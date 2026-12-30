#include <gtest/gtest.h>

#include <src/productivity/mux.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

  using productivity::Mux;
  constexpr uint32_t initial_window = 256U * 1024U;
  constexpr size_t send_buffer_limit = 256U * 1024U;

  void put32(std::vector<uint8_t> &out, uint32_t value) {
    out.push_back(static_cast<uint8_t>(value & 0xffU));
    out.push_back(static_cast<uint8_t>((value >> 8U) & 0xffU));
    out.push_back(static_cast<uint8_t>((value >> 16U) & 0xffU));
    out.push_back(static_cast<uint8_t>((value >> 24U) & 0xffU));
  }

  std::vector<uint8_t> frame(uint8_t type, uint32_t id, const std::vector<uint8_t> &payload = {},
                             uint8_t flags = 0) {
    std::vector<uint8_t> out {type, flags, 0, 0};
    put32(out, id);
    put32(out, static_cast<uint32_t>(payload.size()));
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
  }

  std::vector<uint8_t> window_payload(uint32_t value = initial_window) {
    std::vector<uint8_t> payload;
    put32(payload, value);
    return payload;
  }

  std::vector<uint8_t> open_payload(std::string_view service = "clipboard/1",
                                    std::string_view metadata = {},
                                    uint32_t window = initial_window) {
    std::vector<uint8_t> payload;
    put32(payload, window);
    payload.push_back(static_cast<uint8_t>(service.size()));
    payload.insert(payload.end(), service.begin(), service.end());
    payload.insert(payload.end(), metadata.begin(), metadata.end());
    return payload;
  }

  std::vector<uint8_t> bytes(size_t size, uint8_t seed = 0x5a) {
    std::vector<uint8_t> out(size);
    for (size_t i = 0; i < size; ++i) {
      out[i] = static_cast<uint8_t>((i * 17U + seed) & 0xffU);
    }
    return out;
  }

  uint32_t get32(const uint8_t *data) {
    return static_cast<uint32_t>(data[0]) |
           (static_cast<uint32_t>(data[1]) << 8U) |
           (static_cast<uint32_t>(data[2]) << 16U) |
           (static_cast<uint32_t>(data[3]) << 24U);
  }

  struct OpenInfo {
    uint32_t id;
    std::string service;
    std::string metadata;
    bool high_priority;
  };

  struct MemorySide {
    explicit MemorySide(Mux::Role side_role): mux(side_role, make_callbacks(this)) {
    }

    static Mux::Callbacks make_callbacks(MemorySide *self) {
      Mux::Callbacks callbacks;
      callbacks.on_open = [self](uint32_t id, std::string_view service,
                                 std::string_view metadata, bool high_priority) {
        self->opens.push_back(OpenInfo {id, std::string(service), std::string(metadata), high_priority});
        if (self->open_hook) {
          self->open_hook(id);
        }
        return self->accept_opens;
      };
      callbacks.on_accepted = [self](uint32_t id) {
        self->accepted.push_back(id);
        if (self->accepted_hook) {
          self->accepted_hook(id);
        }
      };
      callbacks.on_data = [self](uint32_t id, const uint8_t *data, size_t size) {
        auto &target = self->received[id];
        target.insert(target.end(), data, data + size);
        if (self->auto_consume) {
          self->mux.consume(id, size);
        }
        if (self->data_hook) {
          self->data_hook(id, data, size);
        }
      };
      callbacks.on_writable = [self](uint32_t id) {
        ++self->writable_calls[id];
        if (self->writable_hook) {
          self->writable_hook(id);
        }
      };
      callbacks.on_fin = [self](uint32_t id) {
        self->finished.push_back(id);
        if (self->fin_hook) {
          self->fin_hook(id);
        }
      };
      callbacks.on_reset = [self](uint32_t id, uint32_t code) {
        self->resets.push_back(std::make_pair(id, code));
        if (self->reset_hook) {
          self->reset_hook(id, code);
        }
      };
      return callbacks;
    }

    Mux mux;
    bool accept_opens = true;
    bool auto_consume = true;
    std::vector<OpenInfo> opens;
    std::vector<uint32_t> accepted;
    std::map<uint32_t, std::vector<uint8_t>> received;
    std::vector<uint32_t> finished;
    std::vector<std::pair<uint32_t, uint32_t>> resets;
    std::map<uint32_t, size_t> writable_calls;
    std::function<void(uint32_t)> open_hook;
    std::function<void(uint32_t)> accepted_hook;
    std::function<void(uint32_t, const uint8_t *, size_t)> data_hook;
    std::function<void(uint32_t)> writable_hook;
    std::function<void(uint32_t)> fin_hook;
    std::function<void(uint32_t, uint32_t)> reset_hook;
  };

  bool transfer_one(Mux &from, Mux &to, std::mt19937 &random) {
    if (!from.has_output()) {
      return true;
    }
    std::vector<uint8_t> output(64U * 1024U);
    const size_t capacity = 1 + static_cast<size_t>(random() % output.size());
    const size_t pulled = from.pull(output.data(), capacity);
    size_t position = 0;
    while (position < pulled) {
      const size_t remaining = pulled - position;
      const size_t amount = std::min(remaining, 1 + static_cast<size_t>(random() % 7919U));
      if (!to.receive(output.data() + position, amount)) {
        return false;
      }
      position += amount;
    }
    return true;
  }

  bool pump_all(Mux &first, Mux &second, std::mt19937 &random) {
    for (size_t turn = 0; turn < 1000000; ++turn) {
      if (!first.has_output() && !second.has_output()) {
        return true;
      }
      if ((turn & 1U) == 0) {
        if (!transfer_one(first, second, random) || !transfer_one(second, first, random)) {
          return false;
        }
      }
      else {
        if (!transfer_one(second, first, random) || !transfer_one(first, second, random)) {
          return false;
        }
      }
    }
    return false;
  }

  std::vector<uint8_t> all_output(Mux &mux) {
    std::vector<uint8_t> output;
    std::array<uint8_t, 4096> chunk {};
    while (mux.has_output()) {
      const size_t size = mux.pull(chunk.data(), chunk.size());
      if (size == 0) {
        break;
      }
      output.insert(output.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(size));
    }
    return output;
  }

}  // namespace

