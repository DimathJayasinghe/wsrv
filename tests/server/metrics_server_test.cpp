// SPDX-License-Identifier: Apache-2.0
// What a running server counts (ADR-0023 section 4): accepts and every kind of refusal, messages
// and bytes in both directions, how connections ended, across all loops. Real loopback sockets.
#include "base/metrics.hpp"
#include "server/server_builder.hpp"
#include "support/running_server.hpp"
#include "support/tcp_client.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <memory>
#include <numeric>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;
using wsrv::Metric;
using wsrv::Opcode;
using wsrv::test::RunningServer;
using wsrv::test::TcpClient;

class EchoHandler final : public wsrv::IWebSocketHandler {
public:
    void on_text(wsrv::Session& session, std::string_view text) override {
        static_cast<void>(session.send_text(text).has_value());
    }
    void on_binary(wsrv::Session& session, wsrv::ByteView data) override {
        static_cast<void>(session.send_binary(data).has_value());
    }
};

class EchoFactory final : public wsrv::IHandlerFactory {
public:
    std::unique_ptr<wsrv::IWebSocketHandler> create(const wsrv::ConnectionInfo& /*info*/) override {
        return std::make_unique<EchoHandler>();
    }
};

wsrv::ServerBuilder base(EchoFactory& factory, std::size_t threads = 1) {
    wsrv::ServerBuilder builder;
    builder.listen("127.0.0.1", 0).handler_factory(factory);
    builder.config().threads = threads;
    builder.config().handshake.allowed_origins = {"https://app.example.com"};
    builder.config().max_connections_per_ip = 0;  // every client is 127.0.0.1
    builder.config().max_new_connections_per_ip_per_second = 0;
    return builder;
}

template <class Condition>
bool eventually(Condition&& condition, std::chrono::milliseconds limit = 5s) {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < deadline) {
        if (condition()) {
            return true;
        }
        std::this_thread::sleep_for(5ms);
    }
    return condition();
}

std::uint64_t value(RunningServer& running, Metric metric) {
    return running.server().metrics().value(metric);
}

TEST(ServerMetrics, ANormalConversationIsCountedInBothDirections) {
    EchoFactory factory;
    RunningServer running{base(factory)};
    {
        TcpClient client{running.port()};
        ASSERT_TRUE(client.upgrade());
        ASSERT_TRUE(client.send_frame(Opcode::Text, "hello"));
        const auto echoed = client.read_frame();
        ASSERT_TRUE(echoed.has_value());
        ASSERT_TRUE(client.send_frame(Opcode::Binary, std::string(300, 'x')));
        ASSERT_TRUE(client.read_frame().has_value());
        EXPECT_EQ(value(running, Metric::ConnectionsAccepted), 1U);
        EXPECT_TRUE(eventually([&] { return value(running, Metric::MessagesOutBinary) == 1; }));
        EXPECT_EQ(value(running, Metric::MessagesInText), 1U);
        EXPECT_EQ(value(running, Metric::MessagesInBinary), 1U);
        EXPECT_EQ(value(running, Metric::MessagesOutText), 1U);
        // The client may read the echo before the server has finished counting what it sent.
        EXPECT_TRUE(eventually([&] { return value(running, Metric::BytesIn) > 300; }))
            << "the request head and both frames";
        EXPECT_TRUE(eventually([&] { return value(running, Metric::BytesOut) > 300; }))
            << "the 101 and both echoes";
        ASSERT_TRUE(client.send_frame(Opcode::Close, std::string("\x03\xE8", 2)));  // 1000
        ASSERT_TRUE(client.read_frame().has_value());  // our Close back
    }
    EXPECT_TRUE(eventually([&] { return value(running, Metric::CloseNormal) == 1; }));
    EXPECT_EQ(value(running, Metric::CloseAbnormal), 0U);
}

TEST(ServerMetrics, AClientThatVanishesIsAnAbnormalClose) {
    EchoFactory factory;
    RunningServer running{base(factory)};
    {
        TcpClient client{running.port()};
        ASSERT_TRUE(client.upgrade());
    }  // no Close frame
    EXPECT_TRUE(eventually([&] { return value(running, Metric::CloseAbnormal) == 1; }));
    EXPECT_EQ(value(running, Metric::CloseNormal), 0U);
}

TEST(ServerMetrics, AProtocolViolationIsCountedAsAProtocolErrorClose) {
    EchoFactory factory;
    RunningServer running{base(factory)};
    TcpClient client{running.port()};
    ASSERT_TRUE(client.upgrade());
    ASSERT_TRUE(client.send(std::string("\xF0\x00", 2)));  // RSV bits set without an extension
    const auto answer = client.read_frame();               // the server's Close 1002
    ASSERT_TRUE(answer.has_value());
    EXPECT_EQ(answer->opcode, Opcode::Close);
    client.close();
    EXPECT_TRUE(eventually([&] { return value(running, Metric::CloseProtocolError) == 1; }));
}

