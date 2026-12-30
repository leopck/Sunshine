/**
 * @file tests/unit/test_productivity_bulk.cpp
 * @brief Exercise productivity upgrades over the production HTTPS listener.
 */
#include "../tests_common.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <future>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <utility>

#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/read.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/asio/write.hpp>

#include <src/crypto.h>
#include <src/nvhttp.h>
#include <src/productivity_bulk.h>
#include <src/productivity_session.h>
#include <src/productivity_tls.h>
#include <src/utility.h>
#include <src/uuid.h>

bool copy_on_test_host(std::vector<std::uint8_t> bytes);  // tests/unit/test_productivity_session.cpp

namespace {
  using namespace std::chrono_literals;
  using boost::asio::ip::tcp;
  namespace fs = std::filesystem;
  namespace ssl = boost::asio::ssl;
  using productivity::Mux;

  std::array<std::uint8_t, 20> ping_frame(std::uint64_t cookie) {
    std::array<std::uint8_t, 20> frame {};
    frame[0] = 8;
    frame[8] = 8;
    for (unsigned i = 0; i < 8; ++i) {
      frame[12 + i] = static_cast<std::uint8_t>(cookie >> (i * 8));
    }
    return frame;
  }

  std::string canonical_cert(std::string_view pem) {
    auto cert = crypto::x509(pem);
    return cert ? crypto::pem(cert) : std::string {};
  }

  int reserve_port(tcp::acceptor &acceptor) {
    acceptor.open(tcp::v4());
    acceptor.bind({boost::asio::ip::address_v4::loopback(), 0});
    return acceptor.local_endpoint().port();
  }

  int unused_port(boost::asio::io_context &io) {
    tcp::acceptor acceptor {io};
    const auto port = reserve_port(acceptor);
    acceptor.close();
    return port;
  }

  class VectorSource final: public productivity::bulk::ByteSource {
  public:
    explicit VectorSource(std::vector<std::uint8_t> bytes): bytes(std::move(bytes)) {}

    Result read(std::uint8_t *out, std::size_t capacity, std::size_t &size) override {
      if (offset == bytes.size()) {
        size = 0;
        return Result::End;
      }
      size = std::min(capacity, bytes.size() - offset);
      std::memcpy(out, bytes.data() + offset, size);
      offset += size;
      return Result::Data;
    }

  private:
    std::vector<std::uint8_t> bytes;
    std::size_t offset = 0;
  };

  struct ClientProtocol {
    ClientProtocol(): mux(Mux::Role::Client, callbacks()) {
      reset_cookie = 0;
    }

    Mux::Callbacks callbacks() {
      Mux::Callbacks result;
      result.on_open = [this](std::uint32_t, std::string_view service, std::string_view, bool) {
        if (service != "clipboard/1" && service != "drive/1" && service != "print/1") {
          return false;
        }
        return true;
      };
      result.on_data = [this](std::uint32_t id, const std::uint8_t *data, std::size_t size) {
        received[id].insert(received[id].end(), data, data + size);
        mux.consume(id, size);
      };
      result.on_fin = [this](std::uint32_t id) {
        finished.insert(id);
        if ((id & 1U) == 0U) {
          if (!answer.empty()) {
            mux.write(id, answer.data(), answer.size());
          }
          mux.finish(id);
        }
      };
      result.on_reset = [this](std::uint32_t id, std::uint32_t code) {
        rejected[id] = code;
      };
      result.on_accepted = [this](std::uint32_t id) {
        write_more(id);
      };
      result.on_writable = [this](std::uint32_t id) {
        write_more(id);
      };
      return result;
    }

    void write_more(std::uint32_t id) {
      const auto found = outgoing.find(id);
      if (found == outgoing.end()) {
        return;
      }
      auto &[bytes, offset, finish] = found->second;
      while (offset < bytes.size()) {
        const auto wrote = mux.write(id, bytes.data() + offset, bytes.size() - offset);
        if (!wrote) {
          return;
        }
        offset += wrote;
      }
      if (finish) {
        finish = false;
        mux.finish(id);
      }
    }

    std::uint32_t openMic(std::vector<std::uint8_t> bytes) {
      const auto id = mux.open("mic/1", {}, true);
      outgoing[id] = {std::move(bytes), 0, false};
      return id;
    }

    std::uint32_t send(std::vector<std::uint8_t> bytes) {
      const auto metadata = productivity::bulk::encodeClipboardMetadata(1, bytes.size());
      const auto id = mux.open(
        "clipboard/1",
        std::string_view {reinterpret_cast<const char *>(metadata.data()), metadata.size()},
        false
      );
      outgoing[id] = {std::move(bytes), 0, true};
      return id;
    }

    struct Outgoing {
      std::vector<std::uint8_t> bytes;
      std::size_t offset = 0;
      bool finish = false;
    };

