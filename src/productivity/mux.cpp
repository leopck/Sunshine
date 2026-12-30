#include "mux.h"

#include <algorithm>
#include <cstring>
#include <new>
#include <utility>

namespace productivity {

  namespace {
    constexpr uint8_t frame_open = 1;
    constexpr uint8_t frame_accept = 2;
    constexpr uint8_t frame_reject = 3;
    constexpr uint8_t frame_data = 4;
    constexpr uint8_t frame_window = 5;
    constexpr uint8_t frame_fin = 6;
    constexpr uint8_t frame_reset = 7;
    constexpr uint8_t frame_ping = 8;
    constexpr uint8_t frame_pong = 9;
  }  // namespace

  Mux::Mux(Role role, Callbacks callbacks):
      role_(role),
      callbacks_(std::move(callbacks)),
      next_id_(role == Role::Client ? 1U : 2U) {
  }

  uint16_t Mux::read_u16(const uint8_t *data) {
    return static_cast<uint16_t>(static_cast<uint16_t>(data[0]) |
                                 static_cast<uint16_t>(static_cast<uint16_t>(data[1]) << 8U));
  }

  uint32_t Mux::read_u32(const uint8_t *data) {
    return static_cast<uint32_t>(data[0]) |
           (static_cast<uint32_t>(data[1]) << 8U) |
           (static_cast<uint32_t>(data[2]) << 16U) |
           (static_cast<uint32_t>(data[3]) << 24U);
  }

  void Mux::append_u16(std::vector<uint8_t> &out, uint16_t value) {
    out.push_back(static_cast<uint8_t>(value & 0xffU));
    out.push_back(static_cast<uint8_t>((value >> 8U) & 0xffU));
  }

  void Mux::append_u32(std::vector<uint8_t> &out, uint32_t value) {
    out.push_back(static_cast<uint8_t>(value & 0xffU));
    out.push_back(static_cast<uint8_t>((value >> 8U) & 0xffU));
    out.push_back(static_cast<uint8_t>((value >> 16U) & 0xffU));
    out.push_back(static_cast<uint8_t>((value >> 24U) & 0xffU));
  }

  void Mux::append_u64(std::vector<uint8_t> &out, uint64_t value) {
    for (unsigned int shift = 0; shift < 64U; shift += 8U) {
      out.push_back(static_cast<uint8_t>((value >> shift) & 0xffU));
    }
  }

  bool Mux::allowed_service(std::string_view service) {
    return service == "clipboard/1" || service == "drive/1" ||
           service == "print/1" || service == "mic/1";
  }

  bool Mux::fail(const char *message) {
    failed_ = true;
    error_ = message;
    return false;
  }

  bool Mux::local_parity(uint32_t id) const {
    return (id & 1U) == (role_ == Role::Client ? 1U : 0U);
  }

  bool Mux::valid_new_remote_id(uint32_t id) const {
    return id != 0 && !local_parity(id) && id > highest_remote_id_;
  }

  bool Mux::is_closed(uint32_t id) const {
    if (id == 0 || streams_.find(id) != streams_.end()) {
      return false;
    }
    // Ids only increase, so every lower id has already been used or skipped.
    return local_parity(id) ? (next_id_ == 0 || id < next_id_) : id <= highest_remote_id_;
  }

  void Mux::erase_stream(uint32_t id) {
    unschedule(id);
    streams_.erase(id);
  }

  void Mux::erase_if_finished(uint32_t id) {
    const auto found = streams_.find(id);
    if (found != streams_.end() && found->second.fin_queued && found->second.remote_fin) {
      erase_stream(id);
    }
  }

  size_t Mux::buffered(const Stream &stream) const {
    return stream.send_data.size() - stream.send_head;
  }

  bool Mux::queue_frame(uint8_t type, uint8_t flags, uint32_t id, const uint8_t *payload, size_t size) {
    if (failed_ || lost_) {
      return false;
    }
    if (controls_.size() >= maximum_controls) {
      return fail("control frame queue full");
    }

    Frame frame;
    frame.bytes.reserve(header_size + size);
    frame.bytes.push_back(type);
    frame.bytes.push_back(flags);
    append_u16(frame.bytes, 0);
    append_u32(frame.bytes, id);
    append_u32(frame.bytes, static_cast<uint32_t>(size));
    if (size != 0) {
      frame.bytes.insert(frame.bytes.end(), payload, payload + size);
    }
    controls_.push_back(std::move(frame));
    return true;
  }

