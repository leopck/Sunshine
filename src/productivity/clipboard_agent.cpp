#include "clipboard_agent.h"

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <fcntl.h>
#include <io.h>
#include <userenv.h>
#include <wtsapi32.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

namespace productivity::clipboard {
namespace {

constexpr std::uint32_t kFrameMagic = 0x31474143; // "CAG1"
constexpr auto kRestartDelay = std::chrono::seconds(3);
constexpr DWORD kExitGraceMs = 2000;
constexpr std::size_t kMaxQueuedApplies = 4;

enum class FrameType : std::uint32_t {
  Ready = 1,  // Agent to parent: the clipboard monitor runs.
  Buffer = 2, // Both ways: total bytes of a snapshot follow.
  File = 3,   // Both ways: handle is an open file with total bytes.
};

// Both ends are the same executable, so the native layout is safe here.
struct Frame {
  std::uint32_t magic = kFrameMagic;
  FrameType type = FrameType::Ready;
  std::uint32_t format = 0;
  std::uint32_t reserved = 0;
  std::uint64_t total = 0;
  std::uint64_t handle = 0; // Agent to parent: value in the agent. Parent to agent: ready to use.
};

class Handle {
public:
  Handle() = default;
  explicit Handle(HANDLE value) : value_(value) {}
  Handle(Handle &&other) noexcept : value_(std::exchange(other.value_, nullptr)) {}
  Handle &operator=(Handle &&other) noexcept {
    if (this != &other) {
      reset(std::exchange(other.value_, nullptr));
    }
    return *this;
  }
  ~Handle() { reset(); }

  void reset(HANDLE value = nullptr) {
    if (value_ != nullptr && value_ != INVALID_HANDLE_VALUE) {
      CloseHandle(value_);
    }
    value_ = value;
  }
  HANDLE get() const { return value_; }
  HANDLE release() { return std::exchange(value_, nullptr); }
  HANDLE *put() {
    reset();
    return &value_;
  }
  explicit operator bool() const {
    return value_ != nullptr && value_ != INVALID_HANDLE_VALUE;
  }

private:
  HANDLE value_ = nullptr;
};

bool readAll(HANDLE pipe, void *data, std::size_t size) {
  auto *bytes = static_cast<std::uint8_t *>(data);
  while (size != 0) {
    DWORD done = 0;
    const DWORD part = static_cast<DWORD>((std::min)(size, std::size_t{1} << 20));
    if (!ReadFile(pipe, bytes, part, &done, nullptr) || done == 0) {
      return false;
    }
    bytes += done;
    size -= done;
  }
  return true;
}

bool writeAll(HANDLE pipe, const void *data, std::size_t size) {
  const auto *bytes = static_cast<const std::uint8_t *>(data);
  while (size != 0) {
    DWORD done = 0;
    const DWORD part = static_cast<DWORD>((std::min)(size, std::size_t{1} << 20));
    if (!WriteFile(pipe, bytes, part, &done, nullptr) || done == 0) {
      return false;
    }
    bytes += done;
    size -= done;
  }
  return true;
}

// Takes the file out of a CRT descriptor. The descriptor is always closed.
Handle detachFile(int fd) {
  Handle result;
  const auto file = reinterpret_cast<HANDLE>(_get_osfhandle(fd));
  if (file != INVALID_HANDLE_VALUE) {
    HANDLE copy = nullptr;
    if (DuplicateHandle(GetCurrentProcess(), file, GetCurrentProcess(), &copy, 0,
                        FALSE, DUPLICATE_SAME_ACCESS)) {
      result.reset(copy);
    }
  }
  _close(fd);
  return result;
}

// Returns a descriptor that owns the file, or -1.
int attachFile(Handle file) {
  const int fd = _open_osfhandle(reinterpret_cast<intptr_t>(file.get()),
                                 _O_RDONLY | _O_BINARY);
  if (fd >= 0) {
    file.release();
  }
  return fd;
}

bool isFileWithSize(HANDLE file, std::uint64_t size) {
  LARGE_INTEGER actual{};
  return GetFileType(file) == FILE_TYPE_DISK && GetFileSizeEx(file, &actual) &&
         static_cast<std::uint64_t>(actual.QuadPart) == size;
}

bool validSize(std::uint32_t format, std::uint64_t total) {
  return total != 0 &&
         ((format == kSnapshotFormatId && total <= kMaxSnapshotBytes) ||
          (format == kFileArchiveFormatId && total <= kMaxFileArchiveBytes));
}

std::wstring executablePath() {
  std::wstring path(32768, L'\0');
  const DWORD length =
      GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
  path.resize(length < path.size() ? length : 0);
  return path;
}

} // namespace

bool runningAsSystem() {
  Handle token;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, token.put())) {
    return false;
  }
  alignas(TOKEN_USER) std::uint8_t user[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]{};
  DWORD size = 0;
  return GetTokenInformation(token.get(), TokenUser, user, sizeof(user), &size) &&
         IsWellKnownSid(reinterpret_cast<TOKEN_USER *>(user)->User.Sid,
                        WinLocalSystemSid);
}

