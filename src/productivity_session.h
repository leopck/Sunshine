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
  class ProductivityClipboard {
  public:
    using send_fn_t = std::function<int(const std::string_view &)>;
    // V2 control header plus protocol header and maximum clipboard chunk.
    static constexpr std::size_t MAX_ENVELOPED_FRAME_BYTES = 4 + 28 + 16 * 1024;

    ProductivityClipboard();
    ~ProductivityClipboard();

    ProductivityClipboard(const ProductivityClipboard &) = delete;
    ProductivityClipboard &operator=(const ProductivityClipboard &) = delete;

    void start();
    void stop();
    bool hasPendingOutput();
    void pump(const send_fn_t &send);
    void handlePacket(const std::string_view &payload, const send_fn_t &send);

  private:
    struct impl_t;
    std::unique_ptr<impl_t> impl;
  };
}
