#include "bulk_link.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <limits>
#include <new>
#include <utility>

namespace productivity::bulk {

namespace {

constexpr std::size_t io_chunk = 16 * 1024;

std::uint32_t read32(const std::uint8_t *data) {
  return static_cast<std::uint32_t>(data[0]) |
         (static_cast<std::uint32_t>(data[1]) << 8U) |
         (static_cast<std::uint32_t>(data[2]) << 16U) |
         (static_cast<std::uint32_t>(data[3]) << 24U);
}

std::uint64_t read64(const std::uint8_t *data) {
  std::uint64_t value = 0;
  for (unsigned shift = 0; shift < 64U; shift += 8U) {
    value |= static_cast<std::uint64_t>(data[shift / 8U]) << shift;
  }
  return value;
}

bool equalInsensitive(std::string_view left, std::string_view right) {
  if (left.size() != right.size()) {
    return false;
  }
  for (std::size_t i = 0; i < left.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(left[i])) !=
        std::tolower(static_cast<unsigned char>(right[i]))) {
      return false;
    }
  }
  return true;
}

std::string_view trim(std::string_view value) {
  while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
    value.remove_prefix(1);
  }
  while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) {
    value.remove_suffix(1);
  }
  return value;
}

bool containsToken(std::string_view value, std::string_view wanted) {
  while (!value.empty()) {
    const std::size_t comma = value.find(',');
    std::string_view item = trim(value.substr(0, comma));
    if (equalInsensitive(item, wanted)) {
      return true;
    }
    if (comma == std::string_view::npos) {
      break;
    }
    value.remove_prefix(comma + 1);
  }
  return false;
}

std::string_view findHeader(
  const std::vector<std::pair<std::string, std::string>> &headers,
  std::string_view name) {
  for (const auto &entry : headers) {
    if (equalInsensitive(entry.first, name)) {
      return entry.second;
    }
  }
  return {};
}

bool splitLine(std::string_view line, std::string_view &first,
               std::string_view &second, std::string_view &third) {
  const std::size_t one = line.find(' ');
  const std::size_t two = one == std::string_view::npos ?
    std::string_view::npos : line.find(' ', one + 1);
  if (one == std::string_view::npos || two == std::string_view::npos ||
      line.find(' ', two + 1) != std::string_view::npos) {
    return false;
  }
  first = line.substr(0, one);
  second = line.substr(one + 1, two - one - 1);
  third = line.substr(two + 1);
  return !first.empty() && !second.empty() && !third.empty();
}

bool parseHeaders(const std::string &bytes,
                  std::vector<std::pair<std::string, std::string>> &headers,
                  std::string_view &first_line) {
  const std::size_t end = bytes.find("\r\n\r\n");
  if (end == std::string::npos) {
    return false;
  }
  const std::size_t first_end = bytes.find("\r\n");
  if (first_end == std::string::npos || first_end >= end) {
    return false;
  }
  first_line = std::string_view(bytes).substr(0, first_end);
  std::size_t position = first_end + 2;
  while (position < end) {
    const std::size_t line_end = bytes.find("\r\n", position);
    if (line_end == std::string::npos || line_end > end) {
      return false;
    }
    const std::string_view line(bytes.data() + position, line_end - position);
    const std::size_t colon = line.find(':');
    if (colon == 0 || colon == std::string_view::npos ||
        line.front() == ' ' || line.front() == '\t') {
      return false;
    }
    for (char c : line.substr(0, colon)) {
      const unsigned char u = static_cast<unsigned char>(c);
      if (u <= 32 || u >= 127 || c == '(' || c == ')' || c == '<' ||
          c == '>' || c == '@' || c == ',' || c == ';' || c == '\\' ||
          c == '"' || c == '/' || c == '[' || c == ']' || c == '?' ||
          c == '=' || c == '{' || c == '}') {
        return false;
      }
    }
    const std::string_view value = trim(line.substr(colon + 1));
    for (char c : value) {
      const unsigned char u = static_cast<unsigned char>(c);
      if ((u < 32 && c != '\t') || u == 127) {
        return false;
      }
    }
    headers.emplace_back(line.substr(0, colon), value);
    position = line_end + 2;
  }
  return true;
}

