#if defined(_WIN32)
#include "src/productivity/clipboard.h"
#include "src/productivity/clipboard_agent.h"

#include <gtest/gtest.h>

#include <windows.h>
#include <shlobj.h>
#include <shellapi.h>
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>

#include <atomic>
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace {
using productivity::clipboard::Manager;
using Bytes = std::vector<std::uint8_t>;

struct Descriptor {
  int fd {-1};
  ~Descriptor() {
    if (fd >= 0) {
      _close(fd);
    }
  }

  Descriptor() = default;
  explicit Descriptor(int owned): fd {owned} {}
  Descriptor(const Descriptor &) = delete;
  Descriptor &operator=(const Descriptor &) = delete;

  Descriptor(Descriptor &&other) noexcept : fd {std::exchange(other.fd, -1)} {}
  Descriptor &operator=(Descriptor &&other) noexcept {
    if (this != &other) {
      if (fd >= 0) {
        _close(fd);
      }
      fd = std::exchange(other.fd, -1);
    }
    return *this;
  }

  int release() {
    return std::exchange(fd, -1);
  }
};

struct Packet {
  std::uint32_t format {};
  std::uint64_t total {};
  Bytes bytes;
};

class Outbox {
public:
  void capture(std::uint32_t format, std::uint64_t total, int fd) {
    Descriptor owned {fd};
    std::lock_guard lock {mutex};
    packet.reset();
    error.clear();
    try {
      if (total > 64u * 1024u * 1024u) {
        throw std::runtime_error("unexpectedly large fixture");
      }
      if (_lseeki64(fd, 0, SEEK_SET) != 0) {
        throw std::runtime_error("invalid capture position");
      }
      Packet result {format, total, {}};
      result.bytes.resize(static_cast<std::size_t>(total));
      std::size_t offset = 0;
      while (offset < result.bytes.size()) {
        const auto remaining = result.bytes.size() - offset;
        const auto count = static_cast<unsigned int>(std::min<std::size_t>(65536, remaining));
        const int got = _read(fd, result.bytes.data() + offset, count);
        if (got <= 0) {
          throw std::runtime_error("short clipboard capture read");
        }
        offset += static_cast<std::size_t>(got);
      }
      packet = std::move(result);
    } catch (const std::exception &exception) {
      error = exception.what();
    }
    ready = true;
    condition.notify_one();
  }

  std::optional<Packet> take() {
    std::unique_lock lock {mutex};
    if (!condition.wait_for(lock, std::chrono::seconds(10), [this] { return ready; })) {
      throw std::runtime_error("native clipboard capture timed out");
    }
    ready = false;
    if (!error.empty()) {
      throw std::runtime_error(error);
    }
    return std::move(packet);
  }

  bool available() {
    std::lock_guard lock {mutex};
    return ready;
  }

private:
  std::mutex mutex;
  std::condition_variable condition;
  bool ready {false};
  std::optional<Packet> packet;
  std::string error;
};

// Receives snapshots from the in-memory SendBufferCallback path.
class BufferOutbox {
public:
  bool capture(std::uint32_t format, Bytes &&bytes) {
    std::lock_guard lock {mutex};
    const auto total = static_cast<std::uint64_t>(bytes.size());
    packet = Packet {format, total, std::move(bytes)};
    ++count;
    ready = true;
    condition.notify_one();
    return true;
  }

  std::optional<Packet> take() {
    std::unique_lock lock {mutex};
    if (!condition.wait_for(lock, std::chrono::seconds(10), [this] { return ready; })) {
      throw std::runtime_error("in-memory clipboard capture timed out");
    }
    ready = false;
    return std::move(packet);
  }

  bool available() {
    std::lock_guard lock {mutex};
    return ready;
  }

  std::size_t captures() {
    std::lock_guard lock {mutex};
    return count;
  }

private:
  std::mutex mutex;
  std::condition_variable condition;
  bool ready {false};
  std::size_t count {0};
  std::optional<Packet> packet;
};

std::optional<std::wstring> environmentValue(const wchar_t *name) {
  const DWORD size = GetEnvironmentVariableW(name, nullptr, 0);
  if (size == 0) {
    return std::nullopt;
  }
  std::wstring value(size, L'\0');
  const DWORD written = GetEnvironmentVariableW(name, value.data(), size);
  value.resize(written);
  return value;
}

// Points TMP and TEMP at a missing directory, so any %TEMP% staging fails.
class MissingTempDirectory {
public:
  MissingTempDirectory():
      path {std::filesystem::temp_directory_path() /
            (L"sunshine-no-temp-" + std::to_wstring(GetCurrentProcessId()) + L"-missing")},
      savedTmp {environmentValue(L"TMP")},
      savedTemp {environmentValue(L"TEMP")} {
    std::error_code ignored;
    std::filesystem::remove_all(path, ignored);
    SetEnvironmentVariableW(L"TMP", path.c_str());
    SetEnvironmentVariableW(L"TEMP", path.c_str());
  }

  ~MissingTempDirectory() {
    SetEnvironmentVariableW(L"TMP", savedTmp ? savedTmp->c_str() : nullptr);
    SetEnvironmentVariableW(L"TEMP", savedTemp ? savedTemp->c_str() : nullptr);
  }

  MissingTempDirectory(const MissingTempDirectory &) = delete;
  MissingTempDirectory &operator=(const MissingTempDirectory &) = delete;

  bool active() const {
    wchar_t buffer[MAX_PATH + 1] {};
    const DWORD length = GetTempPathW(MAX_PATH + 1, buffer);
    const std::wstring expected = path.wstring();
    return length != 0 && std::wstring(buffer, length).rfind(expected, 0) == 0 &&
           GetFileAttributesW(expected.c_str()) == INVALID_FILE_ATTRIBUTES;
  }

  std::filesystem::path path;

private:
  std::optional<std::wstring> savedTmp;
  std::optional<std::wstring> savedTemp;
};

class Workspace {
public:
  Workspace() {
    static std::uint32_t serial = 0;
    const auto name = "sunshine-clipboard-" + std::to_string(GetCurrentProcessId()) +
                      '-' + std::to_string(GetTickCount64()) + '-' + std::to_string(++serial);
    root = std::filesystem::temp_directory_path() / name;
    std::filesystem::create_directories(root);
  }

  ~Workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
  }

  std::filesystem::path root;
};

void logClipboardSequence(const char *location) {
  SetLastError(ERROR_SUCCESS);
  const auto sequence = GetClipboardSequenceNumber();
  const auto error = GetLastError();
  std::cerr << location << ": clipboard sequence=" << sequence
            << ", last-error=" << error << '\n';
}

bool logClipboardOpen(const char *location) {
  const bool opened = OpenClipboard(nullptr) != 0;
  const auto error = opened ? ERROR_SUCCESS : GetLastError();
  std::cerr << location << ": OpenClipboard="
            << (opened ? "success" : "failed") << ", last-error=" << error << '\n';
  if (opened) {
    CloseClipboard();
  }
  return opened;
}