struct AgentManager::Impl {
  struct Outgoing {
    Frame frame;
    std::vector<std::uint8_t> bytes;
    Handle file;
  };

  explicit Impl(bool asCurrentUser) : asCurrentUser(asCurrentUser) {}

  bool start(SendCallback onFile, StartDiagnosticCallback onFailure,
             SendBufferCallback onBuffer, StartOptions startOptions) {
    if (!onFile || supervisor.joinable()) {
      return false;
    }
    send = std::move(onFile);
    sendBuffer = std::move(onBuffer);
    diagnostic = std::move(onFailure);
    options = startOptions;
    stopping = false;
    try {
      writer = std::thread([this] { writeLoop(); });
      supervisor = std::thread([this] { supervise(); });
    } catch (...) {
      stop();
      return false;
    }
    return true;
  }

  void stop() noexcept {
    HANDLE agent = nullptr;
    {
      std::lock_guard<std::mutex> lock(mutex);
      stopping = true;
      // The agent ends when its input closes. The writer may be using the pipe,
      // so it closes the pipe itself.
      if (process) {
        DuplicateHandle(GetCurrentProcess(), process.get(), GetCurrentProcess(),
                        &agent, 0, FALSE, DUPLICATE_SAME_ACCESS);
      }
    }
    changed.notify_all();
    if (agent != nullptr) {
      if (WaitForSingleObject(agent, kExitGraceMs) != WAIT_OBJECT_0) {
        TerminateProcess(agent, 1);
      }
      CloseHandle(agent);
    }
    if (supervisor.joinable()) {
      supervisor.join();
    }
    if (writer.joinable()) {
      writer.join();
    }
    outgoing.clear();
  }

  // Keeps one agent alive for the user of this session.
  void supervise() {
    bool reported = false;
    while (!stopping) {
      Handle fromAgent;
      const char *stage = nullptr;
      const DWORD error = launch(fromAgent, stage);
      if (error == ERROR_SUCCESS) {
        reported = false;
        readLoop(fromAgent.get());
        ready = false;
        std::unique_lock<std::mutex> lock(mutex);
        // The writer can hold the pipe only while it writes to a dead agent.
        changed.wait(lock, [this] { return !writing; });
        toAgent.reset();
        process.reset();
        outgoing.clear();
      } else if (!reported && error != ERROR_NO_TOKEN && diagnostic) {
        // Nobody being logged in is normal and needs no message.
        reported = true;
        diagnostic(stage, error);
      }
      std::unique_lock<std::mutex> lock(mutex);
      changed.wait_for(lock, kRestartDelay, [this] { return stopping.load(); });
    }
  }