bool validHexToken(std::string_view token) {
  if (token.size() != 64) {
    return false;
  }
  for (char c : token) {
    if (!std::isxdigit(static_cast<unsigned char>(c))) {
      return false;
    }
  }
  return true;
}

bool parseResponseStatus(std::string_view code, int &status) {
  if (code.size() != 3 ||
      !std::isdigit(static_cast<unsigned char>(code[0])) ||
      !std::isdigit(static_cast<unsigned char>(code[1])) ||
      !std::isdigit(static_cast<unsigned char>(code[2]))) {
    return false;
  }
  status = (code[0] - '0') * 100 + (code[1] - '0') * 10 + code[2] - '0';
  return status >= 100 && status <= 999;
}

}  // namespace

bool validClipboardSize(std::uint32_t format, std::uint64_t total) {
  if (format == snapshot_format) {
    return total <= maximum_snapshot_bytes;
  }
  if (format == file_archive_format) {
    return total <= maximum_file_archive_bytes;
  }
  return false;
}

std::array<std::uint8_t, clipboard_metadata_size>
encodeClipboardMetadata(std::uint32_t format, std::uint64_t total) {
  std::array<std::uint8_t, clipboard_metadata_size> result{};
  for (unsigned shift = 0; shift < 32U; shift += 8U) {
    result[shift / 8U] = static_cast<std::uint8_t>(format >> shift);
  }
  for (unsigned shift = 0; shift < 64U; shift += 8U) {
    result[4 + shift / 8U] = static_cast<std::uint8_t>(total >> shift);
  }
  return result;
}

bool decodeClipboardMetadata(std::string_view metadata,
                             std::uint32_t &format,
                             std::uint64_t &total) {
  if (metadata.size() != clipboard_metadata_size) {
    return false;
  }
  const auto *data = reinterpret_cast<const std::uint8_t *>(metadata.data());
  format = read32(data);
  total = read64(data + 4);
  return validClipboardSize(format, total);
}

ServicePipe::ServicePipe(Mux &mux, std::uint32_t id,
                         std::unique_ptr<ServiceIo> io,
                         std::function<void(ServicePipe *)> on_closed):
    mux_(mux), id_(id), io_(std::move(io)), on_closed_(std::move(on_closed)) {
}

ServicePipe::~ServicePipe() {
  if (io_) {
    io_->close();
  }
}

void ServicePipe::compactOutbound() {
  if (outbound_head_ == outbound_.size()) {
    outbound_.clear();
    outbound_head_ = 0;
  }
  else if (outbound_head_ != 0 &&
           (outbound_head_ >= io_chunk ||
            outbound_.size() == maximum_service_buffer)) {
    std::copy(outbound_.begin() + static_cast<std::ptrdiff_t>(outbound_head_),
              outbound_.end(), outbound_.begin());
    outbound_.resize(outbound_.size() - outbound_head_);
    outbound_head_ = 0;
  }
}

void ServicePipe::compactInbound() {
  if (inbound_head_ == inbound_.size()) {
    inbound_.clear();
    inbound_head_ = 0;
  }
  else if (inbound_head_ != 0 &&
           (inbound_head_ >= io_chunk ||
            inbound_.size() == maximum_service_buffer)) {
    std::copy(inbound_.begin() + static_cast<std::ptrdiff_t>(inbound_head_),
              inbound_.end(), inbound_.begin());
    inbound_.resize(inbound_.size() - inbound_head_);
    inbound_head_ = 0;
  }
}

void ServicePipe::sendFinIfDrained() {
  if (local_eof_ && outbound_.empty() && !local_fin_sent_) {
    mux_.finish(id_);
    local_fin_sent_ = true;
  }
  if (remote_fin_ && inbound_.empty() && !local_write_closed_) {
    io_->closeWrite();
    local_write_closed_ = true;
  }
  if (local_eof_ && remote_fin_ && outbound_.empty() && inbound_.empty()) {
    closeSocket();
  }
}

void ServicePipe::closeSocket() {
  if (closed_) {
    return;
  }
  closed_ = true;
  io_->close();
  if (on_closed_) {
    on_closed_(this);
  }
}

void ServicePipe::accepted() {
  if (!closed_) {
    accepted_ = true;
    flushOutbound();
    readLocal();
  }
}

