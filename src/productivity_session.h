/**
 * @file src/productivity_session.h
 * @brief Clipboard transport for a productivity-enabled stream session.
 */
#pragma once

#include <cstdint>
#include <cstddef>
#include <functional>
#include <memory>
#include <string_view>

namespace productivity {
  namespace bulk {
    class ByteSink;
    class ByteSource;
  }
}

namespace productivity_bulk {
  class Session;
}

namespace stream {
  /**
   * @brief Control-stream V2 message type for native clipboard packets.
   *
   * Uses a private high slot so upstream Sunshine 0x5504 and 0x5505 remain free.
   */
  inline constexpr std::uint16_t CLIPBOARD_CONTROL_TYPE = 0x5580;

  /**
   * @brief Per-client clipboard synchronization policy.
   */
  enum class ClipboardAcl {
    Off,               ///< Clipboard synchronization disabled for this client.
    HostToClientOnly,  ///< Host clipboard changes propagate to the client; client writes are rejected.
    Bidirectional,     ///< Both host-to-client and client-to-host clipboard transfers are permitted.
  };

  /**
   * @brief Resolve the effective clipboard ACL for a client from global settings and ACL rules.
   *
   * Parses comma- or semicolon-separated `Name=mode` rules (trimmed, case-insensitive).
   * Supported modes: `off|none|0`, `readonly|ro|host-to-client`, `full|rw|bidirectional`.
   * Exact `client_name` matches take precedence over a `*` wildcard rule; unmatched clients
   * fall back to `ClipboardAcl::Bidirectional` when `global_enabled` is true.
   */
  ClipboardAcl resolve_clipboard_acl(bool global_enabled,
                                     std::string_view acl_spec,
                                     std::string_view client_name);

  /**
   * @brief Clipboard transfer state and native clipboard ownership for a stream session.
   */
  class ProductivityClipboard {
  public:
    using send_fn_t = std::function<int(const std::string_view &)>;  ///< Enqueue one frame; return zero on success.
    using wake_fn_t = std::function<void()>;  ///< Thread-safe request to run the control loop now.

    /**
     * @brief Cumulative transport counters since construction.
     *
     * Transfers count completed transfers only: the END chunk was sent, or a
     * received transfer was handed to the clipboard manager. Durations are
     * steady-clock microseconds.
     */
    struct Telemetry {
      std::uint64_t transfers_sent = 0;  ///< Outgoing transfers whose END chunk was sent.
      std::uint64_t transfers_received = 0;  ///< Incoming transfers handed to the clipboard manager.
      std::uint64_t in_memory_sent = 0;  ///< Sent transfers read from RAM.
      std::uint64_t in_memory_received = 0;  ///< Received transfers reassembled in RAM.
      std::uint64_t disk_sent = 0;  ///< Sent transfers read from a file descriptor.
      std::uint64_t disk_received = 0;  ///< Received transfers reassembled in a temporary file.
      std::uint64_t pump_passes = 0;  ///< pump() calls that found a queued transfer; idle calls do not count.
      std::uint64_t chunks_sent = 0;  ///< Data chunks sent, including empty START|END chunks.
      std::uint64_t flight_window_stalls = 0;  ///< pump() passes stopped by a full flight window.
      std::uint64_t last_enqueue_to_first_send_us = 0;  ///< Queue wait of the last transfer that started sending.
      std::uint64_t last_transfer_us = 0;  ///< First chunk to END chunk of the last completed transfer, either direction.
    };

    static constexpr std::size_t MAX_ENVELOPED_FRAME_BYTES = 4 + 28 + 16 * 1024;  ///< Largest cleartext V2 packet, including headers.

    /**
     * @brief Construct a stopped clipboard transport.
     */
    ProductivityClipboard();

    /**
     * @brief Destroy the transport, close queued descriptors, and join the native clipboard worker.
     */
    ~ProductivityClipboard();

    ProductivityClipboard(const ProductivityClipboard &) = delete;
    ProductivityClipboard &operator=(const ProductivityClipboard &) = delete;

    /** Use this connection for new transfers; an empty pointer restores ENet fallback. */
    void attachBulk(std::weak_ptr<productivity_bulk::Session> session);

    /** Create staging for one authenticated incoming bulk clipboard transfer. */
    std::unique_ptr<productivity::bulk::ByteSink> makeBulkSink(std::uint32_t format, std::uint64_t total);

    /** Complete or return an outgoing bulk transfer to the common queue. */
    void bulkSent(std::uint64_t serial);
    void bulkAborted(std::uint64_t serial, std::uint32_t format, std::uint64_t total,
                     std::uint32_t reason, std::unique_ptr<productivity::bulk::ByteSource> source);

    /**
     * @brief Start native clipboard capture after the encrypted stream is ready.
     *
     * Only one Windows clipboard owner may run on the host. Other platforms do
     * not start a native capture worker.
     *
     * @param wake Optional callback run on the clipboard worker after a new
     *             outbound transfer is queued, so the control loop can send it
     *             without waiting for its idle timeout. It must stay callable
     *             until this object is destroyed.
     * @param acl Per-client clipboard policy; `ClipboardAcl::Off` leaves the manager stopped.
     * @param allow_extended_formats Whether extended clipboard snapshot formats may be sent.
     * @return True when the clipboard worker started, otherwise false.
     */
    bool start(wake_fn_t wake = {},
               ClipboardAcl acl = ClipboardAcl::Bidirectional,
               bool allow_extended_formats = true);

    /**
     * @brief Stop producing new outbound frames without joining the native worker.
     */
    void stop();

    /**
     * @brief Check whether the outbound queue can make progress.
     * @return True when a pending transfer can send its next frame, otherwise false.
     */
    bool hasPendingOutput();

    /**
     * @brief Send a bounded amount of queued clipboard data.
     * @param send Callback that writes cleartext V2 frames on the session's encrypted control thread.
     */
    void pump(const send_fn_t &send);

    /**
     * @brief Consume one clipboard payload from the decrypted control stream.
     * @param payload Clipboard payload excluding the four-byte V2 control header.
     * @param send Callback that writes replies on the same serialized encrypted control thread.
     */
    void handlePacket(const std::string_view &payload, const send_fn_t &send);

    /**
     * @brief Copy the transport counters. Thread-safe.
     * @return Counters accumulated since construction.
     */
    Telemetry telemetry() const;

  private:
    struct impl_t;
    std::unique_ptr<impl_t> impl;
  };
}