// Audit roadmap P1.2: "why did my user disconnect" asks for the code, not only its class. The code
// is a closed set (the RFC 6455 codes and one bucket for the application range), so peer data still
// cannot create a series.
TEST(ServerMetrics, EveryCloseIsAlsoCountedByItsExactCode) {
    EchoFactory factory;
    RunningServer running{base(factory)};
    {
        TcpClient client{running.port()};
        ASSERT_TRUE(client.upgrade());
        ASSERT_TRUE(client.send_frame(Opcode::Close, std::string("\x03\xE8", 2)));  // 1000
        ASSERT_TRUE(client.read_frame().has_value());
    }
    {
        TcpClient client{running.port()};
        ASSERT_TRUE(client.upgrade());
    }  // no Close frame: 1006, never sent on the wire
    {
        TcpClient client{running.port()};
        ASSERT_TRUE(client.upgrade());
        ASSERT_TRUE(
            client.send(std::string("\xF0\x00", 2)));  // RSV bits without an extension: 1002
        ASSERT_TRUE(client.read_frame().has_value());
    }
    {
        TcpClient client{running.port()};
        ASSERT_TRUE(client.upgrade());
        ASSERT_TRUE(client.send_frame(Opcode::Close,
                                      std::string("\x0F\xA1", 2)));  // 4001: the application's own
        ASSERT_TRUE(client.read_frame().has_value());
    }
    EXPECT_TRUE(eventually([&] {
        return value(running, Metric::CloseCode1000) == 1 &&
               value(running, Metric::CloseCode1006) == 1 &&
               value(running, Metric::CloseCode1002) == 1 &&
               value(running, Metric::CloseCodeApplication) == 1;
    }));
    EXPECT_EQ(value(running, Metric::CloseCode1001), 0U);
    EXPECT_EQ(value(running, Metric::CloseCodeOther), 0U);
    // The class counters still add up to the same four closes.
    EXPECT_EQ(value(running, Metric::CloseNormal) + value(running, Metric::CloseAbnormal) +
                  value(running, Metric::CloseProtocolError) + value(running, Metric::CloseOther),
              4U);
}

TEST(ServerMetrics, EveryKindOfRefusalHasItsOwnCounter) {
    EchoFactory factory;
    wsrv::ServerBuilder builder = base(factory);
    builder.config().max_connections = 2;
    builder.config().max_connections_per_ip = 0;
    RunningServer running{builder};
    TcpClient first{running.port()};
    TcpClient second{running.port()};
    ASSERT_TRUE(first.upgrade());
    ASSERT_TRUE(second.upgrade());
    TcpClient third{running.port()};  // over the global cap: closed without an answer
    EXPECT_TRUE(eventually([&] { return value(running, Metric::RejectedGlobalCap) == 1; }));
    EXPECT_EQ(value(running, Metric::ConnectionsAccepted), 2U) << "a refusal is not an accept";
    EXPECT_EQ(value(running, Metric::RejectedIpConnections), 0U);
}

TEST(ServerMetrics, PerIpRefusalsAreCountedByReason) {
    EchoFactory factory;
    wsrv::ServerBuilder builder = base(factory);
    builder.config().max_connections_per_ip = 1;
    builder.config().max_new_connections_per_ip_per_second = 0;
    RunningServer running{builder};
    TcpClient first{running.port()};
    ASSERT_TRUE(first.upgrade());
    TcpClient over{running.port()};
    EXPECT_TRUE(eventually([&] { return value(running, Metric::RejectedIpConnections) == 1; }));
    EXPECT_EQ(value(running, Metric::RejectedIpRate), 0U);
    EXPECT_EQ(running.server().ip_limited_connections(), 1U) << "the older accessor still works";

    wsrv::ServerBuilder rate = base(factory);
    rate.config().max_connections_per_ip = 0;
    rate.config().max_new_connections_per_ip_per_second = 1;
    RunningServer fast{rate};
    TcpClient one{fast.port()};
    ASSERT_TRUE(one.upgrade());
    TcpClient two{fast.port()};
    EXPECT_TRUE(eventually([&] { return value(fast, Metric::RejectedIpRate) == 1; }));
}

TEST(ServerMetrics, ARefusedHandshakeIsCounted) {
    EchoFactory factory;
    RunningServer running{base(factory)};
    TcpClient client{running.port()};
    EXPECT_FALSE(client.upgrade("https://evil.example.com"));  // 403: origin not allowed
    EXPECT_TRUE(eventually([&] { return value(running, Metric::HandshakeFailed) == 1; }));
    EXPECT_EQ(value(running, Metric::ConnectionsAccepted), 1U) << "it was accepted, then refused";
}