void ServicePipe::writable() {
  if (!closed_) {
    flushOutbound();
    if (outbound_.size() - outbound_head_ < maximum_service_buffer) {
      readLocal();
    }
    sendFinIfDrained();
  }
}

void ServicePipe::localReadable() {
  if (!closed_ && !local_eof_) {
    readLocal();
  }
}

void ServicePipe::localWritable() {
  if (!closed_) {
    flushInbound();
    sendFinIfDrained();
  }
}

void ServicePipe::localEof() {
  if (!closed_) {
    // The peer can reach EOF while its OPEN is still waiting for ACCEPT.
    // Drain the socket before recording EOF or those last bytes would vanish.
    readLocal();
    sendFinIfDrained();
  }
}

void ServicePipe::localError() {
  fail();
}

void ServicePipe::remoteReset() {
  if (!closed_) {
    closeSocket();
  }
}

void ServicePipe::fail(std::uint32_t code) {
  if (closed_) {
    return;
  }
  mux_.reset(id_, code);
  closeSocket();
}

void ServicePipe::readLocal() {
  if (closed_ || local_eof_) {
    return;
  }
  flushOutbound();
  std::array<std::uint8_t, io_chunk> chunk{};
  while (!closed_ && !local_eof_ &&
         outbound_.size() - outbound_head_ < maximum_service_buffer) {
    const std::size_t capacity = (std::min)(
      chunk.size(), maximum_service_buffer -
        (outbound_.size() - outbound_head_));
    std::size_t amount = 0;
    const ServiceIo::Result result = io_->read(chunk.data(), capacity, amount);
    if (amount > capacity || (amount != 0 && result != ServiceIo::Result::Ok)) {
      fail();
      return;
    }
    if (result == ServiceIo::Result::End) {
      local_eof_ = true;
      break;
    }
    if (result == ServiceIo::Result::Error) {
      fail();
      return;
    }
    if (result == ServiceIo::Result::WouldBlock || amount == 0) {
      break;
    }
    outbound_.insert(outbound_.end(), chunk.data(), chunk.data() + amount);
    flushOutbound();
  }
  sendFinIfDrained();
}

void ServicePipe::flushOutbound() {
  if (!accepted_ || closed_) {
    return;
  }
  while (!closed_ && outbound_head_ < outbound_.size()) {
    const std::size_t amount = mux_.write(
      id_, outbound_.data() + outbound_head_, outbound_.size() - outbound_head_);
    if (amount == 0) {
      break;
    }
    outbound_head_ += amount;
    compactOutbound();
  }
}

void ServicePipe::remoteData(const std::uint8_t *data, std::size_t size) {
  if (closed_ || remote_fin_) {
    return;
  }
  if (size > maximum_service_buffer - (inbound_.size() - inbound_head_)) {
    fail(reset_sink_error);
    return;
  }
  try {
    inbound_.insert(inbound_.end(), data, data + size);
  }
  catch (...) {
    fail(reset_sink_error);
    return;
  }
  flushInbound();
  sendFinIfDrained();
}

void ServicePipe::flushInbound() {
  compactInbound();
  while (!closed_ && inbound_head_ < inbound_.size()) {
    std::size_t written = 0;
    const std::size_t offered = inbound_.size() - inbound_head_;
    const ServiceIo::Result result = io_->write(
      inbound_.data() + inbound_head_, offered, written);
    if (written > offered || result == ServiceIo::Result::Error ||
        (written != 0 && result != ServiceIo::Result::Ok)) {
      fail(reset_sink_error);
      return;
    }
    if (written != 0) {
      inbound_head_ += written;
      mux_.consume(id_, written);
      compactInbound();
    }
    if (result == ServiceIo::Result::WouldBlock || written < offered) {
      break;
    }
  }
}

void ServicePipe::remoteFin() {
  if (!closed_ && !remote_fin_) {
    remote_fin_ = true;
    flushInbound();
    sendFinIfDrained();
  }
}