void syncDesktop() {
  HDESK desktop = OpenInputDesktop(DF_ALLOWOTHERACCOUNTHOOK, FALSE, GENERIC_ALL);
  if (!desktop) {
    const auto error = GetLastError();
    std::cerr << "Desktop synchronization: OpenInputDesktop failed with Win32 error " << error << '\n';
    throw std::system_error(static_cast<int>(error), std::system_category(), "OpenInputDesktop");
  }
  if (!SetThreadDesktop(desktop)) {
    const auto error = GetLastError();
    std::cerr << "Desktop synchronization: SetThreadDesktop failed with Win32 error " << error << '\n';
    CloseDesktop(desktop);
    throw std::system_error(static_cast<int>(error), std::system_category(), "SetThreadDesktop");
  }
  logClipboardSequence("After desktop synchronization");
  const bool clipboardAvailable = logClipboardOpen("After desktop synchronization");
  CloseDesktop(desktop);
  if (!clipboardAvailable) {
    throw std::runtime_error("OpenClipboard failed after desktop synchronization");
  }
}

bool attach(Manager &manager, Outbox &outbox,
            productivity::clipboard::StartOptions options = {}) {
  logClipboardSequence("Before desktop synchronization");
  if (!logClipboardOpen("Before desktop synchronization")) {
    return false;
  }
  return manager.start([&outbox](std::uint32_t format, std::uint64_t total, int fd) {
    outbox.capture(format, total, fd);
  }, syncDesktop, [](const char *stage, std::uint32_t nativeError) {
    std::cerr << "Clipboard startup failed at " << stage
              << " (native error " << nativeError << ")\n";
  }, {}, options);
}

bool attachWithBuffer(Manager &manager, Outbox &outbox, BufferOutbox &buffers,
                      productivity::clipboard::StartOptions options = {}) {
  logClipboardSequence("Before desktop synchronization");
  if (!logClipboardOpen("Before desktop synchronization")) {
    return false;
  }
  return manager.start(
    [&outbox](std::uint32_t format, std::uint64_t total, int fd) {
      outbox.capture(format, total, fd);
    },
    syncDesktop,
    [](const char *stage, std::uint32_t nativeError) {
      std::cerr << "Clipboard startup failed at " << stage
                << " (native error " << nativeError << ")\n";
    },
    [&buffers](std::uint32_t format, Bytes &&bytes) {
      return buffers.capture(format, std::move(bytes));
    },
    options
  );
}

class ClipboardGuard {
public:
  ClipboardGuard() {
    open = OpenClipboard(nullptr) != 0;
  }

  ~ClipboardGuard() {
    if (open) {
      CloseClipboard();
    }
  }

  bool open {false};
};

bool setBytes(UINT format, const Bytes &bytes) {
  HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes.size());
  if (!memory) {
    return false;
  }
  if (void *destination = GlobalLock(memory)) {
    std::memcpy(destination, bytes.data(), bytes.size());
    GlobalUnlock(memory);
  } else {
    GlobalFree(memory);
    return false;
  }
  if (!SetClipboardData(format, memory)) {
    GlobalFree(memory);
    return false;
  }
  return true;
}

std::optional<Bytes> getBytes(UINT requested) {
  ClipboardGuard clipboard;
  if (!clipboard.open) {
    return std::nullopt;
  }
  HGLOBAL memory = GetClipboardData(requested);
  if (!memory) {
    return std::nullopt;
  }
  void *source = GlobalLock(memory);
  if (!source) {
    return std::nullopt;
  }
  Bytes result(static_cast<std::size_t>(GlobalSize(memory)));
  std::memcpy(result.data(), source, result.size());
  GlobalUnlock(memory);
  return result;
}

Bytes wideBytes(std::wstring_view text) {
  Bytes result((text.size() + 1) * sizeof(wchar_t), 0);
  std::memcpy(result.data(), text.data(), text.size() * sizeof(wchar_t));
  return result;
}

void append32(Bytes &bytes, std::uint32_t value) {
  for (int shift = 0; shift < 32; shift += 8) {
    bytes.push_back(static_cast<std::uint8_t>(value >> shift));
  }
}

void append64(Bytes &bytes, std::uint64_t value) {
  for (int shift = 0; shift < 64; shift += 8) {
    bytes.push_back(static_cast<std::uint8_t>(value >> shift));
  }
}

template<typename Value>
Value readLittle(const Bytes &bytes, std::size_t offset) {
  Value value {};
  std::memcpy(&value, bytes.data() + offset, sizeof(value));
  return value;
}

std::uint16_t read16(const Bytes &bytes, std::size_t offset) {
  return static_cast<std::uint16_t>(bytes[offset]) |
         static_cast<std::uint16_t>(bytes[offset + 1] << 8);
}

// Builds a format-1 snapshot from (kind, data) records in the given order.
Bytes snapshotWire(const std::vector<std::pair<std::uint32_t, Bytes>> &records) {
  std::uint64_t total = 32;
  for (const auto &record : records) {
    total += 16 + record.second.size();
  }
  Bytes wire {'P', 'C', 'B', 'B', 1, 0, 1, 0};
  append32(wire, 32);
  append32(wire, static_cast<std::uint32_t>(records.size()));
  append64(wire, total);
  append64(wire, 0);
  for (const auto &[kind, data] : records) {
    append32(wire, kind);
    append32(wire, 0);
    append64(wire, static_cast<std::uint64_t>(data.size()));
    wire.insert(wire.end(), data.begin(), data.end());
  }
  return wire;
}

std::map<std::uint32_t, Bytes> decodeSnapshot(const Bytes &bytes) {
  if (bytes.size() < 32 || std::memcmp(bytes.data(), "PCBB", 4) != 0 ||
      read16(bytes, 4) != 1 || read16(bytes, 6) != 1 ||
      readLittle<std::uint32_t>(bytes, 8) != 32 ||
      readLittle<std::uint64_t>(bytes, 16) != bytes.size() ||
      readLittle<std::uint64_t>(bytes, 24) != 0) {
    throw std::runtime_error("invalid snapshot header");
  }
  const auto count = readLittle<std::uint32_t>(bytes, 12);
  std::map<std::uint32_t, Bytes> entries;
  std::size_t offset = 32;
  for (std::uint32_t index = 0; index < count; ++index) {
    if (offset + 16 > bytes.size()) {
      throw std::runtime_error("truncated representation header");
    }
    const auto kind = readLittle<std::uint32_t>(bytes, offset);
    if (readLittle<std::uint32_t>(bytes, offset + 4) != 0) {
      throw std::runtime_error("nonzero representation flags");
    }
    const auto size = readLittle<std::uint64_t>(bytes, offset + 8);
    offset += 16;
    if (size > bytes.size() - offset || !entries.emplace(kind, Bytes(bytes.begin() + offset, bytes.begin() + offset + size)).second) {
      throw std::runtime_error("invalid representation length or duplicate kind");
    }
    offset += static_cast<std::size_t>(size);
  }
  if (offset != bytes.size()) {
    throw std::runtime_error("trailing snapshot data");
  }
  return entries;
}