    Mux mux;
    std::map<std::uint32_t, std::vector<std::uint8_t>> received;
    std::map<std::uint32_t, Outgoing> outgoing;
    std::map<std::uint32_t, std::uint32_t> rejected;
    std::set<std::uint32_t> finished;
    std::vector<std::uint8_t> answer;  ///< Sent back before finishing a stream opened by the host.
    std::uint64_t reset_cookie;
  };

  class TlsClient {
  public:
    TlsClient(unsigned short port, const std::filesystem::path &cert, const std::filesystem::path &key,
              int receive_buffer = 0):
        context(ssl::context::tls_client), socket(io, context),
        tls(socket.native_handle(), socket.next_layer()) {
      context.use_certificate_chain_file(cert.string());
      context.use_private_key_file(key.string(), ssl::context::pem);
      context.set_default_verify_paths();
      context.set_verify_mode(ssl::verify_none);
      if (SSL_use_certificate_chain_file(socket.native_handle(), cert.string().c_str()) != 1 ||
          SSL_use_PrivateKey_file(socket.native_handle(), key.string().c_str(), SSL_FILETYPE_PEM) != 1) {
        throw std::runtime_error("failed to load paired test credentials into SSL");
      }
      socket.lowest_layer().open(tcp::v4());
      if (receive_buffer) {
        socket.lowest_layer().set_option(boost::asio::socket_base::receive_buffer_size(receive_buffer));
      }
      socket.lowest_layer().connect({boost::asio::ip::address_v4::loopback(), port});
      SSL_set_connect_state(socket.native_handle());
      if (!tls.start()) {
        throw std::runtime_error("TLS client did not start");
      }
      run_until([this]() { return SSL_is_init_finished(socket.native_handle()) == 1; });
    }

    /** Exchange records until done() is true. Plain bytes collect in response. */
    template<class Done>
    void run_until(Done &&done) {
      const auto deadline = std::chrono::steady_clock::now() + 5s;
      for (;;) {
        bool progress = false;
        const bool open = tls.read([this](const std::uint8_t *data, std::size_t size) {
          response.append(reinterpret_cast<const char *>(data), size);
          return true;
        }, progress);
        const bool sent = tls.flush(progress);
        if (done()) {
          return;
        }
        if (!open || !sent) {
          throw std::runtime_error("bulk TLS peer closed");
        }
        if (std::chrono::steady_clock::now() > deadline) {
          throw std::runtime_error("bulk TLS peer did not answer");
        }
        if (!progress) {
          std::this_thread::sleep_for(1ms);
        }
      }
    }

    ~TlsClient() {
      close();
    }

    void close() {
      if (!socket.lowest_layer().is_open()) {
        return;
      }
      boost::system::error_code ec;
      socket.lowest_layer().shutdown(tcp::socket::shutdown_both, ec);
      socket.lowest_layer().close(ec);
    }

    std::string request(std::string_view path, std::string_view token,
                        const std::vector<std::uint8_t> &prefix = {}, std::size_t trailing = 0) {
      std::string wire = std::format(
        "GET {} HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: Upgrade\r\n"
        "Upgrade: productivity-bulk/1\r\nX-Productivity-Token: {}\r\n\r\n",
        path, token
      );
      wire.append(reinterpret_cast<const char *>(prefix.data()), prefix.size());
      response.clear();
      if (!tls.write(reinterpret_cast<const std::uint8_t *>(wire.data()), wire.size())) {
        throw std::runtime_error("test request was not encrypted");
      }
      std::size_t header_end = 0;
      run_until([&]() {
        const auto end = response.find("\r\n\r\n");
        header_end = end + 4;
        return end != std::string::npos && response.size() >= header_end + trailing;
      });
      return response.substr(0, header_end);
    }

    std::vector<std::uint8_t> after_header() const {
      const auto end = response.find("\r\n\r\n");
      if (end == std::string::npos) {
        return {};
      }
      const auto begin = end + 4;
      return {response.begin() + static_cast<std::ptrdiff_t>(begin), response.end()};
    }

    /** Exchange mux frames once. Returns false when nothing moved. */
    bool poll(ClientProtocol &protocol) {
      const auto receive = [&protocol](const std::uint8_t *data, std::size_t size) {
        if (!protocol.mux.receive(data, size)) {
          throw std::runtime_error(protocol.mux.last_error());
        }
        return true;
      };
      // Frames can arrive together with the 101 response.
      const auto early = after_header();
      response.clear();
      if (!early.empty()) {
        receive(early.data(), early.size());
      }
      bool progress = false;
      if (!tls.read(receive, progress)) {
        throw std::runtime_error("bulk TLS peer closed");
      }
      std::array<std::uint8_t, 16 * 1024> output {};
      while (tls.can_write() && protocol.mux.has_output()) {
        const auto size = protocol.mux.pull(output.data(), output.size());
        if (size == 0) {
          break;
        }
        if (!tls.write(output.data(), size)) {
          throw std::runtime_error("test TLS write failed");
        }
      }
      if (!tls.flush(progress)) {
        throw std::runtime_error("bulk TLS peer closed");
      }
      return progress;
    }

