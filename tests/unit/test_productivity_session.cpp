/**
 * @file tests/unit/test_productivity_session.cpp
 * @brief Round-trip and validation tests for the native clipboard protocol.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef _WIN32
  #include <io.h>
#else
  #include <unistd.h>
#endif

// local includes
#include <src/productivity/clipboard.h>
#include <src/productivity_session.h>

int descriptorForFile(FILE *file) {
#ifdef _WIN32
  return _fileno(file);
#else
  return fileno(file);
#endif
}

int duplicateDescriptor(int fd) {
#ifdef _WIN32
  return _dup(fd);
#else
  return dup(fd);
#endif
}

long long readDescriptor(int fd, void *buffer, std::size_t bytes) {
#ifdef _WIN32
  return _read(fd, buffer, static_cast<unsigned int>(bytes));
#else
  return read(fd, buffer, bytes);
#endif
}

long long seekDescriptor(int fd, std::int64_t offset, int origin) {
#ifdef _WIN32
  return _lseeki64(fd, offset, origin);
#else
  return lseek(fd, static_cast<off_t>(offset), origin);
#endif
}

void closeDescriptor(int fd) {
#ifdef _WIN32
  _close(fd);
#else
  close(fd);
#endif
}

namespace {
  struct FakeManagerState {
    productivity::clipboard::SendCallback send;
  };

  std::unordered_map<productivity::clipboard::Manager *, FakeManagerState> fake_managers;
  productivity::clipboard::Manager *last_started_manager;
  std::uint32_t last_received_format = 0;
  std::uint64_t last_received_total = 0;
  std::vector<std::uint8_t> last_received_payload;

  void readIncoming(productivity::clipboard::Manager *, std::uint32_t format,
                    std::uint64_t total, int fd) {
    EXPECT_EQ(format, 1U);
    last_received_format = format;
    last_received_total = total;
    last_received_payload.clear();
    if (total > 4U * 1024U * 1024U) {
      closeDescriptor(fd);
      return;
    }
    std::vector<std::uint8_t> data(static_cast<std::size_t>(total));
    ASSERT_EQ(seekDescriptor(fd, 0, SEEK_SET), 0);
    std::size_t offset = 0;
    while (offset < data.size()) {
      const auto got = readDescriptor(fd, data.data() + offset, data.size() - offset);
      ASSERT_GT(got, 0);
      offset += static_cast<std::size_t>(got);
    }
    closeDescriptor(fd);
    last_received_payload = std::move(data);
  }
}

namespace productivity::clipboard {
  struct Manager::Impl {};

  Manager::Manager(): impl_ {std::make_unique<Impl>()} {}

  Manager::~Manager() {
    fake_managers.erase(this);
  }

  bool Manager::start(SendCallback send, DesktopSyncCallback,
                      StartDiagnosticCallback) {
    fake_managers[this].send = std::move(send);
    last_started_manager = this;
    return true;
  }

  void Manager::stop() noexcept {
    fake_managers[this].send = nullptr;
  }

  bool Manager::running() const noexcept {
    const auto it = fake_managers.find(const_cast<Manager *>(this));
    return it != fake_managers.end() && static_cast<bool>(it->second.send);
  }

  bool Manager::applyRemote(std::uint32_t formatId, std::uint64_t totalBytes, int fd) {
    readIncoming(this, formatId, totalBytes, fd);
    return true;
  }
}

void syncThreadDesktop() {
}

namespace {
  void append16(std::vector<std::uint8_t> &out, std::uint16_t value) {
    out.push_back(value);
    out.push_back(value >> 8);
  }

  void append32(std::vector<std::uint8_t> &out, std::uint32_t value) {
    for (int index = 0; index < 4; ++index) {
      out.push_back(value >> (index * 8));
    }
  }

  void append64(std::vector<std::uint8_t> &out, std::uint64_t value) {
    for (int index = 0; index < 8; ++index) {
      out.push_back(value >> (index * 8));
    }
  }

  std::vector<std::uint8_t> packet(std::uint16_t version, std::uint16_t flags,
                                   std::uint32_t id, std::uint32_t format,
                                   std::uint64_t total, std::uint64_t offset) {
    std::vector<std::uint8_t> result;
    append16(result, version);
    append16(result, flags);
    append32(result, id);
    append32(result, format);
    append64(result, total);
    append64(result, offset);
    return result;
  }

  std::uint16_t packetFlags(const std::string_view &payload) {
    return static_cast<std::uint8_t>(payload[6]) |
           (static_cast<std::uint16_t>(static_cast<std::uint8_t>(payload[7])) << 8);
  }

  std::uint32_t packetId(const std::string_view &payload) {
    return static_cast<std::uint8_t>(payload[8]) |
           (static_cast<std::uint32_t>(static_cast<std::uint8_t>(payload[9])) << 8) |
           (static_cast<std::uint32_t>(static_cast<std::uint8_t>(payload[10])) << 16) |
           (static_cast<std::uint32_t>(static_cast<std::uint8_t>(payload[11])) << 24);
  }

  int temporaryDescriptor(const std::vector<std::uint8_t> &bytes) {
    FILE *file = std::tmpfile();
    EXPECT_NE(file, nullptr);
    if (!file) {
      return -1;
    }
    if (!bytes.empty()) {
      EXPECT_EQ(std::fwrite(bytes.data(), 1, bytes.size(), file), bytes.size());
    }
    EXPECT_EQ(std::fflush(file), 0);
    EXPECT_EQ(std::fseek(file, 0, SEEK_SET), 0);
    const int descriptor = duplicateDescriptor(descriptorForFile(file));
    EXPECT_EQ(fclose(file), 0);
    EXPECT_EQ(seekDescriptor(descriptor, 0, SEEK_SET), 0);
    return descriptor;
  }
}

TEST(ProductivityClipboardTests, DeliversMultiChunkPayloadWithAcksAndEvenHostId) {
  stream::ProductivityClipboard sender;
  stream::ProductivityClipboard receiver;
  sender.start();
  auto *outgoing_manager = last_started_manager;
  receiver.start();
  auto *incoming_manager = last_started_manager;

  stream::ProductivityClipboard::send_fn_t to_receiver;
  stream::ProductivityClipboard::send_fn_t to_sender;
  std::vector<std::vector<std::uint8_t>> wire_frames;
  std::vector<std::vector<std::uint8_t>> reverse_responses;
  to_receiver = [&](const std::string_view &payload) {
    wire_frames.emplace_back(payload.begin(), payload.end());
    receiver.handlePacket(payload.substr(4), to_sender);
    return 0;
  };
  to_sender = [&](const std::string_view &payload) {
    reverse_responses.emplace_back(payload.begin(), payload.end());
    sender.handlePacket(payload.substr(4), to_receiver);
    return 0;
  };

  std::vector<std::uint8_t> source(600 * 1024 + 37);
  for (std::size_t index = 0; index < source.size(); ++index) {
    source[index] = static_cast<std::uint8_t>((index * 37 + index / 251) & 0xff);
  }
  const int fd = temporaryDescriptor(source);
  ASSERT_GE(fd, 0);
  fake_managers[outgoing_manager].send(1, source.size(), fd);
  sender.pump(to_receiver);

  EXPECT_FALSE(wire_frames.empty());
  for (std::size_t index = 0; index < wire_frames.size(); ++index) {
    EXPECT_NE(packetFlags(std::string_view {reinterpret_cast<const char *>(wire_frames[index].data()),
                                           wire_frames[index].size()}), 8U)
      << "Unexpected abort on frame " << index;
  }
  for (const auto &response : reverse_responses) {
    EXPECT_EQ(packetFlags(std::string_view {reinterpret_cast<const char *>(response.data()), response.size()}), 4U)
      << "Receiver rejected a valid transfer";
  }
  EXPECT_EQ(packetId(std::string_view {reinterpret_cast<const char *>(wire_frames.front().data()),
                                      wire_frames.front().size()}), 2U);
  EXPECT_EQ(wire_frames.size(), 38U);
  ASSERT_GE(wire_frames.front().size(), 4U);
  EXPECT_EQ(wire_frames.front()[2] | (wire_frames.front()[3] << 8), 28 + 16 * 1024);
  EXPECT_EQ(wire_frames.front().size(), std::size_t {4 + 28 + 16 * 1024});
  EXPECT_EQ(wire_frames.front().size(), stream::ProductivityClipboard::MAX_ENVELOPED_FRAME_BYTES);
  EXPECT_EQ(packetFlags(std::string_view {reinterpret_cast<const char *>(wire_frames.back().data()),
                                          wire_frames.back().size()}), 2U);
  EXPECT_EQ(last_received_payload, source);

  sender.stop();
  receiver.stop();
  fake_managers.erase(outgoing_manager);
  fake_managers.erase(incoming_manager);
}

TEST(ProductivityClipboardTests, RejectsOversizedAndDiscontinuousTransfersWithoutDelivery) {
  stream::ProductivityClipboard receiver;
  receiver.start();
  auto *incoming_manager = last_started_manager;
  std::vector<std::string> responses;
  last_received_payload.clear();

  auto ignore_response = [&](const std::string_view &payload) {
    responses.emplace_back(payload);
    return 0;
  };

  const auto oversized = packet(1, 1, 2, 1, 64ULL * 1024 * 1024 + 1, 0);
  receiver.handlePacket(std::string_view {reinterpret_cast<const char *>(oversized.data()), oversized.size()}, ignore_response);
  ASSERT_FALSE(responses.empty());
  EXPECT_EQ(packetFlags(responses.back()), 8U);
  EXPECT_TRUE(last_received_payload.empty());

  const auto discontinuous = packet(1, 1, 4, 1, 100, 1);
  receiver.handlePacket(std::string_view {reinterpret_cast<const char *>(discontinuous.data()), discontinuous.size()}, ignore_response);
  ASSERT_FALSE(responses.empty());
  EXPECT_EQ(packetFlags(responses.back()), 8U);
  EXPECT_TRUE(last_received_payload.empty());

  const auto unknown_version = packet(2, 1, 6, 1, 0, 0);
  receiver.handlePacket(std::string_view {reinterpret_cast<const char *>(unknown_version.data()), unknown_version.size()}, ignore_response);
  EXPECT_EQ(packetFlags(responses.back()), 8U);
  EXPECT_TRUE(last_received_payload.empty());

  auto truncated = packet(1, 1, 8, 1, 1, 0);
  truncated.resize(27);
  ASSERT_EQ(truncated.size(), 27U);
  receiver.handlePacket(std::string_view {reinterpret_cast<const char *>(truncated.data()), truncated.size()}, ignore_response);
  EXPECT_EQ(packetFlags(responses.back()), 8U);
  EXPECT_TRUE(last_received_payload.empty());

  receiver.stop();
  fake_managers.erase(incoming_manager);
}

TEST(ProductivityClipboardTests, FlightWindowStopsSpinAndAbortDoesNotCorruptNextTransfer) {
  stream::ProductivityClipboard sender;
  sender.start();
  auto *outgoing_manager = last_started_manager;

  // Queue a transfer larger than the 1 MiB flight window (1.5 MiB) plus a second transfer.
  std::vector<std::uint8_t> large(1536 * 1024, 0x5A);
  std::vector<std::uint8_t> small(64, 0xA5);
  const int fd1 = temporaryDescriptor(large);
  const int fd2 = temporaryDescriptor(small);
  ASSERT_GE(fd1, 0);
  ASSERT_GE(fd2, 0);
  fake_managers[outgoing_manager].send(1, large.size(), fd1);
  fake_managers[outgoing_manager].send(1, small.size(), fd2);

  std::size_t frames_sent = 0;
  std::uint32_t first_id = 0;
  sender.pump([&](const std::string_view &payload) {
    EXPECT_LE(payload.size(), stream::ProductivityClipboard::MAX_ENVELOPED_FRAME_BYTES);
    if (frames_sent == 0) {
      first_id = packetId(payload);
    }
    ++frames_sent;
    return 0;
  });
  // Exactly 1 MiB (64 x 16 KiB) sent, now flight window is full so hasPendingOutput must be false.
  EXPECT_EQ(frames_sent, 64U);
  EXPECT_FALSE(sender.hasPendingOutput());

  // Now simulate an abort arriving synchronously during the next pump after an ACK opens space.
  const auto ack = packet(1, 4, first_id, 1, large.size(), 256 * 1024);
  sender.handlePacket(std::string_view {reinterpret_cast<const char *>(ack.data()), ack.size()},
                      [](const std::string_view &) { return 0; });
  EXPECT_TRUE(sender.hasPendingOutput());

  bool aborted_first = false;
  std::vector<std::uint32_t> seen_ids;
  sender.pump([&](const std::string_view &payload) {
    const auto id = packetId(payload);
    seen_ids.push_back(id);
    if (!aborted_first && id == first_id) {
      aborted_first = true;
      const auto abort_pkt = packet(1, 8, first_id, 1, large.size(), 0);
      sender.handlePacket(std::string_view {reinterpret_cast<const char *>(abort_pkt.data()), abort_pkt.size()},
                          [](const std::string_view &) { return 0; });
    }
    return 0;
  });

  // Second transfer must still be delivered cleanly after the first was aborted.
  ASSERT_EQ(seen_ids.size(), 2U);
  EXPECT_EQ(seen_ids[0], first_id);
  EXPECT_EQ(seen_ids[1], first_id + 2);
  EXPECT_FALSE(sender.hasPendingOutput());

  sender.stop();
  fake_managers.erase(outgoing_manager);
}

TEST(ProductivityClipboardTests, DeliversMultiWindowPayloadOverFullEnvelopedFrames) {
  stream::ProductivityClipboard sender;
  stream::ProductivityClipboard receiver;
  sender.start();
  auto *outgoing_manager = last_started_manager;
  receiver.start();
  auto *incoming_manager = last_started_manager;

  // 1.5 MiB + 19 bytes exercises multiple flight windows, 256 KiB ACK pacing,
  // full MAX_ENVELOPED_FRAME_BYTES frames, and Windows %TEMP% reassembly.
  std::vector<std::uint8_t> payload(1536 * 1024 + 19);
  for (std::size_t i = 0; i < payload.size(); ++i) {
    payload[i] = static_cast<std::uint8_t>((i * 73U + 19U) & 0xFFU);
  }
  const int source_fd = temporaryDescriptor(payload);
  ASSERT_GE(source_fd, 0);
  fake_managers[outgoing_manager].send(1, payload.size(), source_fd);

  std::size_t full_frames = 0;
  std::size_t ack_count = 0;
  auto to_sender = [&](const std::string_view &response) {
    if (packetFlags(response) == 4U) {
      ++ack_count;
    }
    sender.handlePacket(response.substr(4), [](const std::string_view &) { return 0; });
    return 0;
  };
  auto to_receiver = [&](const std::string_view &frame) {
    EXPECT_LE(frame.size(), stream::ProductivityClipboard::MAX_ENVELOPED_FRAME_BYTES);
    if (frame.size() == stream::ProductivityClipboard::MAX_ENVELOPED_FRAME_BYTES) {
      ++full_frames;
    }
    receiver.handlePacket(frame.substr(4), to_sender);
    return 0;
  };

  for (int pass = 0; pass < 16 && sender.hasPendingOutput(); ++pass) {
    sender.pump(to_receiver);
  }

  EXPECT_FALSE(sender.hasPendingOutput());
  EXPECT_EQ(full_frames, 96U);
  EXPECT_GE(ack_count, 6U);
  EXPECT_EQ(last_received_format, 1U);
  EXPECT_EQ(last_received_total, payload.size());
  EXPECT_EQ(last_received_payload, payload);

  sender.stop();
  receiver.stop();
  fake_managers.erase(outgoing_manager);
  fake_managers.erase(incoming_manager);
}
