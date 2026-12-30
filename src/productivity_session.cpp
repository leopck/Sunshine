/**
 * @file src/productivity_session.cpp
 * @brief Clipboard protocol used by a productivity-enabled stream session.
 */
#include "productivity_session.h"

#include <algorithm>
#include <atomic>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <list>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

#include "logging.h"
#include "productivity_bulk.h"
#include "productivity/bulk_link.h"

#if defined(_WIN32) || defined(SUNSHINE_TESTS)
  #ifdef _WIN32
    #include <io.h>
    #include <fcntl.h>
    #include "platform/windows/misc.h"
    #include <windows.h>
  #else
    #include <unistd.h>
  #endif

  #include "productivity/clipboard.h"
  #if defined(_WIN32) && !defined(SUNSHINE_TESTS)
    #include "productivity/clipboard_agent.h"
  #endif
#endif

namespace stream {
  using namespace std::literals;
  namespace {
    constexpr std::uint16_t protocol_version = 1;
    constexpr std::uint16_t flag_start = 0x01;
    constexpr std::uint16_t flag_end = 0x02;
    constexpr std::uint16_t flag_ack = 0x04;
    constexpr std::uint16_t flag_abort = 0x08;
    constexpr std::size_t payload_header_size = 2 + 2 + 4 + 4 + 8 + 8;
    constexpr std::size_t packet_header_size = 4 + payload_header_size;
    constexpr std::size_t max_chunk_size = 16 * 1024;
    constexpr std::uint64_t ack_interval = 256 * 1024;
    constexpr std::uint64_t max_flight_bytes = 1024 * 1024;
    constexpr std::uint64_t max_snapshot_bytes = 64ULL * 1024 * 1024;
    constexpr std::uint64_t max_archive_bytes = 16ULL * 1024 * 1024 * 1024;
    constexpr std::size_t max_waiting_transfers = 2;
    constexpr std::size_t max_started_transfers = 8;  ///< The shared connection drops older started copies itself.
    constexpr std::uint32_t snapshot_format = 1;
    constexpr std::uint32_t archive_format = 2;
    // Snapshots up to this size move through RAM on both ends; larger
    // snapshots and every file archive use a temporary file.
    constexpr std::uint64_t in_memory_staging_max_bytes = 4ULL * 1024 * 1024;
    // Six 16 KiB chunks (96 KiB) per pass keep a bulk transfer from delaying
    // input and control packets on the same thread by more than one slice.
    constexpr int max_chunks_per_pump = 6;
    static_assert(packet_header_size + max_chunk_size == ProductivityClipboard::MAX_ENVELOPED_FRAME_BYTES);
#if defined(_WIN32) || defined(SUNSHINE_TESTS)
    static_assert(snapshot_format == productivity::clipboard::kSnapshotFormatId);
    static_assert(archive_format == productivity::clipboard::kFileArchiveFormatId);
    static_assert(max_snapshot_bytes == productivity::clipboard::kMaxSnapshotBytes);
    static_assert(in_memory_staging_max_bytes == productivity::clipboard::kInMemoryStagingMaxBytes);
#endif

    std::uint64_t elapsed_us(std::chrono::steady_clock::time_point since,
                             std::chrono::steady_clock::time_point until) {
      return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(until - since).count());
    }

    void put16(std::uint8_t *out, std::uint16_t value) {
      out[0] = value;
      out[1] = value >> 8;
    }

    void put32(std::uint8_t *out, std::uint32_t value) {
      for (int i = 0; i < 4; ++i) {
        out[i] = value >> (i * 8);
      }
    }

    void put64(std::uint8_t *out, std::uint64_t value) {
      for (int i = 0; i < 8; ++i) {
        out[i] = value >> (i * 8);
      }
    }

    std::uint16_t get16(const std::uint8_t *in) {
      return in[0] | (std::uint16_t(in[1]) << 8);
    }

    std::uint32_t get32(const std::uint8_t *in) {
      std::uint32_t value = 0;
      for (int i = 0; i < 4; ++i) {
        value |= std::uint32_t(in[i]) << (i * 8);
      }
      return value;
    }

    std::uint64_t get64(const std::uint8_t *in) {
      std::uint64_t value = 0;
      for (int i = 0; i < 8; ++i) {
        value |= std::uint64_t(in[i]) << (i * 8);
      }
      return value;
    }

    bool valid_format_size(std::uint32_t format, std::uint64_t size) {
      return (format == snapshot_format && size <= max_snapshot_bytes) ||
             (format == archive_format && size <= max_archive_bytes);
    }

    std::string_view trim_ascii(std::string_view text) {
      while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) {
        text.remove_prefix(1);
      }
      while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) {
        text.remove_suffix(1);
      }
      return text;
    }

    bool ascii_iequals(std::string_view lhs, std::string_view rhs) {
      if (lhs.size() != rhs.size()) {
        return false;
      }
      for (std::size_t i = 0; i < lhs.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(lhs[i])) !=
            std::tolower(static_cast<unsigned char>(rhs[i]))) {
          return false;
        }
      }
      return true;
    }

    std::optional<ClipboardAcl> parse_acl_mode(std::string_view mode) {
      if (ascii_iequals(mode, "off"sv) || ascii_iequals(mode, "none"sv) || mode == "0"sv) {
        return ClipboardAcl::Off;
      }
      if (ascii_iequals(mode, "readonly"sv) || ascii_iequals(mode, "ro"sv) ||
          ascii_iequals(mode, "host-to-client"sv)) {
        return ClipboardAcl::HostToClientOnly;
      }
      if (ascii_iequals(mode, "full"sv) || ascii_iequals(mode, "rw"sv) ||
          ascii_iequals(mode, "bidirectional"sv)) {
        return ClipboardAcl::Bidirectional;
      }
      return std::nullopt;
    }

