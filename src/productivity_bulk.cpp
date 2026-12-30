/**
 * @file src/productivity_bulk.cpp
 * @brief Run one upgraded TLS connection without blocking HTTP or stream workers.
 */
#include "productivity_bulk.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>

#include <boost/asio/ip/address_v4.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/write.hpp>
#include <openssl/crypto.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>

#include "logging.h"
#include "nvhttp.h"
#include "productivity_session.h"
#include "productivity_tls.h"

namespace productivity_bulk {
  namespace {
    using namespace std::literals;
    using boost::asio::ip::tcp;
    using productivity::bulk::ByteSource;
    using productivity::bulk::Link;
    using productivity::Mux;
    using productivity::bulk::ServiceIo;

    constexpr auto idle_sleep = 2ms;
    constexpr auto receive_timeout = 45s;  ///< Three missed client pings.

    struct registry_t {
      std::mutex mutex;
      std::vector<std::weak_ptr<Session>> sessions;
    };

    registry_t &registry() {
      static registry_t instance;
      return instance;
    }

    bool insensitive_equal(std::string_view left, std::string_view right) {
      return left.size() == right.size() && std::equal(left.begin(), left.end(), right.begin(), [](char a, char b) {
        return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
      });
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

    bool header_token(std::string_view value, std::string_view wanted) {
      while (!value.empty()) {
        const auto comma = value.find(',');
        if (insensitive_equal(trim(value.substr(0, comma)), wanted)) {
          return true;
        }
        if (comma == std::string_view::npos) {
          break;
        }
        value.remove_prefix(comma + 1);
      }
      return false;
    }

    bool same_token(std::string_view left, std::string_view right) {
      return valid_token(left) && valid_token(right) &&
        CRYPTO_memcmp(left.data(), right.data(), token_hex_size) == 0;
    }

    std::vector<std::shared_ptr<Session>> live_sessions() {
      std::vector<std::shared_ptr<Session>> result;
      auto &entries = registry();
      std::lock_guard lock {entries.mutex};
      auto it = entries.sessions.begin();
      while (it != entries.sessions.end()) {
        if (auto session = it->lock()) {
          result.push_back(std::move(session));
          ++it;
        } else {
          it = entries.sessions.erase(it);
        }
      }
      return result;
    }

    void respond_and_close(std::unique_ptr<nvhttp::SunshineHTTPS> &socket, int status) {
      if (!socket) {
        return;
      }
      auto response = productivity::bulk::buildUpgradeResponse(status);
      if (response.empty()) {
        response = "HTTP/1.1 400 Bad Request\r\nConnection: close\r\nContent-Length: 0\r\n\r\n";
      }
      // A short refusal stays on the blocking SSL stream. Nonblocking SSL stream
      // writes can lose ciphertext when only part of the TCP write completes.
      boost::system::error_code ec;
      socket->lowest_layer().non_blocking(false, ec);
      boost::asio::write(*socket, boost::asio::buffer(response), ec);
      socket->lowest_layer().shutdown(tcp::socket::shutdown_both, ec);
      socket->lowest_layer().close(ec);
      socket.reset();
    }

    /**
     * @brief A local helper socket. Synchronous nonblocking I/O keeps teardown prompt.
     */
    class SocketIo final: public ServiceIo {
    public:
      explicit SocketIo(tcp::socket &&socket):
          socket_(std::move(socket)) {
      }

      /**
       * @brief Connect without waiting. The caller must poll the socket's io_context.
       *
       * A synchronous connect waits for the result even on a nonblocking socket. Windows takes
       * about two seconds to refuse a loopback port, which would stop every other stream.
       */
      static std::shared_ptr<SocketIo> connect(boost::asio::io_context &io, int port) {
        auto result = std::make_shared<SocketIo>(tcp::socket {io});
        result->state_ = State::Connecting;
        result->socket_.async_connect(
          {boost::asio::ip::address_v4::loopback(), static_cast<unsigned short>(port)},
          [weak = std::weak_ptr<SocketIo> {result}](boost::system::error_code ec) {
            const auto self = weak.lock();
            if (!self || self->closed_) {
              return;
            }
            if (!ec) {
              self->socket_.non_blocking(true, ec);
            }
            if (ec) {
              BOOST_LOG(warning) << "Productivity service helper is not reachable: " << ec.message();
            }
            self->state_ = ec ? State::Failed : State::Connected;
          }
        );
        return result;
      }

      Result read(std::uint8_t *out, std::size_t capacity, std::size_t &size) override {
        size = 0;
        if (closed_) {
          return Result::End;
        }
        if (state_ != State::Connected) {
          return state_ == State::Failed ? Result::Error : Result::WouldBlock;
        }
        boost::system::error_code ec;
        size = socket_.read_some(boost::asio::buffer(out, capacity), ec);
        if (!ec) {
          return size == 0 ? Result::End : Result::Ok;
        }
        size = 0;
        // The helper finished sending. Treating this as an error would reset the stream and
        // discard everything that has not left yet.
        if (ec == boost::asio::error::eof) {
          return Result::End;
        }
        return want_local_retry(ec) ? Result::WouldBlock : Result::Error;
      }

      Result write(const std::uint8_t *data, std::size_t size, std::size_t &written) override {
        written = 0;
        if (closed_) {
          return Result::Error;
        }
        if (state_ != State::Connected) {
          return state_ == State::Failed ? Result::Error : Result::WouldBlock;
        }
        boost::system::error_code ec;
        written = socket_.write_some(boost::asio::buffer(data, size), ec);
        if (!ec) {
          return Result::Ok;
        }
        if (want_local_retry(ec)) {
          written = 0;
          return Result::WouldBlock;
        }
        written = 0;
        return Result::Error;
      }

      void closeWrite() override {
        boost::system::error_code ec;
        socket_.shutdown(tcp::socket::shutdown_send, ec);
      }

      void close() override {
        if (closed_) {
          return;
        }
        closed_ = true;
        boost::system::error_code ec;
        socket_.shutdown(tcp::socket::shutdown_both, ec);
        socket_.cancel(ec);
        socket_.close(ec);
      }

    private:
      static bool want_local_retry(const boost::system::error_code &ec) {
        return ec == boost::asio::error::would_block || ec == boost::asio::error::try_again ||
          ec == boost::asio::error::interrupted;
      }

      enum class State { Connecting, Connected, Failed };

      tcp::socket socket_;
      State state_ = State::Connected;
      bool closed_ = false;
    };
  }