  void Mux::schedule(uint32_t id) {
    auto found = streams_.find(id);
    if (found == streams_.end() || found->second.scheduled ||
        found->second.phase != Phase::Open || found->second.send_credit == 0 ||
        buffered(found->second) == 0) {
      return;
    }

    found->second.scheduled = true;
    if (found->second.high_priority) {
      ready_high_.push_back(id);
    }
    else {
      ready_normal_.push_back(id);
    }
  }

  void Mux::unschedule(uint32_t id) {
    const auto remove_from = [id](std::deque<uint32_t> &ready) {
      ready.erase(std::remove(ready.begin(), ready.end(), id), ready.end());
    };
    remove_from(ready_high_);
    remove_from(ready_normal_);
    remove_from(ready_credit_);
  }

  void Mux::notify_writable(uint32_t id) {
    if (callbacks_.on_writable && streams_.find(id) != streams_.end()) {
      callbacks_.on_writable(id);
    }
  }

  bool Mux::make_data_frame(uint32_t id) {
    auto found = streams_.find(id);
    if (found == streams_.end()) {
      return false;
    }

    Stream &stream = found->second;
    const size_t amount = std::min({buffered(stream),
                                    static_cast<size_t>(stream.send_credit),
                                    maximum_scheduled_data});
    if (amount == 0) {
      return false;
    }

    Frame frame;
    frame.bytes.resize(header_size + amount);
    frame.bytes[0] = frame_data;
    frame.bytes[1] = 0;
    frame.bytes[2] = 0;
    frame.bytes[3] = 0;
    const std::array<uint8_t, 4> id_bytes {
      static_cast<uint8_t>(id & 0xffU),
      static_cast<uint8_t>((id >> 8U) & 0xffU),
      static_cast<uint8_t>((id >> 16U) & 0xffU),
      static_cast<uint8_t>((id >> 24U) & 0xffU),
    };
    const std::array<uint8_t, 4> size_bytes {
      static_cast<uint8_t>(amount & 0xffU),
      static_cast<uint8_t>((amount >> 8U) & 0xffU),
      static_cast<uint8_t>((amount >> 16U) & 0xffU),
      static_cast<uint8_t>((amount >> 24U) & 0xffU),
    };
    std::copy(id_bytes.begin(), id_bytes.end(), frame.bytes.begin() + 4);
    std::copy(size_bytes.begin(), size_bytes.end(), frame.bytes.begin() + 8);
    std::copy_n(stream.send_data.begin() + static_cast<std::ptrdiff_t>(stream.send_head),
                static_cast<std::ptrdiff_t>(amount),
                frame.bytes.begin() + static_cast<std::ptrdiff_t>(header_size));

    pending_ = std::move(frame);
    has_pending_ = true;
    stream.send_credit -= static_cast<uint32_t>(amount);
    stream.send_head += amount;
    if (stream.send_head == stream.send_data.size()) {
      stream.send_data.clear();
      stream.send_head = 0;
    }

    schedule(id);
    notify_writable(id);
    return true;
  }

  bool Mux::queue_fin_if_drained(uint32_t id) {
    auto found = streams_.find(id);
    if (found == streams_.end() || !found->second.local_fin || found->second.fin_queued) {
      return true;
    }
    if (buffered(found->second) != 0) {
      return true;
    }
    if (has_pending_ && pending_.bytes[0] == frame_data &&
        read_u32(pending_.bytes.data() + 4) == id) {
      return true;
    }
    if (!queue_frame(frame_fin, 0, id, nullptr, 0)) {
      return false;
    }
    found->second.fin_queued = true;
    return true;
  }