#if defined(_WIN32) || defined(SUNSHINE_TESTS)
  #ifndef _WIN32
    constexpr int _O_BINARY = 0;
    int _fileno(FILE *file) {
      return fileno(file);
    }
    int _fseeki64(FILE *file, long long offset, int origin) {
      return fseeko(file, static_cast<off_t>(offset), origin);
    }
    off_t _lseeki64(int fd, long long offset, int origin) {
      return lseek(fd, static_cast<off_t>(offset), origin);
    }
    int _dup(int fd) {
      return dup(fd);
    }
    int _setmode(int, int) {
      return 0;
    }
    int _close(int fd) {
      return close(fd);
    }
    int _read(int fd, void *buffer, unsigned int size) {
      return static_cast<int>(read(fd, buffer, size));
    }
  #endif
    void close_fd(int &fd) {
      if (fd >= 0) {
        _close(fd);
        fd = -1;
      }
    }

    std::mutex manager_mutex;
    /**
     * @brief The clipboard of this process, or of a helper process of the logged-in user.
     */
    class clipboard_port_t {
    public:
      virtual ~clipboard_port_t() = default;
      virtual bool start(productivity::clipboard::SendCallback send, productivity::clipboard::DesktopSyncCallback sync, productivity::clipboard::StartDiagnosticCallback diagnostic, productivity::clipboard::SendBufferCallback send_buffer, productivity::clipboard::StartOptions options) = 0;
      virtual void stop() = 0;
      virtual bool applyRemote(std::uint32_t format, std::uint64_t total, int fd) = 0;
      virtual bool applyRemoteBuffer(std::uint32_t format, std::vector<std::uint8_t> bytes) = 0;
      virtual productivity::clipboard::Telemetry telemetry() const = 0;
    };

    template<class T>
    class clipboard_port_for_t final: public clipboard_port_t {
    public:
      bool start(productivity::clipboard::SendCallback send, productivity::clipboard::DesktopSyncCallback sync, productivity::clipboard::StartDiagnosticCallback diagnostic, productivity::clipboard::SendBufferCallback send_buffer, productivity::clipboard::StartOptions options) override {
        return worker.start(std::move(send), std::move(sync), std::move(diagnostic), std::move(send_buffer), options);
      }

      void stop() override {
        worker.stop();
      }

      bool applyRemote(std::uint32_t format, std::uint64_t total, int fd) override {
        return worker.applyRemote(format, total, fd);
      }

      bool applyRemoteBuffer(std::uint32_t format, std::vector<std::uint8_t> bytes) override {
        return worker.applyRemoteBuffer(format, std::move(bytes));
      }

      productivity::clipboard::Telemetry telemetry() const override {
        return worker.telemetry();
      }

    private:
      T worker;
    };

    std::unique_ptr<clipboard_port_t> make_clipboard_port() {
  #if defined(_WIN32) && !defined(SUNSHINE_TESTS)
      // Windows hides HTML, RTF, PNG, and other registered formats from a SYSTEM process.
      if (productivity::clipboard::runningAsSystem()) {
        return std::make_unique<clipboard_port_for_t<productivity::clipboard::AgentManager>>();
      }
  #endif
      return std::make_unique<clipboard_port_for_t<productivity::clipboard::Manager>>();
    }

    clipboard_port_t *active_manager = nullptr;