Mux::Callbacks Link::makeCallbacks() {
  Mux::Callbacks callbacks;
  callbacks.on_open = [this](std::uint32_t id, std::string_view service,
                             std::string_view metadata, bool high_priority) {
    return onOpen(id, service, metadata, high_priority);
  };
  callbacks.on_accepted = [this](std::uint32_t id) { onAccepted(id); };
  callbacks.on_data = [this](std::uint32_t id, const std::uint8_t *data,
                             std::size_t size) { onData(id, data, size); };
  callbacks.on_writable = [this](std::uint32_t id) { onWritable(id); };
  callbacks.on_fin = [this](std::uint32_t id) { onFin(id); };
  callbacks.on_reset = [this](std::uint32_t id, std::uint32_t code) {
    onReset(id, code);
  };
  return callbacks;
}

Link::Link(Mux::Role role, ClipboardCallbacks clipboard,
           ServiceFactory service_factory):
    mux_(role, makeCallbacks()), local_client_(role == Mux::Role::Client),
    clipboard_(std::move(clipboard)), service_factory_(std::move(service_factory)) {
}

Link::~Link() = default;

bool Link::validRemoteService(std::string_view service) const {
  return local_client_ ? (service == "drive/1" || service == "print/1") :
                         service == "mic/1";
}

void Link::sendClipboard(std::uint64_t serial, std::uint32_t format,
                         std::uint64_t total,
                         std::unique_ptr<ByteSource> source) {
  if (outbound_.source) {
    mux_.reset(outbound_.id, reset_superseded);
    abortOutbound(reset_superseded);
  }
  if (!source || !validClipboardSize(format, total)) {
    if (clipboard_.on_send_aborted) {
      clipboard_.on_send_aborted(serial, format, total,
                                 reset_invalid_transfer, std::move(source));
    }
    return;
  }

  outbound_ = Outbound{};
  outbound_.serial = serial;
  outbound_.format = format;
  outbound_.total = total;
  outbound_.source = std::move(source);
  const auto metadata = encodeClipboardMetadata(format, total);
  outbound_.id = mux_.open(
    "clipboard/1",
    std::string_view(reinterpret_cast<const char *>(metadata.data()),
                     metadata.size()),
    false);
  if (outbound_.id == 0) {
    abortOutbound(reset_source_error);
  }
}

std::uint32_t Link::openService(std::string_view service,
                                std::string_view metadata, bool high_priority,
                                std::unique_ptr<ServiceIo> io) {
  const bool valid_local = local_client_ ? service == "mic/1" :
    (service == "drive/1" || service == "print/1");
  if (!io || !valid_local) {
    if (io) {
      io->close();
    }
    return 0;
  }
  const std::uint32_t id = mux_.open(service, metadata, high_priority);
  if (id == 0) {
    if (io) {
      io->close();
    }
    return 0;
  }
  auto pipe = std::make_unique<ServicePipe>(mux_, id, std::move(io));
  services_.emplace(id, std::move(pipe));
  return id;
}

void Link::serviceReadable(std::uint32_t id) {
  const auto found = services_.find(id);
  if (found != services_.end()) {
    found->second->accepted();
    found->second->localReadable();
  }
}

void Link::serviceWritable(std::uint32_t id) {
  const auto found = services_.find(id);
  if (found != services_.end()) {
    found->second->accepted();
    found->second->localWritable();
  }
}

void Link::serviceEof(std::uint32_t id) {
  const auto found = services_.find(id);
  if (found != services_.end()) {
    found->second->accepted();
    found->second->localEof();
  }
}

void Link::serviceError(std::uint32_t id) {
  const auto found = services_.find(id);
  if (found != services_.end()) {
    found->second->localError();
  }
}

ServicePipe *Link::service(std::uint32_t id) {
  const auto found = services_.find(id);
  return found == services_.end() ? nullptr : found->second.get();
}

void Link::removeService(std::uint32_t id) {
  services_.erase(id);
}

void Link::connectionLost() {
  mux_.connection_lost();
}

