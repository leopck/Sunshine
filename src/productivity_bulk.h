/**
 * @file src/productivity_bulk.h
 * @brief Per-session TLS transport for productivity clipboard and loopback services.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "productivity/bulk_link.h"

namespace nvhttp {
  class SunshineHTTPS;
}

namespace stream {
  enum class ClipboardAcl;
  class ProductivityClipboard;
}

namespace productivity_bulk {
  inline constexpr std::size_t token_bytes = 32;
  inline constexpr std::size_t token_hex_size = token_bytes * 2;

  /**
   * @brief Generate a new credential for one primary launch or resume.
   * @return Sixty-four lowercase hexadecimal characters, or an empty string on RNG failure.
   */
  std::string make_token();

  /**
   * @brief Check the wire representation without exposing its contents.
   */
  bool valid_token(std::string_view token);

  struct ServiceConfig {
    bool drive = false;
    bool print = false;
    bool mic = false;
    int drive_port = 8090;
    int print_port = 9100;
    int mic_port = 9200;
  };

  struct UpgradeRequest {
    std::string_view method;
    std::string_view path;
    std::string_view connection;
    std::string_view upgrade;
    std::string_view token;
  };

  /**
   * @brief Validate upgrade headers independently of the network transport.
   * @return Zero for a valid bulk upgrade, otherwise the HTTP error status to return.
   */
  int validate_upgrade(const UpgradeRequest &request);

  class Session: public std::enable_shared_from_this<Session> {
  public:
    /**
     * @brief Register a live stream session for one bulk connection.
     *
     * Throws std::invalid_argument for an invalid token. Callers generate the token with
     * make_token(), so production requests fail closed before reaching this API.
     */
    static std::shared_ptr<Session> create(
      std::string token,
      std::string client_cert,
      stream::ClipboardAcl clipboard_acl,
      stream::ProductivityClipboard *clipboard,
      ServiceConfig services
    );
    ~Session();

    Session(const Session &) = delete;
    Session &operator=(const Session &) = delete;

    /** Return true only while an authenticated connection is running. */
    bool attached() const;

    /**
     * @brief Queue one clipboard transfer without blocking the control thread.
     * @return False when no authenticated connection is available. The caller then uses ENet.
     */
    bool sendClipboard(
      std::uint64_t serial,
      std::uint32_t format,
      std::uint64_t total,
      std::unique_ptr<productivity::bulk::ByteSource> source
    );

    /** End the live session and close its transport. Never logs the token. */
    void stop();

    /**
     * @brief Validate and take ownership of an upgraded HTTPS connection.
     *
     * Failure writes an HTTP error and closes the socket. Success writes HTTP 101 from the
     * connection thread, then delivers prefix bytes to the Mux in their original order.
     */
    static void upgrade(
      std::unique_ptr<nvhttp::SunshineHTTPS> &socket,
      const UpgradeRequest &request,
      std::string_view connection_cert,
      std::vector<std::uint8_t> prefix
    );

    /** Close connections whose paired certificate was removed or disabled. */
    static void close_client(std::string_view client_cert);

    /** Close every registered transport during server shutdown. */
    static void close_all();

  private:
    Session(
      std::string token,
      std::string client_cert,
      stream::ClipboardAcl clipboard_acl,
      stream::ProductivityClipboard *clipboard,
      ServiceConfig services
    );

    struct impl_t;
    std::unique_ptr<impl_t> impl;
  };
}  // namespace productivity_bulk
