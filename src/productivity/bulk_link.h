#pragma once

#include "mux.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace productivity::bulk {

inline constexpr std::uint32_t snapshot_format = 1;
inline constexpr std::uint32_t file_archive_format = 2;
inline constexpr std::uint64_t maximum_snapshot_bytes = 64ull * 1024ull * 1024ull;
inline constexpr std::uint64_t maximum_file_archive_bytes = 1024ull * 1024ull * 1024ull;
inline constexpr std::size_t clipboard_metadata_size = 12;
inline constexpr std::size_t maximum_http_headers = 8 * 1024;
inline constexpr std::size_t maximum_service_buffer = 256 * 1024;

inline constexpr std::uint32_t reset_superseded = 1;
inline constexpr std::uint32_t reset_invalid_transfer = 2;
inline constexpr std::uint32_t reset_source_error = 3;
inline constexpr std::uint32_t reset_sink_error = 4;

bool validClipboardSize(std::uint32_t format, std::uint64_t total);
std::array<std::uint8_t, clipboard_metadata_size>
encodeClipboardMetadata(std::uint32_t format, std::uint64_t total);
bool decodeClipboardMetadata(std::string_view metadata,
                             std::uint32_t &format,
                             std::uint64_t &total);

class ByteSource {
public:
  enum class Result { Data, End, WouldBlock, Error };
  virtual ~ByteSource() = default;
  virtual Result read(std::uint8_t *out, std::size_t capacity,
                      std::size_t &size) = 0;
};

class ByteSink {
public:
  virtual ~ByteSink() = default;
  virtual bool write(const std::uint8_t *data, std::size_t size) = 0;
  virtual bool finish() = 0;
  virtual void abort() noexcept = 0;
};

struct ClipboardCallbacks {
  std::function<std::unique_ptr<ByteSink>(std::uint32_t format,
                                          std::uint64_t total)> make_sink;
  std::function<void(std::uint32_t format, std::uint64_t total,
                     std::unique_ptr<ByteSink> sink)> on_received;
  std::function<void(std::uint64_t serial)> on_sent;
  std::function<void(std::uint64_t serial, std::uint32_t format,
                     std::uint64_t total, std::uint32_t reason,
                     std::unique_ptr<ByteSource> source)> on_send_aborted;
};

class ServiceIo {
public:
  enum class Result { Ok, WouldBlock, End, Error };
  virtual ~ServiceIo() = default;
  virtual Result read(std::uint8_t *out, std::size_t capacity,
                      std::size_t &size) = 0;
  // A partial write returns Ok with size less than the offered size.
  virtual Result write(const std::uint8_t *data, std::size_t size,
                       std::size_t &written) = 0;
  virtual void closeWrite() = 0;
  virtual void close() = 0;
};

class ServicePipe {
public:
  ServicePipe(Mux &mux, std::uint32_t id, std::unique_ptr<ServiceIo> io,
              std::function<void(ServicePipe *)> on_closed = {});
  ~ServicePipe();

  ServicePipe(const ServicePipe &) = delete;
  ServicePipe &operator=(const ServicePipe &) = delete;

  void accepted();
  void writable();
  void localReadable();
  void localWritable();
  void localEof();
  void localError();
  void remoteData(const std::uint8_t *data, std::size_t size);
  void remoteFin();
  void remoteReset();

  std::uint32_t id() const { return id_; }
  std::size_t localBuffered() const { return outbound_.size() - outbound_head_; }
  std::size_t remoteBuffered() const { return inbound_.size() - inbound_head_; }
  bool closed() const { return closed_; }

private:
  void flushOutbound();
  void flushInbound();
  void readLocal();
  void sendFinIfDrained();
  void closeSocket();
  void fail(std::uint32_t code = reset_source_error);
  void compactOutbound();
  void compactInbound();

  Mux &mux_;
  std::uint32_t id_;
  std::unique_ptr<ServiceIo> io_;
  std::function<void(ServicePipe *)> on_closed_;
  std::vector<std::uint8_t> outbound_;
  std::size_t outbound_head_ = 0;
  std::vector<std::uint8_t> inbound_;
  std::size_t inbound_head_ = 0;
  bool accepted_ = false;
  bool local_eof_ = false;
  bool local_fin_sent_ = false;
  bool remote_fin_ = false;
  bool local_write_closed_ = false;
  bool closed_ = false;
};

