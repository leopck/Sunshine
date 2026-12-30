/**
 * @file src/productivity_tls.h
 * @brief Nonblocking TLS records over a TCP socket that already completed its handshake.
 */
#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <vector>

#include <boost/asio/buffer.hpp>
#include <boost/asio/error.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/ssl.h>

namespace productivity_bulk {
  /**
   * @brief Move TLS records between OpenSSL and a nonblocking socket.
   *
   * boost::asio::ssl::stream cannot do this. Its synchronous operations remove ciphertext
   * from the engine before writing it, so a full socket buffer loses the unwritten part and
   * breaks the TLS stream. This class keeps every encrypted byte until the socket takes it.
   *
   * The socket and SSL object must outlive this object. Use it from one thread. After start(),
   * nothing else may read from or write to the stream.
   */
  class NonblockingTls {
  public:
    using socket_t = boost::asio::ip::tcp::socket;

    static constexpr std::size_t record_size = 16 * 1024;
    static constexpr std::size_t buffer_limit = 64 * 1024;

    NonblockingTls(SSL *ssl, socket_t &socket):
        ssl(ssl),
        socket(socket) {
    }

    /**
     * @brief Take over the connection.
     *
     * Ciphertext that the previous owner read but did not decrypt is not recovered. The peer
     * must therefore wait for our first bytes before it sends more.
     */
    bool start() {
      boost::system::error_code ec;
      socket.non_blocking(true, ec);
      if (ec) {
        return false;
      }
      // Microphone packets are small and must not wait for Nagle's algorithm.
      socket.set_option(boost::asio::ip::tcp::no_delay(true), ec);
      auto *incoming = BIO_new(BIO_s_mem());
      auto *outgoing = BIO_new(BIO_s_mem());
      if (!incoming || !outgoing) {
        BIO_free(incoming);
        BIO_free(outgoing);
        return false;
      }
      BIO_set_mem_eof_return(incoming, -1);
      BIO_set_mem_eof_return(outgoing, -1);
      SSL_set_bio(ssl, incoming, outgoing);
      last_received_at = std::chrono::steady_clock::now();
      return true;
    }

    /**
     * @brief Decrypt everything that has arrived.
     * @param consume Called with (data, size) for each record. Return false to stop.
     * @param progress Set to true when bytes arrived.
     * @return False when the connection ended or failed. Data received before that was delivered.
     */
    template<class Consume>
    bool read(Consume &&consume, bool &progress) {
      std::array<std::uint8_t, record_size> bytes;
      bool ended = false;
      // Bounding the undecrypted bytes stops a peer from growing this buffer.
      while (BIO_ctrl_pending(SSL_get_rbio(ssl)) < buffer_limit) {
        boost::system::error_code ec;
        const auto size = socket.read_some(boost::asio::buffer(bytes), ec);
        if (would_block(ec)) {
          break;
        }
        if (ec || size == 0) {
          ended = true;
          break;
        }
        progress = true;
        last_received_at = std::chrono::steady_clock::now();
        if (BIO_write(SSL_get_rbio(ssl), bytes.data(), static_cast<int>(size)) != static_cast<int>(size)) {
          return false;
        }
      }
      for (;;) {
        ERR_clear_error();
        const int size = SSL_read(ssl, bytes.data(), static_cast<int>(bytes.size()));
        if (size > 0) {
          if (!consume(bytes.data(), static_cast<std::size_t>(size))) {
            return false;
          }
          continue;
        }
        return SSL_get_error(ssl, size) == SSL_ERROR_WANT_READ && !ended;
      }
    }

    /**
     * @brief Check whether another record may be encrypted now.
     */
    bool can_write() const {
      return encrypted.size() - encrypted_head < buffer_limit;
    }

    /**
     * @brief Encrypt all bytes. They leave with flush(). Check can_write() first.
     */
    bool write(const std::uint8_t *data, std::size_t size) {
      while (size) {
        ERR_clear_error();
        const int accepted = SSL_write(ssl, data, static_cast<int>(size));
        if (accepted <= 0) {
          return false;
        }
        data += accepted;
        size -= static_cast<std::size_t>(accepted);
      }
      return true;
    }

    /**
     * @brief Send encrypted bytes until the socket is full.
     * @param progress Set to true when bytes left.
     * @return False when the connection failed.
     */
    bool flush(bool &progress) {
      auto *outgoing = SSL_get_wbio(ssl);
      if (const auto pending = BIO_ctrl_pending(outgoing)) {
        if (encrypted_head) {
          encrypted.erase(encrypted.begin(), encrypted.begin() + static_cast<std::ptrdiff_t>(encrypted_head));
          encrypted_head = 0;
        }
        const auto old_size = encrypted.size();
        encrypted.resize(old_size + pending);
        if (BIO_read(outgoing, encrypted.data() + old_size, static_cast<int>(pending)) != static_cast<int>(pending)) {
          return false;
        }
      }
      while (encrypted_head < encrypted.size()) {
        boost::system::error_code ec;
        const auto sent = socket.write_some(
          boost::asio::buffer(encrypted.data() + encrypted_head, encrypted.size() - encrypted_head),
          ec
        );
        if (would_block(ec)) {
          return true;
        }
        if (ec) {
          return false;
        }
        progress = true;
        encrypted_head += sent;
      }
      encrypted.clear();
      encrypted_head = 0;
      return true;
    }

    std::chrono::steady_clock::time_point last_received() const {
      return last_received_at;
    }

  private:
    static bool would_block(const boost::system::error_code &ec) {
      return ec == boost::asio::error::would_block || ec == boost::asio::error::try_again ||
             ec == boost::asio::error::interrupted;
    }

    SSL *ssl;
    socket_t &socket;
    std::vector<std::uint8_t> encrypted;
    std::size_t encrypted_head = 0;
    std::chrono::steady_clock::time_point last_received_at;
  };
}  // namespace productivity_bulk