  DWORD launch(Handle &fromAgent, const char *&stage) {
    Handle token;
    void *environment = nullptr;
    if (!asCurrentUser) {
      DWORD session = 0;
      stage = "agent-user";
      if (!ProcessIdToSessionId(GetCurrentProcessId(), &session) ||
          !WTSQueryUserToken(session, token.put())) {
        return GetLastError();
      }
      CreateEnvironmentBlock(&environment, token.get(), FALSE);
    }

    stage = "agent-pipes";
    Handle agentInput;
    Handle agentOutput;
    Handle input;
    if (!CreatePipe(agentInput.put(), input.put(), nullptr, 0) ||
        !CreatePipe(fromAgent.put(), agentOutput.put(), nullptr, 0) ||
        !SetHandleInformation(agentInput.get(), HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT) ||
        !SetHandleInformation(agentOutput.get(), HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT)) {
      const DWORD error = GetLastError();
      DestroyEnvironmentBlock(environment);
      return error;
    }

    // Pass only these two handles to the user's process, never the service's others.
    HANDLE inherited[] = {agentInput.get(), agentOutput.get()};
    SIZE_T attributeBytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attributeBytes);
    std::vector<std::uint8_t> attributes(attributeBytes);
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = agentInput.get();
    startup.StartupInfo.hStdOutput = agentOutput.get();
    std::wstring desktop = L"winsta0\\default";
    startup.StartupInfo.lpDesktop = desktop.data();
    startup.lpAttributeList =
        reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.data());
    const std::wstring path = executablePath();
    std::wstring command = L"\"" + path + L"\" --clipboard-agent " +
                           (options.allowExtendedFormats ? L"1" : L"0") +
                           (options.allowLocalCapture ? L"1" : L"0") +
                           (options.allowRemoteApply ? L"1" : L"0");
    constexpr DWORD kFlags =
        EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW;
    PROCESS_INFORMATION created{};
    stage = "agent-process";
    DWORD error = ERROR_SUCCESS;
    if (!InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &attributeBytes)) {
      error = GetLastError();
    } else {
      const bool started =
          UpdateProcThreadAttribute(startup.lpAttributeList, 0,
                                    PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited,
                                    sizeof(inherited), nullptr, nullptr) &&
          (asCurrentUser
               ? CreateProcessW(path.c_str(), command.data(), nullptr, nullptr, TRUE,
                                kFlags, environment, nullptr, &startup.StartupInfo,
                                &created)
               : CreateProcessAsUserW(token.get(), path.c_str(), command.data(), nullptr,
                                      nullptr, TRUE, kFlags, environment, nullptr,
                                      &startup.StartupInfo, &created));
      if (!started) {
        error = GetLastError();
      }
      DeleteProcThreadAttributeList(startup.lpAttributeList);
    }
    DestroyEnvironmentBlock(environment);
    if (error != ERROR_SUCCESS) {
      return error;
    }
    CloseHandle(created.hThread);
    std::lock_guard<std::mutex> lock(mutex);
    process.reset(created.hProcess);
    toAgent = std::move(input);
    if (stopping) {
      toAgent.reset();
    }
    return ERROR_SUCCESS;
  }

  // The agent runs with the user's rights, so nothing it sends is trusted.
  void readLoop(HANDLE pipe) {
    Frame frame;
    while (readAll(pipe, &frame, sizeof(frame)) && frame.magic == kFrameMagic) {
      switch (frame.type) {
      case FrameType::Ready:
        ready = true;
        break;
      case FrameType::Buffer: {
        if (!validSize(frame.format, frame.total) || frame.total > kInMemoryStagingMaxBytes) {
          return;
        }
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(frame.total));
        if (!readAll(pipe, bytes.data(), bytes.size())) {
          return;
        }
        if (!stopping && sendBuffer && sendBuffer(frame.format, std::move(bytes))) {
          recordCapture(true, frame.total);
        }
        break;
      }
      case FrameType::File: {
        HANDLE copy = nullptr;
        if (!DuplicateHandle(process.get(), reinterpret_cast<HANDLE>(frame.handle),
                             GetCurrentProcess(), &copy, GENERIC_READ, FALSE,
                             DUPLICATE_CLOSE_SOURCE)) {
          return;
        }
        Handle file(copy);
        if (!validSize(frame.format, frame.total) || !isFileWithSize(copy, frame.total)) {
          return;
        }
        const int fd = attachFile(std::move(file));
        if (fd < 0) {
          return;
        }
        if (stopping) {
          _close(fd);
          return;
        }
        recordCapture(false, frame.total);
        send(frame.format, frame.total, fd);
        break;
      }
      default:
        return;
      }
    }
  }

  bool queue(Outgoing item) {
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (stopping || !ready || !options.allowRemoteApply ||
          outgoing.size() >= kMaxQueuedApplies) {
        return false;
      }
      outgoing.push_back(std::move(item));
    }
    changed.notify_all();
    return true;
  }

  // Writes on its own thread, because a slow agent must not delay the stream.
  void writeLoop() {
    std::unique_lock<std::mutex> lock(mutex);
    for (;;) {
      changed.wait(lock, [this] { return stopping || !outgoing.empty(); });
      if (stopping) {
        toAgent.reset();
        return;
      }
      Outgoing item = std::move(outgoing.front());
      outgoing.pop_front();
      if (!toAgent) {
        continue;
      }
      writing = true;
      const HANDLE pipe = toAgent.get();
      const HANDLE agent = process.get();
      lock.unlock();
      deliver(pipe, agent, item);
      lock.lock();
      writing = false;
      changed.notify_all();
    }
  }

  void deliver(HANDLE pipe, HANDLE agent, Outgoing &item) {
    if (item.file) {
      HANDLE remote = nullptr;
      if (!DuplicateHandle(GetCurrentProcess(), item.file.get(), agent, &remote,
                           GENERIC_READ, FALSE, 0)) {
        return;
      }
      item.frame.handle = reinterpret_cast<std::uint64_t>(remote);
    }
    if (writeAll(pipe, &item.frame, sizeof(item.frame)) &&
        writeAll(pipe, item.bytes.data(), item.bytes.size())) {
      std::lock_guard<std::mutex> lock(telemetryMutex);
      ++telemetry.applyCount;
      ++(item.file ? telemetry.diskApplies : telemetry.inMemoryApplies);
      telemetry.bytesReceived += item.frame.total;
      telemetry.lastPayloadBytes = item.frame.total;
    }
  }

  void recordCapture(bool inMemory, std::uint64_t bytes) {
    std::lock_guard<std::mutex> lock(telemetryMutex);
    ++telemetry.captureCount;
    ++(inMemory ? telemetry.inMemoryCaptures : telemetry.diskCaptures);
    telemetry.bytesSent += bytes;
    telemetry.lastPayloadBytes = bytes;
  }

  const bool asCurrentUser;
  SendCallback send;
  SendBufferCallback sendBuffer;
  StartDiagnosticCallback diagnostic;
  StartOptions options;
  std::atomic<bool> stopping{false};
  std::atomic<bool> ready{false};
  std::mutex mutex; // Guards the fields up to writing.
  std::condition_variable changed;
  std::deque<Outgoing> outgoing;
  Handle toAgent;
  Handle process; // Changed only by the supervisor thread.
  bool writing = false;
  mutable std::mutex telemetryMutex;
  Telemetry telemetry;
  std::thread supervisor;
  std::thread writer;
};