bool Link::onOpen(std::uint32_t id, std::string_view service,
                  std::string_view metadata, bool high_priority) {
  if (service == "clipboard/1") {
    std::uint32_t format = 0;
    std::uint64_t total = 0;
    if (!decodeClipboardMetadata(metadata, format, total) ||
        !clipboard_.make_sink) {
      return false;
    }
    std::unique_ptr<ByteSink> sink;
    try {
      sink = clipboard_.make_sink(format, total);
    }
    catch (...) {
      return false;
    }
    if (!sink) {
      return false;
    }
    if (inbound_.sink) {
      mux_.reset(inbound_.id, reset_superseded);
      abortInbound(reset_superseded);
    }
    inbound_ = Inbound{};
    inbound_.format = format;
    inbound_.total = total;
    inbound_.id = id;
    inbound_.sink = std::move(sink);
    return true;
  }

  if (!validRemoteService(service) || !service_factory_) {
    return false;
  }
  std::unique_ptr<ServiceIo> io;
  try {
    io = service_factory_(id, service, metadata, high_priority);
  }
  catch (...) {
    return false;
  }
  if (!io) {
    return false;
  }
  auto pipe = std::make_unique<ServicePipe>(mux_, id, std::move(io));
  // on_open runs before Mux queues ACCEPT. The next event can safely read.
  services_.emplace(id, std::move(pipe));
  return true;
}

void Link::onAccepted(std::uint32_t id) {
  if (outbound_.source && outbound_.id == id) {
    outbound_.accepted = true;
    pumpOutbound();
    return;
  }
  const auto found = services_.find(id);
  if (found != services_.end()) {
    found->second->accepted();
  }
}

void Link::onData(std::uint32_t id, const std::uint8_t *data,
                  std::size_t size) {
  if (inbound_.sink && inbound_.id == id) {
    if (size > inbound_.total - inbound_.received) {
      mux_.reset(id, reset_invalid_transfer);
      abortInbound(reset_invalid_transfer);
      return;
    }
    bool written = false;
    try {
      written = inbound_.sink->write(data, size);
    }
    catch (...) {
      written = false;
    }
    if (!written) {
      mux_.reset(id, reset_sink_error);
      abortInbound(reset_sink_error);
      return;
    }
    inbound_.received += size;
    mux_.consume(id, size);
    return;
  }
  const auto found = services_.find(id);
  if (found != services_.end()) {
    found->second->accepted();
    found->second->remoteData(data, size);
  }
}

void Link::onWritable(std::uint32_t id) {
  if (outbound_.source && outbound_.id == id) {
    pumpOutbound();
  }
  const auto found = services_.find(id);
  if (found != services_.end()) {
    found->second->writable();
  }
}

void Link::onFin(std::uint32_t id) {
  if (outbound_.source && outbound_.id == id) {
    if (!outbound_.finished || outbound_.read != outbound_.total) {
      mux_.reset(id, reset_invalid_transfer);
      abortOutbound(reset_invalid_transfer);
      return;
    }
    const std::uint64_t serial = outbound_.serial;
    outbound_ = Outbound{};
    if (clipboard_.on_sent) {
      clipboard_.on_sent(serial);
    }
    return;
  }
  if (inbound_.sink && inbound_.id == id) {
    if (inbound_.received != inbound_.total) {
      mux_.reset(id, reset_invalid_transfer);
      abortInbound(reset_invalid_transfer);
      return;
    }
    const std::uint32_t format = inbound_.format;
    const std::uint64_t total = inbound_.total;
    std::unique_ptr<ByteSink> sink = std::move(inbound_.sink);
    inbound_ = Inbound{};
    bool complete = false;
    try {
      complete = sink->finish();
    }
    catch (...) {
      complete = false;
    }
    if (!complete) {
      sink->abort();
      mux_.reset(id, reset_sink_error);
      return;
    }
    mux_.finish(id);
    if (clipboard_.on_received) {
      clipboard_.on_received(format, total, std::move(sink));
    }
    return;
  }
  const auto found = services_.find(id);
  if (found != services_.end()) {
    found->second->accepted();
    found->second->remoteFin();
  }
}

void Link::onReset(std::uint32_t id, std::uint32_t code) {
  if (outbound_.source && outbound_.id == id) {
    abortOutbound(code);
  }
  if (inbound_.sink && inbound_.id == id) {
    abortInbound(code);
  }
  const auto found = services_.find(id);
  if (found != services_.end()) {
    std::unique_ptr<ServicePipe> pipe = std::move(found->second);
    services_.erase(found);
    pipe->remoteReset();
  }
}