#endif

    FILE *create_temp_file() {
#ifdef _WIN32
      wchar_t temp_dir[MAX_PATH + 1];
      const DWORD len = GetTempPathW(MAX_PATH + 1, temp_dir);
      if (len == 0 || len > MAX_PATH) {
        return nullptr;
      }
      static std::atomic<std::uint64_t> serial {0};
      const DWORD pid = GetCurrentProcessId();
      for (unsigned attempt = 0; attempt < 32; ++attempt) {
        const auto seq = serial.fetch_add(1, std::memory_order_relaxed);
        const auto tick = GetTickCount64();
        wchar_t path[MAX_PATH + 64];
        const int written = _snwprintf_s(
          path,
          sizeof(path) / sizeof(path[0]),
          _TRUNCATE,
          L"%spcb-rx-%lu-%llx-%llu.tmp",
          temp_dir,
          static_cast<unsigned long>(pid),
          static_cast<unsigned long long>(tick),
          static_cast<unsigned long long>(seq)
        );
        if (written <= 0) {
          return nullptr;
        }
        HANDLE handle = CreateFileW(
          path,
          GENERIC_READ | GENERIC_WRITE,
          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
          nullptr,
          CREATE_NEW,
          FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE,
          nullptr
        );
        if (handle == INVALID_HANDLE_VALUE) {
          const DWORD err = GetLastError();
          if (err == ERROR_FILE_EXISTS || err == ERROR_ALREADY_EXISTS) {
            continue;
          }
          return nullptr;
        }
        const int fd = _open_osfhandle(reinterpret_cast<intptr_t>(handle), _O_RDWR | _O_BINARY);
        if (fd < 0) {
          CloseHandle(handle);
          return nullptr;
        }
        FILE *file = _fdopen(fd, "w+b");
        if (!file) {
          _close(fd);
          return nullptr;
        }
        return file;
      }
      return nullptr;
#else
      return std::tmpfile();
#endif
    }
  }

  struct ProductivityClipboard::impl_t {
    using clock = std::chrono::steady_clock;

    struct transfer_t {
      std::uint32_t id = 0;
      std::uint32_t format = 0;
      std::uint64_t total = 0;
      std::uint64_t sent = 0;
      std::uint64_t acked = 0;
      int fd = -1;  ///< Source descriptor; -1 when the payload is in buffer.
      std::vector<std::uint8_t> buffer;  ///< In-memory payload, used when fd is -1.
      clock::time_point enqueued_at;
      clock::time_point first_sent_at;
      bool enet_started = false;
      bool bulk = false;
      bool bulk_failed = false;  ///< Refused or interrupted once; use ENet instead of trying again.
    };

    struct receive_t {
      bool discarding = false;
      bool in_memory = false;  ///< Reassembling into buffer instead of file.
      std::uint32_t id = 0;
      std::uint32_t format = 0;
      std::uint64_t total = 0;
      std::uint64_t received = 0;
      std::uint64_t last_acked = 0;
      bool bulk = false;
      FILE *file = nullptr;
      std::vector<std::uint8_t> buffer;
      clock::time_point started_at;
    };

    struct pass_t {
      bool active = false;  ///< A transfer was queued.
      bool stalled = false;  ///< The flight window stopped the pass.
      std::uint64_t chunks = 0;
    };

    class Source final: public productivity::bulk::ByteSource {
    public:
      explicit Source(transfer_t &transfer): transfer(transfer) {}

      Result read(std::uint8_t *out, std::size_t capacity, std::size_t &size) override {
        size = 0;
        if (offset >= transfer.total) {
          return Result::End;
        }
        const auto wanted = static_cast<std::size_t>(std::min<std::uint64_t>(capacity, transfer.total - offset));
        if (transfer.fd < 0) {
          std::memcpy(out, transfer.buffer.data() + offset, wanted);
        } else {
#if defined(_WIN32) || defined(SUNSHINE_TESTS)
          if (_lseeki64(transfer.fd, static_cast<long long>(offset), SEEK_SET) != static_cast<long long>(offset) ||
              (wanted && _read(transfer.fd, out, static_cast<unsigned int>(wanted)) != static_cast<int>(wanted))) {
            return Result::Error;
          }
#else
          return Result::Error;
#endif
        }
        size = wanted;
        offset += wanted;
        return Result::Data;
      }

    private:
      transfer_t &transfer;
      std::uint64_t offset = 0;
    };

    class Sink final: public productivity::bulk::ByteSink {
    public:
      Sink(impl_t &owner, std::uint32_t id): owner(owner), id(id) {}
      ~Sink() override {
        if (active) {
          abort();
        }
      }

      bool write(const std::uint8_t *data, std::size_t size) override {
        std::lock_guard lock {owner.receive_mutex};
        auto &receive = owner.receive;
        if (!active || !receive.bulk || receive.id != id || size > receive.total - receive.received) {
          return false;
        }
        if (receive.in_memory) {
          receive.buffer.insert(receive.buffer.end(), data, data + size);
        } else if (size && std::fwrite(data, 1, size, receive.file) != size) {
          return false;
        }
        receive.received += size;
        return true;
      }

      bool finish() override {
        std::lock_guard lock {owner.receive_mutex};
        auto &receive = owner.receive;
        if (!active || !receive.bulk || receive.id != id || receive.received != receive.total) {
          return false;
        }
        active = false;
        const auto in_memory = receive.in_memory;
        const auto started = receive.started_at;
        if (!owner.apply_completed()) {
          return false;
        }
        owner.reset_receive();
        owner.record_completed(false, in_memory, started);
        return true;
      }

      void abort() noexcept override {
        if (!active) {
          return;
        }
        active = false;
        std::lock_guard lock {owner.receive_mutex};
        if (owner.receive.bulk && owner.receive.id == id) {
          owner.reset_receive();
        }
      }

    private:
      impl_t &owner;
      std::uint32_t id;
      bool active = true;
    };

    std::atomic<bool> running {false};
    std::atomic<bool> summary_logged {false};
    ClipboardAcl acl = ClipboardAcl::Bidirectional;
    std::uint32_t next_id = 2;
    std::uint32_t next_bulk_receive_id = 1;
    receive_t receive;
    std::mutex outgoing_mutex;
    std::list<transfer_t> outgoing;
    std::mutex bulk_mutex;
    std::weak_ptr<productivity_bulk::Session> bulk;
    std::mutex receive_mutex;
    wake_fn_t wake;
    std::mutex telemetry_mutex;
    Telemetry stats;
#if defined(_WIN32) || defined(SUNSHINE_TESTS)
    std::unique_ptr<clipboard_port_t> manager;
#endif

    static std::vector<std::uint8_t> frame(std::uint16_t flags, std::uint32_t id,
                                           std::uint32_t format, std::uint64_t total,
                                           std::uint64_t offset, const std::uint8_t *data,
                                           std::size_t size) {
      std::vector<std::uint8_t> result(packet_header_size + size);
      put16(result.data(), CLIPBOARD_CONTROL_TYPE);
      put16(result.data() + 2, payload_header_size + size);
      put16(result.data() + 4, protocol_version);
      put16(result.data() + 6, flags);
      put32(result.data() + 8, id);
      put32(result.data() + 12, format);
      put64(result.data() + 16, total);
      put64(result.data() + 24, offset);
      if (size) {
        std::memcpy(result.data() + packet_header_size, data, size);
      }
      return result;
    }

    int emit(const send_fn_t &send, std::uint16_t flags, std::uint32_t id,
             std::uint32_t format, std::uint64_t total, std::uint64_t offset,
             const std::uint8_t *data = nullptr, std::size_t size = 0) {
      const auto packet = frame(flags, id, format, total, offset, data, size);
      return send(std::string_view {reinterpret_cast<const char *>(packet.data()), packet.size()});
    }

    void notify() {
      if (wake) {
        wake();
      }
    }

    std::shared_ptr<productivity_bulk::Session> attached_bulk() {
      std::lock_guard lock {bulk_mutex};
      auto session = bulk.lock();
      return session && session->attached() ? session : nullptr;
    }

    void offer_bulk(std::uint32_t id) {
      auto session = attached_bulk();
      if (!session) {
        return;
      }
      std::unique_ptr<productivity::bulk::ByteSource> source;
      std::uint32_t format = 0;
      std::uint64_t total = 0;
      std::chrono::steady_clock::time_point enqueued;
      std::chrono::steady_clock::time_point first_sent;
      {
        std::lock_guard lock {outgoing_mutex};
        auto found = std::find_if(outgoing.begin(), outgoing.end(), [id](const transfer_t &item) {
          return item.id == id;
        });
        if (found == outgoing.end() || found->bulk || found->bulk_failed || found->enet_started || !running) {
          return;
        }
        // An ENet transfer must drain atomically before a new bulk transfer starts.
        const bool enet_active = std::any_of(outgoing.begin(), found, [](const transfer_t &item) {
          return item.enet_started;
        });
        if (enet_active) {
          return;
        }
        found->bulk = true;
        found->first_sent_at = clock::now();
        enqueued = found->enqueued_at;
        first_sent = found->first_sent_at;
        format = found->format;
        total = found->total;
        source = std::make_unique<Source>(*found);
      }
      {
        std::lock_guard lock {telemetry_mutex};
        stats.last_enqueue_to_first_send_us = elapsed_us(enqueued, first_sent);
      }
      if (!session->sendClipboard(id, format, total, std::move(source))) {
        std::lock_guard lock {outgoing_mutex};
        auto found = std::find_if(outgoing.begin(), outgoing.end(), [id](const transfer_t &item) {
          return item.id == id;
        });
        if (found != outgoing.end() && found->bulk) {
          found->bulk = false;
          found->bulk_failed = true;
        }
      } else {
        return;
      }
      // The control thread may already have skipped this transfer.
      notify();
    }

    void record_completed(bool sent, bool in_memory, clock::time_point started) {
      const auto duration = elapsed_us(started, clock::now());
      std::lock_guard lock {telemetry_mutex};
      if (sent) {
        ++stats.transfers_sent;
        ++(in_memory ? stats.in_memory_sent : stats.disk_sent);
      } else {
        ++stats.transfers_received;
        ++(in_memory ? stats.in_memory_received : stats.disk_received);
      }
      stats.last_transfer_us = duration;
    }

    void log_summary() {
      Telemetry t;
      {
        std::lock_guard lock {telemetry_mutex};
        t = stats;
      }
      if (!t.transfers_sent && !t.transfers_received) {
        return;
      }
      BOOST_LOG(debug) << "Clipboard transport: sent "sv << t.transfers_sent
                       << " ("sv << t.in_memory_sent << " RAM, "sv << t.disk_sent << " file), received "sv
                       << t.transfers_received << " ("sv << t.in_memory_received << " RAM, "sv
                       << t.disk_received << " file); "sv << t.chunks_sent << " chunks in "sv
                       << t.pump_passes << " passes, "sv << t.flight_window_stalls
                       << " window stalls; last queue wait "sv << t.last_enqueue_to_first_send_us
                       << " us, last transfer "sv << t.last_transfer_us << " us"sv;
#if defined(_WIN32) || defined(SUNSHINE_TESTS)
      if (manager) {
        const auto m = manager->telemetry();
        BOOST_LOG(debug) << "Clipboard manager: captures "sv << m.captureCount
                         << " ("sv << m.inMemoryCaptures << " RAM, "sv << m.diskCaptures << " file), applies "sv
                         << m.applyCount << " ("sv << m.inMemoryApplies << " RAM, "sv << m.diskApplies
                         << " file); last capture "sv << m.lastCaptureUs << " us, last apply "sv
                         << m.lastApplyUs << " us; bytes sent "sv << m.bytesSent << ", received "sv
                         << m.bytesReceived;
      }
#endif
    }

    void reset_receive() {
      if (receive.file) {
        std::fclose(receive.file);
      }
      receive = {};
    }

    void fail_receive(const send_fn_t &send, std::uint32_t id,
                      std::uint32_t format, std::uint64_t total, bool ended) {
      reset_receive();
      receive.discarding = !ended;
      receive.id = id;
      receive.format = format;
      receive.total = total;
      emit(send, flag_abort, id, format, total, 0);
    }

    void acknowledge(const send_fn_t &send, std::uint64_t offset) {
      emit(send, flag_ack, receive.id, receive.format, receive.total, offset);
      receive.last_acked = offset;
    }

    bool apply_completed() {
#if !defined(_WIN32) && !defined(SUNSHINE_TESTS)
      return false;
#else
      if (receive.in_memory) {
        return manager && manager->applyRemoteBuffer(receive.format, std::move(receive.buffer));
      }
      int fd = -1;
      if (std::fflush(receive.file) == 0 && !std::ferror(receive.file) &&
          _fseeki64(receive.file, 0, SEEK_SET) == 0) {
        fd = _dup(_fileno(receive.file));
      }
      if (fd < 0 || _setmode(fd, _O_BINARY) == -1 || _lseeki64(fd, 0, SEEK_SET) != 0) {
        close_fd(fd);
        return false;
      }
      if (std::fclose(receive.file) != 0) {
        receive.file = nullptr;
        close_fd(fd);
        return false;
      }
      receive.file = nullptr;
      if (!manager) {
        close_fd(fd);
        return false;
      }
      if (!manager->applyRemote(receive.format, receive.total, fd)) {
        // applyRemote() owns the descriptor even on rejection.
        return false;
      }
      return true;
#endif
    }

    void clear_outgoing() {
      std::lock_guard lock {outgoing_mutex};
#if defined(_WIN32) || defined(SUNSHINE_TESTS)
      for (auto &transfer : outgoing) {
        close_fd(transfer.fd);
      }
#endif
      outgoing.clear();
    }

    /**
     * @brief Make room for the newest copy. Call with outgoing_mutex held.
     *
     * Only the newest clipboard content matters, so it replaces a waiting copy that has not
     * started. Refusing it would make the other PC paste older content.
     */
    bool make_room() {
      if (outgoing.size() < max_waiting_transfers) {
        return true;
      }
      auto &newest = outgoing.back();
      if (newest.bulk || newest.enet_started) {
        return outgoing.size() < max_started_transfers;
      }
#if defined(_WIN32) || defined(SUNSHINE_TESTS)
      close_fd(newest.fd);
#endif
      outgoing.pop_back();
      return true;
    }

    void enqueue(std::uint32_t format, std::uint64_t total, int fd) {
#if defined(_WIN32) || defined(SUNSHINE_TESTS)
      if (!running || !valid_format_size(format, total)) {
        close_fd(fd);
        return;
      }
      std::uint32_t transfer_id = 0;
      {
        std::lock_guard lock {outgoing_mutex};
        if (!running || !make_room()) {
          close_fd(fd);
          return;
        }
        transfer_t transfer;
        transfer.id = next_id;
        transfer.format = format;
        transfer.total = total;
        transfer.fd = fd;
        transfer.enqueued_at = clock::now();
        next_id += 2;
        transfer_id = transfer.id;
        outgoing.push_back(std::move(transfer));
      }
      notify();
      offer_bulk(transfer_id);
#else
      (void) format;
      (void) total;
      (void) fd;
#endif
    }

    bool enqueue_buffer(std::uint32_t format, std::vector<std::uint8_t> &&bytes) {
      if (!running || format != snapshot_format || bytes.size() > in_memory_staging_max_bytes) {
        return false;
      }
      std::uint32_t transfer_id = 0;
      {
        std::lock_guard lock {outgoing_mutex};
        if (!running || !make_room()) {
          return false;
        }
        transfer_t transfer;
        transfer.id = next_id;
        transfer.format = format;
        transfer.total = bytes.size();
        transfer.buffer = std::move(bytes);
        transfer.enqueued_at = clock::now();
        next_id += 2;
        transfer_id = transfer.id;
        outgoing.push_back(std::move(transfer));
      }
      notify();
      offer_bulk(transfer_id);
      return true;
    }

    void handle_ack(std::uint32_t id, std::uint32_t format,
                    std::uint64_t total, std::uint64_t offset) {
      std::lock_guard lock {outgoing_mutex};
      if (outgoing.empty()) {
        return;
      }
      auto &active = outgoing.front();
      if (active.id == id && active.format == format && active.total == total &&
          offset >= active.acked && offset <= active.sent) {
        active.acked = offset;
      }
    }

    void handle_abort(std::uint32_t id, std::uint32_t format) {
      if ((receive.file || receive.in_memory || receive.discarding) &&
          receive.id == id && receive.format == format) {
        reset_receive();
      }
      std::lock_guard lock {outgoing_mutex};
      if (!outgoing.empty()) {
        auto &active = outgoing.front();
        if (active.id == id && active.format == format) {
#if defined(_WIN32) || defined(SUNSHINE_TESTS)
          close_fd(active.fd);
#endif
          outgoing.pop_front();
        }
      }
    }

    void handle_packet(const std::string_view &payload, const send_fn_t &send) {
      std::lock_guard receive_lock {receive_mutex};
      const auto *bytes = reinterpret_cast<const std::uint8_t *>(payload.data());
      if (payload.size() < payload_header_size) {
        fail_receive(send, 0, 0, 0, false);
        return;
      }
      const auto version = get16(bytes);
      const auto flags = get16(bytes + 2);
      const auto id = get32(bytes + 4);
      const auto format = get32(bytes + 8);
      const auto total = get64(bytes + 12);
      const auto offset = get64(bytes + 20);
      const auto *data = bytes + payload_header_size;
      const auto size = payload.size() - payload_header_size;

      if (version != protocol_version) {
        if (!(flags & (flag_ack | flag_abort))) {
          fail_receive(send, id, format, total, flags & flag_end);
        }
        return;
      }
      if (flags & flag_abort) {
        if (flags == flag_abort && size == 0) {
          handle_abort(id, format);
        }
        return;
      }
      if (flags & flag_ack) {
        if (flags == flag_ack && size == 0) {
          handle_ack(id, format, total, offset);
        }
        return;
      }
      if (acl != ClipboardAcl::Bidirectional) {
        fail_receive(send, id, format, total, true);
        return;
      }
      if ((flags & ~(flag_start | flag_end)) || size > max_chunk_size) {
        fail_receive(send, id, format, total, flags & flag_end);
        return;
      }
      if (!(flags & flag_start) && receive.discarding) {
        if (flags & flag_end) {
          reset_receive();
        }
        return;
      }
      if (flags & flag_start) {
        reset_receive();
        receive.id = id;
        receive.format = format;
        receive.total = total;
        if (offset != 0 || !valid_format_size(format, total)) {
          fail_receive(send, id, format, total, flags & flag_end);
          return;
        }
        receive.started_at = clock::now();
        if (format == snapshot_format && total <= in_memory_staging_max_bytes) {
          receive.in_memory = true;
          receive.buffer.reserve(static_cast<std::size_t>(total));
        } else {
          receive.file = create_temp_file();
          if (!receive.file) {
            fail_receive(send, id, format, total, flags & flag_end);
            return;
          }
        }
      } else if (!receive.file && !receive.in_memory) {
        fail_receive(send, id, format, total, flags & flag_end);
        return;
      }
      if (receive.id != id || receive.format != format || receive.total != total ||
          receive.received != offset || offset > total || size > total - offset) {
        fail_receive(send, id, format, total, flags & flag_end);
        return;
      }
      if (size) {
        if (receive.in_memory) {
          receive.buffer.insert(receive.buffer.end(), data, data + size);
        } else if (std::fwrite(data, 1, size, receive.file) != size) {
          fail_receive(send, id, format, total, flags & flag_end);
          return;
        }
      }
      receive.received = offset + size;

      if (flags & flag_end) {
        if (receive.received != receive.total) {
          fail_receive(send, id, format, total, true);
          return;
        }
        const auto completed_id = receive.id;
        const auto completed_format = receive.format;
        const auto completed_total = receive.total;
        const auto completed_in_memory = receive.in_memory;
        const auto started_at = receive.started_at;
        if (!apply_completed()) {
          fail_receive(send, completed_id, completed_format, completed_total, true);
          return;
        }
        reset_receive();
        record_completed(false, completed_in_memory, started_at);
        emit(send, flag_ack, completed_id, completed_format, completed_total, completed_total);
      } else if (receive.received - receive.last_acked >= ack_interval) {
        acknowledge(send, receive.received);
      }
    }

    bool has_pending_output() {
      const auto bulk_session = attached_bulk();
      std::lock_guard lock {outgoing_mutex};
      if (!running || outgoing.empty()) {
        return false;
      }
      const auto &active = outgoing.front();
      if (active.bulk) {
        return false;
      }
      if (!active.enet_started && !active.bulk_failed && bulk_session) {
        return true;
      }
      return (active.sent < active.total || active.total == 0) &&
             (active.sent - active.acked < max_flight_bytes);
    }

    void pump(const send_fn_t &send) {
      const auto bulk_session = attached_bulk();
      std::uint32_t bulk_id = 0;
      {
        std::lock_guard lock {outgoing_mutex};
        if (!running || outgoing.empty()) {
          return;
        }
        const auto &front = outgoing.front();
        if (front.bulk) {
          return;
        }
        if (!front.enet_started && !front.bulk_failed && bulk_session) {
          bulk_id = front.id;
        }
      }
      if (bulk_id) {
        offer_bulk(bulk_id);
        return;
      }
      const auto pass = pump_slice(send);
      if (!pass.active) {
        return;
      }
      std::lock_guard lock {telemetry_mutex};
      ++stats.pump_passes;
      stats.chunks_sent += pass.chunks;
      if (pass.stalled) {
        ++stats.flight_window_stalls;
      }
    }

    pass_t pump_slice(const send_fn_t &send) {
      pass_t pass;
      // Bound work per pass so normal input/control packets retain priority.
      for (int budget = 0; running && budget < max_chunks_per_pump; ++budget) {
        std::uint32_t transfer_id = 0;
        std::uint32_t transfer_format = 0;
        std::uint64_t transfer_total = 0;
        std::uint64_t offset = 0;
        int fd = -1;
        // Only this thread removes or changes the active transfer, and list
        // elements never move, so the pointer stays usable after the lock is
        // released.
        const std::uint8_t *chunk = nullptr;
        {
          std::lock_guard lock {outgoing_mutex};
          if (!running || outgoing.empty()) {
            return pass;
          }
          auto &active = outgoing.front();
          pass.active = true;
          if (active.bulk) {
            return pass;
          }
          if (active.sent - active.acked >= max_flight_bytes) {
            pass.stalled = true;
            return pass;
          }
          if (active.sent >= active.total && active.total != 0) {
            return pass;
          }
          transfer_id = active.id;
          transfer_format = active.format;
          transfer_total = active.total;
          offset = active.sent;
          fd = active.fd;
          if (fd < 0) {
            chunk = active.buffer.data() + offset;
          }
          active.enet_started = true;
          if (offset == 0) {
            active.first_sent_at = clock::now();
            const auto waited = elapsed_us(active.enqueued_at, active.first_sent_at);
            std::lock_guard stats_lock {telemetry_mutex};
            stats.last_enqueue_to_first_send_us = waited;
          }
        }

        const auto remaining = transfer_total - offset;
        const auto size = static_cast<unsigned int>(std::min<std::uint64_t>(remaining, max_chunk_size));
        auto flags = static_cast<std::uint16_t>(offset == 0 ? flag_start : 0);
        if (offset + size == transfer_total) {
          flags |= flag_end;
        }

#if defined(_WIN32) || defined(SUNSHINE_TESTS)
        std::array<std::uint8_t, max_chunk_size> data;
        if (fd >= 0) {
          if (size && (_lseeki64(fd, offset, SEEK_SET) != static_cast<long long>(offset) ||
                       _read(fd, data.data(), size) != static_cast<int>(size))) {
            BOOST_LOG(warning) << "Clipboard transfer source could not be read completely"sv;
            emit(send, flag_abort, transfer_id, transfer_format, transfer_total, offset);
            std::lock_guard lock {outgoing_mutex};
            if (!outgoing.empty() && outgoing.front().id == transfer_id) {
              close_fd(outgoing.front().fd);
              outgoing.pop_front();
            }
            continue;
          }
          chunk = data.data();
        }
#endif
        clock::time_point first_sent_at;
        {
          std::lock_guard lock {outgoing_mutex};
          if (!running || outgoing.empty() || outgoing.front().id != transfer_id) {
            return pass;
          }
          outgoing.front().sent = offset + size;
          first_sent_at = outgoing.front().first_sent_at;
        }
        if (emit(send, flags, transfer_id, transfer_format, transfer_total,
                 offset, chunk, size)) {
          BOOST_LOG(warning) << "Failed to enqueue a clipboard control packet"sv;
          running = false;
          clear_outgoing();
          return pass;
        }
        ++pass.chunks;
        if (flags & flag_end) {
          bool completed = false;
          {
            std::lock_guard lock {outgoing_mutex};
            if (!outgoing.empty() && outgoing.front().id == transfer_id) {
#if defined(_WIN32) || defined(SUNSHINE_TESTS)
              close_fd(outgoing.front().fd);
#endif
              outgoing.pop_front();
              completed = true;
            }
          }
          if (completed) {
            record_completed(true, fd < 0, first_sent_at);
          }
        }
      }
      return pass;
    }
  };

  ClipboardAcl resolve_clipboard_acl(bool global_enabled,
                                     std::string_view acl_spec,
                                     std::string_view client_name) {
    if (!global_enabled) {
      return ClipboardAcl::Off;
    }

    const auto target_client = trim_ascii(client_name);
    std::optional<ClipboardAcl> exact_match;
    std::optional<ClipboardAcl> wildcard_match;

    std::size_t pos = 0;
    while (pos <= acl_spec.size()) {
      const auto sep = acl_spec.find_first_of(",;", pos);
      const auto token = trim_ascii(
        sep == std::string_view::npos ? acl_spec.substr(pos) : acl_spec.substr(pos, sep - pos)
      );

      if (!token.empty()) {
        const auto eq = token.find('=');
        if (eq != std::string_view::npos) {
          const auto rule_name = trim_ascii(token.substr(0, eq));
          const auto rule_mode = trim_ascii(token.substr(eq + 1));
          if (!rule_name.empty()) {
            if (const auto parsed = parse_acl_mode(rule_mode)) {
              if (rule_name == "*"sv) {
                wildcard_match = *parsed;
              } else if (!target_client.empty() && ascii_iequals(rule_name, target_client)) {
                exact_match = *parsed;
              }
            }
          }
        }
      }

      if (sep == std::string_view::npos) {
        break;
      }
      pos = sep + 1;
    }

    if (exact_match.has_value()) {
      return *exact_match;
    }
    if (wildcard_match.has_value()) {
      return *wildcard_match;
    }
    return ClipboardAcl::Bidirectional;
  }

  ProductivityClipboard::ProductivityClipboard():
      impl {std::make_unique<impl_t>()} {
  }

  ProductivityClipboard::~ProductivityClipboard() {
    stop();
    impl->reset_receive();
    impl->clear_outgoing();
#if defined(_WIN32) || defined(SUNSHINE_TESTS)
    std::lock_guard lock {manager_mutex};
    if (impl->manager) {
      impl->manager->stop();
    }
    if (active_manager == impl->manager.get()) {
      active_manager = nullptr;
    }
    impl->manager.reset();
#endif
  }

  bool ProductivityClipboard::start(wake_fn_t wake,
                                    ClipboardAcl acl,
                                    bool allow_extended_formats) {
    impl->acl = acl;
    if (acl == ClipboardAcl::Off) {
      return false;
    }
    // Set before the clipboard worker starts; the worker only reads it.
    impl->wake = std::move(wake);
#if defined(_WIN32) || defined(SUNSHINE_TESTS)
    std::lock_guard lock {manager_mutex};
#ifndef SUNSHINE_TESTS
    if (active_manager) {
      BOOST_LOG(warning) << "Only one streaming session can share the host clipboard at a time"sv;
      return false;
    }
#endif
    productivity::clipboard::StartOptions options;
    options.allowExtendedFormats = allow_extended_formats;
    options.allowLocalCapture = true;
    options.allowRemoteApply = (acl == ClipboardAcl::Bidirectional);

    impl->manager = make_clipboard_port();
    if (!impl->manager->start([this](std::uint32_t format, std::uint64_t total, int fd) {
          impl->enqueue(format, total, fd);
        }, []() {
#ifdef _WIN32
          platf::syncThreadDesktop();
#endif
        }, [](const char *stage, std::uint32_t nativeError) {
          BOOST_LOG(error) << "Windows clipboard startup failed at "sv << stage
                           << "; native error "sv << nativeError;
        }, [this](std::uint32_t format, std::vector<std::uint8_t> &&bytes) {
          return impl->enqueue_buffer(format, std::move(bytes));
        }, options)) {
      BOOST_LOG(error) << "Failed to start the Windows clipboard monitor"sv;
      impl->manager.reset();
      return false;
    }
    active_manager = impl->manager.get();
    impl->running.store(true, std::memory_order_release);
    return true;
#else
    (void) allow_extended_formats;
    return false;
#endif
  }

  void ProductivityClipboard::attachBulk(std::weak_ptr<productivity_bulk::Session> session) {
    {
      std::lock_guard lock {impl->bulk_mutex};
      impl->bulk = std::move(session);
    }
    impl->notify();
  }

  std::unique_ptr<productivity::bulk::ByteSink>
  ProductivityClipboard::makeBulkSink(std::uint32_t format, std::uint64_t total) {
    if (!impl->running || impl->acl != ClipboardAcl::Bidirectional || !valid_format_size(format, total)) {
      return {};
    }
    std::lock_guard lock {impl->receive_mutex};
    impl->reset_receive();
    auto &receive = impl->receive;
    receive.bulk = true;
    receive.id = impl->next_bulk_receive_id++;
    receive.format = format;
    receive.total = total;
    receive.started_at = std::chrono::steady_clock::now();
    if (format == snapshot_format && total <= in_memory_staging_max_bytes) {
      receive.in_memory = true;
      receive.buffer.reserve(static_cast<std::size_t>(total));
    } else {
      receive.file = create_temp_file();
      if (!receive.file) {
        impl->reset_receive();
        return {};
      }
    }
    return std::make_unique<ProductivityClipboard::impl_t::Sink>(*impl, receive.id);
  }

  void ProductivityClipboard::bulkSent(std::uint64_t serial) {
    bool completed = false;
    bool in_memory = false;
    ProductivityClipboard::impl_t::clock::time_point started;
    {
      std::lock_guard lock {impl->outgoing_mutex};
      auto found = std::find_if(impl->outgoing.begin(), impl->outgoing.end(), [serial](const auto &item) {
        return item.bulk && item.id == serial;
      });
      if (found != impl->outgoing.end()) {
        in_memory = found->fd < 0;
        started = found->first_sent_at;
#if defined(_WIN32) || defined(SUNSHINE_TESTS)
        close_fd(found->fd);
#endif
        impl->outgoing.erase(found);
        completed = true;
      }
    }
    if (completed) {
      impl->record_completed(true, in_memory, started);
      impl->notify();
    }
  }

  void ProductivityClipboard::bulkAborted(std::uint64_t serial, std::uint32_t, std::uint64_t,
                                          std::uint32_t, std::unique_ptr<productivity::bulk::ByteSource>) {
    bool retry = false;
    {
      std::lock_guard lock {impl->outgoing_mutex};
      auto found = std::find_if(impl->outgoing.begin(), impl->outgoing.end(), [serial](const auto &item) {
        return item.bulk && item.id == serial;
      });
      if (found == impl->outgoing.end()) {
        return;
      }
      if (std::next(found) != impl->outgoing.end()) {
        // A newer copy replaces this one.
#if defined(_WIN32) || defined(SUNSHINE_TESTS)
        close_fd(found->fd);
#endif
        impl->outgoing.erase(found);
      } else {
        found->bulk = false;
        found->bulk_failed = true;
        found->sent = 0;
        found->acked = 0;
        retry = true;
      }
    }
    if (retry) {
      impl->notify();
    }
  }

  void ProductivityClipboard::stop() {
    impl->running = false;
    if (!impl->summary_logged.exchange(true)) {
      impl->log_summary();
    }
  }

  bool ProductivityClipboard::hasPendingOutput() {
    return impl->has_pending_output();
  }

  void ProductivityClipboard::pump(const send_fn_t &send) {
    impl->pump(send);
  }

  void ProductivityClipboard::handlePacket(const std::string_view &payload, const send_fn_t &send) {
    if (impl->running) {
      impl->handle_packet(payload, send);
    }
  }

  ProductivityClipboard::Telemetry ProductivityClipboard::telemetry() const {
    std::lock_guard lock {impl->telemetry_mutex};
    return impl->stats;
  }
}