TEST(MuxCore, IncrementalOneByteReceiveAndMetadata) {
  MemorySide host(Mux::Role::Host);
  Mux client(Mux::Role::Client, {});
  const uint32_t id = client.open("mic/1", std::string_view("\x01\x00\x02\x03", 4), true);
  ASSERT_EQ(id, 1U);
  const std::vector<uint8_t> opening = all_output(client);
  for (const uint8_t byte : opening) {
    ASSERT_TRUE(host.mux.receive(&byte, 1)) << host.mux.last_error();
  }
  ASSERT_EQ(host.opens.size(), 1U);
  EXPECT_EQ(host.opens[0].service, "mic/1");
  EXPECT_EQ(host.opens[0].metadata, std::string("\x01\x00\x02\x03", 4));
  EXPECT_TRUE(host.opens[0].high_priority);

  const std::vector<uint8_t> acceptance = all_output(host.mux);
  ASSERT_FALSE(acceptance.empty());
  for (const uint8_t byte : acceptance) {
    ASSERT_TRUE(client.receive(&byte, 1)) << client.last_error();
  }
  EXPECT_EQ(client.write(id, bytes(32).data(), 32), 32U);
  const std::vector<uint8_t> outgoing = all_output(client);
  for (const uint8_t byte : outgoing) {
    ASSERT_TRUE(host.mux.receive(&byte, 1)) << host.mux.last_error();
  }
  EXPECT_EQ(host.received[id], bytes(32));
}

TEST(MuxCore, BidirectionalMultiMegabyteIntegrityRandomSplits) {
  MemorySide client(Mux::Role::Client);
  MemorySide host(Mux::Role::Host);
  std::mt19937 random(0x1234abcdU);
  const uint32_t client_id = client.mux.open("clipboard/1", {}, false);
  const uint32_t host_id = host.mux.open("drive/1", {}, false);
  ASSERT_EQ(client_id, 1U);
  ASSERT_EQ(host_id, 2U);
  ASSERT_TRUE(pump_all(client.mux, host.mux, random)) << client.mux.last_error() << host.mux.last_error();

  const std::vector<uint8_t> client_data = bytes(4U * 1024U * 1024U, 0x31);
  const std::vector<uint8_t> host_data = bytes(4U * 1024U * 1024U, 0xa9);
  size_t client_written = 0;
  size_t host_written = 0;
  bool client_finished = false;
  bool host_finished = false;

  for (size_t turn = 0; turn < 1000000; ++turn) {
    if (client_written < client_data.size()) {
      client_written += client.mux.write(client_id, client_data.data() + client_written,
                                         client_data.size() - client_written);
      if (client_written == client_data.size() && !client_finished) {
        client.mux.finish(client_id);
        client_finished = true;
      }
    }
    if (host_written < host_data.size()) {
      host_written += host.mux.write(host_id, host_data.data() + host_written,
                                     host_data.size() - host_written);
      if (host_written == host_data.size() && !host_finished) {
        host.mux.finish(host_id);
        host_finished = true;
      }
    }
    if (client.received[host_id].size() == host_data.size() &&
        host.received[client_id].size() == client_data.size()) {
      break;
    }
    if ((turn & 1U) == 0) {
      ASSERT_TRUE(transfer_one(client.mux, host.mux, random)) << host.mux.last_error();
      ASSERT_TRUE(transfer_one(host.mux, client.mux, random)) << client.mux.last_error();
    }
    else {
      ASSERT_TRUE(transfer_one(host.mux, client.mux, random)) << client.mux.last_error();
      ASSERT_TRUE(transfer_one(client.mux, host.mux, random)) << host.mux.last_error();
    }
    ASSERT_LT(turn, 999999U) << "pipe made no progress";
  }
  ASSERT_TRUE(pump_all(client.mux, host.mux, random));
  EXPECT_EQ(client.received[host_id], host_data);
  EXPECT_EQ(host.received[client_id], client_data);
  EXPECT_EQ(client.finished, std::vector<uint32_t> {host_id});
  EXPECT_EQ(host.finished, std::vector<uint32_t> {client_id});
}