  bool Mux::prepare_data_frame() {
    for (int priority = 0; priority < 2; ++priority) {
      auto &ready = priority == 0 ? ready_high_ : ready_normal_;
      while (!ready.empty()) {
        const uint32_t id = ready.front();
        ready.pop_front();
        auto found = streams_.find(id);
        if (found == streams_.end()) {
          continue;
        }
        found->second.scheduled = false;
        if (found->second.phase == Phase::Open && found->second.send_credit != 0 &&
            buffered(found->second) != 0 && make_data_frame(id)) {
          return true;
        }
      }
    }
    return false;
  }

  bool Mux::prepare_credit_frame() {
    if (ready_credit_.empty()) {
      return false;
    }
    const uint32_t id = ready_credit_.front();
    ready_credit_.pop_front();
    Stream &stream = streams_.at(id);
    const uint32_t credit = stream.returned_credit;

    Frame frame;
    frame.bytes.reserve(header_size + 4);
    frame.bytes.push_back(frame_window);
    frame.bytes.push_back(0);
    append_u16(frame.bytes, 0);
    append_u32(frame.bytes, id);
    append_u32(frame.bytes, 4);
    append_u32(frame.bytes, credit);
    pending_ = std::move(frame);
    has_pending_ = true;

    stream.credit_scheduled = false;
    stream.returned_credit = 0;
    stream.receive_credit += credit;
    return true;
  }

  uint32_t Mux::open(std::string_view service, std::string_view metadata, bool high_priority) {
    if (failed_ || lost_) {
      return 0;
    }
    if (service.empty() || service.size() > 255 || metadata.size() > 1024 ||
        service.size() + metadata.size() + 5 > maximum_control_payload) {
      error_ = "invalid open arguments";
      return 0;
    }
    if (next_id_ == 0) {
      error_ = "stream ids exhausted";
      return 0;
    }
    if (streams_.size() >= maximum_streams) {
      error_ = "stream limit reached";
      return 0;
    }
    if (controls_.size() >= maximum_controls_for_open) {
      error_ = "connection busy";
      return 0;
    }

    try {
      const uint32_t id = next_id_;
      if (id == (role_ == Role::Client ? 0xffffffffU : 0xfffffffeU)) {
        next_id_ = 0;
      }
      else {
        next_id_ += 2;
      }

      Stream stream;
      stream.locally_opened = true;
      stream.high_priority = high_priority;
      stream.receive_credit = default_window;
      stream.receive_window = default_window;
      streams_.emplace(id, std::move(stream));

      std::vector<uint8_t> payload;
      payload.reserve(5 + service.size() + metadata.size());
      append_u32(payload, default_window);
      payload.push_back(static_cast<uint8_t>(service.size()));
      payload.insert(payload.end(), service.begin(), service.end());
      payload.insert(payload.end(), metadata.begin(), metadata.end());
      if (!queue_frame(frame_open, high_priority ? 1U : 0U, id, payload.data(), payload.size())) {
        streams_.erase(id);
        return 0;
      }
      return id;
    }
    catch (const std::bad_alloc &) {
      fail("out of memory");
      return 0;
    }
    catch (...) {
      fail("open failed");
      return 0;
    }
  }

  size_t Mux::write(uint32_t id, const uint8_t *data, size_t size) {
    if (failed_ || lost_ || size == 0) {
      return 0;
    }
    if (data == nullptr) {
      fail("null write data");
      return 0;
    }

    try {
      auto found = streams_.find(id);
      if (found == streams_.end() || found->second.local_fin) {
        return 0;
      }
      Stream &stream = found->second;
      const size_t available = send_buffer_limit - buffered(stream);
      const size_t taken = std::min(size, available);
      if (taken == 0) {
        return 0;
      }

      if (stream.send_head == stream.send_data.size()) {
        stream.send_data.clear();
        stream.send_head = 0;
      }
      else if (stream.send_head != 0 &&
               (stream.send_data.size() + taken > send_buffer_limit || stream.send_head >= 65536)) {
        std::copy(stream.send_data.begin() + static_cast<std::ptrdiff_t>(stream.send_head),
                  stream.send_data.end(), stream.send_data.begin());
        stream.send_data.resize(buffered(stream));
        stream.send_head = 0;
      }
      stream.send_data.insert(stream.send_data.end(), data, data + taken);
      schedule(id);
      return taken;
    }
    catch (const std::bad_alloc &) {
      fail("out of memory");
      return 0;
    }
    catch (...) {
      fail("write failed");
      return 0;
    }
  }