  std::string make_token() {
    std::array<unsigned char, token_bytes> random {};
    if (RAND_bytes(random.data(), static_cast<int>(random.size())) != 1) {
      return {};
    }
    static constexpr char digits[] = "0123456789abcdef";
    std::string result(token_hex_size, '0');
    for (std::size_t i = 0; i < random.size(); ++i) {
      result[i * 2] = digits[random[i] >> 4U];
      result[i * 2 + 1] = digits[random[i] & 0x0fU];
    }
    return result;
  }

  bool valid_token(std::string_view token) {
    return token.size() == token_hex_size && std::all_of(token.begin(), token.end(), [](char c) {
      return std::isdigit(static_cast<unsigned char>(c)) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    });
  }

  int validate_upgrade(const UpgradeRequest &request) {
    if (request.path != "/productivity/bulk"sv) {
      return 404;
    }
    if (request.method != "GET"sv || !header_token(request.connection, "upgrade"sv) ||
        !insensitive_equal(trim(request.upgrade), "productivity-bulk/1"sv)) {
      return 400;
    }
    return valid_token(request.token) ? 0 : 403;
  }

  struct Session::impl_t {
    struct QueuedClipboard {
      std::uint64_t serial;
      std::uint32_t format;
      std::uint64_t total;
      std::unique_ptr<ByteSource> source;
    };

    struct Connection {
      Connection(impl_t &owner, std::unique_ptr<nvhttp::SunshineHTTPS> &&socket, std::vector<std::uint8_t> &&prefix):
          owner(owner), socket(std::move(socket)), tls(this->socket->native_handle(), this->socket->next_layer()),
          prefix(std::move(prefix)) {
        productivity::bulk::ClipboardCallbacks clipboard;
        clipboard.make_sink = [&owner](std::uint32_t format, std::uint64_t total) {
          return owner.clipboard ? owner.clipboard->makeBulkSink(format, total) : nullptr;
        };
        clipboard.on_sent = [&owner](std::uint64_t serial) {
          if (owner.clipboard) {
            owner.clipboard->bulkSent(serial);
          }
        };
        clipboard.on_send_aborted = [&owner](std::uint64_t serial, std::uint32_t format,
                                          std::uint64_t total, std::uint32_t reason,
                                          std::unique_ptr<ByteSource> source) {
          if (owner.clipboard) {
            owner.clipboard->bulkAborted(serial, format, total, reason, std::move(source));
          }
        };
        Link::ServiceFactory services = [this, &owner](std::uint32_t id, std::string_view service,
                                              std::string_view, bool) -> std::unique_ptr<ServiceIo> {
          if (service != "mic/1"sv || !owner.services.mic) {
            return {};
          }
          auto io = SocketIo::connect(local_io, owner.services.mic_port);
          sockets[id] = io;
          return std::unique_ptr<ServiceIo>(new SharedServiceIo {std::move(io)});
        };
        link = std::make_unique<Link>(Mux::Role::Host, std::move(clipboard), std::move(services));
      }

