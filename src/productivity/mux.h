#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace productivity {

  class Mux {
  public:
    enum class Role { Client, Host };

    struct Callbacks {
      // Return true to accept. Default (empty) rejects everything.
      std::function<bool(uint32_t id, std::string_view service, std::string_view metadata, bool high_priority)> on_open;
      std::function<void(uint32_t id)> on_accepted;
      std::function<void(uint32_t id, const uint8_t *data, size_t size)> on_data;
      std::function<void(uint32_t id)> on_writable;
      std::function<void(uint32_t id)> on_fin;
      std::function<void(uint32_t id, uint32_t code)> on_reset;
    };

    Mux(Role role, Callbacks callbacks);

    uint32_t open(std::string_view service, std::string_view metadata, bool high_priority);
    size_t write(uint32_t id, const uint8_t *data, size_t size);
    void finish(uint32_t id);
    void reset(uint32_t id, uint32_t code);
    void consume(uint32_t id, size_t bytes);
    bool receive(const uint8_t *data, size_t size);
    size_t pull(uint8_t *out, size_t capacity);
    bool has_output() const;
    void ping(uint64_t cookie);
    void connection_lost();
    const char *last_error() const;

  private:
    enum class Phase { AwaitAccept, Open };

    struct Stream {
      bool locally_opened = false;
      bool high_priority = false;
      Phase phase = Phase::AwaitAccept;
      uint32_t send_credit = 0;
      uint32_t receive_credit = 0;
      uint32_t receive_window = 0;
      uint32_t returned_credit = 0;  // consumed, but not yet granted again
      bool credit_scheduled = false;
      bool local_fin = false;
      bool fin_queued = false;
      bool remote_fin = false;
      bool scheduled = false;
      std::vector<uint8_t> send_data;
      size_t send_head = 0;
    };

    struct Frame {
      std::vector<uint8_t> bytes;
      size_t offset = 0;
    };

    static constexpr uint32_t default_window = 256 * 1024;
    static constexpr uint32_t maximum_window = 1024 * 1024;
    static constexpr size_t send_buffer_limit = 256 * 1024;
    static constexpr size_t maximum_streams = 64;
    // Credit is returned in batches of this size. The sender still holds the
    // rest of the window, so waiting for a full batch cannot stall it.
    static constexpr uint32_t credit_batch = default_window / 4;
    static constexpr size_t maximum_controls = 256;
    // Leaves room to answer the peer when local code opens and resets quickly.
    static constexpr size_t maximum_controls_for_open = 64;
    static constexpr size_t maximum_data_payload = 65536;
    static constexpr size_t maximum_control_payload = 2048;
    static constexpr size_t maximum_scheduled_data = 16 * 1024;
    static constexpr size_t header_size = 12;

    Role role_;
    Callbacks callbacks_;
    std::map<uint32_t, Stream> streams_;
    std::deque<Frame> controls_;
    Frame pending_;
    bool has_pending_ = false;
    std::deque<uint32_t> ready_high_;
    std::deque<uint32_t> ready_normal_;
    std::deque<uint32_t> ready_credit_;
    uint32_t next_id_;
    uint32_t highest_remote_id_ = 0;
    std::array<uint8_t, header_size> receive_header_ {};
    size_t receive_header_size_ = 0;
    std::vector<uint8_t> receive_payload_;
    size_t receive_payload_size_ = 0;
    size_t receive_payload_target_ = 0;
    uint8_t receive_type_ = 0;
    uint8_t receive_flags_ = 0;
    uint32_t receive_stream_id_ = 0;
    bool failed_ = false;
    bool lost_ = false;
    const char *error_ = "";

    bool fail(const char *message);
    bool local_parity(uint32_t id) const;
    bool valid_new_remote_id(uint32_t id) const;
    // True for a stream that existed and is gone. Frames for it may still be in
    // flight, so they are ignored instead of ending the connection.
    bool is_closed(uint32_t id) const;
    void erase_stream(uint32_t id);
    void erase_if_finished(uint32_t id);
    bool queue_frame(uint8_t type, uint8_t flags, uint32_t id, const uint8_t *payload, size_t size);
    void schedule(uint32_t id);
    void unschedule(uint32_t id);
    void notify_writable(uint32_t id);
    bool make_data_frame(uint32_t id);
    bool queue_fin_if_drained(uint32_t id);
    bool prepare_data_frame();
    bool prepare_credit_frame();
    bool dispatch_frame();
    bool dispatch_open();
    bool dispatch_accept();
    bool dispatch_reject();
    bool dispatch_data();
    bool dispatch_window();
    bool dispatch_fin();
    bool dispatch_reset();
    size_t buffered(const Stream &stream) const;

    static uint16_t read_u16(const uint8_t *data);
    static uint32_t read_u32(const uint8_t *data);
    static void append_u16(std::vector<uint8_t> &out, uint16_t value);
    static void append_u32(std::vector<uint8_t> &out, uint32_t value);
    static void append_u64(std::vector<uint8_t> &out, uint64_t value);
    static bool allowed_service(std::string_view service);
  };

}  // namespace productivity