TEST(MuxCore, ReceiveWindowStopsDataAndBoundedSendBuffer) {
  MemorySide client(Mux::Role::Client);
  MemorySide host(Mux::Role::Host);
  host.auto_consume = false;
  std::mt19937 random(0x7722U);
  const uint32_t id = client.mux.open("clipboard/1", {}, false);
  ASSERT_TRUE(pump_all(client.mux, host.mux, random));

  const std::vector<uint8_t> source = bytes(800000, 0x44);
  size_t written = source.size() + 1;
  written = client.mux.write(id, source.data(), source.size());
  EXPECT_EQ(written, send_buffer_limit);
  EXPECT_EQ(client.mux.write(id, source.data() + written, source.size() - written), 0U);

  for (size_t turn = 0; turn < 10000; ++turn) {
    if (written < source.size()) {
      const size_t taken = client.mux.write(id, source.data() + written, source.size() - written);
      written += taken;
      EXPECT_LE(taken, source.size() - written + taken);
    }
    if (!client.mux.has_output() && !host.mux.has_output()) {
      break;
    }
    ASSERT_TRUE(transfer_one(client.mux, host.mux, random));
    ASSERT_TRUE(transfer_one(host.mux, client.mux, random));
  }
  ASSERT_EQ(host.received[id].size(), initial_window);
  EXPECT_EQ(host.received[id], std::vector<uint8_t>(source.begin(), source.begin() + initial_window));
  EXPECT_GE(written, host.received[id].size());

  host.mux.consume(id, 65536);
  for (size_t turn = 0; turn < 10000 && (client.mux.has_output() || host.mux.has_output()); ++turn) {
    if (written < source.size()) {
      written += client.mux.write(id, source.data() + written, source.size() - written);
    }
    ASSERT_TRUE(transfer_one(host.mux, client.mux, random));
    ASSERT_TRUE(transfer_one(client.mux, host.mux, random));
  }
  EXPECT_EQ(host.received[id].size(), initial_window + 65536U);
  EXPECT_EQ(host.received[id], std::vector<uint8_t>(source.begin(), source.begin() + initial_window + 65536U));
}

TEST(MuxCore, HighPriorityPrecedesSaturatedBulkStreamsAndFramesAreBounded) {
  MemorySide client(Mux::Role::Client);
  MemorySide host(Mux::Role::Host);
  std::mt19937 random(0xf11aU);
  const uint32_t bulk_one = client.mux.open("clipboard/1", {}, false);
  const uint32_t bulk_two = client.mux.open("clipboard/1", {}, false);
  const uint32_t audio = client.mux.open("mic/1", {}, true);
  ASSERT_TRUE(pump_all(client.mux, host.mux, random));
  const std::vector<uint8_t> payload = bytes(send_buffer_limit);
  ASSERT_EQ(client.mux.write(bulk_one, payload.data(), payload.size()), payload.size());
  ASSERT_EQ(client.mux.write(bulk_two, payload.data(), payload.size()), payload.size());
  ASSERT_EQ(client.mux.write(audio, payload.data(), 65536), 65536U);

  const std::vector<uint8_t> output = all_output(client.mux);
  ASSERT_GE(output.size(), 12U + 65536U);
  ASSERT_EQ(output[0], 4U);
  EXPECT_EQ(get32(output.data() + 4), audio);
  size_t position = 0;
  while (position < output.size()) {
    ASSERT_LE(position + 12U, output.size());
    const uint8_t type = output[position];
    const uint32_t length = get32(output.data() + position + 8);
    ASSERT_LE(static_cast<size_t>(length), output.size() - position - 12U);
    if (type == 4) {
      EXPECT_LE(length, 16384U);
      if (get32(output.data() + position + 4) == audio) {
        break;
      }
    }
    position += 12U + length;
  }
}