      ~Connection() {
        stop();
      }

      void start() {
        running.store(true, std::memory_order_release);
        worker = std::jthread([this]() {
          run();
        });
      }

      void stop() {
        stopping.store(true, std::memory_order_release);
        wake.notify_all();
        if (worker.joinable()) {
          worker.join();
        }
      }

      static void open_listeners(Connection &self) {
        const std::pair<std::string_view, int> wanted[] = {
          {"drive/1"sv, self.owner.services.drive ? self.owner.services.drive_port : 0},
          {"print/1"sv, self.owner.services.print ? self.owner.services.print_port : 0},
        };
        for (const auto &[name, port] : wanted) {
          if (port == 0) {
            continue;
          }
          Listener listener {std::string {name}, tcp::acceptor {self.local_io}};
          boost::system::error_code ec;
          listener.socket.open(tcp::v4(), ec);
#ifndef _WIN32
          // Connections that just closed must not block the port when the client reconnects.
          // Windows allows that by default, and there the option would let programs share a port.
          if (!ec) {
            listener.socket.set_option(tcp::acceptor::reuse_address(true), ec);
          }
#endif
          if (!ec) {
            listener.socket.bind({boost::asio::ip::address_v4::loopback(), static_cast<unsigned short>(port)}, ec);
          }
          if (!ec) {
            listener.socket.listen(tcp::socket::max_listen_connections, ec);
          }
          if (!ec) {
            listener.socket.non_blocking(true, ec);
          }
          if (ec) {
            BOOST_LOG(warning) << "Productivity service " << name << " unavailable on loopback port "
                               << port << ": " << ec.message();
            continue;
          }
          self.listeners.push_back(std::move(listener));
        }
      }

      /** Encrypt and send waiting frames, highest priority first, until the socket is full. */
      bool send_frames(bool &progress) {
        std::array<std::uint8_t, NonblockingTls::record_size> plain;
        for (;;) {
          while (tls.can_write() && link->mux().has_output()) {
            const auto size = link->mux().pull(plain.data(), plain.size());
            if (size == 0) {
              break;
            }
            if (!tls.write(plain.data(), size)) {
              return false;
            }
          }
          bool sent = false;
          if (!tls.flush(sent)) {
            return false;
          }
          progress |= sent;
          if (!sent || !tls.can_write() || !link->mux().has_output() ||
              stopping.load(std::memory_order_acquire)) {
            return true;
          }
        }
      }

      void run() {
        serve();
        finish();
      }

      void serve() {
        if (!tls.start()) {
          return;
        }
        open_listeners(*this);
        std::vector<std::string_view> offered;
        for (const auto &listener : listeners) {
          offered.emplace_back(listener.name == "drive/1"sv ? "drive"sv : "print"sv);
        }
        if (owner.services.mic) {
          offered.emplace_back("mic");
        }
        // Listener binding precedes this response, so the offer is accurate immediately.
        const auto response = productivity::bulk::buildUpgradeResponse(101, offered);
        if (!tls.write(reinterpret_cast<const std::uint8_t *>(response.data()), response.size())) {
          return;
        }
        const auto receive = [this](const std::uint8_t *data, std::size_t size) {
          if (link->mux().receive(data, size)) {
            return true;
          }
          BOOST_LOG(warning) << "Productivity bulk protocol error: " << link->mux().last_error();
          return false;
        };
        if (!prefix.empty() && !receive(prefix.data(), prefix.size())) {
          return;
        }

        while (!stopping.load(std::memory_order_acquire)) {
          bool progress = false;
          if (!tls.read(receive, progress)) {
            return;
          }
          if (std::chrono::steady_clock::now() - tls.last_received() >= receive_timeout) {
            BOOST_LOG(info) << "Productivity bulk connection stopped answering"sv;
            return;
          }

          local_io.restart();
          local_io.poll();
          accept_services();
          poll_services();
          start_clipboard();
          if (!send_frames(progress)) {
            return;
          }

          if (!progress) {
            std::unique_lock lock {wake_mutex};
            wake.wait_for(lock, idle_sleep, [this]() {
              return stopping.load(std::memory_order_acquire) || !pending_clipboard.empty();
            });
          }
        }
      }