  void Mux::finish(uint32_t id) {
    if (failed_ || lost_) {
      return;
    }
    try {
      auto found = streams_.find(id);
      if (found == streams_.end() || found->second.local_fin) {
        return;
      }
      found->second.local_fin = true;
      queue_fin_if_drained(id);
      erase_if_finished(id);
    }
    catch (...) {
      fail("finish failed");
    }
  }

  void Mux::reset(uint32_t id, uint32_t code) {
    if (failed_ || lost_) {
      return;
    }
    try {
      auto found = streams_.find(id);
      if (found == streams_.end()) {
        return;
      }

      std::array<uint8_t, 4> payload {
        static_cast<uint8_t>(code & 0xffU),
        static_cast<uint8_t>((code >> 8U) & 0xffU),
        static_cast<uint8_t>((code >> 16U) & 0xffU),
        static_cast<uint8_t>((code >> 24U) & 0xffU),
      };
      erase_stream(id);
      queue_frame(frame_reset, 0, id, payload.data(), payload.size());
    }
    catch (...) {
      fail("reset failed");
    }
  }

  void Mux::consume(uint32_t id, size_t bytes) {
    if (failed_ || lost_ || bytes == 0) {
      return;
    }
    try {
      auto found = streams_.find(id);
      if (found == streams_.end()) {
        return;
      }
      Stream &stream = found->second;
      const size_t used = stream.receive_window - stream.receive_credit - stream.returned_credit;
      stream.returned_credit += static_cast<uint32_t>(std::min(bytes, used));

      // No more data can arrive after the peer's FIN, so credit is pointless.
      if (stream.returned_credit >= credit_batch && !stream.credit_scheduled && !stream.remote_fin) {
        ready_credit_.push_back(id);
        stream.credit_scheduled = true;
      }
    }
    catch (...) {
      fail("consume failed");
    }
  }

  bool Mux::dispatch_open() {
    const uint32_t id = receive_stream_id_;
    if (!valid_new_remote_id(id)) {
      return fail("wrong-parity, reused, or zero stream id");
    }
    if (receive_payload_.size() < 5) {
      return fail("short OPEN payload");
    }

    const uint32_t initial_window = read_u32(receive_payload_.data());
    if (initial_window > maximum_window) {
      return fail("initial window overflow");
    }
    const size_t name_size = receive_payload_[4];
    if (name_size == 0 || receive_payload_.size() < 5 + name_size) {
      return fail("invalid OPEN service name");
    }
    const size_t metadata_size = receive_payload_.size() - 5 - name_size;
    if (metadata_size > 1024) {
      return fail("OPEN metadata too large");
    }
    if (streams_.size() >= maximum_streams) {
      return fail("too many open streams");
    }

    highest_remote_id_ = id;
    const std::string_view service(
      reinterpret_cast<const char *>(receive_payload_.data() + 5), name_size);
    const std::string_view metadata(
      reinterpret_cast<const char *>(receive_payload_.data() + 5 + name_size), metadata_size);

    if (!allowed_service(service)) {
      std::array<uint8_t, 4> payload {1, 0, 0, 0};
      return queue_frame(frame_reject, 0, id, payload.data(), payload.size());
    }

    const bool high_priority = (receive_flags_ & 1U) != 0;
    Stream stream;
    stream.high_priority = high_priority;
    stream.phase = Phase::AwaitAccept;
    stream.send_credit = initial_window;
    stream.receive_credit = default_window;
    stream.receive_window = default_window;
    streams_.emplace(id, std::move(stream));

    bool accepted = false;
    if (callbacks_.on_open) {
      accepted = callbacks_.on_open(id, service, metadata, high_priority);
    }

    auto found = streams_.find(id);
    if (found == streams_.end()) {
      return !failed_;
    }
    if (!accepted) {
      erase_stream(id);
      std::array<uint8_t, 4> payload {1, 0, 0, 0};
      return queue_frame(frame_reject, 0, id, payload.data(), payload.size());
    }

    found->second.phase = Phase::Open;
    std::array<uint8_t, 4> payload {
      static_cast<uint8_t>(default_window & 0xffU),
      static_cast<uint8_t>((default_window >> 8U) & 0xffU),
      static_cast<uint8_t>((default_window >> 16U) & 0xffU),
      static_cast<uint8_t>((default_window >> 24U) & 0xffU),
    };
    if (!queue_frame(frame_accept, 0, id, payload.data(), payload.size())) {
      return false;
    }
    schedule(id);
    return true;
  }