    boost::asio::io_context io;
    ssl::context context;
    ssl::stream<tcp::socket> socket;
    productivity_bulk::NonblockingTls tls;
    std::string response;
  };

  class BulkHttpsTest: public BaseTest {
  protected:
    void SetUp() override {
      BaseTest::SetUp();
      const auto server_creds = crypto::gen_creds("bulk HTTPS test", 2048);
      const auto prefix = "bulk-" + uuid_util::uuid_t::generate().string();
      server_cert = fs::path {SUNSHINE_TEST_BIN_DIR} / (prefix + "-cert.pem");
      server_key = fs::path {SUNSHINE_TEST_BIN_DIR} / (prefix + "-key.pem");
      std::ofstream {server_cert} << server_creds.x509;
      std::ofstream {server_key} << server_creds.pkey;
      write_credentials(primary, "primary");
      write_credentials(secondary, "secondary");
      primary_cert = canonical_cert(primary.creds.x509);
      primary_uuid = nvhttp::test_support::add_client("bulk-primary", primary.creds.x509, true);
      ASSERT_FALSE(primary_uuid.empty());
      ASSERT_FALSE(nvhttp::test_support::add_client("bulk-secondary", secondary.creds.x509, true).empty());
      server = nvhttp::test_support::make_https_server(server_cert.string(), server_key.string(), scope, true);
      server->io_service = std::make_shared<boost::asio::io_context>();
      server->config.address = "127.0.0.1";
      server->config.port = 0;
      server->start([this](unsigned short assigned) { port = assigned; });
      server->io_service->poll();
      ASSERT_NE(port, 0);
      runner = std::jthread([this]() { server->io_service->run(); });
    }

    void TearDown() override {
      productivity_bulk::Session::close_all();
      if (server) {
        server->io_service->stop();
        if (runner.joinable()) {
          runner.join();
        }
        server->stop();
        server->io_service->restart();
        server->io_service->poll();
        server.reset();
      }
      nvhttp::test_support::reset_client_state();
      for (const auto *path : {&server_cert, &server_key, &primary.cert, &primary.key, &secondary.cert, &secondary.key}) {
        std::error_code ec;
        fs::remove(*path, ec);
      }
      BaseTest::TearDown();
    }

    struct Credentials {
      crypto::creds_t creds;
      fs::path cert;
      fs::path key;
    };

    void write_credentials(Credentials &output, std::string_view name) {
      output.creds = crypto::gen_creds(std::string {name}, 2048);
      const auto prefix = "bulk-client-" + uuid_util::uuid_t::generate().string();
      output.cert = fs::path {SUNSHINE_TEST_BIN_DIR} / (prefix + "-cert.pem");
      output.key = fs::path {SUNSHINE_TEST_BIN_DIR} / (prefix + "-key.pem");
      std::ofstream {output.cert} << output.creds.x509;
      std::ofstream {output.key} << output.creds.pkey;
    }

    std::unique_ptr<TlsClient> connect(const Credentials &from, int receive_buffer = 0) {
      return std::make_unique<TlsClient>(port, from.cert, from.key, receive_buffer);
    }

    static std::vector<std::uint8_t> pattern(std::size_t size, std::uint32_t seed) {
      std::vector<std::uint8_t> bytes(size);
      for (auto &byte : bytes) {
        seed = seed * 1664525U + 1013904223U;
        byte = static_cast<std::uint8_t>(seed >> 24U);
      }
      return bytes;
    }

    std::shared_ptr<productivity_bulk::Session> live_session(
      stream::ProductivityClipboard *clipboard = nullptr,
      stream::ClipboardAcl acl = stream::ClipboardAcl::Bidirectional,
      productivity_bulk::ServiceConfig services = {}
    ) {
      return productivity_bulk::Session::create(productivity_bulk::make_token(), primary_cert,
                                                acl, clipboard, services);
    }

    static int status(std::string_view response) {
      const auto space = response.find(' ');
      return std::stoi(std::string {response.substr(space + 1, 3)});
    }

    static std::vector<std::string> offered(std::string_view response) {
      constexpr std::string_view name = "\r\nX-Productivity-Services: ";
      const auto begin = response.find(name);
      if (begin == std::string_view::npos) {
        return {};
      }
      const auto value = begin + name.size();
      return productivity::bulk::parseServicesHeader(response.substr(value, response.find("\r\n", value) - value));
    }

    bool wait_detached(const std::shared_ptr<productivity_bulk::Session> &session,
                       std::chrono::milliseconds timeout = 2s) {
      const auto deadline = std::chrono::steady_clock::now() + timeout;
      while (std::chrono::steady_clock::now() < deadline) {
        if (!session->attached()) {
          return true;
        }
        std::this_thread::sleep_for(2ms);
      }
      return !session->attached();
    }

    void pump_until(TlsClient &client, ClientProtocol &protocol,
                    const std::function<bool()> &done, std::chrono::milliseconds timeout = 5s) {
      const auto deadline = std::chrono::steady_clock::now() + timeout;
      while (std::chrono::steady_clock::now() < deadline) {
        const bool progress = client.poll(protocol);
        if (done()) {
          return;
        }
        if (!progress) {
          std::this_thread::sleep_for(1ms);
        }
      }
      FAIL() << "Timed out waiting for bulk protocol data";
    }