      void accept_services() {
        for (auto &listener : listeners) {
          for (int accepted = 0; accepted != 64; ++accepted) {
            tcp::socket socket {local_io};
            boost::system::error_code ec;
            listener.socket.accept(socket, ec);
            if (ec == boost::asio::error::would_block || ec == boost::asio::error::try_again) {
              break;
            }
            if (ec) {
              BOOST_LOG(warning) << "Productivity service " << listener.name << " accept failed: " << ec.message();
              break;
            }
            socket.non_blocking(true, ec);
            if (ec) {
              continue;
            }
            auto io = std::make_shared<SocketIo>(std::move(socket));
            const auto id = link->openService(listener.name, {}, false, std::unique_ptr<ServiceIo>(new SharedServiceIo {io}));
            if (id == 0) {
              continue;
            }
            sockets[id] = std::move(io);
          }
        }
      }

      void poll_services() {
        std::vector<std::uint32_t> closed;
        for (auto &[id, socket] : sockets) {
          if (!socket) {
            continue;
          }
          link->serviceReadable(id);
          link->serviceWritable(id);
          auto *pipe = link->service(id);
          if (!pipe || pipe->closed()) {
            closed.push_back(id);
          }
        }
        // Link callbacks may run above. Erase pipes only after they return.
        for (const auto id : closed) {
          link->removeService(id);
          sockets.erase(id);
        }
      }

      void start_clipboard() {
        std::deque<QueuedClipboard> pending;
        {
          std::lock_guard lock {wake_mutex};
          pending.swap(pending_clipboard);
        }
        while (!pending.empty()) {
          auto item = std::move(pending.front());
          pending.pop_front();
          link->sendClipboard(item.serial, item.format, item.total, std::move(item.source));
        }
      }

      void finish() {
        // Refuse new application writes before resetting streams and draining their callbacks.
        running.store(false, std::memory_order_release);
        stopping.store(true, std::memory_order_release);
        boost::system::error_code ec;
        socket->lowest_layer().shutdown(tcp::socket::shutdown_both, ec);
        socket->lowest_layer().close(ec);
        // A replacement connection must be able to bind these ports at once.
        for (auto &listener : listeners) {
          listener.socket.close(ec);
        }
        for (auto &[id, io] : sockets) {
          io->close();
        }
        link->connectionLost();
        std::lock_guard lock {wake_mutex};
        for (auto &pending : pending_clipboard) {
          if (owner.clipboard) {
            owner.clipboard->bulkAborted(pending.serial, pending.format, pending.total,
                                         productivity::bulk::reset_source_error, std::move(pending.source));
          }
        }
        pending_clipboard.clear();
      }

      struct SharedServiceIo final: ServiceIo {
        explicit SharedServiceIo(std::shared_ptr<SocketIo> io): io(std::move(io)) {}
        Result read(std::uint8_t *out, std::size_t capacity, std::size_t &size) override {
          return io->read(out, capacity, size);
        }
        Result write(const std::uint8_t *data, std::size_t size, std::size_t &written) override {
          return io->write(data, size, written);
        }
        void closeWrite() override { io->closeWrite(); }
        void close() override { io->close(); }
        std::shared_ptr<SocketIo> io;
      };

      struct Listener {
        std::string name;
        tcp::acceptor socket;
      };

      impl_t &owner;
      std::unique_ptr<nvhttp::SunshineHTTPS> socket;
      NonblockingTls tls;
      std::vector<std::uint8_t> prefix;
      boost::asio::io_context local_io;
      std::unique_ptr<Link> link;
      std::vector<Listener> listeners;
      std::map<std::uint32_t, std::shared_ptr<SocketIo>> sockets;
      std::deque<QueuedClipboard> pending_clipboard;
      std::mutex wake_mutex;
      std::condition_variable wake;
      std::atomic<bool> running {false};
      std::atomic<bool> stopping {false};
      std::jthread worker;
    };

    Session &owner;
    std::string token;
    std::string client_cert;
    stream::ClipboardAcl clipboard_acl;
    stream::ProductivityClipboard *clipboard;
    ServiceConfig services;
    std::mutex lifecycle_mutex;  ///< Serializes attach and stop, including joining the worker.
    std::mutex connection_mutex;  ///< Guards the pointer and live flag. Never held while joining.
    std::shared_ptr<Connection> connection;
    bool live = true;

