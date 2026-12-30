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
#include <string_view>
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
    productivity::clipboard::SendBufferCallback send_buffer;
    productivity::clipboard::StartOptions options;
  };

  std::unordered_map<productivity::clipboard::Manager *, FakeManagerState> fake_managers;
  productivity::clipboard::Manager *last_started_manager;
  std::uint32_t last_received_format = 0;
  std::uint64_t last_received_total = 0;
  std::vector<std::uint8_t> last_received_payload;
  std::size_t descriptor_applies = 0;
  std::size_t buffer_applies = 0;

  void readIncoming(productivity::clipboard::Manager *, std::uint32_t format,
                    std::uint64_t total, int fd) {
    EXPECT_EQ(format, 1U);
    ++descriptor_applies;
    last_received_format = format;
    last_received_total = total;
    last_received_payload.clear();
    if (total > productivity::clipboard::kMaxSnapshotBytes) {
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

// Used by the shared connection tests to copy something on the simulated host.
bool copy_on_test_host(std::vector<std::uint8_t> bytes) {
  return fake_managers[last_started_manager].send_buffer(1, std::move(bytes));
}

namespace productivity::clipboard {
  struct Manager::Impl {};

  Manager::Manager(): impl_ {std::make_unique<Impl>()} {}

  Manager::~Manager() {
    fake_managers.erase(this);
  }

  bool Manager::start(SendCallback send, DesktopSyncCallback,
                      StartDiagnosticCallback, SendBufferCallback send_buffer,
                      StartOptions options) {
    fake_managers[this].send = std::move(send);
    fake_managers[this].send_buffer = std::move(send_buffer);
    fake_managers[this].options = options;
    last_started_manager = this;
    return true;
  }

  void Manager::stop() noexcept {
    fake_managers[this].send = nullptr;
    fake_managers[this].send_buffer = nullptr;
  }

  bool Manager::running() const noexcept {
    const auto it = fake_managers.find(const_cast<Manager *>(this));
    return it != fake_managers.end() && static_cast<bool>(it->second.send);
  }

  bool Manager::applyRemote(std::uint32_t formatId, std::uint64_t totalBytes, int fd) {
    readIncoming(this, formatId, totalBytes, fd);
    return true;
  }

  bool Manager::applyRemoteBuffer(std::uint32_t format, std::vector<std::uint8_t> bytes) {
    EXPECT_EQ(format, kSnapshotFormatId);
    EXPECT_LE(bytes.size(), kInMemoryStagingMaxBytes);
    ++buffer_applies;
    last_received_format = format;
    last_received_total = bytes.size();
    last_received_payload = std::move(bytes);
    return true;
  }

  Telemetry Manager::telemetry() const {
    return {};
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

  std::string_view view(const std::vector<std::uint8_t> &bytes) {
    return {reinterpret_cast<const char *>(bytes.data()), bytes.size()};
  }

  std::vector<std::uint8_t> patternPayload(std::size_t size, unsigned seed) {
    std::vector<std::uint8_t> bytes(size);
    for (std::size_t index = 0; index < size; ++index) {
      bytes[index] = static_cast<std::uint8_t>((index * 131U + index / 509U + seed) & 0xFFU);
    }
    return bytes;
  }

  /**
   * Connects a sender to a receiver through synchronous callbacks, records the
   * forward frames, and counts receiver replies that are not ACKs.
   */
  class Link {
  public:
    Link(stream::ProductivityClipboard &sender, stream::ProductivityClipboard &receiver):
        sender_ {sender},
        receiver_ {receiver} {
      to_sender_ = [this](const std::string_view &response) {
        if (packetFlags(response) != 4U) {
          ++rejections;
        }
        sender_.handlePacket(response.substr(4), [](const std::string_view &) {
          return 0;
        });
        return 0;
      };
      to_receiver_ = [this](const std::string_view &frame) {
        EXPECT_LE(frame.size(), stream::ProductivityClipboard::MAX_ENVELOPED_FRAME_BYTES);
        frames.emplace_back(frame.begin(), frame.end());
        receiver_.handlePacket(frame.substr(4), to_sender_);
        return 0;
      };
    }

    Link(const Link &) = delete;
    Link &operator=(const Link &) = delete;

    /// Pump until the sender has no sendable output; return the frames sent by each pass.
    std::vector<std::size_t> drain(std::size_t max_passes) {
      std::vector<std::size_t> per_pass;
      while (sender_.hasPendingOutput() && per_pass.size() < max_passes) {
        const auto before = frames.size();
        sender_.pump(to_receiver_);
        per_pass.push_back(frames.size() - before);
      }
      return per_pass;
    }

    std::vector<std::vector<std::uint8_t>> frames;
    std::size_t rejections = 0;

  private:
    stream::ProductivityClipboard &sender_;
    stream::ProductivityClipboard &receiver_;
    stream::ProductivityClipboard::send_fn_t to_sender_;
    stream::ProductivityClipboard::send_fn_t to_receiver_;
  };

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
  for (int pass = 0; pass < 64 && sender.hasPendingOutput(); ++pass) {
    sender.pump(to_receiver);
  }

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
  const stream::ProductivityClipboard::send_fn_t count_frames = [&](const std::string_view &payload) {
    EXPECT_LE(payload.size(), stream::ProductivityClipboard::MAX_ENVELOPED_FRAME_BYTES);
    if (frames_sent == 0) {
      first_id = packetId(payload);
    }
    ++frames_sent;
    return 0;
  };
  for (int pass = 0; pass < 128 && sender.hasPendingOutput(); ++pass) {
    sender.pump(count_frames);
  }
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
  // full MAX_ENVELOPED_FRAME_BYTES frames, and in-memory reassembly.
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

  for (int pass = 0; pass < 128 && sender.hasPendingOutput(); ++pass) {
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

TEST(ProductivityClipboardTests, PumpSendsAtMostSixChunksPerPass) {
  stream::ProductivityClipboard sender;
  stream::ProductivityClipboard receiver;
  sender.start();
  auto *outgoing_manager = last_started_manager;
  receiver.start();
  auto *incoming_manager = last_started_manager;
  Link link {sender, receiver};

  // 320 KiB is 20 chunks: three full passes and a final pass of two.
  const auto payload = patternPayload(320 * 1024, 7);
  const int fd = temporaryDescriptor(payload);
  ASSERT_GE(fd, 0);
  fake_managers[outgoing_manager].send(1, payload.size(), fd);

  const auto per_pass = link.drain(64);
  EXPECT_EQ(per_pass, (std::vector<std::size_t> {6, 6, 6, 2}));
  EXPECT_FALSE(sender.hasPendingOutput());
  EXPECT_EQ(link.rejections, 0U);
  ASSERT_EQ(link.frames.size(), 20U);
  EXPECT_EQ(packetFlags(view(link.frames.front())), 1U);
  EXPECT_EQ(packetFlags(view(link.frames.back())), 2U);
  EXPECT_EQ(last_received_payload, payload);

  sender.stop();
  receiver.stop();
  fake_managers.erase(outgoing_manager);
  fake_managers.erase(incoming_manager);
}

TEST(ProductivityClipboardTests, InMemorySendProducesSameFramesAsDescriptorSend) {
  stream::ProductivityClipboard sender;
  stream::ProductivityClipboard receiver;
  sender.start();
  auto *outgoing_manager = last_started_manager;
  receiver.start();
  auto *incoming_manager = last_started_manager;
  Link link {sender, receiver};

  const auto payload = patternPayload(40 * 1024 + 5, 3);
  const int fd = temporaryDescriptor(payload);
  ASSERT_GE(fd, 0);
  fake_managers[outgoing_manager].send(1, payload.size(), fd);
  link.drain(64);
  auto descriptor_frames = std::move(link.frames);
  link.frames.clear();

  ASSERT_TRUE(fake_managers[outgoing_manager].send_buffer(1, std::vector<std::uint8_t>(payload)));
  link.drain(64);
  auto buffer_frames = std::move(link.frames);

  // Only the transfer id (payload bytes 8-11 after the 4-byte envelope) may differ.
  ASSERT_EQ(descriptor_frames.size(), 3U);
  ASSERT_EQ(buffer_frames.size(), descriptor_frames.size());
  for (std::size_t index = 0; index < buffer_frames.size(); ++index) {
    EXPECT_EQ(packetId(view(descriptor_frames[index])), 2U);
    EXPECT_EQ(packetId(view(buffer_frames[index])), 4U);
    std::fill(descriptor_frames[index].begin() + 8, descriptor_frames[index].begin() + 12, 0);
    std::fill(buffer_frames[index].begin() + 8, buffer_frames[index].begin() + 12, 0);
    EXPECT_EQ(buffer_frames[index], descriptor_frames[index]) << "Frame " << index << " differs";
  }
  EXPECT_EQ(link.rejections, 0U);

  sender.stop();
  receiver.stop();
  fake_managers.erase(outgoing_manager);
  fake_managers.erase(incoming_manager);
}

TEST(ProductivityClipboardTests, StagesSnapshotsUpToFourMebibytesInMemory) {
  constexpr std::size_t staging_limit = productivity::clipboard::kInMemoryStagingMaxBytes;
  stream::ProductivityClipboard sender;
  stream::ProductivityClipboard receiver;
  sender.start();
  auto *outgoing_manager = last_started_manager;
  receiver.start();
  auto *incoming_manager = last_started_manager;
  Link link {sender, receiver};
  descriptor_applies = 0;
  buffer_applies = 0;

  // In-memory send, larger than one flight window, reassembled in RAM.
  const auto small = patternPayload(1024 * 1024 + 123, 11);
  ASSERT_TRUE(fake_managers[outgoing_manager].send_buffer(1, std::vector<std::uint8_t>(small)));
  link.drain(1024);
  EXPECT_FALSE(sender.hasPendingOutput());
  EXPECT_EQ(buffer_applies, 1U);
  EXPECT_EQ(descriptor_applies, 0U);
  EXPECT_EQ(last_received_payload, small);
  {
    const auto sent = sender.telemetry();
    const auto received = receiver.telemetry();
    EXPECT_EQ(sent.transfers_sent, 1U);
    EXPECT_EQ(sent.in_memory_sent, 1U);
    EXPECT_EQ(sent.disk_sent, 0U);
    EXPECT_EQ(received.transfers_received, 1U);
    EXPECT_EQ(received.in_memory_received, 1U);
    EXPECT_EQ(received.disk_received, 0U);
  }

  // Exactly at the limit: descriptor send, RAM reassembly.
  const auto at_limit = patternPayload(staging_limit, 13);
  int fd = temporaryDescriptor(at_limit);
  ASSERT_GE(fd, 0);
  fake_managers[outgoing_manager].send(1, at_limit.size(), fd);
  link.drain(1024);
  EXPECT_EQ(buffer_applies, 2U);
  EXPECT_EQ(descriptor_applies, 0U);
  EXPECT_EQ(last_received_payload, at_limit);

  // One byte over: the receiver falls back to a temporary file.
  const auto over_limit = patternPayload(staging_limit + 1, 17);
  fd = temporaryDescriptor(over_limit);
  ASSERT_GE(fd, 0);
  fake_managers[outgoing_manager].send(1, over_limit.size(), fd);
  link.drain(1024);
  EXPECT_EQ(buffer_applies, 2U);
  EXPECT_EQ(descriptor_applies, 1U);
  EXPECT_EQ(last_received_total, over_limit.size());
  EXPECT_EQ(last_received_payload, over_limit);
  EXPECT_EQ(link.rejections, 0U);
  {
    const auto sent = sender.telemetry();
    const auto received = receiver.telemetry();
    EXPECT_EQ(sent.transfers_sent, 3U);
    EXPECT_EQ(sent.in_memory_sent, 1U);
    EXPECT_EQ(sent.disk_sent, 2U);
    EXPECT_EQ(received.transfers_received, 3U);
    EXPECT_EQ(received.in_memory_received, 2U);
    EXPECT_EQ(received.disk_received, 1U);
  }

  // The in-memory send path refuses payloads it must not stage.
  EXPECT_FALSE(fake_managers[outgoing_manager].send_buffer(1, std::vector<std::uint8_t>(staging_limit + 1)));
  EXPECT_FALSE(fake_managers[outgoing_manager].send_buffer(2, std::vector<std::uint8_t>(16)));
  EXPECT_FALSE(sender.hasPendingOutput());

  sender.stop();
  receiver.stop();
  fake_managers.erase(outgoing_manager);
  fake_managers.erase(incoming_manager);
}

TEST(ProductivityClipboardTests, WakesOnEnqueueAndCountsPassesChunksAndStalls) {
  stream::ProductivityClipboard sender;
  int wakes = 0;
  sender.start([&wakes]() {
    ++wakes;
  });
  auto *outgoing_manager = last_started_manager;
  const stream::ProductivityClipboard::send_fn_t discard = [](const std::string_view &) {
    return 0;
  };

  // An idle pump is not a pass.
  sender.pump(discard);
  EXPECT_EQ(sender.telemetry().pump_passes, 0U);

  const std::vector<std::uint8_t> large(1536 * 1024, 0x5A);
  const int fd = temporaryDescriptor(large);
  ASSERT_GE(fd, 0);
  fake_managers[outgoing_manager].send(1, large.size(), fd);
  EXPECT_EQ(wakes, 1);
  ASSERT_TRUE(fake_managers[outgoing_manager].send_buffer(1, std::vector<std::uint8_t>(64, 0xA5)));
  EXPECT_EQ(wakes, 2);
  // Two transfers already wait, so the newest copy replaces the older waiting one.
  EXPECT_TRUE(fake_managers[outgoing_manager].send_buffer(1, std::vector<std::uint8_t>(64, 0x11)));
  EXPECT_EQ(wakes, 3);

  // 64 chunks fill the 1 MiB window: ten passes of six, then four more and a stall.
  int passes = 0;
  for (; passes < 128 && sender.hasPendingOutput(); ++passes) {
    sender.pump(discard);
  }
  EXPECT_EQ(passes, 11);
  auto stats = sender.telemetry();
  EXPECT_EQ(stats.pump_passes, 11U);
  EXPECT_EQ(stats.chunks_sent, 64U);
  EXPECT_EQ(stats.flight_window_stalls, 1U);
  EXPECT_EQ(stats.transfers_sent, 0U);

  // A pass against a full window sends nothing and counts as a stall.
  sender.pump(discard);
  stats = sender.telemetry();
  EXPECT_EQ(stats.pump_passes, 12U);
  EXPECT_EQ(stats.chunks_sent, 64U);
  EXPECT_EQ(stats.flight_window_stalls, 2U);

  // Abort the large transfer; the queued in-memory snapshot goes out in one chunk.
  const auto abort_packet = packet(1, 8, 2, 1, large.size(), 0);
  sender.handlePacket(view(abort_packet), discard);
  ASSERT_TRUE(sender.hasPendingOutput());
  std::uint8_t sent_byte = 0;
  sender.pump([&sent_byte](const std::string_view &payload) {
    sent_byte = static_cast<std::uint8_t>(payload.back());
    return 0;
  });
  EXPECT_EQ(sent_byte, 0x11);
  stats = sender.telemetry();
  EXPECT_EQ(stats.pump_passes, 13U);
  EXPECT_EQ(stats.chunks_sent, 65U);
  EXPECT_EQ(stats.flight_window_stalls, 2U);
  EXPECT_EQ(stats.transfers_sent, 1U);
  EXPECT_EQ(stats.in_memory_sent, 1U);
  EXPECT_EQ(stats.disk_sent, 0U);
  EXPECT_FALSE(sender.hasPendingOutput());
  EXPECT_EQ(wakes, 3);

  sender.stop();
  fake_managers.erase(outgoing_manager);
}

TEST(ProductivityClipboardTests, ResolveClipboardAclRules) {
  using stream::ClipboardAcl;
  using stream::resolve_clipboard_acl;

  // Global disable overrides every ACL rule.
  EXPECT_EQ(resolve_clipboard_acl(false, "", "WorkLaptop"), ClipboardAcl::Off);
  EXPECT_EQ(resolve_clipboard_acl(false, "*=full, WorkLaptop=bidirectional", "WorkLaptop"), ClipboardAcl::Off);

  // Empty spec or unmatched client without wildcard falls back to Bidirectional.
  EXPECT_EQ(resolve_clipboard_acl(true, "", "WorkLaptop"), ClipboardAcl::Bidirectional);
  EXPECT_EQ(resolve_clipboard_acl(true, "OtherClient=off", "WorkLaptop"), ClipboardAcl::Bidirectional);

  // Exact client match wins over wildcard regardless of rule order, case, or whitespace.
  EXPECT_EQ(resolve_clipboard_acl(true, "*=off, WorkLaptop=readonly", "worklaptop"), ClipboardAcl::HostToClientOnly);
  EXPECT_EQ(resolve_clipboard_acl(true, "  WorkLaptop = FULL ; * = off ", "WORKLAPTOP"), ClipboardAcl::Bidirectional);
  EXPECT_EQ(resolve_clipboard_acl(true, "* = ro ; Guest = 0 ; Admin = rw", "guest"), ClipboardAcl::Off);
  EXPECT_EQ(resolve_clipboard_acl(true, "* = ro ; Guest = 0 ; Admin = rw", "ADMIN"), ClipboardAcl::Bidirectional);
  EXPECT_EQ(resolve_clipboard_acl(true, "* = ro ; Guest = 0 ; Admin = rw", "Unknown"), ClipboardAcl::HostToClientOnly);

  // Mode aliases, semicolon/comma delimiters, and ignored malformed entries.
  const std::string_view spec =
    " ; Alpha = NONE, Beta=host-to-client ; Gamma = BiDirectional ; "
    "MalformedNoEquals, =off, Delta=unknown_mode, *=RO ";
  EXPECT_EQ(resolve_clipboard_acl(true, spec, "alpha"), ClipboardAcl::Off);
  EXPECT_EQ(resolve_clipboard_acl(true, spec, "BETA"), ClipboardAcl::HostToClientOnly);
  EXPECT_EQ(resolve_clipboard_acl(true, spec, "gamma"), ClipboardAcl::Bidirectional);
  EXPECT_EQ(resolve_clipboard_acl(true, spec, "delta"), ClipboardAcl::HostToClientOnly);
  EXPECT_EQ(resolve_clipboard_acl(true, spec, ""), ClipboardAcl::HostToClientOnly);
}

TEST(ProductivityClipboardTests, StartAppliesAclAndExtendedFormatsOptions) {
  {
    last_started_manager = nullptr;
    stream::ProductivityClipboard disabled;
    EXPECT_FALSE(disabled.start({}, stream::ClipboardAcl::Off, true));
    EXPECT_EQ(last_started_manager, nullptr);
  }

  {
    last_started_manager = nullptr;
    stream::ProductivityClipboard readonly;
    EXPECT_TRUE(readonly.start({}, stream::ClipboardAcl::HostToClientOnly, false));
    ASSERT_NE(last_started_manager, nullptr);
    const auto opts = fake_managers[last_started_manager].options;
    EXPECT_FALSE(opts.allowExtendedFormats);
    EXPECT_TRUE(opts.allowLocalCapture);
    EXPECT_FALSE(opts.allowRemoteApply);
    readonly.stop();
    fake_managers.erase(last_started_manager);
  }

  {
    last_started_manager = nullptr;
    stream::ProductivityClipboard full;
    EXPECT_TRUE(full.start({}, stream::ClipboardAcl::Bidirectional, true));
    ASSERT_NE(last_started_manager, nullptr);
    const auto opts = fake_managers[last_started_manager].options;
    EXPECT_TRUE(opts.allowExtendedFormats);
    EXPECT_TRUE(opts.allowLocalCapture);
    EXPECT_TRUE(opts.allowRemoteApply);
    full.stop();
    fake_managers.erase(last_started_manager);
  }
}

TEST(ProductivityClipboardTests, HostToClientOnlyRejectsInboundDataWhileAllowingOutboundAcks) {
  stream::ProductivityClipboard host;
  ASSERT_TRUE(host.start({}, stream::ClipboardAcl::HostToClientOnly, true));
  auto *host_manager = last_started_manager;
  ASSERT_NE(host_manager, nullptr);

  descriptor_applies = 0;
  buffer_applies = 0;
  last_received_payload.clear();

  std::vector<std::string> replies;
  const stream::ProductivityClipboard::send_fn_t record_reply = [&](const std::string_view &frame) {
    replies.emplace_back(frame);
    return 0;
  };

  // Inbound client data packets must be rejected with flag_abort and never applied.
  auto single_chunk = packet(1, 3, 101, 1, 4, 0);
  single_chunk.insert(single_chunk.end(), {'t', 'e', 's', 't'});
  host.handlePacket(view(single_chunk), record_reply);
  ASSERT_EQ(replies.size(), 1U);
  EXPECT_EQ(packetFlags(replies.back()), 8U);
  EXPECT_EQ(packetId(replies.back()), 101U);

  auto start_chunk = packet(1, 1, 103, 1, 32, 0);
  start_chunk.insert(start_chunk.end(), 16, 0x42);
  host.handlePacket(view(start_chunk), record_reply);
  ASSERT_EQ(replies.size(), 2U);
  EXPECT_EQ(packetFlags(replies.back()), 8U);
  EXPECT_EQ(packetId(replies.back()), 103U);

  auto cont_chunk = packet(1, 0, 103, 1, 32, 16);
  cont_chunk.insert(cont_chunk.end(), 16, 0x43);
  host.handlePacket(view(cont_chunk), record_reply);
  ASSERT_EQ(replies.size(), 3U);
  EXPECT_EQ(packetFlags(replies.back()), 8U);
  EXPECT_EQ(packetId(replies.back()), 103U);

  EXPECT_EQ(descriptor_applies, 0U);
  EXPECT_EQ(buffer_applies, 0U);
  EXPECT_TRUE(last_received_payload.empty());

  // Outbound host->client multi-window transfer still processes client ACKs normally.
  const auto outbound = patternPayload(1536 * 1024 + 19, 29);
  const int fd = temporaryDescriptor(outbound);
  ASSERT_GE(fd, 0);
  fake_managers[host_manager].send(1, outbound.size(), fd);

  std::size_t frames_sent = 0;
  std::uint32_t outbound_id = 0;
  const stream::ProductivityClipboard::send_fn_t count_outbound = [&](const std::string_view &frame) {
    if (frames_sent == 0) {
      outbound_id = packetId(frame);
    }
    ++frames_sent;
    return 0;
  };
  for (int pass = 0; pass < 128 && host.hasPendingOutput(); ++pass) {
    host.pump(count_outbound);
  }
  // Flight window (1 MiB = 64 x 16 KiB) fills and stalls until client ACKs arrive.
  EXPECT_EQ(frames_sent, 64U);
  EXPECT_FALSE(host.hasPendingOutput());

  const auto ack_half = packet(1, 4, outbound_id, 1, outbound.size(), 1024 * 1024);
  host.handlePacket(view(ack_half), record_reply);
  EXPECT_EQ(replies.size(), 3U);  // ACK must not emit an abort reply.
  EXPECT_TRUE(host.hasPendingOutput());

  for (int pass = 0; pass < 128 && host.hasPendingOutput(); ++pass) {
    host.pump(count_outbound);
  }
  EXPECT_FALSE(host.hasPendingOutput());
  EXPECT_EQ(frames_sent, 97U);  // 96 full 16 KiB chunks + 1 trailing 19-byte chunk.
  EXPECT_EQ(host.telemetry().transfers_sent, 1U);

  // Client abort for a subsequent outbound transfer is also honored.
  const auto second = patternPayload(1536 * 1024, 31);
  const int fd2 = temporaryDescriptor(second);
  ASSERT_GE(fd2, 0);
  fake_managers[host_manager].send(1, second.size(), fd2);
  std::uint32_t second_id = 0;
  host.pump([&](const std::string_view &frame) {
    if (second_id == 0) {
      second_id = packetId(frame);
    }
    return 0;
  });
  ASSERT_NE(second_id, 0U);
  EXPECT_TRUE(host.hasPendingOutput());
  const auto client_abort = packet(1, 8, second_id, 1, second.size(), 0);
  host.handlePacket(view(client_abort), record_reply);
  EXPECT_FALSE(host.hasPendingOutput());
  EXPECT_EQ(replies.size(), 3U);

  host.stop();
  fake_managers.erase(host_manager);
}

namespace stream {
  std::uint16_t test_clipboard_packet_type();
}

/**
 * @brief Outgoing clipboard frames encode the exact control-stream table type (0x5580, little endian).
 */
TEST(ProductivityClipboardTests, EnvelopeTypeMatchesControlStreamTableEntry) {
  ASSERT_EQ(stream::CLIPBOARD_CONTROL_TYPE, 0x5580U);
  EXPECT_EQ(stream::test_clipboard_packet_type(), stream::CLIPBOARD_CONTROL_TYPE);

  stream::ProductivityClipboard host;
  ASSERT_TRUE(host.start());
  auto *host_manager = last_started_manager;
  ASSERT_NE(host_manager, nullptr);

  const auto payload = patternPayload(16, 7);
  const int fd = temporaryDescriptor(payload);
  ASSERT_GE(fd, 0);
  fake_managers[host_manager].send(1, payload.size(), fd);

  std::string emitted;
  host.pump([&](const std::string_view &frame) {
    emitted.assign(frame.data(), frame.size());
    return 0;
  });

  ASSERT_GE(emitted.size(), 4U);
  const std::uint16_t envelope_type = static_cast<std::uint16_t>(
    static_cast<std::uint8_t>(emitted[0]) |
    (static_cast<std::uint16_t>(static_cast<std::uint8_t>(emitted[1])) << 8)
  );
  EXPECT_EQ(envelope_type, stream::CLIPBOARD_CONTROL_TYPE);
  EXPECT_EQ(envelope_type, stream::test_clipboard_packet_type());

  host.stop();
  fake_managers.erase(host_manager);
}