  bool Mux::dispatch_accept() {
    if (receive_payload_.size() != 4) {
      return fail("invalid ACCEPT length");
    }
    const uint32_t id = receive_stream_id_;
    auto found = streams_.find(id);
    if (found == streams_.end()) {
      if (is_closed(id)) {
        return true;
      }
      return fail("ACCEPT for unknown stream");
    }
    if (!found->second.locally_opened || found->second.phase != Phase::AwaitAccept) {
      return fail("unexpected ACCEPT");
    }

    const uint32_t initial_window = read_u32(receive_payload_.data());
    if (initial_window > maximum_window) {
      return fail("initial window overflow");
    }
    found->second.send_credit = initial_window;
    found->second.phase = Phase::Open;
    schedule(id);
    if (callbacks_.on_accepted && streams_.find(id) != streams_.end()) {
      callbacks_.on_accepted(id);
    }
    return true;
  }

  bool Mux::dispatch_reject() {
    if (receive_payload_.size() != 4) {
      return fail("invalid REJECT length");
    }
    const uint32_t id = receive_stream_id_;
    auto found = streams_.find(id);
    if (found == streams_.end()) {
      if (is_closed(id)) {
        return true;
      }
      return fail("REJECT for unknown stream");
    }
    if (!found->second.locally_opened || found->second.phase != Phase::AwaitAccept) {
      return fail("unexpected REJECT");
    }

    const uint32_t code = read_u32(receive_payload_.data());
    erase_stream(id);
    if (callbacks_.on_reset) {
      callbacks_.on_reset(id, code);
    }
    return true;
  }

  bool Mux::dispatch_data() {
    const uint32_t id = receive_stream_id_;
    auto found = streams_.find(id);
    if (found == streams_.end()) {
      if (is_closed(id)) {
        return true;
      }
      return fail("DATA for unknown stream");
    }
    if (found->second.phase != Phase::Open) {
      return fail("DATA before ACCEPT");
    }
    if (found->second.remote_fin) {
      return fail("DATA after FIN");
    }

    const size_t size = receive_payload_.size();
    if (size > found->second.receive_credit) {
      return fail("DATA beyond granted window");
    }
    found->second.receive_credit -= static_cast<uint32_t>(size);
    if (callbacks_.on_data && streams_.find(id) != streams_.end()) {
      callbacks_.on_data(id, receive_payload_.data(), size);
    }
    return true;
  }

  bool Mux::dispatch_window() {
    if (receive_payload_.size() != 4) {
      return fail("invalid WINDOW length");
    }
    const uint32_t id = receive_stream_id_;
    auto found = streams_.find(id);
    if (found == streams_.end()) {
      if (is_closed(id)) {
        return true;
      }
      return fail("WINDOW for unknown stream");
    }
    if (found->second.phase != Phase::Open) {
      return fail("WINDOW before ACCEPT");
    }

    const uint32_t credit = read_u32(receive_payload_.data());
    if (credit == 0) {
      return fail("zero WINDOW credit");
    }
    if (credit > maximum_window - found->second.send_credit) {
      return fail("credit overflow");
    }
    found->second.send_credit += credit;
    schedule(id);
    if (callbacks_.on_writable && streams_.find(id) != streams_.end()) {
      callbacks_.on_writable(id);
    }
    return true;
  }