    std::unique_ptr<SimpleWeb::ServerBase<nvhttp::SunshineHTTPS>> server;
    std::shared_ptr<SimpleWeb::ScopeRunner> scope;
    std::jthread runner;
    unsigned short port = 0;
    fs::path server_cert;
    fs::path server_key;
    Credentials primary;
    Credentials secondary;
    std::string primary_cert;
    std::string primary_uuid;
  };

  TEST(ProductivityBulkTokenTest, RandomLowercaseCredentialsAndHeaderValidation) {
    std::set<std::string> tokens;
    for (int i = 0; i < 32; ++i) {
      auto token = productivity_bulk::make_token();
      ASSERT_TRUE(productivity_bulk::valid_token(token));
      EXPECT_EQ(token.size(), 64U);
      tokens.insert(std::move(token));
    }
    EXPECT_EQ(tokens.size(), 32U);
    EXPECT_FALSE(productivity_bulk::valid_token(std::string(64, 'g')));
    const std::string all_a(64, 'a');
    const auto valid = productivity_bulk::UpgradeRequest {
      "GET", "/productivity/bulk", "keep-alive, Upgrade", "Productivity-Bulk/1", all_a
    };
    EXPECT_EQ(productivity_bulk::validate_upgrade(valid), 0);
    EXPECT_EQ(productivity_bulk::validate_upgrade({"GET", "/other", "Upgrade", "productivity-bulk/1", std::string(64, 'a')}), 404);
    EXPECT_EQ(productivity_bulk::validate_upgrade({"GET", "/productivity/bulk", "Upgrade", "productivity-bulk/1", "bad"}), 403);
  }

  TEST_F(BulkHttpsTest, ReattachAfterAbruptLossAndReplacement) {
    // The same valid token frames the initial Mux packet and every later retry.
    const auto token = productivity_bulk::make_token();
    auto session = productivity_bulk::Session::create(token, primary_cert,
      stream::ClipboardAcl::Bidirectional, nullptr, {});
    auto first = connect(primary);
    const auto ping = ping_frame(0x0102030405060708ULL);
    auto response = first->request("/productivity/bulk", token, {ping.begin(), ping.end()}, ping.size());
    ASSERT_EQ(status(response), 101);
    EXPECT_TRUE(offered(response).empty());
    EXPECT_TRUE(session->attached());
    const auto buffered = first->after_header();
    ASSERT_EQ(buffered.size(), ping.size());
    EXPECT_EQ(buffered[0], 9);
    EXPECT_TRUE(std::equal(ping.begin() + 12, ping.end(), buffered.begin() + 12));

    // The first connection still looks alive, as it does after a network drop.
    auto second = connect(primary);
    response = second->request("/productivity/bulk", token);
    EXPECT_EQ(status(response), 101);
    EXPECT_TRUE(session->attached());
    ClientProtocol unused;
    EXPECT_THROW(pump_until(*first, unused, [] { return false; }), std::runtime_error);

    second->close();
    ASSERT_TRUE(wait_detached(session));
    auto replacement = connect(primary);
    response = replacement->request("/productivity/bulk", token);
    EXPECT_EQ(status(response), 101);
    EXPECT_TRUE(session->attached());
  }

  TEST_F(BulkHttpsTest, RejectsBadMissingExpiredAndOtherClientCredentials) {
    const auto token = productivity_bulk::make_token();
    auto session = productivity_bulk::Session::create(token, primary_cert,
      stream::ClipboardAcl::Bidirectional, nullptr, {});
    auto client = connect(primary);
    EXPECT_EQ(status(client->request("/productivity/bulk", "not-a-token")), 403);
    client = connect(primary);
    EXPECT_EQ(status(client->request("/productivity/bulk", "")), 403);
    client = connect(primary);
    EXPECT_EQ(status(client->request("/productivity/bulk", productivity_bulk::make_token())), 403);
    auto other = connect(secondary);
    EXPECT_EQ(status(other->request("/productivity/bulk", token)), 403);

    client = connect(primary);
    ASSERT_EQ(status(client->request("/productivity/bulk", token)), 101);
    session->stop();
    ASSERT_FALSE(session->attached());
    client = connect(primary);
    EXPECT_EQ(status(client->request("/productivity/bulk", token)), 403);
  }

  TEST_F(BulkHttpsTest, ForeignUpgradePathReturns404WithoutChangingNormalRoutes) {
    auto session = live_session();
    auto client = connect(primary);
    EXPECT_EQ(status(client->request("/serverinfo", productivity_bulk::make_token())), 404);
  }