AgentManager::AgentManager(bool asCurrentUser)
    : impl_(std::make_unique<Impl>(asCurrentUser)) {}
AgentManager::~AgentManager() { impl_->stop(); }

bool AgentManager::start(SendCallback onLocalChange, DesktopSyncCallback,
                         StartDiagnosticCallback onStartFailure,
                         SendBufferCallback onLocalBuffer, StartOptions options) {
  return impl_->start(std::move(onLocalChange), std::move(onStartFailure),
                      std::move(onLocalBuffer), options);
}

void AgentManager::stop() noexcept { impl_->stop(); }
bool AgentManager::running() const noexcept { return impl_->ready; }

bool AgentManager::applyRemote(std::uint32_t formatId, std::uint64_t totalBytes, int fd) {
  if (fd < 0) {
    return false;
  }
  Impl::Outgoing item;
  item.file = detachFile(fd);
  item.frame.type = FrameType::File;
  item.frame.format = formatId;
  item.frame.total = totalBytes;
  return item.file && validSize(formatId, totalBytes) && impl_->queue(std::move(item));
}

bool AgentManager::applyRemoteBuffer(std::uint32_t format, std::vector<std::uint8_t> bytes) {
  if (!validSize(format, bytes.size()) || bytes.size() > kInMemoryStagingMaxBytes) {
    return false;
  }
  Impl::Outgoing item;
  item.frame.type = FrameType::Buffer;
  item.frame.format = format;
  item.frame.total = bytes.size();
  item.bytes = std::move(bytes);
  return impl_->queue(std::move(item));
}