TEST(MuxCore, FinIsHalfCloseAndFollowsBufferedData) {
  MemorySide client(Mux::Role::Client);
  MemorySide host(Mux::Role::Host);
  std::mt19937 random(0x5511U);
  const uint32_t id = client.mux.open("clipboard/1", {}, false);
  ASSERT_TRUE(pump_all(client.mux, host.mux, random));
  const std::vector<uint8_t> payload = bytes(200000, 0x65);
  ASSERT_EQ(client.mux.write(id, payload.data(), payload.size()), payload.size());
  client.mux.finish(id);
  EXPECT_EQ(client.mux.write(id, payload.data(), 1), 0U);
  ASSERT_TRUE(pump_all(client.mux, host.mux, random)) << host.mux.last_error();
  ASSERT_EQ(host.received[id], payload);
  ASSERT_EQ(host.finished, std::vector<uint32_t> {id});

  const std::vector<uint8_t> reply = bytes(9000, 0x99);
  ASSERT_EQ(host.mux.write(id, reply.data(), reply.size()), reply.size());
  host.mux.finish(id);
  ASSERT_TRUE(pump_all(client.mux, host.mux, random));
  EXPECT_EQ(client.received[id], reply);
  EXPECT_EQ(client.finished, std::vector<uint32_t> {id});
  ASSERT_TRUE(pump_all(client.mux, host.mux, random));
  EXPECT_FALSE(client.mux.has_output());
  EXPECT_FALSE(host.mux.has_output());
}

TEST(MuxCore, ResetMidTransferAndLateFramesAreIgnored) {
  MemorySide client(Mux::Role::Client);
  MemorySide host(Mux::Role::Host);
  std::mt19937 random(0x8899U);
  const uint32_t id = client.mux.open("clipboard/1", {}, false);
  ASSERT_TRUE(pump_all(client.mux, host.mux, random));
  const std::vector<uint8_t> payload = bytes(100000);
  ASSERT_EQ(client.mux.write(id, payload.data(), payload.size()), payload.size());
  std::array<uint8_t, 1000> prefix {};
  ASSERT_GT(client.mux.pull(prefix.data(), prefix.size()), 0U);
  ASSERT_TRUE(host.mux.receive(prefix.data(), prefix.size()));
  client.mux.reset(id, 0x12345678U);
  ASSERT_TRUE(pump_all(client.mux, host.mux, random));
  ASSERT_EQ(host.resets.size(), 1U);
  EXPECT_EQ(host.resets[0], std::make_pair(id, 0x12345678U));

  EXPECT_TRUE(client.mux.receive(frame(4, id, {1, 2, 3}).data(), 15));
  const std::vector<uint8_t> credit = window_payload(1024);
  const std::vector<uint8_t> late_window = frame(5, id, credit);
  EXPECT_TRUE(client.mux.receive(late_window.data(), late_window.size()));
  const std::vector<uint8_t> late_fin = frame(6, id);
  EXPECT_TRUE(client.mux.receive(late_fin.data(), late_fin.size()));
  const std::vector<uint8_t> late_accept = frame(2, id, window_payload());
  EXPECT_TRUE(client.mux.receive(late_accept.data(), late_accept.size()));
}

TEST(MuxCore, ReentrantCallbacksCanOpenWriteFinishResetAndConsume) {
  MemorySide client(Mux::Role::Client);
  MemorySide host(Mux::Role::Host);
  std::mt19937 random(0xabc123U);
  uint32_t second_id = 0;
  client.accepted_hook = [&](uint32_t id) {
    if (id == 1) {
      second_id = client.mux.open("mic/1", {}, true);
      const std::vector<uint8_t> hello = bytes(4000, 0x11);
      EXPECT_EQ(client.mux.write(id, hello.data(), hello.size()), hello.size());
      client.mux.finish(id);
    }
  };
  host.auto_consume = false;
  host.data_hook = [&](uint32_t id, const uint8_t *, size_t size) {
    host.mux.consume(id, size);
    const std::vector<uint8_t> reply = bytes(100, 0xee);
    EXPECT_EQ(host.mux.write(id, reply.data(), reply.size()), reply.size());
    host.mux.finish(id);
  };
  client.data_hook = [&](uint32_t id, const uint8_t *, size_t) {
    client.mux.reset(id, 77U);
  };

  ASSERT_EQ(client.mux.open("clipboard/1", {}, false), 1U);
  ASSERT_TRUE(pump_all(client.mux, host.mux, random)) << client.mux.last_error() << host.mux.last_error();
  EXPECT_EQ(second_id, 3U);
  EXPECT_EQ(host.opens.size(), 2U);
  EXPECT_EQ(host.received[1], bytes(4000, 0x11));
  EXPECT_EQ(client.received[1], bytes(100, 0xee));
  client.mux.reset(second_id, 88U);
  ASSERT_TRUE(pump_all(client.mux, host.mux, random));
  // Stream 1 had already finished in both directions when its reset arrived,
  // so only the unfinished stream 3 is reported.
  const std::vector<std::pair<uint32_t, uint32_t>> expected {{3U, 88U}};
  EXPECT_EQ(host.resets, expected);
}