Descriptor descriptorFor(const std::filesystem::path &path, const Bytes &bytes) {
  Descriptor fd {_wopen(path.wstring().c_str(), _O_BINARY | _O_CREAT | _O_TRUNC | _O_RDWR, _S_IREAD | _S_IWRITE)};
  if (fd.fd < 0) {
    throw std::system_error(errno, std::generic_category(), "open test transfer descriptor");
  }
  std::size_t offset = 0;
  while (offset < bytes.size()) {
    const auto count = static_cast<unsigned int>(std::min<std::size_t>(4096, bytes.size() - offset));
    const int put = _write(fd.fd, bytes.data() + offset, count);
    if (put <= 0) {
      throw std::runtime_error("short fixture write");
    }
    offset += static_cast<std::size_t>(put);
  }
  if (_lseeki64(fd.fd, 0, SEEK_SET) != 0) {
    throw std::runtime_error("fixture seek failed");
  }
  return fd;
}

std::optional<std::vector<std::wstring>> selectedFiles() {
  ClipboardGuard clipboard;
  if (!clipboard.open) {
    return std::nullopt;
  }
  auto *drop = static_cast<HDROP>(GetClipboardData(CF_HDROP));
  if (!drop) {
    return std::nullopt;
  }
  const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
  std::vector<std::wstring> result;
  for (UINT index = 0; index < count; ++index) {
    const UINT chars = DragQueryFileW(drop, index, nullptr, 0);
    std::wstring path(chars, L'\0');
    DragQueryFileW(drop, index, path.data(), chars + 1);
    result.push_back(std::move(path));
  }
  return result;
}

template<typename Predicate>
bool waitUntil(Predicate &&predicate) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return false;
}

bool clearClipboard() {
  ClipboardGuard clipboard;
  return clipboard.open && EmptyClipboard() != 0;
}

Bytes readFile(const std::filesystem::path &path) {
  std::ifstream input(path, std::ios::binary | std::ios::ate);
  if (!input) {
    throw std::runtime_error("failed to open a file fixture");
  }
  const auto size = input.tellg();
  if (size < 0) {
    throw std::runtime_error("invalid file fixture size");
  }
  Bytes bytes(static_cast<std::size_t>(size));
  input.seekg(0);
  input.read(reinterpret_cast<char *>(bytes.data()), size);
  if (!input) {
    throw std::runtime_error("failed to read a file fixture");
  }
  return bytes;
}

class NativeClipboardTest : public ::testing::Test {
protected:
  void SetUp() override {
    const char *requested = std::getenv("SUNSHINE_NATIVE_WINDOWS_CLIPBOARD_TEST");
    if (!requested || std::strcmp(requested, "1") != 0) {
      GTEST_SKIP() << "Set SUNSHINE_NATIVE_WINDOWS_CLIPBOARD_TEST=1 only in an isolated Windows test session";
    }
  }
};

TEST_F(NativeClipboardTest, ReceivesBeforeAnyLocalCapture) {
  Manager receiver;
  Outbox echo;
  ASSERT_TRUE(attach(receiver, echo));
  ASSERT_TRUE(receiver.running());
  std::this_thread::sleep_for(std::chrono::milliseconds(150));
  EXPECT_FALSE(echo.available());

  const auto expected = wideBytes(L"Host first: \u03bb\u03c6\U0001F409");
  const auto total = static_cast<std::uint64_t>(48 + expected.size());
  Bytes packet {
    'P', 'C', 'B', 'B',
    1, 0,
    1, 0,
    32, 0, 0, 0,
    1, 0, 0, 0,
  };
  append64(packet, total);
  append64(packet, 0);
  append32(packet, 1);
  append32(packet, 0);
  append64(packet, static_cast<std::uint64_t>(expected.size()));
  packet.insert(packet.end(), expected.begin(), expected.end());
  ASSERT_EQ(packet.size(), total);

  auto received = descriptorFor(
      std::filesystem::temp_directory_path() / L"sunshine-native-initial-receive.bin", packet);
  ASSERT_TRUE(receiver.applyRemote(productivity::clipboard::kSnapshotFormatId,
                                   total, received.release()));
  ASSERT_TRUE(waitUntil([&expected] {
    return getBytes(CF_UNICODETEXT) == std::optional<Bytes> {expected};
  }));
  ASSERT_EQ(getBytes(CF_UNICODETEXT), std::optional<Bytes> {expected});
  std::this_thread::sleep_for(std::chrono::milliseconds(150));
  EXPECT_FALSE(echo.available());
  receiver.stop();
}

TEST_F(NativeClipboardTest, SilentlyStartsThenPreservesUnicodeInBothDirections) {
  Manager source;
  Outbox outbound;
  ASSERT_TRUE(attach(source, outbound));
  ASSERT_TRUE(source.running());
  std::this_thread::sleep_for(std::chrono::milliseconds(150));
  EXPECT_FALSE(outbound.available());

  {
    ClipboardGuard clipboard;
    ASSERT_TRUE(clipboard.open);
    ASSERT_TRUE(EmptyClipboard());
    const auto expected = wideBytes(L"Normal Ctrl+C: \u03bb\u03c6\U0001F409");
    ASSERT_TRUE(setBytes(CF_UNICODETEXT, expected));
  }
  const auto packet = outbound.take();
  ASSERT_TRUE(packet.has_value());
  ASSERT_EQ(packet->format, productivity::clipboard::kSnapshotFormatId);
  source.stop();
  ASSERT_TRUE(clearClipboard());

  const auto entries = decodeSnapshot(packet->bytes);
  ASSERT_EQ(entries.size(), 1u);
  const auto expected = wideBytes(L"Normal Ctrl+C: \u03bb\u03c6\U0001F409");
  ASSERT_EQ(entries.at(1), expected);

  Manager receiver;
  Outbox echo;
  ASSERT_TRUE(attach(receiver, echo));
  auto received = descriptorFor(std::filesystem::temp_directory_path() / L"sunshine-native-text-transfer.bin", packet->bytes);
  ASSERT_TRUE(receiver.applyRemote(packet->format, packet->total, received.release()));
  ASSERT_TRUE(waitUntil([] { return getBytes(CF_UNICODETEXT).has_value(); }));
  ASSERT_EQ(getBytes(CF_UNICODETEXT), std::optional<Bytes> {expected});
  source.stop();
  receiver.stop();
  EXPECT_FALSE(echo.available());
}

Bytes dibFixture() {
  Bytes dib;
  append32(dib, 40);
  append32(dib, 2);
  append32(dib, 2);
  dib.insert(dib.end(), {1, 0, 32, 0, 0, 0, 0, 0});
  append32(dib, 16);
  append32(dib, 0);
  append32(dib, 0);
  append32(dib, 0);
  append32(dib, 0);
  dib.insert(dib.end(), {255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 255, 255});
  return dib;
}