  TEST_F(BulkHttpsTest, DisabledClientClosesItsConnectionAndCannotReattach) {
    const auto token = productivity_bulk::make_token();
    auto session = productivity_bulk::Session::create(token, primary_cert,
      stream::ClipboardAcl::Bidirectional, nullptr, {});
    auto client = connect(primary);
    ASSERT_EQ(status(client->request("/productivity/bulk", token)), 101);
    ASSERT_TRUE(nvhttp::set_client_enabled(primary_uuid, false));
    ASSERT_TRUE(wait_detached(session));
    client = connect(primary);
    // Authorization rejects a disabled certificate before the upgrade hook runs.
    EXPECT_NE(status(client->request("/productivity/bulk", token)), 101);
  }

  TEST_F(BulkHttpsTest, SessionStopDoesNotWaitForAReadingPeer) {
    const auto token = productivity_bulk::make_token();
    auto session = productivity_bulk::Session::create(token, primary_cert,
      stream::ClipboardAcl::Bidirectional, nullptr, {});
    auto client = connect(primary);
    ASSERT_EQ(status(client->request("/productivity/bulk", token)), 101);
    ClientProtocol protocol;
    std::vector<std::uint8_t> payload(8 * 1024 * 1024, 0xa5);
    ASSERT_TRUE(session->sendClipboard(7, 1, payload.size(), std::make_unique<VectorSource>(payload)));
    pump_until(*client, protocol, [&] {
      return std::any_of(protocol.received.begin(), protocol.received.end(), [](const auto &entry) {
        return !entry.second.empty();
      });
    });
    // Leave an unfinished transfer unread by the peer. Stop must wake the nonblocking worker.
    const auto before = std::chrono::steady_clock::now();
    session->stop();
    EXPECT_LT(std::chrono::steady_clock::now() - before, 1s);
    EXPECT_FALSE(session->attached());
  }

  TEST_F(BulkHttpsTest, BusyDrivePortDoesNotDisablePrintListener) {
    boost::asio::io_context io;
    tcp::acceptor busy {io};
    productivity_bulk::ServiceConfig config;
    config.drive = true;
    config.drive_port = reserve_port(busy);
    config.print = true;
    config.print_port = unused_port(io);
    const auto token = productivity_bulk::make_token();
    auto session = productivity_bulk::Session::create(token, primary_cert,
      stream::ClipboardAcl::Bidirectional, nullptr, config);
    auto client = connect(primary);
    const auto response = client->request("/productivity/bulk", token);
    ASSERT_EQ(status(response), 101) << response;
    EXPECT_EQ(offered(response), std::vector<std::string> {"print"}) << response;
    tcp::socket print {io};
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    boost::system::error_code ec;
    do {
      print.close(ec);
      print.connect({boost::asio::ip::address_v4::loopback(), static_cast<unsigned short>(config.print_port)}, ec);
      if (ec == boost::asio::error::connection_refused) {
        std::this_thread::sleep_for(2ms);
      }
    } while (ec == boost::asio::error::connection_refused && std::chrono::steady_clock::now() < deadline);
    EXPECT_FALSE(ec) << ec.message();
  }