Telemetry AgentManager::telemetry() const {
  std::lock_guard<std::mutex> lock(impl_->telemetryMutex);
  return impl_->telemetry;
}

int runAgent(int argc, char *argv[]) {
  const std::string flags = argc > 2 ? argv[2] : "";
  if (flags.size() != 3) {
    return 2;
  }
  StartOptions options;
  options.allowExtendedFormats = flags[0] == '1';
  options.allowLocalCapture = flags[1] == '1';
  options.allowRemoteApply = flags[2] == '1';
  const HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
  const HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);

  std::mutex outputMutex;
  Manager manager;
  const bool started = manager.start(
      [&](std::uint32_t format, std::uint64_t total, int fd) {
        Handle file = detachFile(fd);
        if (!file) {
          return;
        }
        Frame frame;
        frame.type = FrameType::File;
        frame.format = format;
        frame.total = total;
        frame.handle = reinterpret_cast<std::uint64_t>(file.get());
        std::lock_guard<std::mutex> lock(outputMutex);
        if (writeAll(output, &frame, sizeof(frame))) {
          file.release(); // The parent closes it when it takes its copy.
        }
      },
      {}, {},
      [&](std::uint32_t format, std::vector<std::uint8_t> &&bytes) {
        Frame frame;
        frame.type = FrameType::Buffer;
        frame.format = format;
        frame.total = bytes.size();
        std::lock_guard<std::mutex> lock(outputMutex);
        return writeAll(output, &frame, sizeof(frame)) &&
               writeAll(output, bytes.data(), bytes.size());
      },
      options);
  if (!started) {
    return 3;
  }
  Frame frame; // Ready
  {
    std::lock_guard<std::mutex> lock(outputMutex);
    if (!writeAll(output, &frame, sizeof(frame))) {
      return 4;
    }
  }

  while (readAll(input, &frame, sizeof(frame)) && frame.magic == kFrameMagic) {
    if (frame.type == FrameType::File) {
      const int fd = attachFile(Handle(reinterpret_cast<HANDLE>(frame.handle)));
      if (fd >= 0) {
        manager.applyRemote(frame.format, frame.total, fd);
      }
    } else if (frame.type == FrameType::Buffer && frame.total <= kInMemoryStagingMaxBytes) {
      std::vector<std::uint8_t> bytes(static_cast<std::size_t>(frame.total));
      if (!readAll(input, bytes.data(), bytes.size())) {
        break;
      }
      manager.applyRemoteBuffer(frame.format, std::move(bytes));
    } else {
      break;
    }
  }
  manager.stop();
  return 0;
}

} // namespace productivity::clipboard

#endif
