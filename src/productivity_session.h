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

namespace stream {
  /**
   * @brief Clipboard transfer state and native clipboard ownership for a stream session.
   */
  class ProductivityClipboard {
  public:
    using send_fn_t = std::function<int(const std::string_view &)>;  ///< Enqueue one frame; return zero on success.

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

    /**
     * @brief Start native clipboard capture after the encrypted stream is ready.
     *
     * Only one Windows clipboard owner may run on the host. Other platforms do
     * not start a native capture worker.
     */
    void start();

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

  private:
    struct impl_t;
    std::unique_ptr<impl_t> impl;
  };
}