  bool Mux::dispatch_fin() {
    if (!receive_payload_.empty()) {
      return fail("invalid FIN length");
    }
    const uint32_t id = receive_stream_id_;
    auto found = streams_.find(id);
    if (found == streams_.end()) {
      if (is_closed(id)) {
        return true;
      }
      return fail("FIN for unknown stream");
    }
    if (found->second.remote_fin) {
      return true;
    }

    found->second.remote_fin = true;
    if (callbacks_.on_fin && streams_.find(id) != streams_.end()) {
      callbacks_.on_fin(id);
    }
    erase_if_finished(id);
    return true;
  }

  bool Mux::dispatch_reset() {
    if (receive_payload_.size() != 4) {
      return fail("invalid RESET length");
    }
    const uint32_t id = receive_stream_id_;
    auto found = streams_.find(id);
    if (found == streams_.end()) {
      if (is_closed(id)) {
        return true;
      }
      return fail("RESET for unknown stream");
    }

    const uint32_t code = read_u32(receive_payload_.data());
    erase_stream(id);
    if (callbacks_.on_reset) {
      callbacks_.on_reset(id, code);
    }
    return true;
  }

  bool Mux::dispatch_frame() {
    switch (receive_type_) {
      case frame_open:
        return dispatch_open();
      case frame_accept:
        return dispatch_accept();
      case frame_reject:
        return dispatch_reject();
      case frame_data:
        return dispatch_data();
      case frame_window:
        return dispatch_window();
      case frame_fin:
        return dispatch_fin();
      case frame_reset:
        return dispatch_reset();
      case frame_ping:
        if (receive_stream_id_ != 0 || receive_payload_.size() != 8) {
          return fail("invalid PING");
        }
        return queue_frame(frame_pong, 0, 0, receive_payload_.data(), receive_payload_.size());
      case frame_pong:
        if (receive_stream_id_ != 0 || receive_payload_.size() != 8) {
          return fail("invalid PONG");
        }
        return true;
      default:
        return fail("unknown frame type");
    }
  }

  bool Mux::receive(const uint8_t *data, size_t size) {
    if (failed_ || lost_) {
      return false;
    }
    if (size == 0) {
      return true;
    }
    if (data == nullptr) {
      return fail("null receive data");
    }

    try {
      size_t position = 0;
      while (!failed_) {
        if (receive_header_size_ < header_size) {
          const size_t amount = std::min(header_size - receive_header_size_, size - position);
          if (amount == 0) {
            break;
          }
          std::copy_n(data + position, amount, receive_header_.begin() +
            static_cast<std::ptrdiff_t>(receive_header_size_));
          receive_header_size_ += amount;
          position += amount;
          if (receive_header_size_ < header_size) {
            break;
          }
        }

        if (receive_type_ == 0) {
          receive_type_ = receive_header_[0];
          receive_flags_ = receive_header_[1];
          receive_stream_id_ = read_u32(receive_header_.data() + 4);
          receive_payload_target_ = read_u32(receive_header_.data() + 8);

          if (receive_type_ < frame_open || receive_type_ > frame_pong) {
            return fail("unknown frame type");
          }
          if (read_u16(receive_header_.data() + 2) != 0) {
            return fail("nonzero reserved field");
          }
          if ((receive_type_ == frame_open && (receive_flags_ & 0xfeU) != 0) ||
              (receive_type_ != frame_open && receive_flags_ != 0)) {
            return fail("invalid frame flags");
          }
          const size_t maximum = receive_type_ == frame_data ? maximum_data_payload : maximum_control_payload;
          if (receive_payload_target_ > maximum ||
              (receive_type_ == frame_data && receive_payload_target_ == 0)) {
            return fail("oversize or empty frame payload");
          }
          receive_payload_.clear();
          receive_payload_.resize(receive_payload_target_);
          receive_payload_size_ = 0;
        }

        if (receive_payload_size_ < receive_payload_target_) {
          const size_t amount = std::min(receive_payload_target_ - receive_payload_size_, size - position);
          if (amount == 0) {
            break;
          }
          std::copy_n(data + position, amount, receive_payload_.begin() +
            static_cast<std::ptrdiff_t>(receive_payload_size_));
          receive_payload_size_ += amount;
          position += amount;
          if (receive_payload_size_ < receive_payload_target_) {
            break;
          }
        }

        if (!dispatch_frame()) {
          return false;
        }
        receive_header_size_ = 0;
        receive_type_ = 0;
        receive_flags_ = 0;
        receive_stream_id_ = 0;
        receive_payload_target_ = 0;
        receive_payload_size_ = 0;

        if (position == size) {
          break;
        }
        if (lost_) {
          break;
        }
      }
      return !failed_;
    }
    catch (const std::bad_alloc &) {
      return fail("out of memory");
    }
    catch (...) {
      return fail("receive callback failed");
    }
  }