    explicit impl_t(Session &owner): owner(owner) {}

    bool attach(std::unique_ptr<nvhttp::SunshineHTTPS> &&socket, std::vector<std::uint8_t> &&prefix) {
      std::lock_guard lifecycle_lock {lifecycle_mutex};
      std::shared_ptr<Connection> previous;
      {
        std::lock_guard lock {connection_mutex};
        if (!live) {
          return false;
        }
        previous = std::move(connection);
      }
      // A dropped network can leave the old connection looking alive for minutes, so a
      // connection with the same credentials replaces it.
      if (previous) {
        previous->stop();
      }
      auto next = std::make_shared<Connection>(*this, std::move(socket), std::move(prefix));
      next->start();
      std::lock_guard lock {connection_mutex};
      connection = std::move(next);
      return true;
    }

    void stop() {
      // A second caller waits here until the worker has ended. The stream frees the clipboard
      // right after this returns.
      std::lock_guard lifecycle_lock {lifecycle_mutex};
      std::shared_ptr<Connection> current;
      {
        std::lock_guard lock {connection_mutex};
        live = false;
        current = std::move(connection);
      }
      if (current) {
        current->stop();
      }
    }

    bool send(std::uint64_t serial, std::uint32_t format, std::uint64_t total,
              std::unique_ptr<ByteSource> source) {
      std::shared_ptr<Connection> current;
      {
        std::lock_guard lock {connection_mutex};
        current = connection;
      }
      if (!current || !current->running.load(std::memory_order_acquire)) {
        return false;
      }
      {
        std::lock_guard lock {current->wake_mutex};
        if (!current->running.load(std::memory_order_acquire)) {
          return false;
        }
        current->pending_clipboard.push_back({serial, format, total, std::move(source)});
      }
      current->wake.notify_all();
      return true;
    }
  };

  Session::Session(std::string token, std::string client_cert, stream::ClipboardAcl clipboard_acl,
                   stream::ProductivityClipboard *clipboard, ServiceConfig services):
      impl(std::make_unique<impl_t>(*this)) {
    if (!valid_token(token)) {
      throw std::invalid_argument("invalid productivity bulk token");
    }
    impl->token = std::move(token);
    impl->client_cert = std::move(client_cert);
    impl->clipboard_acl = clipboard_acl;
    impl->clipboard = clipboard;
    impl->services = services;
  }

  std::shared_ptr<Session> Session::create(std::string token, std::string client_cert,
                                           stream::ClipboardAcl clipboard_acl,
                                           stream::ProductivityClipboard *clipboard,
                                           ServiceConfig services) {
    auto session = std::shared_ptr<Session>(new Session(std::move(token), std::move(client_cert),
                                                        clipboard_acl, clipboard, services));
    auto &entries = registry();
    std::lock_guard lock {entries.mutex};
    entries.sessions.emplace_back(session);
    return session;
  }

  Session::~Session() {
    stop();
  }

  bool Session::attached() const {
    std::lock_guard lock {impl->connection_mutex};
    return impl->connection && impl->connection->running.load(std::memory_order_acquire);
  }

  bool Session::sendClipboard(std::uint64_t serial, std::uint32_t format, std::uint64_t total,
                              std::unique_ptr<ByteSource> source) {
    return impl->send(serial, format, total, std::move(source));
  }

  void Session::stop() {
    impl->stop();
  }

  void Session::upgrade(std::unique_ptr<nvhttp::SunshineHTTPS> &socket, const UpgradeRequest &request,
                        std::string_view connection_cert, std::vector<std::uint8_t> prefix) {
    if (const auto status = validate_upgrade(request)) {
      respond_and_close(socket, status);
      return;
    }
    for (const auto &session : live_sessions()) {
      if (!same_token(session->impl->token, request.token)) {
        continue;
      }
      if (session->impl->client_cert != connection_cert ||
          !session->impl->attach(std::move(socket), std::move(prefix))) {
        respond_and_close(socket, 403);
      }
      return;
    }
    respond_and_close(socket, 403);
  }

  void Session::close_client(std::string_view client_cert) {
    for (const auto &session : live_sessions()) {
      if (session->impl->client_cert == client_cert) {
        session->stop();
      }
    }
  }

  void Session::close_all() {
    for (const auto &session : live_sessions()) {
      session->stop();
    }
  }
}  // namespace productivity_bulk