Bytes htmlFixture() {
  const std::string document = "<html><body><!--StartFragment--><b>hi</b><!--EndFragment--></body></html>";
  std::string header =
      "Version:0.9\r\n"
      "StartHTML:0000000000\r\n"
      "EndHTML:0000000000\r\n"
      "StartFragment:0000000000\r\n"
      "EndFragment:0000000000\r\n";
  auto setOffset = [&header](std::string_view label, std::size_t value) {
    const auto text = std::to_string(value);
    header.replace(header.find(label) + label.size(), 10,
                   std::string(10 - text.size(), '0') + text);
  };
  setOffset("StartHTML:", header.size());
  setOffset("EndHTML:", header.size() + document.size());
  const std::string startMarker = "<!--StartFragment-->";
  setOffset("StartFragment:", header.size() + document.find(startMarker) + startMarker.size());
  setOffset("EndFragment:", header.size() + document.find("<!--EndFragment-->"));
  Bytes bytes(header.begin(), header.end());
  bytes.insert(bytes.end(), document.begin(), document.end());
  return bytes;
}

TEST_F(NativeClipboardTest, RetainsAllSupportedRepresentationsTogether) {
  const UINT html = RegisterClipboardFormatW(L"HTML Format");
  const UINT rtf = RegisterClipboardFormatW(L"Rich Text Format");
  const UINT png = RegisterClipboardFormatW(L"PNG");
  const UINT jpeg = RegisterClipboardFormatW(L"JPEG");
  const UINT jfif = RegisterClipboardFormatW(L"JFIF");
  ASSERT_TRUE(html && rtf && png && jpeg && jfif);
  const Bytes text = wideBytes(L"styled\U0001F409text");
  const Bytes htmlBytes = htmlFixture();
  const Bytes rtfBytes = {'{', '\\', 'r', 't', 'f', '1', ' ', '\\', 'b', ' ', 'h', 'i', '}'};
  const auto dib = dibFixture();
  const Bytes pngBytes = {137, 80, 78, 71, 13, 10, 26, 10, 0, 0, 0, 13,
                          73, 72, 68, 82, 0, 0, 0, 1, 0, 0, 0, 1, 8, 4, 0, 0, 0, 0, 31, 21, 196, 193};
  const Bytes jpegBytes = {0xFF, 0xD8, 0xFF, 0xD9};
  const Bytes jfifBytes = {0xFF, 0xD8, 0xFF, 0xE0, 0, 2, 0, 0xFF, 0xD9};

  Manager source;
  Outbox outbound;
  ASSERT_TRUE(attach(source, outbound));
  {
    ClipboardGuard clipboard;
    ASSERT_TRUE(clipboard.open);
    ASSERT_TRUE(EmptyClipboard());
    ASSERT_TRUE(setBytes(CF_UNICODETEXT, text));
    ASSERT_TRUE(setBytes(html, htmlBytes));
    ASSERT_TRUE(setBytes(rtf, rtfBytes));
    ASSERT_TRUE(setBytes(CF_DIB, dib));
    ASSERT_TRUE(setBytes(png, pngBytes));
    ASSERT_TRUE(setBytes(jpeg, jpegBytes));
    ASSERT_TRUE(setBytes(jfif, jfifBytes));
  }
  const auto packet = outbound.take();
  ASSERT_TRUE(packet.has_value());
  ASSERT_EQ(packet->format, productivity::clipboard::kSnapshotFormatId);
  source.stop();
  ASSERT_TRUE(clearClipboard());

  const auto entries = decodeSnapshot(packet->bytes);
  ASSERT_EQ(entries.size(), 7u);
  const std::map<std::uint32_t, Bytes> expected {
    {1, text}, {2, htmlBytes}, {3, rtfBytes}, {4, dib}, {5, pngBytes}, {6, jpegBytes}, {7, jfifBytes}};
  for (const auto &[kind, bytes] : expected) {
    EXPECT_EQ(entries.at(kind), bytes) << kind;
  }

  Manager receiver;
  Outbox echo;
  ASSERT_TRUE(attach(receiver, echo));
  auto received = descriptorFor(std::filesystem::temp_directory_path() / L"sunshine-native-formats-transfer.bin", packet->bytes);
  ASSERT_TRUE(receiver.applyRemote(packet->format, packet->total, received.release()));
  ASSERT_TRUE(waitUntil([jfif] { return getBytes(jfif).has_value(); }));
  for (const auto &[kind, bytes] : expected) {
    const UINT format = kind == 1 ? CF_UNICODETEXT : kind == 4 ? CF_DIB :
                        kind == 5 ? png : kind == 6 ? jpeg : kind == 7 ? jfif :
                        kind == 2 ? html : rtf;
    EXPECT_EQ(getBytes(format), std::optional<Bytes> {bytes}) << kind;
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  receiver.stop();
  EXPECT_FALSE(echo.available());
}

TEST_F(NativeClipboardTest, StagesExplorerDirectoryAndBinaryContents) {
  Workspace workspace;
  const auto sourceRoot = workspace.root / L"selected";
  const auto sourceFile = sourceRoot / L"nested" / L"payload.bin";
  std::filesystem::create_directories(sourceFile.parent_path());
  const Bytes expected {0, 255, 1, 0, 42, 128, 65, 10};
  {
    std::ofstream output(sourceFile, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(output.is_open());
    output.write(reinterpret_cast<const char *>(expected.data()), expected.size());
    ASSERT_TRUE(output.good());
  }

  DROPFILES header {};
  header.pFiles = sizeof(header);
  header.fWide = TRUE;
  const auto prefix = sourceRoot.wstring() + std::wstring(2, L'\0');
  Bytes drop(sizeof(header) + prefix.size() * sizeof(wchar_t));
  std::memcpy(drop.data(), &header, sizeof(header));
  std::memcpy(drop.data() + sizeof(header), prefix.data(), prefix.size() * sizeof(wchar_t));

  Manager source;
  Outbox outbound;
  ASSERT_TRUE(attach(source, outbound));
  {
    ClipboardGuard clipboard;
    ASSERT_TRUE(clipboard.open);
    ASSERT_TRUE(EmptyClipboard());
    ASSERT_TRUE(setBytes(CF_HDROP, drop));
  }
  const auto packet = outbound.take();
  ASSERT_TRUE(packet.has_value());
  ASSERT_EQ(packet->format, productivity::clipboard::kFileArchiveFormatId);
  source.stop();
  ASSERT_TRUE(clearClipboard());
  std::filesystem::remove_all(sourceRoot);

  Manager receiver;
  Outbox echo;
  ASSERT_TRUE(attach(receiver, echo));
  auto received = descriptorFor(std::filesystem::temp_directory_path() / L"sunshine-native-files-transfer.bin", packet->bytes);
  ASSERT_TRUE(receiver.applyRemote(packet->format, packet->total, received.release()));
  ASSERT_TRUE(waitUntil([] { return selectedFiles().has_value(); }));

  const auto paths = selectedFiles();
  ASSERT_TRUE(paths.has_value());
  ASSERT_EQ(paths->size(), 1u);
  const std::filesystem::path staged = paths->front() / std::filesystem::path(L"nested");
  const auto stagedFile = staged / sourceFile.filename();
  EXPECT_NE(stagedFile, sourceFile);
  EXPECT_TRUE(std::filesystem::is_regular_file(stagedFile));
  EXPECT_EQ(readFile(stagedFile), expected);
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  receiver.stop();
  EXPECT_FALSE(echo.available());
}

TEST_F(NativeClipboardTest, TrimsPaddedUnicodeWithTrailingGarbage) {
  Manager source;
  Outbox outbound;
  ASSERT_TRUE(attach(source, outbound));
  const auto expected = wideBytes(L"Padded text \u03bb");
  Bytes padded = expected;
  padded.insert(padded.end(), {0xDE, 0xAD, 0xBE, 0xEF, 0x42, 0x43});
  {
    ClipboardGuard clipboard;
    ASSERT_TRUE(clipboard.open);
    ASSERT_TRUE(EmptyClipboard());
    ASSERT_TRUE(setBytes(CF_UNICODETEXT, padded));
  }
  const auto packet = outbound.take();
  ASSERT_TRUE(packet.has_value());
  ASSERT_EQ(packet->format, productivity::clipboard::kSnapshotFormatId);
  source.stop();

  const auto entries = decodeSnapshot(packet->bytes);
  ASSERT_EQ(entries.size(), 1u);
  EXPECT_EQ(entries.at(1), expected);
}

TEST_F(NativeClipboardTest, SkipsOversizedSecondaryFormatAndPreservesValidText) {
  Manager source;
  Outbox outbound;
  ASSERT_TRUE(attach(source, outbound));
  const auto expected = wideBytes(L"Valid text beside 65 MiB DIB");
  Bytes oversizedDib(65u * 1024u * 1024u, 0x33);
  {
    ClipboardGuard clipboard;
    ASSERT_TRUE(clipboard.open);
    ASSERT_TRUE(EmptyClipboard());
    ASSERT_TRUE(setBytes(CF_UNICODETEXT, expected));
    ASSERT_TRUE(setBytes(CF_DIB, oversizedDib));
  }
  const auto packet = outbound.take();
  ASSERT_TRUE(packet.has_value());
  ASSERT_EQ(packet->format, productivity::clipboard::kSnapshotFormatId);
  source.stop();

  const auto entries = decodeSnapshot(packet->bytes);
  ASSERT_EQ(entries.size(), 1u);
  EXPECT_EQ(entries.at(1), expected);
}

TEST_F(NativeClipboardTest, DropsUncompressedDibWhenCombinedWithCompressedPngExceedsCap) {
  const UINT png = RegisterClipboardFormatW(L"PNG");
  ASSERT_NE(png, 0u);
  Manager source;
  Outbox outbound;
  ASSERT_TRUE(attach(source, outbound));
  const auto expectedText = wideBytes(L"Compressed PNG wins over 40 MiB DIB");
  Bytes largeDib(40u * 1024u * 1024u, 0x22);
  Bytes largePng(30u * 1024u * 1024u, 0x77);
  {
    ClipboardGuard clipboard;
    ASSERT_TRUE(clipboard.open);
    ASSERT_TRUE(EmptyClipboard());
    ASSERT_TRUE(setBytes(CF_UNICODETEXT, expectedText));
    ASSERT_TRUE(setBytes(CF_DIB, largeDib));
    ASSERT_TRUE(setBytes(png, largePng));
  }
  const auto packet = outbound.take();
  ASSERT_TRUE(packet.has_value());
  ASSERT_EQ(packet->format, productivity::clipboard::kSnapshotFormatId);
  source.stop();

  const auto entries = decodeSnapshot(packet->bytes);
  ASSERT_EQ(entries.size(), 2u);
  EXPECT_EQ(entries.at(1), expectedText);
  EXPECT_EQ(entries.count(4), 0u);
  EXPECT_EQ(entries.at(5), largePng);
}

TEST_F(NativeClipboardTest, RoundTripsMultiChunkLargeImageAndText) {
  const UINT png = RegisterClipboardFormatW(L"PNG");
  ASSERT_NE(png, 0u);
  Manager source;
  Outbox outbound;
  ASSERT_TRUE(attach(source, outbound));
  const auto expectedText = wideBytes(L"Large image caption \U0001F680");
  Bytes largePng(128u * 1024u + 37u);
  for (std::size_t i = 0; i < largePng.size(); ++i) {
    largePng[i] = static_cast<std::uint8_t>((i * 31u + 7u) & 0xFFu);
  }
  {
    ClipboardGuard clipboard;
    ASSERT_TRUE(clipboard.open);
    ASSERT_TRUE(EmptyClipboard());
    ASSERT_TRUE(setBytes(CF_UNICODETEXT, expectedText));
    ASSERT_TRUE(setBytes(png, largePng));
  }
  const auto packet = outbound.take();
  ASSERT_TRUE(packet.has_value());
  ASSERT_EQ(packet->format, productivity::clipboard::kSnapshotFormatId);
  source.stop();

  {
    ClipboardGuard clipboard;
    ASSERT_TRUE(clipboard.open);
    ASSERT_TRUE(EmptyClipboard());
  }

  Manager receiver;
  Outbox echo;
  ASSERT_TRUE(attach(receiver, echo));
  auto received = descriptorFor(
      std::filesystem::temp_directory_path() / L"sunshine-native-large-png.bin", packet->bytes);
  ASSERT_TRUE(receiver.applyRemote(packet->format, packet->total, received.release()));
  ASSERT_TRUE(waitUntil([png, &largePng] {
    return getBytes(png) == std::optional<Bytes> {largePng};
  }));
  EXPECT_EQ(getBytes(CF_UNICODETEXT), std::optional<Bytes> {expectedText});
  EXPECT_EQ(getBytes(png), std::optional<Bytes> {largePng});
  std::this_thread::sleep_for(std::chrono::milliseconds(150));
  EXPECT_FALSE(echo.available());
  receiver.stop();
}

TEST_F(NativeClipboardTest, InMemorySnapshotRoundTripsWithoutTempFiles) {
  const UINT png = RegisterClipboardFormatW(L"PNG");
  ASSERT_NE(png, 0u);
  const auto text = wideBytes(L"In-memory fast path \u03bb\U0001F680");
  Bytes image(256u * 1024u + 11u);
  for (std::size_t i = 0; i < image.size(); ++i) {
    image[i] = static_cast<std::uint8_t>((i * 13u + 5u) & 0xFFu);
  }
  const auto expectedWire = snapshotWire({{1, text}, {5, image}});
  ASSERT_LE(expectedWire.size(), productivity::clipboard::kInMemoryStagingMaxBytes);

  // Any %TEMP% file creation fails from here on, so success proves RAM only.
  MissingTempDirectory noTemp;
  ASSERT_TRUE(noTemp.active());

  Manager source;
  Outbox outbound;
  BufferOutbox outboundBuffers;
  ASSERT_TRUE(attachWithBuffer(source, outbound, outboundBuffers));
  {
    ClipboardGuard clipboard;
    ASSERT_TRUE(clipboard.open);
    ASSERT_TRUE(EmptyClipboard());
    ASSERT_TRUE(setBytes(CF_UNICODETEXT, text));
    ASSERT_TRUE(setBytes(png, image));
  }
  const auto packet = outboundBuffers.take();
  ASSERT_TRUE(packet.has_value());
  ASSERT_EQ(packet->format, productivity::clipboard::kSnapshotFormatId);
  EXPECT_EQ(packet->bytes, expectedWire);
  source.stop();
  EXPECT_FALSE(outbound.available());

  const auto sent = source.telemetry();
  EXPECT_EQ(sent.captureCount, 1u);
  EXPECT_GE(sent.inMemoryCaptures, 1u);
  EXPECT_EQ(sent.diskCaptures, 0u);
  EXPECT_EQ(sent.bytesSent, expectedWire.size());
  EXPECT_EQ(sent.lastPayloadBytes, expectedWire.size());
  EXPECT_EQ(sent.applyCount, 0u);
  ASSERT_TRUE(clearClipboard());

  Manager receiver;
  Outbox echo;
  BufferOutbox echoBuffers;
  ASSERT_TRUE(attachWithBuffer(receiver, echo, echoBuffers));
  ASSERT_TRUE(receiver.applyRemoteBuffer(productivity::clipboard::kSnapshotFormatId, packet->bytes));
  ASSERT_TRUE(waitUntil([png, &image] {
    return getBytes(png) == std::optional<Bytes> {image};
  }));
  EXPECT_EQ(getBytes(CF_UNICODETEXT), std::optional<Bytes> {text});
  EXPECT_EQ(getBytes(png), std::optional<Bytes> {image});
  std::this_thread::sleep_for(std::chrono::milliseconds(150));
  EXPECT_FALSE(echo.available());
  EXPECT_FALSE(echoBuffers.available());
  receiver.stop();

  const auto received = receiver.telemetry();
  EXPECT_EQ(received.applyCount, 1u);
  EXPECT_GE(received.inMemoryApplies, 1u);
  EXPECT_EQ(received.diskApplies, 0u);
  EXPECT_EQ(received.bytesReceived, expectedWire.size());
  EXPECT_EQ(received.captureCount, 0u);
  EXPECT_EQ(received.bytesSent, 0u);
}

TEST_F(NativeClipboardTest, SnapshotAboveInMemoryLimitUsesTempFile) {
  const UINT png = RegisterClipboardFormatW(L"PNG");
  ASSERT_NE(png, 0u);
  const auto text = wideBytes(L"Five MiB image");
  const Bytes image(5u * 1024u * 1024u, 0x5A);
  const auto expectedWire = snapshotWire({{1, text}, {5, image}});
  ASSERT_GT(expectedWire.size(), productivity::clipboard::kInMemoryStagingMaxBytes);

  Manager source;
  Outbox outbound;
  BufferOutbox outboundBuffers;
  ASSERT_TRUE(attachWithBuffer(source, outbound, outboundBuffers));
  {
    ClipboardGuard clipboard;
    ASSERT_TRUE(clipboard.open);
    ASSERT_TRUE(EmptyClipboard());
    ASSERT_TRUE(setBytes(CF_UNICODETEXT, text));
    ASSERT_TRUE(setBytes(png, image));
  }
  const auto packet = outbound.take();
  ASSERT_TRUE(packet.has_value());
  ASSERT_EQ(packet->format, productivity::clipboard::kSnapshotFormatId);
  EXPECT_EQ(packet->bytes, expectedWire);
  source.stop();
  EXPECT_EQ(outboundBuffers.captures(), 0u);

  const auto sent = source.telemetry();
  EXPECT_EQ(sent.captureCount, 1u);
  EXPECT_EQ(sent.inMemoryCaptures, 0u);
  EXPECT_EQ(sent.diskCaptures, 1u);
  EXPECT_EQ(sent.bytesSent, expectedWire.size());
  ASSERT_TRUE(clearClipboard());

  Manager receiver;
  Outbox echo;
  ASSERT_TRUE(attach(receiver, echo));
  EXPECT_FALSE(receiver.applyRemoteBuffer(productivity::clipboard::kSnapshotFormatId, packet->bytes));
  const auto tinySnapshot = snapshotWire({{1, text}});
  EXPECT_FALSE(receiver.applyRemoteBuffer(productivity::clipboard::kFileArchiveFormatId, tinySnapshot));
  EXPECT_FALSE(receiver.applyRemoteBuffer(productivity::clipboard::kSnapshotFormatId, Bytes(tinySnapshot.begin(), tinySnapshot.begin() + 31)));
  std::this_thread::sleep_for(std::chrono::milliseconds(150));
  EXPECT_FALSE(getBytes(CF_UNICODETEXT).has_value());
  receiver.stop();
  EXPECT_EQ(receiver.telemetry().applyCount, 0u);
  EXPECT_FALSE(echo.available());
}

TEST_F(NativeClipboardTest, DiskAndMemoryTransfersApplyInArrivalOrder) {
  ASSERT_TRUE(clearClipboard());
  const auto first = wideBytes(L"First, through a file");
  const auto second = wideBytes(L"Second, through memory");
  const auto firstWire = snapshotWire({{1, first}});
  const auto secondWire = snapshotWire({{1, second}});

  Manager receiver;
  Outbox echo;
  BufferOutbox echoBuffers;
  ASSERT_TRUE(attachWithBuffer(receiver, echo, echoBuffers));
  auto fd = descriptorFor(
      std::filesystem::temp_directory_path() / L"sunshine-native-fifo-first.bin", firstWire);
  ASSERT_TRUE(receiver.applyRemote(productivity::clipboard::kSnapshotFormatId,
                                   firstWire.size(), fd.release()));
  ASSERT_TRUE(receiver.applyRemoteBuffer(productivity::clipboard::kSnapshotFormatId, secondWire));
  ASSERT_TRUE(waitUntil([&receiver] { return receiver.telemetry().applyCount == 2; }));
  EXPECT_EQ(getBytes(CF_UNICODETEXT), std::optional<Bytes> {second});
  std::this_thread::sleep_for(std::chrono::milliseconds(150));
  EXPECT_FALSE(echo.available());
  EXPECT_FALSE(echoBuffers.available());
  receiver.stop();

  const auto received = receiver.telemetry();
  EXPECT_EQ(received.diskApplies, 1u);
  EXPECT_EQ(received.inMemoryApplies, 1u);
  EXPECT_EQ(received.bytesReceived, firstWire.size() + secondWire.size());
  EXPECT_EQ(received.lastPayloadBytes, secondWire.size());
  EXPECT_EQ(received.captureCount, 0u);
}

TEST_F(NativeClipboardTest, SvgAndXmlSpreadsheetRoundTripInMemoryWithoutEcho) {
  const UINT svg = RegisterClipboardFormatW(L"image/svg+xml");
  const UINT spreadsheet = RegisterClipboardFormatW(L"XML Spreadsheet");
  ASSERT_NE(svg, 0u);
  ASSERT_NE(spreadsheet, 0u);
  const auto text = wideBytes(L"Cell A1\tCell B1 \u03bb");
  const std::string_view svgSource =
    "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"8\" height=\"8\">"
    "<rect width=\"8\" height=\"8\" fill=\"#76b900\"/></svg>";
  const std::string_view spreadsheetSource =
    "<?xml version=\"1.0\"?>\r\n"
    "<Workbook xmlns=\"urn:schemas-microsoft-com:office:spreadsheet\" "
    "xmlns:ss=\"urn:schemas-microsoft-com:office:spreadsheet\">"
    "<Worksheet ss:Name=\"Sheet1\"><Table><Row>"
    "<Cell><Data ss:Type=\"String\">Cell A1</Data></Cell>"
    "<Cell ss:Formula=\"=1+1\"><Data ss:Type=\"Number\">2</Data></Cell>"
    "</Row></Table></Worksheet></Workbook>";
  const Bytes svgBytes(svgSource.begin(), svgSource.end());
  const Bytes spreadsheetBytes(spreadsheetSource.begin(), spreadsheetSource.end());
  // Capture walks the format table in kind order: text, SVG, XML Spreadsheet.
  const auto expectedWire = snapshotWire({{1, text}, {8, svgBytes}, {9, spreadsheetBytes}});
  ASSERT_LE(expectedWire.size(), productivity::clipboard::kInMemoryStagingMaxBytes);

  MissingTempDirectory noTemp;
  ASSERT_TRUE(noTemp.active());

  Manager source;
  Outbox outbound;
  BufferOutbox outboundBuffers;
  ASSERT_TRUE(attachWithBuffer(source, outbound, outboundBuffers));
  {
    ClipboardGuard clipboard;
    ASSERT_TRUE(clipboard.open);
    ASSERT_TRUE(EmptyClipboard());
    ASSERT_TRUE(setBytes(CF_UNICODETEXT, text));
    ASSERT_TRUE(setBytes(svg, svgBytes));
    ASSERT_TRUE(setBytes(spreadsheet, spreadsheetBytes));
  }
  const auto packet = outboundBuffers.take();
  ASSERT_TRUE(packet.has_value());
  ASSERT_EQ(packet->format, productivity::clipboard::kSnapshotFormatId);
  EXPECT_EQ(packet->bytes, expectedWire);
  source.stop();
  EXPECT_FALSE(outbound.available());

  const auto sent = source.telemetry();
  EXPECT_EQ(sent.captureCount, 1u);
  EXPECT_GE(sent.inMemoryCaptures, 1u);
  EXPECT_EQ(sent.diskCaptures, 0u);
  EXPECT_EQ(sent.bytesSent, expectedWire.size());
  ASSERT_TRUE(clearClipboard());

  Manager receiver;
  Outbox echo;
  BufferOutbox echoBuffers;
  ASSERT_TRUE(attachWithBuffer(receiver, echo, echoBuffers));
  ASSERT_TRUE(receiver.applyRemoteBuffer(productivity::clipboard::kSnapshotFormatId, packet->bytes));
  ASSERT_TRUE(waitUntil([spreadsheet, &spreadsheetBytes] {
    return getBytes(spreadsheet) == std::optional<Bytes> {spreadsheetBytes};
  }));
  EXPECT_EQ(getBytes(CF_UNICODETEXT), std::optional<Bytes> {text});
  EXPECT_EQ(getBytes(svg), std::optional<Bytes> {svgBytes});
  EXPECT_EQ(getBytes(spreadsheet), std::optional<Bytes> {spreadsheetBytes});
  std::this_thread::sleep_for(std::chrono::milliseconds(150));
  EXPECT_FALSE(echo.available());
  EXPECT_FALSE(echoBuffers.available());
  receiver.stop();

  const auto received = receiver.telemetry();
  EXPECT_EQ(received.applyCount, 1u);
  EXPECT_GE(received.inMemoryApplies, 1u);
  EXPECT_EQ(received.diskApplies, 0u);
  EXPECT_EQ(received.bytesReceived, expectedWire.size());
  EXPECT_EQ(received.captureCount, 0u);
}

TEST_F(NativeClipboardTest, LegacyModeDropsExtendedFormatsAndKeepsText) {
  const UINT svg = RegisterClipboardFormatW(L"image/svg+xml");
  const UINT spreadsheet = RegisterClipboardFormatW(L"XML Spreadsheet");
  ASSERT_NE(svg, 0u);
  ASSERT_NE(spreadsheet, 0u);
  const auto text = wideBytes(L"Legacy peer text \u03bb");
  const Bytes svgBytes {'<', 's', 'v', 'g', '/', '>'};
  const Bytes spreadsheetBytes {'<', 'W', 'o', 'r', 'k', 'b', 'o', 'o', 'k', '/', '>'};

  productivity::clipboard::StartOptions options;
  options.allowExtendedFormats = false;
  Manager source;
  Outbox outbound;
  BufferOutbox outboundBuffers;
  ASSERT_TRUE(attachWithBuffer(source, outbound, outboundBuffers, options));
  {
    ClipboardGuard clipboard;
    ASSERT_TRUE(clipboard.open);
    ASSERT_TRUE(EmptyClipboard());
    ASSERT_TRUE(setBytes(CF_UNICODETEXT, text));
    ASSERT_TRUE(setBytes(svg, svgBytes));
    ASSERT_TRUE(setBytes(spreadsheet, spreadsheetBytes));
  }
  const auto packet = outboundBuffers.take();
  ASSERT_TRUE(packet.has_value());
  EXPECT_EQ(packet->bytes, snapshotWire({{1, text}}));
  const auto entries = decodeSnapshot(packet->bytes);
  ASSERT_EQ(entries.size(), 1u);
  EXPECT_EQ(entries.at(1), text);
  EXPECT_EQ(entries.count(8), 0u);
  EXPECT_EQ(entries.count(9), 0u);
  source.stop();
  EXPECT_FALSE(outbound.available());
}

TEST_F(NativeClipboardTest, SkipsUnknownRepresentationAndAppliesFollowingText) {
  ASSERT_TRUE(clearClipboard());
  Manager receiver;
  Outbox echo;
  BufferOutbox echoBuffers;
  ASSERT_TRUE(attachWithBuffer(receiver, echo, echoBuffers));
  const Bytes unknown {'u', 'n', 'k', 'n', 'o', 'w', 'n', '-', '4', '2'};
  const auto text = wideBytes(L"Text after unknown kind 42");
  const auto wire = snapshotWire({{42, unknown}, {1, text}});

  ASSERT_TRUE(receiver.applyRemoteBuffer(productivity::clipboard::kSnapshotFormatId,
                                         wire));
  ASSERT_TRUE(waitUntil([&text] {
    return getBytes(CF_UNICODETEXT) == std::optional<Bytes> {text};
  }));
  EXPECT_EQ(getBytes(CF_UNICODETEXT), std::optional<Bytes> {text});
  EXPECT_EQ(receiver.telemetry().applyCount, 1u);
  std::this_thread::sleep_for(std::chrono::milliseconds(150));
  receiver.stop();
  EXPECT_FALSE(echo.available());
  EXPECT_FALSE(echoBuffers.available());
}

bool startAgent(productivity::clipboard::AgentManager &agent, Outbox &files, BufferOutbox &buffers) {
  return agent.start(
           [&files](std::uint32_t format, std::uint64_t total, int fd) {
             files.capture(format, total, fd);
           },
           {},
           [](const char *stage, std::uint32_t nativeError) {
             std::cerr << "Agent failed at " << stage << " (native error " << nativeError << ")\n";
           },
           [&buffers](std::uint32_t format, Bytes &&bytes) {
             return buffers.capture(format, std::move(bytes));
           }
         ) &&
         waitUntil([&agent] {
           return agent.running();
         });
}

// The host service uses the clipboard through a process of the logged-in user.
TEST_F(NativeClipboardTest, AgentProcessCarriesAllFormatsAndLargeContentBothWays) {
  productivity::clipboard::AgentManager agent {true};
  Outbox files;
  BufferOutbox buffers;
  ASSERT_TRUE(startAgent(agent, files, buffers));

  const auto text = wideBytes(L"Copied in another program \u03bb");
  const auto html = htmlFixture();
  const auto htmlFormat = RegisterClipboardFormatW(L"HTML Format");
  {
    ClipboardGuard clipboard;
    ASSERT_TRUE(clipboard.open);
    ASSERT_TRUE(EmptyClipboard());
    ASSERT_TRUE(setBytes(CF_UNICODETEXT, text));
    ASSERT_TRUE(setBytes(htmlFormat, html));
  }
  const auto captured = buffers.take();
  ASSERT_TRUE(captured.has_value());
  const auto entries = decodeSnapshot(captured->bytes);
  ASSERT_EQ(entries.size(), 2u);
  EXPECT_EQ(entries.at(1), text);
  EXPECT_EQ(entries.at(2), html);

  const auto remote = wideBytes(L"From the other PC");
  ASSERT_TRUE(agent.applyRemoteBuffer(productivity::clipboard::kSnapshotFormatId, snapshotWire({{1, remote}})));
  EXPECT_TRUE(waitUntil([&] {
    return getBytes(CF_UNICODETEXT) == std::optional<Bytes> {remote};
  }));

  // Above the in-memory limit the content travels as an open file, in both directions.
  Bytes image(6 * 1024 * 1024 + 7);
  for (std::size_t i = 0; i < image.size(); ++i) {
    image[i] = static_cast<std::uint8_t>(i * 31 + (i >> 11));
  }
  const auto png = RegisterClipboardFormatW(L"PNG");
  {
    ClipboardGuard clipboard;
    ASSERT_TRUE(clipboard.open);
    ASSERT_TRUE(EmptyClipboard());
    ASSERT_TRUE(setBytes(png, image));
  }
  const auto large = files.take();
  ASSERT_TRUE(large.has_value());
  const auto largeEntries = decodeSnapshot(large->bytes);
  ASSERT_EQ(largeEntries.size(), 1u);
  EXPECT_EQ(largeEntries.begin()->second, image);
  ASSERT_TRUE(clearClipboard());
  // Clearing is a local change. Remote content that arrives before the agent has
  // handled it counts as outdated and is dropped.
  std::this_thread::sleep_for(std::chrono::milliseconds(500));
  auto file = descriptorFor(std::filesystem::temp_directory_path() / L"sunshine-native-agent.bin", large->bytes);
  ASSERT_TRUE(agent.applyRemote(large->format, large->total, file.release()));
  EXPECT_TRUE(waitUntil([&] {
    return getBytes(png) == std::optional<Bytes> {image};
  }));

  std::this_thread::sleep_for(std::chrono::milliseconds(500));
  EXPECT_FALSE(buffers.available());
  EXPECT_FALSE(files.available());
  agent.stop();
  EXPECT_FALSE(agent.running());
}

// Host and client on two connected PCs: each passes on what the other one placed on
// the clipboard. Two processes are needed here, because only then does a side treat the
// other side's content as a new copy.
TEST_F(NativeClipboardTest, AgentAndManagerDoNotPassOneCopyAroundForever) {
  productivity::clipboard::AgentManager host {true};
  Manager client;
  std::atomic<int> toClient {0};
  std::atomic<int> toHost {0};
  ASSERT_TRUE(client.start(
    [&](std::uint32_t format, std::uint64_t total, int fd) {
      ++toHost;
      host.applyRemote(format, total, fd);
    },
    syncDesktop,
    {},
    [&](std::uint32_t format, Bytes &&bytes) {
      ++toHost;
      return host.applyRemoteBuffer(format, std::move(bytes));
    }
  ));
  ASSERT_TRUE(host.start(
    [&](std::uint32_t format, std::uint64_t total, int fd) {
      ++toClient;
      client.applyRemote(format, total, fd);
    },
    {},
    {},
    [&](std::uint32_t format, Bytes &&bytes) {
      // The network delay lets the client finish its own capture first.
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
      ++toClient;
      return client.applyRemoteBuffer(format, std::move(bytes));
    }
  ));
  ASSERT_TRUE(waitUntil([&host] {
    return host.running();
  }));

  const auto text = wideBytes(L"Copied once by the user");
  int before = 0;
  for (int copy = 0; copy < 2; ++copy) {
    ASSERT_TRUE(waitUntil([&] {
      ClipboardGuard clipboard;
      return clipboard.open && EmptyClipboard() && setBytes(CF_UNICODETEXT, text);
    }));
    std::this_thread::sleep_for(std::chrono::seconds(4));
    const int now = toClient + toHost;
    // The second copy has the same text, but the user made it, so it is sent too.
    EXPECT_GT(now, before) << "copy " << copy;
    EXPECT_LE(now, before + 4) << "copy " << copy;
    before = now;
  }
  EXPECT_GT(client.telemetry().applyCount, 0u) << "Nothing was passed on, so this proves nothing";
  EXPECT_EQ(getBytes(CF_UNICODETEXT), std::optional<Bytes> {text});
  host.stop();
  client.stop();
}

TEST_F(NativeClipboardTest, ReadOnlyModeRejectsRemoteSnapshotsWithoutClipboardChanges) {
  const auto localText = wideBytes(L"Local read-only baseline");
  const auto remoteText = wideBytes(L"Remote write must not land");
  {
    ClipboardGuard clipboard;
    ASSERT_TRUE(clipboard.open);
    ASSERT_TRUE(EmptyClipboard());
    ASSERT_TRUE(setBytes(CF_UNICODETEXT, localText));
  }

  productivity::clipboard::StartOptions options;
  options.allowRemoteApply = false;
  Manager receiver;
  Outbox outbound;
  ASSERT_TRUE(attach(receiver, outbound, options));
  const auto wire = snapshotWire({{1, remoteText}});
  EXPECT_FALSE(receiver.applyRemoteBuffer(productivity::clipboard::kSnapshotFormatId,
                                          wire));
  auto received = descriptorFor(
      std::filesystem::temp_directory_path() / L"sunshine-native-read-only.bin", wire);
  const int rawFd = received.release();
  EXPECT_FALSE(receiver.applyRemote(productivity::clipboard::kSnapshotFormatId,
                                    wire.size(), rawFd));
  EXPECT_EQ(_lseeki64(rawFd, 0, SEEK_CUR), -1);
  std::this_thread::sleep_for(std::chrono::milliseconds(150));
  EXPECT_EQ(getBytes(CF_UNICODETEXT), std::optional<Bytes> {localText});
  receiver.stop();
  EXPECT_EQ(receiver.telemetry().applyCount, 0u);
  EXPECT_FALSE(outbound.available());
}
} // namespace

int main(int argc, char **argv) {
  if (argc > 1 && std::string_view {argv[1]} == productivity::clipboard::kAgentArgument) {
    return productivity::clipboard::runAgent(argc, argv);
  }
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
#endif
