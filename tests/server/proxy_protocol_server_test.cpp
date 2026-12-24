// SPDX-License-Identifier: Apache-2.0
// The PROXY protocol on a real server (ADR-0045). Every client here connects from 127.0.0.1, which
// plays the TCP load balancer: it sends the header, and the header names the client. What must
// hold: the named client is what the application, the per-IP limits and the slot accounting see;
// the header and the request may come in one segment or in pieces; a connection without a valid
// header, or from a peer that is not a listed balancer, is closed without an answer; a balancer's
// health check (LOCAL) is served as the balancer; a CDN in front of the balancer is followed to its
// forwarded header. The TLS case (the header before the ClientHello) is in tls_server_test.cpp.
#include "base/metrics.hpp"
#include "net/endpoint.hpp"
#include "server/client_ip.hpp"
#include "server/config.hpp"
#include "server/server_builder.hpp"
#include "support/running_server.hpp"
#include "support/tcp_client.hpp"

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;
using wsrv::Metric;
using wsrv::test::RunningServer;
using wsrv::test::TcpClient;

constexpr std::string_view kAlice = "PROXY TCP4 203.0.113.7 192.0.2.10 56324 443\r\n";
constexpr std::string_view kBob = "PROXY TCP4 203.0.113.8 192.0.2.10 40000 443\r\n";

/// Remembers the peer address every connection was announced with.
class PeerRecorder final : public wsrv::IHandlerFactory {
public:
    std::unique_ptr<wsrv::IWebSocketHandler> create(const wsrv::ConnectionInfo& info) override {
        const std::lock_guard<std::mutex> lock{mutex_};
        peers_.push_back(wsrv::format_endpoint(info.peer));
        return std::make_unique<wsrv::IWebSocketHandler>();
    }
    std::vector<std::string> peers() {
        const std::lock_guard<std::mutex> lock{mutex_};
        return peers_;
    }

private:
    std::mutex mutex_;
    std::vector<std::string> peers_;
};

/// `balancers` may send the PROXY header (proxy_protocol_from); `proxies` are whose forwarded
/// header is believed (trusted_proxy): two lists, two powers (ADR-0045 section 2).
wsrv::ServerBuilder behind_balancer(PeerRecorder& factory,
                                    std::size_t per_ip = 0,
                                    std::vector<std::string> balancers = {"127.0.0.0/8"},
                                    std::vector<std::string> proxies = {}) {
    wsrv::ServerBuilder builder;
    builder.listen("127.0.0.1", 0).handler_factory(factory);
    wsrv::ServerConfig& config = builder.config();
    config.handshake.allowed_origins = {"https://app.example.com"};
    config.proxy_protocol = true;
    config.max_connections_per_ip = per_ip;
    config.max_new_connections_per_ip_per_second = 0;
    for (const std::string& text : balancers) {
        config.proxy_protocol_from.push_back(*wsrv::parse_ip_net(text));
    }
    for (const std::string& text : proxies) {
        config.trusted_proxies.push_back(*wsrv::parse_ip_net(text));
    }
    return builder;
}

bool upgraded(TcpClient& client, std::string_view header, std::string_view extra_headers = {}) {
    return client.send(header) && client.upgrade_head(extra_headers).rfind("HTTP/1.1 101 ", 0) == 0;
}