TEST(ServerMetrics, TheCountsAddUpAcrossLoops) {
    EchoFactory factory;
    RunningServer running{base(factory, 3)};
    std::vector<std::unique_ptr<TcpClient>> clients;
    for (int i = 0; i < 6; ++i) {  // round-robin over three loops
        clients.push_back(std::make_unique<TcpClient>(running.port()));
        ASSERT_TRUE(clients.back()->upgrade());
        ASSERT_TRUE(clients.back()->send_frame(Opcode::Text, "x"));
        ASSERT_TRUE(clients.back()->read_frame().has_value());
    }
    EXPECT_TRUE(eventually([&] { return value(running, Metric::MessagesInText) == 6; }));
    EXPECT_EQ(value(running, Metric::ConnectionsAccepted), 6U);
    EXPECT_EQ(running.server().metrics_gauges().connections_current, 6U);
}

TEST(ServerMetrics, TheTextPageShowsTheLiveNumbers) {
    EchoFactory factory;
    RunningServer running{base(factory)};
    TcpClient client{running.port()};
    ASSERT_TRUE(client.upgrade());
    const std::string text = running.server().metrics_text();
    EXPECT_NE(text.find("wsrv_connections_current 1\n"), std::string::npos) << text;
    EXPECT_NE(text.find("wsrv_connections_total{result=\"accepted\"} 1\n"), std::string::npos)
        << text;
}

}  // namespace

// Histograms of a running server (ADR-0046).
namespace {

using wsrv::Distribution;

std::uint64_t observations(RunningServer& running, Distribution distribution) {
    const wsrv::HistogramSnapshot data = running.server().metrics().histogram(distribution);
    return std::accumulate(data.buckets.begin(), data.buckets.end(), std::uint64_t{0});
}

class SleepyHandler final : public wsrv::IWebSocketHandler {
public:
    void on_text(wsrv::Session& /*session*/, std::string_view /*text*/) override {
        std::this_thread::sleep_for(400ms);  // blocks its loop, which a handler must never do
    }
};

class SleepyFactory final : public wsrv::IHandlerFactory {
public:
    std::unique_ptr<wsrv::IWebSocketHandler> create(const wsrv::ConnectionInfo& /*info*/) override {
        return std::make_unique<SleepyHandler>();
    }
};

TEST(ServerHistograms, ASuccessfulHandshakeAndEachSentMessageAreObserved) {
    EchoFactory factory;
    RunningServer running{base(factory)};
    {
        TcpClient refused{running.port()};
        ASSERT_TRUE(refused.send(std::string_view{"GET / HTTP/1.1\r\nHost: x\r\n\r\n"}));
        ASSERT_TRUE(eventually([&] { return value(running, Metric::HandshakeFailed) == 1; }));
    }
    EXPECT_EQ(observations(running, Distribution::HandshakeSeconds), 0U);
    TcpClient client{running.port()};
    ASSERT_TRUE(client.upgrade());
    EXPECT_TRUE(
        eventually([&] { return observations(running, Distribution::HandshakeSeconds) == 1; }));
    ASSERT_TRUE(client.send_frame(Opcode::Text, "hello"));
    ASSERT_TRUE(client.read_frame().has_value());
    ASSERT_TRUE(client.send_frame(Opcode::Binary, std::string(3000, 'x')));
    ASSERT_TRUE(client.read_frame().has_value());
    EXPECT_TRUE(
        eventually([&] { return observations(running, Distribution::OutboundQueueBytes) == 2; }));
    const auto queue = running.server().metrics().histogram(Distribution::OutboundQueueBytes);
    EXPECT_GE(queue.sum, 3005U);  // at least the two payloads were in the queue
}

TEST(ServerHistograms, ABlockedLoopShowsInTheLagHistogram) {
    SleepyFactory factory;
    wsrv::ServerBuilder builder;
    builder.listen("127.0.0.1", 0).handler_factory(factory);
    builder.config().handshake.allowed_origins = {"https://app.example.com"};
    RunningServer running{std::move(builder)};
    ASSERT_TRUE(
        eventually([&] { return observations(running, Distribution::LoopLagSeconds) >= 2; }));
    TcpClient client{running.port()};
    ASSERT_TRUE(client.upgrade());
    ASSERT_TRUE(client.send_frame(Opcode::Text, "block"));
    // 400 ms of blocking with a 100 ms probe: one sample is at least 250 ms late.
    constexpr std::size_t kOver250ms = 5;
    static_assert(wsrv::kLoopLagBoundsMicros[kOver250ms - 1] == 250'000);
    EXPECT_TRUE(eventually([&] {
        const auto lag = running.server().metrics().histogram(Distribution::LoopLagSeconds);
        return std::accumulate(
                   lag.buckets.begin() + kOver250ms, lag.buckets.end(), std::uint64_t{0}) >= 1;
    }));
}

}  // namespace