class Link {
public:
  using ServiceFactory =
    std::function<std::unique_ptr<ServiceIo>(std::uint32_t id,
                                             std::string_view service,
                                             std::string_view metadata,
                                             bool high_priority)>;

  Link(Mux::Role role, ClipboardCallbacks clipboard,
       ServiceFactory service_factory = {});
  ~Link();

  Link(const Link &) = delete;
  Link &operator=(const Link &) = delete;

  Mux &mux() { return mux_; }
  const Mux &mux() const { return mux_; }

  void sendClipboard(std::uint64_t serial, std::uint32_t format,
                     std::uint64_t total, std::unique_ptr<ByteSource> source);
  std::uint32_t openService(std::string_view service,
                            std::string_view metadata, bool high_priority,
                            std::unique_ptr<ServiceIo> io);
  void serviceReadable(std::uint32_t id);
  void serviceWritable(std::uint32_t id);
  void serviceEof(std::uint32_t id);
  void serviceError(std::uint32_t id);
  ServicePipe *service(std::uint32_t id);
  void removeService(std::uint32_t id);
  void connectionLost();

private:
  struct Outbound {
    std::uint64_t serial = 0;
    std::uint32_t format = 0;
    std::uint64_t total = 0;
    std::uint64_t read = 0;
    std::uint64_t buffered = 0;
    std::array<std::uint8_t, 16 * 1024> pending{};
    std::size_t pending_head = 0;
    std::size_t pending_size = 0;
    std::uint32_t id = 0;
    std::unique_ptr<ByteSource> source;
    bool accepted = false;
    bool finished = false;
  };

  struct Inbound {
    std::uint32_t format = 0;
    std::uint64_t total = 0;
    std::uint64_t received = 0;
    std::uint32_t id = 0;
    std::unique_ptr<ByteSink> sink;
  };

  bool onOpen(std::uint32_t id, std::string_view service,
              std::string_view metadata, bool high_priority);
  void onAccepted(std::uint32_t id);
  void onData(std::uint32_t id, const std::uint8_t *data, std::size_t size);
  void onWritable(std::uint32_t id);
  void onFin(std::uint32_t id);
  void onReset(std::uint32_t id, std::uint32_t code);
  void pumpOutbound();
  void abortOutbound(std::uint32_t reason);
  void abortInbound(std::uint32_t reason);
  bool validRemoteService(std::string_view service) const;
  Mux::Callbacks makeCallbacks();

  Mux mux_;
  bool local_client_;
  ClipboardCallbacks clipboard_;
  ServiceFactory service_factory_;
  Outbound outbound_;
  Inbound inbound_;
  std::map<std::uint32_t, std::unique_ptr<ServicePipe>> services_;
};

enum class HttpParseResult { NeedMore, Complete, Invalid, TooLarge };

class HttpRequestParser {
public:
  HttpParseResult receive(const std::uint8_t *data, std::size_t size,
                          std::size_t &consumed);
  bool validUpgrade() const;
  std::string_view token() const;
  std::string_view header(std::string_view name) const;
  const std::string &bytes() const { return bytes_; }

private:
  bool parse();
  std::string bytes_;
  std::vector<std::pair<std::string, std::string>> headers_;
  std::string token_;
  bool parsed_ = false;
};

class HttpResponseParser {
public:
  HttpParseResult receive(const std::uint8_t *data, std::size_t size,
                          std::size_t &consumed);
  bool validUpgrade() const;
  int status() const { return status_; }
  std::string_view header(std::string_view name) const;
  std::vector<std::string> offeredServices() const;
  const std::string &bytes() const { return bytes_; }

private:
  bool parse();
  std::string bytes_;
  std::vector<std::pair<std::string, std::string>> headers_;
  int status_ = 0;
  bool parsed_ = false;
};

std::string buildUpgradeRequest(std::string_view host, std::string_view token);
std::vector<std::string> parseServicesHeader(std::string_view value);
// Names are plain service names, in the order supplied by the host.
std::string buildUpgradeResponse(
  int status, std::vector<std::string_view> offered_services = {});

}  // namespace productivity::bulk