/// The server closed the connection and never wrote a byte.
bool closed_without_an_answer(TcpClient& client) {
    return client.read_all().empty() && client.wait_for_eof();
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

std::string v2_proxy_tcp6() {
    // 2001:db8::7 port 80 -> 2001:db8::1 port 443 (spec section 2.2, protocol byte 0x21)
    std::string header{"\r\n\r\n\0\r\nQUIT\n", 12};
    header += '\x21';
    header += '\x21';
    header += '\0';
    header += '\x24';  // 36 bytes of addresses
    std::array<char, 36> block{};
    block[0] = '\x20';
    block[1] = '\x01';
    block[2] = '\x0d';
    block[3] = '\xb8';
    block[15] = '\x07';
    block[16] = '\x20';
    block[17] = '\x01';
    block[18] = '\x0d';
    block[19] = '\xb8';
    block[31] = '\x01';
    block[33] = '\x50';
    block[34] = '\x01';
    block[35] = '\xbb';
    header.append(block.data(), block.size());
    return header;
}

std::string v2_local() {
    std::string header{"\r\n\r\n\0\r\nQUIT\n", 12};
    header += '\x20';  // version 2, LOCAL
    header += '\0';
    header += '\0';
    header += '\0';
    return header;
}

TEST(ProxyProtocolServer, TheHeaderNamesTheClientTheApplicationSees) {
    PeerRecorder factory;
    RunningServer running{behind_balancer(factory)};
    TcpClient client{running.port()};
    ASSERT_TRUE(upgraded(client, kAlice));
    EXPECT_TRUE(eventually([&] { return factory.peers().size() == 1; }));
    EXPECT_EQ(factory.peers().at(0), "203.0.113.7:56324");
}

TEST(ProxyProtocolServer, HeaderAndRequestInOneSegmentAreBothRead) {
    // The usual case: the balancer's header and the client's first bytes arrive together. The
    // bytes behind the header must not wait for an epoll edge that never comes again.
    PeerRecorder factory;
    RunningServer running{behind_balancer(factory)};
    TcpClient client{running.port()};
    ASSERT_TRUE(client.send(std::string{kAlice} + TcpClient::upgrade_request()));
    EXPECT_EQ(client.read_http_head().rfind("HTTP/1.1 101 ", 0), 0U);
}

TEST(ProxyProtocolServer, AHeaderSplitAcrossSegmentsIsWaitedFor) {
    PeerRecorder factory;
    RunningServer running{behind_balancer(factory)};
    TcpClient client{running.port()};
    ASSERT_TRUE(client.send(kAlice.substr(0, 9)));
    std::this_thread::sleep_for(50ms);
    ASSERT_TRUE(client.send(kAlice.substr(9, 20)));
    std::this_thread::sleep_for(50ms);
    ASSERT_TRUE(client.send(std::string{kAlice.substr(29)} + TcpClient::upgrade_request()));
    EXPECT_EQ(client.read_http_head().rfind("HTTP/1.1 101 ", 0), 0U);
    EXPECT_TRUE(eventually([&] { return factory.peers().size() == 1; }));
    EXPECT_EQ(factory.peers().at(0), "203.0.113.7:56324");
}

TEST(ProxyProtocolServer, AVersionTwoHeaderNamesAnIpv6Client) {
    PeerRecorder factory;
    RunningServer running{behind_balancer(factory)};
    TcpClient client{running.port()};
    ASSERT_TRUE(upgraded(client, v2_proxy_tcp6()));
    EXPECT_TRUE(eventually([&] { return factory.peers().size() == 1; }));
    EXPECT_EQ(factory.peers().at(0), "[2001:db8::7]:80");
}

TEST(ProxyProtocolServer, ABalancerHealthCheckIsServedAsTheBalancer) {
    PeerRecorder factory;
    RunningServer running{behind_balancer(factory)};
    TcpClient client{running.port()};
    ASSERT_TRUE(upgraded(client, v2_local()));
    EXPECT_TRUE(eventually([&] { return factory.peers().size() == 1; }));
    EXPECT_EQ(factory.peers().at(0).rfind("127.0.0.1:", 0), 0U) << factory.peers().at(0);
}

TEST(ProxyProtocolServer, AHeaderThatNamesNobodyNeverLetsTheClientNameItself) {
    // PROXY UNKNOWN and a v2 LOCAL name no client, so the TCP peer (the balancer) stays. A TCP
    // balancer never writes X-Forwarded-For: one in the request is the client's own claim, and the
    // balancer being in trusted_proxy must not make it believed.
    PeerRecorder factory;
    RunningServer running{behind_balancer(factory, 1)};
    TcpClient first{running.port()};
    ASSERT_TRUE(upgraded(first, "PROXY UNKNOWN\r\n", "X-Forwarded-For: 203.0.113.1\r\n"));
    EXPECT_TRUE(eventually([&] { return factory.peers().size() == 1; }));
    EXPECT_EQ(factory.peers().at(0).rfind("127.0.0.1:", 0), 0U) << factory.peers().at(0);

    TcpClient second{running.port()};
    ASSERT_TRUE(second.send(v2_local()));
    const std::string head = second.upgrade_head("X-Forwarded-For: 203.0.113.2\r\n");
    EXPECT_EQ(head.rfind("HTTP/1.1 429 ", 0), 0U) << "both are the balancer, which has one slot";
}

TEST(ProxyProtocolServer, AConnectionWithoutAHeaderIsClosedWithoutAnAnswer) {
    PeerRecorder factory;
    RunningServer running{behind_balancer(factory)};
    TcpClient client{running.port()};
    ASSERT_TRUE(client.send(TcpClient::upgrade_request()));  // spec: no guessing
    EXPECT_TRUE(closed_without_an_answer(client));
    EXPECT_TRUE(eventually(
        [&] { return running.server().metrics().value(Metric::RejectedProxyHeader) == 1; }));
    EXPECT_TRUE(factory.peers().empty());
}

TEST(ProxyProtocolServer, ABalancerThatSendsNothingIsClosedAtTheHandshakeTimeout) {
    PeerRecorder factory;
    wsrv::ServerBuilder builder = behind_balancer(factory);
    builder.config().handshake_timeout = 300ms;
    RunningServer running{std::move(builder)};
    TcpClient client{running.port()};
    const auto started = std::chrono::steady_clock::now();
    EXPECT_TRUE(closed_without_an_answer(client));
    EXPECT_LT(std::chrono::steady_clock::now() - started, 3s);
}

TEST(ProxyProtocolServer, APeerThatIsNotAListedBalancerIsClosedAtAccept) {
    // 127.0.0.1 is not inside 10.0.0.0/8: it may not name an address, and cannot be served
    // without a header either.
    PeerRecorder factory;
    RunningServer running{behind_balancer(factory, 0, {"10.0.0.0/8"})};
    TcpClient client{running.port()};
    static_cast<void>(client.send(std::string{kAlice} + TcpClient::upgrade_request()));
    EXPECT_TRUE(closed_without_an_answer(client));
    EXPECT_TRUE(eventually(
        [&] { return running.server().metrics().value(Metric::RejectedProxyUntrusted) == 1; }));
    EXPECT_TRUE(factory.peers().empty());
}

TEST(ProxyProtocolServer, ThePerIpLimitCountsTheClientTheHeaderNamesNotTheBalancer) {
    PeerRecorder factory;
    RunningServer running{behind_balancer(factory, 1)};
    TcpClient alice{running.port()};
    ASSERT_TRUE(upgraded(alice, kAlice));
    TcpClient bob{running.port()};
    EXPECT_TRUE(upgraded(bob, kBob)) << "another client behind the same balancer has its own slot";

    TcpClient alice_again{running.port()};
    ASSERT_TRUE(alice_again.send(std::string{kAlice} + TcpClient::upgrade_request()));
    // Refused when the header is read, before the HTTP parser. On a plain listener the client gets
    // the prebuilt 429 of an accept-time refusal (ADR-0021 amendment A1); behind TLS only the
    // close.
    EXPECT_EQ(alice_again.read_http_head().rfind("HTTP/1.1 429 ", 0), 0U);
    EXPECT_TRUE(alice_again.wait_for_eof());
    EXPECT_TRUE(eventually(
        [&] { return running.server().metrics().value(Metric::RejectedIpConnections) == 1; }));
}

TEST(ProxyProtocolServer, TheSlotComesBackWhenTheConnectionEnds) {
    PeerRecorder factory;
    RunningServer running{behind_balancer(factory, 1)};
    {
        TcpClient first{running.port()};
        ASSERT_TRUE(upgraded(first, kAlice));
    }
    EXPECT_TRUE(eventually([&] {
        TcpClient next{running.port()};
        return upgraded(next, kAlice);
    }));
}

TEST(ProxyProtocolServer, ASlotTakenAtTheHeaderComesBackWhenTheHandshakeFails) {
    PeerRecorder factory;
    RunningServer running{behind_balancer(factory, 1)};
    {
        TcpClient broken{running.port()};
        ASSERT_TRUE(broken.send(std::string{kAlice} + "GET / HTTP/1.0\r\n\r\n"));  // refused: 400
        EXPECT_FALSE(broken.read_http_head().empty());
        EXPECT_TRUE(broken.wait_for_eof());
    }
    EXPECT_TRUE(eventually([&] {
        TcpClient next{running.port()};
        return upgraded(next, kAlice);
    }));
}

TEST(ProxyProtocolServer, ACdnInFrontOfTheBalancerIsFollowedToItsForwardedHeader) {
    // The header names 198.51.100.5, which is itself a listed proxy (a CDN edge): its
    // X-Forwarded-For names the client, as for a direct connection from it (ADR-0029).
    PeerRecorder factory;
    RunningServer running{behind_balancer(factory, 1, {"127.0.0.0/8"}, {"198.51.100.0/24"})};
    TcpClient client{running.port()};
    ASSERT_TRUE(upgraded(client,
                         "PROXY TCP4 198.51.100.5 192.0.2.10 1234 443\r\n",
                         "X-Forwarded-For: 203.0.113.50\r\n"));
    EXPECT_TRUE(eventually([&] { return factory.peers().size() == 1; }));
    EXPECT_EQ(factory.peers().at(0), "203.0.113.50:0");

    TcpClient same_client{running.port()};
    const std::string refused = [&] {
        static_cast<void>(same_client.send("PROXY TCP4 198.51.100.6 192.0.2.10 1235 443\r\n"));
        return same_client.upgrade_head("X-Forwarded-For: 203.0.113.50\r\n");
    }();
    EXPECT_EQ(refused.rfind("HTTP/1.1 429 ", 0), 0U) << "one slot per client, through any edge";
}

TEST(ProxyProtocolServer, ASourceInsideTheBalancerRangeCannotNameItselfWithAForwardedHeader) {
    // The spoof the second list closes: a client behind an internal balancer, whose own address is
    // inside the balancers' range, adds X-Forwarded-For. Only trusted_proxy (empty here) decides
    // whose forwarded header is believed, so the header's source stays the client.
    PeerRecorder factory;
    RunningServer running{behind_balancer(factory, 1, {"127.0.0.0/8", "10.0.0.0/16"})};
    TcpClient client{running.port()};
    ASSERT_TRUE(upgraded(
        client, "PROXY TCP4 10.0.5.7 10.0.0.1 40000 443\r\n", "X-Forwarded-For: 203.0.113.99\r\n"));
    EXPECT_TRUE(eventually([&] { return factory.peers().size() == 1; }));
    EXPECT_EQ(factory.peers().at(0), "10.0.5.7:40000");
}

TEST(ProxyProtocolServer, AForwardedHeaderProxyIsNotABalancer) {
    // In trusted_proxy, not in proxy_protocol_from: on a PROXY listener it may not connect.
    PeerRecorder factory;
    RunningServer running{behind_balancer(factory, 0, {"10.0.0.0/8"}, {"127.0.0.0/8"})};
    TcpClient client{running.port()};
    static_cast<void>(client.send(std::string{kAlice} + TcpClient::upgrade_request()));
    EXPECT_TRUE(closed_without_an_answer(client));
    EXPECT_TRUE(eventually(
        [&] { return running.server().metrics().value(Metric::RejectedProxyUntrusted) == 1; }));
}

TEST(ProxyProtocolServer, TheSwitchNeedsItsOwnListOfBalancersAndNeverEveryAddress) {
    wsrv::ServerConfig config;
    config.proxy_protocol = true;
    EXPECT_FALSE(wsrv::validate(config).has_value());
    config.trusted_proxies.push_back(*wsrv::parse_ip_net("10.0.0.0/8"));
    EXPECT_FALSE(wsrv::validate(config).has_value()) << "trusted_proxy is not the balancer list";
    config.proxy_protocol_from.push_back(*wsrv::parse_ip_net("10.0.0.0/8"));
    EXPECT_TRUE(wsrv::validate(config).has_value());
    for (const char* everyone : {"0.0.0.0/0", "::/0", "::ffff:0:0/96", "::/80"}) {
        wsrv::ServerConfig wide = config;
        wide.proxy_protocol_from.push_back(*wsrv::parse_ip_net(everyone));
        EXPECT_FALSE(wsrv::validate(wide).has_value()) << everyone;
    }
    wsrv::ServerConfig off = config;
    off.proxy_protocol = false;
    EXPECT_FALSE(wsrv::validate(off).has_value()) << "balancers listed without the switch";
}

}  // namespace