TEST(MuxCore, StreamLimitAndConnectionLossResetExactlyOnce) {
  MemorySide client(Mux::Role::Client);
  std::vector<uint32_t> ids;
  for (size_t i = 0; i < 64; ++i) {
    const uint32_t id = client.mux.open("clipboard/1", {}, false);
    ASSERT_NE(id, 0U);
    ids.push_back(id);
  }
  EXPECT_EQ(client.mux.open("clipboard/1", {}, false), 0U);
  client.mux.connection_lost();
  client.mux.connection_lost();
  ASSERT_EQ(client.resets.size(), ids.size());
  std::map<uint32_t, size_t> counts;
  for (const auto &entry : client.resets) {
    ++counts[entry.first];
    EXPECT_EQ(entry.second, 0U);
  }
  for (const uint32_t id : ids) {
    EXPECT_EQ(counts[id], 1U);
  }
  EXPECT_EQ(client.mux.open("clipboard/1", {}, false), 0U);
}

TEST(MuxCore, RemoteSixtyFifthStreamIsFatal) {
  Mux::Callbacks callbacks;
  callbacks.on_open = [](uint32_t, std::string_view, std::string_view, bool) { return true; };
  Mux host(Mux::Role::Host, std::move(callbacks));
  for (uint32_t id = 1; id <= 127; id += 2) {
    const std::vector<uint8_t> opening = frame(1, id, open_payload());
    ASSERT_TRUE(host.receive(opening.data(), opening.size())) << host.last_error();
    const std::vector<uint8_t> output = all_output(host);
    EXPECT_FALSE(output.empty());
  }
  const std::vector<uint8_t> opening = frame(1, 129, open_payload());
  EXPECT_FALSE(host.receive(opening.data(), opening.size()));
  EXPECT_NE(std::string(host.last_error()).find("too many"), std::string::npos);
}

TEST(MuxCore, PingPongAndControlQueueBacklogIsFatal) {
  Mux client(Mux::Role::Client, {});
  Mux host(Mux::Role::Host, {});
  client.ping(0x0123456789abcdefULL);
  const std::vector<uint8_t> ping = all_output(client);
  ASSERT_EQ(ping.size(), 20U);
  ASSERT_TRUE(host.receive(ping.data(), ping.size()));
  const std::vector<uint8_t> first_pong = all_output(host);
  ASSERT_EQ(first_pong.size(), 20U);
  ASSERT_TRUE(client.receive(first_pong.data(), first_pong.size()));
  EXPECT_EQ(first_pong[0], 9U);
  EXPECT_TRUE(std::equal(first_pong.begin() + 12, first_pong.end(), ping.begin() + 12));

  // A peer that keeps asking but never reads must be cut off.
  const std::vector<uint8_t> unread = frame(8, 0, {0, 1, 2, 3, 4, 5, 6, 7});
  size_t accepted = 0;
  while (accepted < 10000 && host.receive(unread.data(), unread.size())) {
    ++accepted;
  }
  EXPECT_GE(accepted, 64U);
  EXPECT_LE(accepted, 1024U);
  const std::vector<uint8_t> output = all_output(host);
  EXPECT_TRUE(output.empty());
  EXPECT_NE(std::string(host.last_error()).find("control"), std::string::npos);
  (void) client;
}

TEST(MuxProtocol, FatalUnknownType) {
  Mux mux(Mux::Role::Client, {});
  const std::vector<uint8_t> input = frame(10, 0);
  EXPECT_FALSE(mux.receive(input.data(), input.size()));
  EXPECT_NE(std::string(mux.last_error()).find("unknown"), std::string::npos);
}

TEST(MuxProtocol, FatalZeroType) {
  Mux mux(Mux::Role::Client, {});
  const std::vector<uint8_t> input = frame(0, 0);
  EXPECT_FALSE(mux.receive(input.data(), input.size()));
}