  TEST_F(BulkHttpsTest, LargeDriveCopyDoesNotDelayHighPriorityMic) {
    struct EchoServer {
      boost::asio::io_context io;
      tcp::acceptor listener {io};
      tcp::socket socket {io};
      std::atomic<bool> stopping {false};
      std::jthread thread;

      EchoServer() {
        port = reserve_port(listener);
        listener.listen(1);
        thread = std::jthread([this]() {
          std::array<std::uint8_t, 1024> bytes {};
          boost::system::error_code ec;
          listener.accept(socket, ec);
          while (!stopping && !ec) {
            const auto read = socket.read_some(boost::asio::buffer(bytes), ec);
            if (ec) {
              break;
            }
            boost::asio::write(socket, boost::asio::buffer(bytes, read), ec);
          }
        });
      }
      ~EchoServer() {
        stopping = true;
        boost::system::error_code ec;
        socket.close(ec);
        listener.close(ec);
      }
      int port = 0;
    } echo;

    boost::asio::io_context io;
    productivity_bulk::ServiceConfig config;
    config.drive = true;
    config.drive_port = unused_port(io);
    config.mic = true;
    config.mic_port = echo.port;
    const auto token = productivity_bulk::make_token();
    auto session = productivity_bulk::Session::create(token, primary_cert,
      stream::ClipboardAcl::Bidirectional, nullptr, config);
    auto client = connect(primary);
    const auto response = client->request("/productivity/bulk", token);
    ASSERT_EQ(status(response), 101);
    const std::vector<std::string> expected_services {"drive", "mic"};
    EXPECT_EQ(offered(response), expected_services) << response;
    ClientProtocol protocol;
    const auto mic_id = protocol.openMic({'f', 'i', 'r', 's', 't'});

    std::vector<std::uint8_t> payload(20 * 1024 * 1024);
    for (std::size_t i = 0; i < payload.size(); ++i) {
      payload[i] = static_cast<std::uint8_t>(i * 31U);
    }
    std::jthread drive_writer([&]() {
      tcp::socket drive {io};
      const auto deadline = std::chrono::steady_clock::now() + 2s;
      boost::system::error_code ec;
      do {
        drive.connect({boost::asio::ip::address_v4::loopback(),
                       static_cast<unsigned short>(config.drive_port)}, ec);
        if (ec == boost::asio::error::connection_refused) {
          std::this_thread::sleep_for(2ms);
        }
      } while (ec == boost::asio::error::connection_refused && std::chrono::steady_clock::now() < deadline);
      if (ec) {
        return;
      }
      drive.non_blocking(true, ec);
      std::size_t sent = 0;
      const auto write_deadline = std::chrono::steady_clock::now() + 90s;
      while (sent < payload.size() && std::chrono::steady_clock::now() < write_deadline) {
        const auto amount = drive.write_some(boost::asio::buffer(payload.data() + sent, payload.size() - sent), ec);
        if (!ec) {
          sent += amount;
        } else if (ec == boost::asio::error::would_block || ec == boost::asio::error::try_again) {
          ec.clear();
          std::this_thread::sleep_for(2ms);
        } else {
          return;
        }
      }
      drive.shutdown(tcp::socket::shutdown_send, ec);
    });

    std::uint32_t drive_id = 0;
    pump_until(*client, protocol, [&] {
      for (const auto &[id, bytes] : protocol.received) {
        if ((id & 1U) == 0U && bytes.size() >= 4 * 1024 * 1024) {
          drive_id = id;
          return true;
        }
      }
      return false;
    }, 10s);
    ASSERT_NE(drive_id, 0U);
    ASSERT_EQ(protocol.received[mic_id], std::vector<std::uint8_t>({'f', 'i', 'r', 's', 't'}));
    const auto second = std::chrono::steady_clock::now();
    const std::array<std::uint8_t, 6> request {'s', 'e', 'c', 'o', 'n', 'd'};
    ASSERT_EQ(protocol.mux.write(mic_id, request.data(), request.size()), request.size());
    pump_until(*client, protocol, [&] { return protocol.received[mic_id].size() >= 11U; }, 1s);
    EXPECT_EQ(protocol.received[mic_id], std::vector<std::uint8_t>({'f', 'i', 'r', 's', 't', 's', 'e', 'c', 'o', 'n', 'd'}));
    EXPECT_LE(std::chrono::steady_clock::now() - second, 1s);
    pump_until(*client, protocol, [&] { return protocol.received[drive_id].size() == payload.size(); }, 90s);
    const auto &actual = protocol.received[drive_id];
    const auto mismatch = std::mismatch(actual.begin(), actual.end(), payload.begin(), payload.end());
    EXPECT_EQ(actual.size(), payload.size());
    EXPECT_TRUE(mismatch.first == actual.end() && mismatch.second == payload.end())
      << "received=" << actual.size() << " sent=" << payload.size()
      << " mismatch=" << std::distance(actual.begin(), mismatch.first);
    drive_writer.join();
  }

  TEST_F(BulkHttpsTest, ClipboardBothDirectionsAndReadonlyAcl) {
    stream::ProductivityClipboard clipboard;
    ASSERT_TRUE(clipboard.start({}, stream::ClipboardAcl::Bidirectional));
    const auto token = productivity_bulk::make_token();
    auto session = productivity_bulk::Session::create(token, primary_cert,
      stream::ClipboardAcl::Bidirectional, &clipboard, {});
    auto client = connect(primary);
    ASSERT_EQ(status(client->request("/productivity/bulk", token)), 101);
    ClientProtocol protocol;
    auto id = protocol.send({1, 2, 3, 4, 5});
    pump_until(*client, protocol, [&] { return clipboard.telemetry().transfers_received == 1; });
    EXPECT_EQ(clipboard.telemetry().transfers_received, 1U);

    const std::vector<std::uint8_t> host_bytes(200 * 1024, 0x5a);
    ASSERT_TRUE(session->sendClipboard(99, 1, host_bytes.size(), std::make_unique<VectorSource>(host_bytes)));
    pump_until(*client, protocol, [&] {
      for (const auto &[stream_id, bytes] : protocol.received) {
        if ((stream_id & 1U) == 0U && bytes.size() == host_bytes.size() && protocol.finished.contains(stream_id)) {
          return true;
        }
      }
      return false;
    });
    bool equal = false;
    for (const auto &[stream_id, bytes] : protocol.received) {
      equal |= (stream_id & 1U) == 0U && bytes == host_bytes;
    }
    EXPECT_TRUE(equal);
    (void) id;
  }