  size_t Mux::pull(uint8_t *out, size_t capacity) {
    if (failed_ || lost_ || capacity == 0) {
      return 0;
    }
    if (out == nullptr) {
      fail("null output buffer");
      return 0;
    }

    try {
      size_t written = 0;
      while (written < capacity && !failed_ && !lost_) {
        if (!has_pending_) {
          for (auto entry = streams_.begin(); entry != streams_.end();) {
            const uint32_t id = entry->first;
            ++entry;
            if (!queue_fin_if_drained(id)) {
              break;
            }
            erase_if_finished(id);
          }
          if (!controls_.empty()) {
            pending_ = std::move(controls_.front());
            controls_.pop_front();
            has_pending_ = true;
          }
          else if (!prepare_credit_frame() && !prepare_data_frame()) {
            break;
          }
          if (!has_pending_) {
            break;
          }
        }

        const size_t available = pending_.bytes.size() - pending_.offset;
        const size_t amount = std::min(available, capacity - written);
        std::copy_n(pending_.bytes.begin() + static_cast<std::ptrdiff_t>(pending_.offset),
                    amount, out + written);
        pending_.offset += amount;
        written += amount;
        if (pending_.offset == pending_.bytes.size()) {
          pending_.bytes.clear();
          pending_.offset = 0;
          has_pending_ = false;
        }
      }
      return written;
    }
    catch (const std::bad_alloc &) {
      fail("out of memory");
      return 0;
    }
    catch (...) {
      fail("output callback failed");
      return 0;
    }
  }

  bool Mux::has_output() const {
    if (failed_ || lost_) {
      return false;
    }
    if (has_pending_ || !controls_.empty() || !ready_credit_.empty()) {
      return true;
    }

    const auto has_data = [this](const std::deque<uint32_t> &ready) {
      for (const uint32_t id : ready) {
        const auto found = streams_.find(id);
        if (found != streams_.end() && found->second.phase == Phase::Open &&
            found->second.send_credit != 0 && buffered(found->second) != 0) {
          return true;
        }
      }
      return false;
    };
    if (has_data(ready_high_) || has_data(ready_normal_)) {
      return true;
    }
    for (const auto &entry : streams_) {
      if (entry.second.local_fin && !entry.second.fin_queued && buffered(entry.second) == 0) {
        return true;
      }
    }
    return false;
  }

  void Mux::ping(uint64_t cookie) {
    if (failed_ || lost_) {
      return;
    }
    try {
      std::vector<uint8_t> payload;
      payload.reserve(8);
      append_u64(payload, cookie);
      queue_frame(frame_ping, 0, 0, payload.data(), payload.size());
    }
    catch (...) {
      fail("ping failed");
    }
  }

  void Mux::connection_lost() {
    if (lost_) {
      return;
    }
    lost_ = true;
    failed_ = false;
    controls_.clear();
    ready_high_.clear();
    ready_normal_.clear();
    ready_credit_.clear();
    pending_ = Frame {};
    has_pending_ = false;

    while (!streams_.empty()) {
      const auto found = streams_.begin();
      const uint32_t id = found->first;
      streams_.erase(found);
      if (callbacks_.on_reset) {
        try {
          callbacks_.on_reset(id, 0);
        }
        catch (...) {
          error_ = "connection loss callback failed";
        }
      }
    }
  }

  const char *Mux::last_error() const {
    return error_;
  }

}  // namespace productivity