TEST(MuxProtocol, FatalNonzeroReserved) {
  Mux mux(Mux::Role::Client, {});
  std::vector<uint8_t> input = frame(8, 0, {0, 1, 2, 3, 4, 5, 6, 7});
  input[2] = 1;
  EXPECT_FALSE(mux.receive(input.data(), input.size()));
  EXPECT_NE(std::string(mux.last_error()).find("reserved"), std::string::npos);
}

TEST(MuxProtocol, FatalOversizeDataLength) {
  Mux mux(Mux::Role::Client, {});
  const std::vector<uint8_t> input = frame(4, 2, std::vector<uint8_t>(65537));
  EXPECT_FALSE(mux.receive(input.data(), input.size()));
}

TEST(MuxProtocol, FatalOversizeControlLength) {
  Mux mux(Mux::Role::Client, {});
  const std::vector<uint8_t> input = frame(8, 0, std::vector<uint8_t>(2049));
  EXPECT_FALSE(mux.receive(input.data(), input.size()));
}

TEST(MuxProtocol, FatalWrongParityId) {
  Mux mux(Mux::Role::Client, {});
  const std::vector<uint8_t> input = frame(1, 3, open_payload());
  EXPECT_FALSE(mux.receive(input.data(), input.size()));
}

TEST(MuxProtocol, FatalZeroId) {
  Mux mux(Mux::Role::Client, {});
  const std::vector<uint8_t> input = frame(1, 0, open_payload());
  EXPECT_FALSE(mux.receive(input.data(), input.size()));
}

TEST(MuxProtocol, FatalReusedId) {
  Mux mux(Mux::Role::Host, {});
  const std::vector<uint8_t> first = frame(1, 1, open_payload());
  ASSERT_TRUE(mux.receive(first.data(), first.size()));
  EXPECT_FALSE(mux.receive(first.data(), first.size()));
}

TEST(MuxProtocol, FatalDataBeyondGrantedWindow) {
  MemorySide client(Mux::Role::Client);
  MemorySide host(Mux::Role::Host);
  host.auto_consume = false;
  std::mt19937 random(0x12U);
  const uint32_t id = client.mux.open("clipboard/1", {}, false);
  ASSERT_TRUE(pump_all(client.mux, host.mux, random));
  std::vector<uint8_t> excessive;
  for (size_t i = 0; i < 4; ++i) {
    const std::vector<uint8_t> item = frame(4, id, std::vector<uint8_t>(65536, 0x42));
    excessive.insert(excessive.end(), item.begin(), item.end());
  }
  const std::vector<uint8_t> last = frame(4, id, {0x42});
  excessive.insert(excessive.end(), last.begin(), last.end());
  EXPECT_FALSE(host.mux.receive(excessive.data(), excessive.size()));
  EXPECT_EQ(host.received[id].size(), initial_window);
}

TEST(MuxProtocol, FatalCreditOverflow) {
  Mux mux(Mux::Role::Client, {});
  ASSERT_EQ(mux.open("clipboard/1", {}, false), 1U);
  std::vector<uint8_t> input = frame(2, 1, window_payload());
  ASSERT_TRUE(mux.receive(input.data(), input.size()));
  input = frame(5, 1, window_payload(1024 * 1024));
  EXPECT_FALSE(mux.receive(input.data(), input.size()));
  EXPECT_NE(std::string(mux.last_error()).find("overflow"), std::string::npos);
}

TEST(MuxProtocol, FatalInitialWindowOverflow) {
  Mux mux(Mux::Role::Host, {});
  const std::vector<uint8_t> input = frame(1, 1, open_payload("clipboard/1", {}, 1024 * 1024 + 1));
  EXPECT_FALSE(mux.receive(input.data(), input.size()));
}

TEST(MuxProtocol, FatalDataBeforeAccept) {
  Mux mux(Mux::Role::Client, {});
  ASSERT_EQ(mux.open("clipboard/1", {}, false), 1U);
  const std::vector<uint8_t> input = frame(4, 1, {1});
  EXPECT_FALSE(mux.receive(input.data(), input.size()));
  EXPECT_NE(std::string(mux.last_error()).find("before ACCEPT"), std::string::npos);
}

TEST(MuxProtocol, FatalWindowBeforeAccept) {
  Mux mux(Mux::Role::Client, {});
  ASSERT_EQ(mux.open("clipboard/1", {}, false), 1U);
  const std::vector<uint8_t> input = frame(5, 1, window_payload(1));
  EXPECT_FALSE(mux.receive(input.data(), input.size()));
  EXPECT_NE(std::string(mux.last_error()).find("before ACCEPT"), std::string::npos);
}