  TEST_F(BulkHttpsTest, SlowReaderReceivesEveryByteWhileSending) {
    stream::ProductivityClipboard clipboard;
    ASSERT_TRUE(clipboard.start({}, stream::ClipboardAcl::Bidirectional));
    const auto token = productivity_bulk::make_token();
    auto session = productivity_bulk::Session::create(token, primary_cert,
      stream::ClipboardAcl::Bidirectional, &clipboard, {});
    auto client = connect(primary, 16 * 1024);
    ASSERT_EQ(status(client->request("/productivity/bulk", token)), 101);
    ClientProtocol protocol;
    const auto expected = pattern(48 * 1024 * 1024, 7);
    ASSERT_TRUE(session->sendClipboard(9, 1, expected.size(), std::make_unique<VectorSource>(expected)));
    protocol.send(pattern(3 * 1024 * 1024, 8));

    std::size_t rounds = 0;
    const auto complete = [&]() {
      // Stop reading now and then, so the host's socket fills in the middle of a TLS record.
      if (++rounds % 64 == 0) {
        std::this_thread::sleep_for(5ms);
      }
      return std::any_of(protocol.finished.begin(), protocol.finished.end(), [&](std::uint32_t id) {
        return protocol.received[id].size() == expected.size();
      });
    };
    pump_until(*client, protocol, [&]() {
      return std::any_of(protocol.received.begin(), protocol.received.end(), [](const auto &entry) {
        return !entry.second.empty();
      });
    });
    std::this_thread::sleep_for(500ms);
    pump_until(*client, protocol, complete, 120s);
    bool equal = false;
    for (const auto &[id, bytes] : protocol.received) {
      equal |= bytes == expected;
    }
    EXPECT_TRUE(equal);
    pump_until(*client, protocol, [&]() { return clipboard.telemetry().transfers_received == 1; });
    session->stop();
    clipboard.stop();
  }

  TEST_F(BulkHttpsTest, EveryStopWaitsForTheWorker) {
    for (int round = 0; round < 20; ++round) {
      auto clipboard = std::make_unique<stream::ProductivityClipboard>();
      ASSERT_TRUE(clipboard->start({}, stream::ClipboardAcl::Bidirectional));
      const auto token = productivity_bulk::make_token();
      auto session = productivity_bulk::Session::create(token, primary_cert,
        stream::ClipboardAcl::Bidirectional, clipboard.get(), {});
      clipboard->attachBulk(session);
      auto client = connect(primary);
      ASSERT_EQ(status(client->request("/productivity/bulk", token)), 101);
      ASSERT_TRUE(copy_on_test_host(pattern(1024 * 1024, 3)));
      std::jthread other([&]() { productivity_bulk::Session::close_client(primary_cert); });
      session->stop();
      // The stream frees the clipboard here. The sanitizers report a worker that still uses it.
      clipboard.reset();
    }
  }

  TEST_F(BulkHttpsTest, UnreachableMicHelperResetsOnlyItsStream) {
    boost::asio::io_context io;
    productivity_bulk::ServiceConfig config;
    config.mic = true;
    config.mic_port = unused_port(io);
    const auto token = productivity_bulk::make_token();
    auto session = productivity_bulk::Session::create(token, primary_cert,
      stream::ClipboardAcl::Bidirectional, nullptr, config);
    auto client = connect(primary);
    ASSERT_EQ(status(client->request("/productivity/bulk", token)), 101);
    ClientProtocol protocol;
    const auto id = protocol.openMic({'h', 'i'});
    const auto expected = pattern(200 * 1024, 5);
    ASSERT_TRUE(session->sendClipboard(9, 1, expected.size(), std::make_unique<VectorSource>(expected)));
    pump_until(*client, protocol, [&]() { return protocol.rejected.contains(id); }, 10s);
    pump_until(*client, protocol, [&]() { return !protocol.finished.empty(); });
    EXPECT_EQ(protocol.received[*protocol.finished.begin()], expected);
    EXPECT_TRUE(session->attached());
  }

  TEST_F(BulkHttpsTest, ServicePortIsAvailableAgainAfterReconnect) {
    boost::asio::io_context io;
    productivity_bulk::ServiceConfig config;
    config.drive = true;
    config.drive_port = unused_port(io);
    const auto token = productivity_bulk::make_token();
    auto session = productivity_bulk::Session::create(token, primary_cert,
      stream::ClipboardAcl::Bidirectional, nullptr, config);
    for (int round = 0; round < 3; ++round) {
      auto client = connect(primary);
      const auto response = client->request("/productivity/bulk", token);
      ASSERT_EQ(status(response), 101);
      ASSERT_EQ(offered(response), std::vector<std::string> {"drive"}) << "round " << round;
      tcp::socket drive {io};
      drive.connect({boost::asio::ip::address_v4::loopback(), static_cast<unsigned short>(config.drive_port)});
      boost::asio::write(drive, boost::asio::buffer("x", 1));
      ClientProtocol protocol;
      pump_until(*client, protocol, [&]() { return !protocol.received.empty(); });
      // The next round replaces this connection while the drive is still in use.
    }
  }

