/**
 * @file src/productivity_session.cpp
 * @brief Clipboard protocol used by a productivity-enabled stream session.
 */
#include "productivity_session.h"

#include <algorithm>
#include <atomic>
#include <array>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <utility>
#include <vector>

#include "logging.h"

#if defined(_WIN32) || defined(SUNSHINE_TESTS)
  #ifdef _WIN32
    #include <io.h>
    #include <fcntl.h>
  #else
    #include <unistd.h>
  #endif

  #include "platform/windows/misc.h"
  #include "productivity/clipboard.h"
  #ifdef _WIN32
    #include <windows.h>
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
    static_assert(packet_header_size + max_chunk_size == ProductivityClipboard::MAX_ENVELOPED_FRAME_BYTES);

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
      return (format == 1 && size <= max_snapshot_bytes) ||
             (format == 2 && size <= max_archive_bytes);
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
    productivity::clipboard::Manager *active_manager = nullptr;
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
    struct transfer_t {
      std::uint32_t id = 0;
      std::uint32_t format = 0;
      std::uint64_t total = 0;
      std::uint64_t sent = 0;
      std::uint64_t acked = 0;
      int fd = -1;
    };

    struct receive_t {
      bool discarding = false;
      std::uint32_t id = 0;
      std::uint32_t format = 0;
      std::uint64_t total = 0;
      std::uint64_t received = 0;
      std::uint64_t last_acked = 0;
      FILE *file = nullptr;
    };

    std::atomic<bool> running {false};
    std::uint32_t next_id = 2;
    receive_t receive;
    std::mutex outgoing_mutex;
    std::deque<transfer_t> outgoing;
#if defined(_WIN32) || defined(SUNSHINE_TESTS)
    std::unique_ptr<productivity::clipboard::Manager> manager;
#endif

    static std::vector<std::uint8_t> frame(std::uint16_t flags, std::uint32_t id,
                                           std::uint32_t format, std::uint64_t total,
                                           std::uint64_t offset, const std::uint8_t *data,
                                           std::size_t size) {
      std::vector<std::uint8_t> result(packet_header_size + size);
      result[0] = 0x05;
      result[1] = 0x55;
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

    void enqueue(std::uint32_t format, std::uint64_t total, int fd) {
#if defined(_WIN32) || defined(SUNSHINE_TESTS)
      if (!running || !valid_format_size(format, total)) {
        close_fd(fd);
        return;
      }
      {
        std::lock_guard lock {outgoing_mutex};
        if (!running || outgoing.size() >= max_waiting_transfers) {
          close_fd(fd);
          return;
        }
        const auto id = next_id;
        next_id += 2;
        outgoing.push_back({id, format, total});
        outgoing.back().fd = fd;
        fd = -1;
      }
      close_fd(fd);
#else
      (void) format;
      (void) total;
      (void) fd;
#endif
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
      if ((receive.file || receive.discarding) &&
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
        receive.file = create_temp_file();
        if (!receive.file) {
          fail_receive(send, id, format, total, flags & flag_end);
          return;
        }
      } else if (!receive.file) {
        fail_receive(send, id, format, total, flags & flag_end);
        return;
      }
      if (receive.id != id || receive.format != format || receive.total != total ||
          receive.received != offset || offset > total || size > total - offset) {
        fail_receive(send, id, format, total, flags & flag_end);
        return;
      }
      if (size && std::fwrite(data, 1, size, receive.file) != size) {
        fail_receive(send, id, format, total, flags & flag_end);
        return;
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
        if (!apply_completed()) {
          fail_receive(send, completed_id, completed_format, completed_total, true);
          return;
        }
        reset_receive();
        emit(send, flag_ack, completed_id, completed_format, completed_total, completed_total);
      } else if (receive.received - receive.last_acked >= ack_interval) {
        acknowledge(send, receive.received);
      }
    }

    bool has_pending_output() {
      std::lock_guard lock {outgoing_mutex};
      if (!running || outgoing.empty()) {
        return false;
      }
      const auto &active = outgoing.front();
      return (active.sent < active.total || active.total == 0) &&
             (active.sent - active.acked < max_flight_bytes);
    }

    void pump(const send_fn_t &send) {
      // Bound work per pass so normal input/control packets retain priority.
      for (int budget = 0; running && budget < 64; ++budget) {
        std::uint32_t transfer_id = 0;
        std::uint32_t transfer_format = 0;
        std::uint64_t transfer_total = 0;
        std::uint64_t offset = 0;
        int fd = -1;
        {
          std::lock_guard lock {outgoing_mutex};
          if (!running || outgoing.empty()) {
            return;
          }
          const auto &active = outgoing.front();
          if (active.sent - active.acked >= max_flight_bytes) {
            return;
          }
          if (active.sent >= active.total && active.total != 0) {
            return;
          }
          transfer_id = active.id;
          transfer_format = active.format;
          transfer_total = active.total;
          offset = active.sent;
          fd = active.fd;
        }

        const auto remaining = transfer_total - offset;
        const auto size = static_cast<unsigned int>(std::min<std::uint64_t>(remaining, max_chunk_size));
        auto flags = static_cast<std::uint16_t>(offset == 0 ? flag_start : 0);
        if (offset + size == transfer_total) {
          flags |= flag_end;
        }

        std::array<std::uint8_t, max_chunk_size> data;
#if defined(_WIN32) || defined(SUNSHINE_TESTS)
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
#endif
        {
          std::lock_guard lock {outgoing_mutex};
          if (!running || outgoing.empty() || outgoing.front().id != transfer_id) {
            return;
          }
          outgoing.front().sent = offset + size;
        }
        if (emit(send, flags, transfer_id, transfer_format, transfer_total,
                 offset, data.data(), size)) {
          BOOST_LOG(warning) << "Failed to enqueue a clipboard control packet"sv;
          running = false;
          clear_outgoing();
          return;
        }
        if (flags & flag_end) {
          std::lock_guard lock {outgoing_mutex};
          if (!outgoing.empty() && outgoing.front().id == transfer_id) {
#if defined(_WIN32) || defined(SUNSHINE_TESTS)
            close_fd(outgoing.front().fd);
#endif
            outgoing.pop_front();
          }
        }
      }
    }
  };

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

  void ProductivityClipboard::start() {
#if defined(_WIN32) || defined(SUNSHINE_TESTS)
    std::lock_guard lock {manager_mutex};
#ifndef SUNSHINE_TESTS
    if (active_manager) {
      BOOST_LOG(warning) << "Only one streaming session can share the host clipboard at a time"sv;
      return;
    }
#endif
    impl->manager = std::make_unique<productivity::clipboard::Manager>();
    if (!impl->manager->start([this](std::uint32_t format, std::uint64_t total, int fd) {
          impl->enqueue(format, total, fd);
        }, []() {
          platf::syncThreadDesktop();
        }, [](const char *stage, std::uint32_t nativeError) {
          BOOST_LOG(error) << "Windows clipboard startup failed at "sv << stage
                           << "; native error "sv << nativeError;
        })) {
      BOOST_LOG(error) << "Failed to start the Windows clipboard monitor"sv;
      impl->manager.reset();
      return;
    }
    active_manager = impl->manager.get();
    impl->running.store(true, std::memory_order_release);
#endif
  }

  void ProductivityClipboard::stop() {
    impl->running = false;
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
}