void Link::pumpOutbound() {
  if (!outbound_.accepted || !outbound_.source) {
    return;
  }
  while (outbound_.source) {
    while (outbound_.pending_head < outbound_.pending_size) {
      const std::size_t amount = mux_.write(
        outbound_.id, outbound_.pending.data() + outbound_.pending_head,
        outbound_.pending_size - outbound_.pending_head);
      if (amount == 0) {
        return;
      }
      outbound_.pending_head += amount;
      outbound_.buffered += amount;
    }
    outbound_.pending_head = 0;
    outbound_.pending_size = 0;
    if (outbound_.read == outbound_.total) {
      mux_.finish(outbound_.id);
      outbound_.finished = true;
      return;
    }
    const std::size_t wanted = static_cast<std::size_t>(std::min<std::uint64_t>(
      outbound_.pending.size(), outbound_.total - outbound_.read));
    std::size_t amount = 0;
    ByteSource::Result result = ByteSource::Result::Error;
    try {
      result = outbound_.source->read(outbound_.pending.data(), wanted, amount);
    }
    catch (...) {
      result = ByteSource::Result::Error;
    }
    if (amount > wanted ||
        (amount != 0 && result != ByteSource::Result::Data)) {
      mux_.reset(outbound_.id, reset_source_error);
      abortOutbound(reset_source_error);
      return;
    }
    if (result == ByteSource::Result::Error) {
      mux_.reset(outbound_.id, reset_source_error);
      abortOutbound(reset_source_error);
      return;
    }
    if (result == ByteSource::Result::End) {
      mux_.reset(outbound_.id, reset_invalid_transfer);
      abortOutbound(reset_invalid_transfer);
      return;
    }
    if (result == ByteSource::Result::WouldBlock || amount == 0) {
      return;
    }
    outbound_.pending_size = amount;
    outbound_.read += amount;
  }
}

void Link::abortOutbound(std::uint32_t reason) {
  if (!outbound_.source) {
    return;
  }
  const std::uint64_t serial = outbound_.serial;
  const std::uint32_t format = outbound_.format;
  const std::uint64_t total = outbound_.total;
  std::unique_ptr<ByteSource> source = std::move(outbound_.source);
  outbound_ = Outbound{};
  if (clipboard_.on_send_aborted) {
    clipboard_.on_send_aborted(serial, format, total, reason, std::move(source));
  }
}

void Link::abortInbound(std::uint32_t) {
  if (!inbound_.sink) {
    return;
  }
  std::unique_ptr<ByteSink> sink = std::move(inbound_.sink);
  inbound_ = Inbound{};
  sink->abort();
}

HttpParseResult HttpRequestParser::receive(const std::uint8_t *data,
                                           std::size_t size,
                                           std::size_t &consumed) {
  consumed = 0;
  if (parsed_) {
    return HttpParseResult::Complete;
  }
  while (consumed < size) {
    const char c = static_cast<char>(data[consumed++]);
    bytes_.push_back(c);
    if (bytes_.size() > maximum_http_headers) {
      bytes_.clear();
      return HttpParseResult::TooLarge;
    }
    if (bytes_.size() >= 4 &&
        bytes_.compare(bytes_.size() - 4, 4, "\r\n\r\n") == 0) {
      if (!parse()) {
        return HttpParseResult::Invalid;
      }
      parsed_ = true;
      return HttpParseResult::Complete;
    }
  }
  return HttpParseResult::NeedMore;
}

bool HttpRequestParser::parse() {
  std::string_view first;
  if (!parseHeaders(bytes_, headers_, first)) {
    return false;
  }
  std::string_view method;
  std::string_view target;
  std::string_view version;
  if (!splitLine(first, method, target, version) || method != "GET" ||
      target != "/productivity/bulk" || version != "HTTP/1.1") {
    return false;
  }
  const std::string_view wire_token = header("X-Productivity-Token");
  token_.assign(wire_token.data(), wire_token.size());
  return true;
}

std::string_view HttpRequestParser::header(std::string_view name) const {
  return findHeader(headers_, name);
}

std::string_view HttpRequestParser::token() const { return token_; }

bool HttpRequestParser::validUpgrade() const {
  return parsed_ && validHexToken(token_) &&
         equalInsensitive(header("Upgrade"), "productivity-bulk/1") &&
         containsToken(header("Connection"), "upgrade") &&
         !header("Host").empty();
}