  TEST_F(BulkHttpsTest, PrintJobArrivesCompleteAndGetsItsAnswer) {
    boost::asio::io_context io;
    productivity_bulk::ServiceConfig config;
    config.print = true;
    config.print_port = unused_port(io);
    const auto token = productivity_bulk::make_token();
    auto session = productivity_bulk::Session::create(token, primary_cert,
      stream::ClipboardAcl::Bidirectional, nullptr, config);
    auto client = connect(primary);
    ASSERT_EQ(status(client->request("/productivity/bulk", token)), 101);
    const auto job = pattern(3 * 1024 * 1024 + 17, 6);
    auto answer = std::async(std::launch::async, [&]() {
      tcp::socket print {io};
      print.connect({boost::asio::ip::address_v4::loopback(), static_cast<unsigned short>(config.print_port)});
      boost::asio::write(print, boost::asio::buffer(job));
      print.shutdown(tcp::socket::shutdown_send);
      std::string text(16, '\0');
      boost::system::error_code ec;
      text.resize(boost::asio::read(print, boost::asio::buffer(text), ec));
      return text;
    });
    ClientProtocol protocol;
    protocol.answer = {'O', 'K'};
    pump_until(*client, protocol, [&]() {
      return answer.wait_for(0s) == std::future_status::ready;
    });
    EXPECT_TRUE(protocol.rejected.empty());
    ASSERT_EQ(protocol.finished.size(), 1U);
    EXPECT_EQ(protocol.received[*protocol.finished.begin()], job);
    EXPECT_EQ(answer.get(), "OK");
  }

  TEST_F(BulkHttpsTest, NewestHostCopyArrivesAndOlderOnesAreDropped) {
    stream::ProductivityClipboard clipboard;
    ASSERT_TRUE(clipboard.start({}, stream::ClipboardAcl::Bidirectional));
    const auto token = productivity_bulk::make_token();
    auto session = productivity_bulk::Session::create(token, primary_cert,
      stream::ClipboardAcl::Bidirectional, &clipboard, {});
    clipboard.attachBulk(session);
    auto client = connect(primary);
    ASSERT_EQ(status(client->request("/productivity/bulk", token)), 101);
    ClientProtocol protocol;
    ASSERT_TRUE(copy_on_test_host(pattern(4 * 1024 * 1024, 1)));
    ASSERT_TRUE(copy_on_test_host(pattern(3 * 1024 * 1024, 2)));
    const auto newest = pattern(2 * 1024 * 1024, 3);
    ASSERT_TRUE(copy_on_test_host(newest));
    pump_until(*client, protocol, [&]() { return clipboard.telemetry().transfers_sent == 1; });
    ASSERT_EQ(protocol.finished.size(), 1U);
    EXPECT_EQ(protocol.received[*protocol.finished.begin()], newest);
    session->stop();
    clipboard.stop();
  }

  TEST_F(BulkHttpsTest, LostConnectionSendsTheCopyOverTheControlStream) {
    stream::ProductivityClipboard clipboard;
    std::atomic<int> wakes = 0;
    ASSERT_TRUE(clipboard.start([&wakes]() { ++wakes; }, stream::ClipboardAcl::Bidirectional));
    const auto token = productivity_bulk::make_token();
    auto session = productivity_bulk::Session::create(token, primary_cert,
      stream::ClipboardAcl::Bidirectional, &clipboard, {});
    clipboard.attachBulk(session);
    auto client = connect(primary);
    ASSERT_EQ(status(client->request("/productivity/bulk", token)), 101);
    ASSERT_TRUE(copy_on_test_host(pattern(900 * 1024, 4)));
    EXPECT_FALSE(clipboard.hasPendingOutput());
    const int before = wakes;
    client->close();
    ASSERT_TRUE(wait_detached(session));
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!clipboard.hasPendingOutput() && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(1ms);
    }
    ASSERT_TRUE(clipboard.hasPendingOutput());
    EXPECT_GT(wakes, before);
    std::size_t frames = 0;
    for (int pass = 0; pass < 64 && clipboard.hasPendingOutput(); ++pass) {
      clipboard.pump([&frames](const std::string_view &) { ++frames; return 0; });
    }
    EXPECT_EQ(frames, 57U);  // 900 KiB in 16 KiB chunks.
    EXPECT_EQ(clipboard.telemetry().transfers_sent, 1U);
    session->stop();
    clipboard.stop();
  }

  TEST_F(BulkHttpsTest, ReadonlyAndOffClipboardAclRejectClientCopies) {
    for (const auto acl : {stream::ClipboardAcl::HostToClientOnly, stream::ClipboardAcl::Off}) {
      stream::ProductivityClipboard clipboard;
      const bool started = clipboard.start({}, acl);
      if (acl == stream::ClipboardAcl::HostToClientOnly) {
        ASSERT_TRUE(started);
      } else {
        ASSERT_FALSE(started);
      }
      const auto token = productivity_bulk::make_token();
      auto session = productivity_bulk::Session::create(token, primary_cert, acl, &clipboard, {});
      auto client = connect(primary);
      ASSERT_EQ(status(client->request("/productivity/bulk", token)), 101);
      ClientProtocol protocol;
      const auto id = protocol.send({9, 8, 7});
      pump_until(*client, protocol, [&] { return protocol.rejected.contains(id); });
      EXPECT_EQ(clipboard.telemetry().transfers_received, 0U);
      session->stop();
    }
  }
}  // namespace