TEST(MuxProtocol, FatalDataAfterFin) {
  Mux mux(Mux::Role::Client, {});
  ASSERT_EQ(mux.open("clipboard/1", {}, false), 1U);
  std::vector<uint8_t> input = frame(2, 1, window_payload());
  ASSERT_TRUE(mux.receive(input.data(), input.size()));
  input = frame(6, 1);
  ASSERT_TRUE(mux.receive(input.data(), input.size()));
  input = frame(4, 1, {1});
  EXPECT_FALSE(mux.receive(input.data(), input.size()));
  EXPECT_NE(std::string(mux.last_error()).find("after FIN"), std::string::npos);
}

TEST(MuxProtocol, DefaultOpenCallbackRejectsWithCodeOne) {
  Mux host(Mux::Role::Host, {});
  std::vector<std::pair<uint32_t, uint32_t>> rejected;
  Mux::Callbacks callbacks;
  callbacks.on_reset = [&](uint32_t id, uint32_t code) {
    rejected.emplace_back(id, code);
  };
  Mux opening_client(Mux::Role::Client, std::move(callbacks));
  ASSERT_EQ(opening_client.open("clipboard/1", {}, false), 1U);
  std::mt19937 random(0x9812U);
  ASSERT_TRUE(pump_all(opening_client, host, random));
  const std::vector<std::pair<uint32_t, uint32_t>> expected {{1, 1}};
  EXPECT_EQ(rejected, expected);
}

TEST(MuxProtocol, UnknownServiceIsRejected) {
  MemorySide host(Mux::Role::Host);
  std::vector<uint32_t> rejected;
  host.accept_opens = true;
  Mux::Callbacks callbacks;
  callbacks.on_reset = [&](uint32_t id, uint32_t code) {
    EXPECT_EQ(id, 1U);
    rejected.push_back(code);
  };
  Mux rejecting_client(Mux::Role::Client, std::move(callbacks));
  ASSERT_EQ(rejecting_client.open("not-allowed/1", {}, false), 1U);
  std::mt19937 random(1U);
  ASSERT_TRUE(pump_all(rejecting_client, host.mux, random));
  EXPECT_EQ(rejected, std::vector<uint32_t> {1U});
  EXPECT_TRUE(host.opens.empty());
}

TEST(MuxHostileInput, TwoHundredThousandRandomAndMutatedBuffersStayBounded) {
  constexpr size_t attempts = 200000;
  constexpr size_t maximum_output = 64 * (12 + 2048);
  std::mt19937 random(0xdecafbadU);
  const std::array<std::vector<uint8_t>, 4> valid {
    frame(8, 0, {0, 1, 2, 3, 4, 5, 6, 7}),
    frame(1, 2, open_payload("clipboard/1", "metadata")),
    frame(1, 2, open_payload("mic/1", {}, 65536), 1),
    frame(9, 0, {7, 6, 5, 4, 3, 2, 1, 0}),
  };

  for (size_t attempt = 0; attempt < attempts; ++attempt) {
    std::vector<uint8_t> input;
    if ((attempt & 1U) == 0) {
      input.resize(static_cast<size_t>(random() % 257U));
      for (uint8_t &byte : input) {
        byte = static_cast<uint8_t>(random() & 0xffU);
      }
    }
    else {
      input = valid[random() % valid.size()];
      const size_t mutations = 1 + static_cast<size_t>(random() % 8U);
      for (size_t mutation = 0; mutation < mutations && !input.empty(); ++mutation) {
        const size_t operation = random() % 3U;
        const size_t position = static_cast<size_t>(random() % input.size());
        if (operation == 0) {
          input[position] = static_cast<uint8_t>(input[position] ^
            static_cast<uint8_t>(1U << (random() % 8U)));
        }
        else if (operation == 1) {
          input.erase(input.begin() + static_cast<std::ptrdiff_t>(position));
        }
        else {
          input.insert(input.begin() + static_cast<std::ptrdiff_t>(position),
                       static_cast<uint8_t>(random() & 0xffU));
        }
      }
    }

    Mux mux(Mux::Role::Client, {});
    bool valid_input = true;
    size_t position = 0;
    while (position < input.size()) {
      const size_t amount = std::min(input.size() - position,
                                     1 + static_cast<size_t>(random() % 37U));
      if (!mux.receive(input.data() + position, amount)) {
        valid_input = false;
        break;
      }
      position += amount;
    }

    size_t produced = 0;
    size_t rounds = 0;
    std::array<uint8_t, 997> output {};
    while (valid_input && mux.has_output() && rounds < 256) {
      const size_t amount = mux.pull(output.data(), output.size());
      ASSERT_NE(amount, 0U) << "stuck output at attempt " << attempt;
      produced += amount;
      ASSERT_LE(produced, maximum_output) << "unbounded output at attempt " << attempt;
      ++rounds;
    }
    ASSERT_LT(rounds, 256U) << "output loop did not stop at attempt " << attempt;
  }
}