HttpParseResult HttpResponseParser::receive(const std::uint8_t *data,
                                            std::size_t size,
                                            std::size_t &consumed) {
  consumed = 0;
  if (parsed_) {
    return HttpParseResult::Complete;
  }
  while (consumed < size) {
    bytes_.push_back(static_cast<char>(data[consumed++]));
    if (bytes_.size() > maximum_http_headers) {
      bytes_.clear();
      return HttpParseResult::TooLarge;
    }
    if (bytes_.size() >= 4 &&
        bytes_.compare(bytes_.size() - 4, 4, "\r\n\r\n") == 0) {
      if (!parse()) {
        return HttpParseResult::Invalid;
      }
      parsed_ = true;
      return HttpParseResult::Complete;
    }
  }
  return HttpParseResult::NeedMore;
}

bool HttpResponseParser::parse() {
  std::string_view first;
  if (!parseHeaders(bytes_, headers_, first)) {
    return false;
  }
  const std::size_t one = first.find(' ');
  const std::size_t two = one == std::string_view::npos ?
    std::string_view::npos : first.find(' ', one + 1);
  if (one == std::string_view::npos || two == std::string_view::npos) {
    return false;
  }
  const std::string_view version = first.substr(0, one);
  const std::string_view code = first.substr(one + 1, two - one - 1);
  const std::string_view reason = first.substr(two + 1);
  if (version != "HTTP/1.1" || reason.empty() ||
      !parseResponseStatus(code, status_)) {
    return false;
  }
  return true;
}

std::string_view HttpResponseParser::header(std::string_view name) const {
  return findHeader(headers_, name);
}

bool HttpResponseParser::validUpgrade() const {
  return parsed_ && status_ == 101 &&
         equalInsensitive(header("Upgrade"), "productivity-bulk/1") &&
         containsToken(header("Connection"), "upgrade");
}

std::string buildUpgradeRequest(std::string_view host, std::string_view token) {
  std::string request = "GET /productivity/bulk HTTP/1.1\r\nHost: ";
  request.append(host);
  request.append("\r\nConnection: Upgrade\r\nUpgrade: productivity-bulk/1\r\n"
                 "X-Productivity-Token: ");
  request.append(token);
  request.append("\r\n\r\n");
  return request;
}

namespace {
bool knownService(std::string_view name) {
  return name == "drive" || name == "print" || name == "mic";
}
}

std::vector<std::string> HttpResponseParser::offeredServices() const {
  return parseServicesHeader(header("X-Productivity-Services"));
}

std::vector<std::string> parseServicesHeader(std::string_view value) {
  std::vector<std::string> result;
  while (!value.empty()) {
    const std::size_t comma = value.find(',');
    const std::string_view name = trim(value.substr(0, comma));
    if (knownService(name) &&
        std::find(result.begin(), result.end(), std::string(name)) == result.end()) {
      result.emplace_back(name);
    }
    if (comma == std::string_view::npos) {
      break;
    }
    value.remove_prefix(comma + 1);
  }
  return result;
}
std::string buildUpgradeResponse(
  int status, std::vector<std::string_view> offered_services) {
  if (status == 101) {
    std::vector<std::string_view> accepted;
    for (std::string_view name : offered_services) {
      if (knownService(name) &&
          std::find(accepted.begin(), accepted.end(), name) == accepted.end()) {
        accepted.push_back(name);
      }
    }
    std::string response =
      "HTTP/1.1 101 Switching Protocols\r\n"
      "Connection: Upgrade\r\nUpgrade: productivity-bulk/1\r\n";
    if (!accepted.empty()) {
      response += "X-Productivity-Services: ";
      for (std::size_t i = 0; i < accepted.size(); ++i) {
        if (i != 0) {
          response += ", ";
        }
        response += accepted[i];
      }
      response += "\r\n";
    }
    response += "\r\n";
    return response;
  }
  if (status == 403 || status == 404) {
    const char *line = status == 403 ?
      "HTTP/1.1 403 Forbidden\r\n" : "HTTP/1.1 404 Not Found\r\n";
    return std::string(line) + "Connection: close\r\nContent-Length: 0\r\n\r\n";
  }
  return {};
}

}  // namespace productivity::bulk