namespace {
  // Moves every pending byte between two sides until both are quiet.
  void settle(MemorySide &a, MemorySide &b) {
    std::array<uint8_t, 4096> buffer {};
    for (int round = 0; round < 100000 && (a.mux.has_output() || b.mux.has_output()); ++round) {
      const size_t from_a = a.mux.pull(buffer.data(), buffer.size());
      ASSERT_TRUE(b.mux.receive(buffer.data(), from_a)) << b.mux.last_error();
      const size_t from_b = b.mux.pull(buffer.data(), buffer.size());
      ASSERT_TRUE(a.mux.receive(buffer.data(), from_b)) << a.mux.last_error();
    }
    ASSERT_FALSE(a.mux.has_output() || b.mux.has_output());
  }
}  // namespace

// Each clipboard copy uses one stream. Finished streams must not count against
// the 64-stream limit, or the connection dies after 64 copies.
TEST(ProductivityMuxLifetime, FinishedStreamsAreReleased) {
  MemorySide client {Mux::Role::Client};
  MemorySide host {Mux::Role::Host};
  host.fin_hook = [&host](uint32_t id) { host.mux.finish(id); };
  const auto payload = bytes(1000);

  for (int copy = 0; copy < 1000; ++copy) {
    const uint32_t id = client.mux.open("clipboard/1", "", false);
    ASSERT_NE(id, 0U) << "copy " << copy << ": " << client.mux.last_error();
    ASSERT_EQ(client.mux.write(id, payload.data(), payload.size()), payload.size());
    client.mux.finish(id);
    ASSERT_NO_FATAL_FAILURE(settle(client, host)) << "copy " << copy;
    ASSERT_EQ(host.received[id], payload);
  }
}

// A receiver that handles data in small pieces while its socket is busy must
// not break its own connection, and must return all credit eventually.
TEST(ProductivityMuxLifetime, ManySmallConsumesDoNotOverflowControlQueue) {
  MemorySide client {Mux::Role::Client};
  MemorySide host {Mux::Role::Host};
  host.auto_consume = false;
  const uint32_t id = client.mux.open("drive/1", "", false);
  const auto payload = bytes(3 * initial_window);
  size_t sent = 0;
  size_t handled = 0;

  for (int round = 0; round < 10000 && handled < payload.size(); ++round) {
    sent += client.mux.write(id, payload.data() + sent, payload.size() - sent);
    ASSERT_NO_FATAL_FAILURE(settle(client, host));
    while (handled < host.received[id].size()) {
      const size_t piece = std::min<size_t>(100, host.received[id].size() - handled);
      host.mux.consume(id, piece);
      handled += piece;
    }
  }
  ASSERT_STREQ(host.mux.last_error(), "");
  ASSERT_EQ(handled, payload.size());
  EXPECT_EQ(host.received[id], payload);
}

// Credit and data can cross with a close on the wire, however long ago the
// stream closed. They must be ignored, while ids never opened stay fatal.
TEST(ProductivityMuxLifetime, LateFramesForAnyClosedStreamAreIgnored) {
  MemorySide client {Mux::Role::Client};
  MemorySide host {Mux::Role::Host};
  for (int i = 0; i < 200; ++i) {
    const uint32_t id = client.mux.open("clipboard/1", "", false);
    ASSERT_NO_FATAL_FAILURE(settle(client, host));
    client.mux.reset(id, 7);
    ASSERT_NO_FATAL_FAILURE(settle(client, host));
  }
  for (const uint8_t type : {uint8_t {4}, uint8_t {5}, uint8_t {6}, uint8_t {7}}) {
    const auto payload = type == 6 ? std::vector<uint8_t> {} : window_payload(1);
    const auto late = frame(type, 1, payload);
    EXPECT_TRUE(client.mux.receive(late.data(), late.size())) << int {type} << client.mux.last_error();
    EXPECT_TRUE(host.mux.receive(late.data(), late.size())) << int {type} << host.mux.last_error();
  }
  const auto unknown = frame(5, 9999, window_payload(1));
  EXPECT_FALSE(client.mux.receive(unknown.data(), unknown.size()));
  EXPECT_FALSE(host.mux.receive(unknown.data(), unknown.size()));
}
