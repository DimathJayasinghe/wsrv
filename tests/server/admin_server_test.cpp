// SPDX-License-Identifier: Apache-2.0
// The admin listener on a running server (ADR-0023 section 3): the three pages over real
// sockets, and the bounds that keep it from being a weak spot: a few clients at once, a deadline
// for a request that never ends, a size limit for its head, and off unless asked for.
#include "server/server_builder.hpp"
#include "support/fakes.hpp"
#include "support/running_server.hpp"
#include "support/tcp_client.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {

using namespace std::chrono_literals;
using wsrv::test::RunningServer;
using wsrv::test::TcpClient;

class SilentFactory final : public wsrv::IHandlerFactory {
public:
    std::unique_ptr<wsrv::IWebSocketHandler> create(const wsrv::ConnectionInfo& /*info*/) override {
        return std::make_unique<wsrv::IWebSocketHandler>();
    }
};

wsrv::ServerBuilder with_admin(SilentFactory& factory) {
    wsrv::ServerBuilder builder;
    builder.listen("127.0.0.1", 0).handler_factory(factory).admin("127.0.0.1", 0);
    builder.config().handshake.allowed_origins = {"https://app.example.com"};
    builder.config().max_connections_per_ip = 0;
    builder.config().max_new_connections_per_ip_per_second = 0;
    return builder;
}

/// A plain blocking client: connect, optionally send, read until the server closes (or `limit`).
class Raw {
public:
    explicit Raw(std::uint16_t port) {
        fd_ = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(port);
        ::inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
        connected_ = ::connect(fd_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0;
    }
    Raw(const Raw&) = delete;
    Raw& operator=(const Raw&) = delete;
    ~Raw() {
        if (fd_ >= 0) {
            ::close(fd_);
        }
    }
    [[nodiscard]] bool connected() const {
        return connected_;
    }
    void send(const std::string& bytes) const {
        static_cast<void>(::send(fd_, bytes.data(), bytes.size(), MSG_NOSIGNAL));
    }
    /// Everything until the server closes; `closed` tells whether it did within `limit`.
    std::string read_all(bool& closed, std::chrono::milliseconds limit = 3s) const {
        std::string out;
        const auto deadline = std::chrono::steady_clock::now() + limit;
        closed = false;
        while (std::chrono::steady_clock::now() < deadline) {
            pollfd entry{fd_, POLLIN, 0};
            if (::poll(&entry, 1, 50) <= 0) {
                continue;
            }
            std::array<char, 4096> buffer{};
            const ssize_t got = ::recv(fd_, buffer.data(), buffer.size(), 0);
            if (got <= 0) {
                closed = true;
                break;
            }
            out.append(buffer.data(), static_cast<std::size_t>(got));
        }
        return out;
    }

private:
    int fd_ = -1;
    bool connected_ = false;
};

std::string get(std::uint16_t port, const std::string& request) {
    Raw client{port};
    EXPECT_TRUE(client.connected());
    client.send(request);
    bool closed = false;
    const std::string response = client.read_all(closed);
    EXPECT_TRUE(closed) << "the admin answer ends with a close";
    return response;
}

TEST(AdminServer, MetricsHealthzAndReadyzAnswerOverHttp) {
    SilentFactory factory;
    RunningServer running{with_admin(factory)};
    const std::uint16_t port = running.server().admin_endpoint()->port;
    ASSERT_NE(port, 0);
    TcpClient websocket{running.port()};
    ASSERT_TRUE(websocket.upgrade());

    const std::string metrics = get(port, "GET /metrics HTTP/1.1\r\nHost: x\r\n\r\n");
    EXPECT_EQ(metrics.rfind("HTTP/1.1 200 OK\r\n", 0), 0U) << metrics;
    EXPECT_NE(metrics.find("wsrv_connections_current 1\n"), std::string::npos) << metrics;
    EXPECT_NE(metrics.find("wsrv_connections_total{result=\"accepted\"} 1\n"), std::string::npos);
    EXPECT_EQ(get(port, "GET /healthz HTTP/1.1\r\n\r\n").rfind("HTTP/1.1 200 OK\r\n", 0), 0U);
    EXPECT_EQ(get(port, "GET /readyz HTTP/1.1\r\n\r\n").rfind("HTTP/1.1 200 OK\r\n", 0), 0U);
    EXPECT_EQ(get(port, "GET /nope HTTP/1.1\r\n\r\n").rfind("HTTP/1.1 404 ", 0), 0U);
}

TEST(AdminServer, TheAdminPortDoesNotSpeakWebSocketAndTheWebSocketPortDoesNotServeMetrics) {
    SilentFactory factory;
    RunningServer running{with_admin(factory)};
    const std::uint16_t admin_port = running.server().admin_endpoint()->port;
    const std::string upgrade = get(admin_port,
                                    "GET /metrics HTTP/1.1\r\nUpgrade: websocket\r\n"
                                    "Connection: Upgrade\r\n\r\n");
    EXPECT_EQ(upgrade.rfind("HTTP/1.1 200 OK\r\n", 0), 0U) << "plain page, no 101";
    // Not find("101"): the metrics page is part of this answer and its series (the close code 1011,
    // the byte counts) may contain those digits. What an upgrade would add is these two.
    EXPECT_EQ(upgrade.find("Switching Protocols"), std::string::npos);
    EXPECT_EQ(upgrade.find("Sec-WebSocket-Accept"), std::string::npos);
    Raw other{running.port()};
    other.send("GET /metrics HTTP/1.1\r\nHost: x\r\n\r\n");
    bool closed = false;
    const std::string answer = other.read_all(closed);
    EXPECT_EQ(answer.find("wsrv_connections"), std::string::npos)
        << "metrics only on the admin port";
}

TEST(AdminServer, ItIsOffUnlessAskedFor) {
    SilentFactory factory;
    wsrv::ServerBuilder builder;
    builder.listen("127.0.0.1", 0).handler_factory(factory);
    RunningServer running{builder};
    EXPECT_FALSE(running.server().admin_endpoint().has_value());
}

TEST(AdminServer, ReadyzGoesTo503WhenShutdownBeginsButLivenessStays) {
    SilentFactory factory;
    wsrv::ServerBuilder builder = with_admin(factory);
    builder.config().shutdown_grace = 3s;
    RunningServer running{builder};
    const std::uint16_t port = running.server().admin_endpoint()->port;
    TcpClient websocket{running.port()};
    ASSERT_TRUE(websocket.upgrade());  // keeps the server in its grace period
    ASSERT_TRUE(running.server().request_shutdown().has_value());
    bool not_ready = false;
    for (int i = 0; i < 100 && !not_ready; ++i) {
        not_ready = get(port, "GET /readyz HTTP/1.1\r\n\r\n").rfind("HTTP/1.1 503 ", 0) == 0;
        if (!not_ready) {
            std::this_thread::sleep_for(20ms);
        }
    }
    EXPECT_TRUE(not_ready);
    EXPECT_EQ(get(port, "GET /healthz HTTP/1.1\r\n\r\n").rfind("HTTP/1.1 200 OK\r\n", 0), 0U);
}

TEST(AdminServer, ARequestThatNeverEndsIsDroppedAtTheDeadline) {  // T2 on the admin port
    SilentFactory factory;
    wsrv::ServerBuilder builder = with_admin(factory);
    builder.config().admin_request_timeout = 300ms;
    RunningServer running{builder};
    Raw slow{running.server().admin_endpoint()->port};
    ASSERT_TRUE(slow.connected());
    slow.send("GET /metrics HTTP/1.1\r\nHost: x\r\n");  // no blank line, ever
    bool closed = false;
    const std::string rest = slow.read_all(closed, 3s);
    EXPECT_TRUE(closed);
    EXPECT_TRUE(rest.empty()) << "no answer for half a request";
}

TEST(AdminServer, AnOversizedHeadIsAnswered400AndClosed) {
    SilentFactory factory;
    RunningServer running{with_admin(factory)};
    Raw big{running.server().admin_endpoint()->port};
    ASSERT_TRUE(big.connected());
    big.send("GET /metrics HTTP/1.1\r\nX-Pad: " + std::string(6000, 'a'));  // never ends either
    bool closed = false;
    const std::string answer = big.read_all(closed);
    EXPECT_TRUE(closed);
    EXPECT_EQ(answer.rfind("HTTP/1.1 400 ", 0), 0U) << answer;
}

// Audit finding F2: with refuse-the-newcomer, `admin_max_connections` silent clients that have sent
// nothing keep every probe out for as long as they reconnect (the deadline is 5 s), and an
// orchestrator that cannot get `/healthz` answered restarts a healthy server. A full port now
// makes room for the newcomer by dropping the OLDEST client; no client here has earned a slot
// (there is no credential to give before the request is read), so age is the fair rule.
TEST(AdminServer, AFullPortMakesRoomForANewcomerByDroppingTheOldestClient) {
    SilentFactory factory;
    wsrv::ServerBuilder builder = with_admin(factory);
    builder.config().admin_max_connections = 2;
    RunningServer running{builder};
    const std::uint16_t port = running.server().admin_endpoint()->port;
    Raw oldest{port};
    Raw newer{port};
    ASSERT_TRUE(oldest.connected());
    ASSERT_TRUE(newer.connected());
    std::this_thread::sleep_for(100ms);  // both are registered with the loop, neither has spoken

    // A probe arrives while both slots are held by silent clients: it is served.
    EXPECT_EQ(get(port, "GET /healthz HTTP/1.1\r\n\r\n").rfind("HTTP/1.1 200 OK\r\n", 0), 0U);

    bool closed = false;
    const std::string nothing = oldest.read_all(closed, 2s);
    EXPECT_TRUE(closed) << "the oldest silent client made room and was dropped";
    EXPECT_TRUE(nothing.empty());

    newer.send("GET /healthz HTTP/1.1\r\n\r\n");  // the newer silent client kept its slot
    EXPECT_EQ(newer.read_all(closed).rfind("HTTP/1.1 200 OK\r\n", 0), 0U);
}

TEST(AdminServer, ASteadyStreamOfSilentClientsDoesNotKeepProbesOut) {
    SilentFactory factory;
    wsrv::ServerBuilder builder = with_admin(factory);
    builder.config().admin_max_connections = 4;
    RunningServer running{builder};
    const std::uint16_t port = running.server().admin_endpoint()->port;
    std::vector<std::unique_ptr<Raw>> attackers;
    int refused = 0;
    for (int round = 0; round < 40; ++round) {
        for (int i = 0; i < 4; ++i) {  // the attacker refills every slot before each probe
            attackers.push_back(std::make_unique<Raw>(port));
        }
        std::this_thread::sleep_for(10ms);
        if (get(port, "GET /healthz HTTP/1.1\r\n\r\n").rfind("HTTP/1.1 200 OK\r\n", 0) != 0) {
            ++refused;
        }
    }
    EXPECT_EQ(refused, 0) << "every probe was served although the port was full each time";
}

TEST(AdminServer, AFinishedRequestFreesItsSlot) {
    SilentFactory factory;
    wsrv::ServerBuilder builder = with_admin(factory);
    builder.config().admin_max_connections = 1;
    RunningServer running{builder};
    const std::uint16_t port = running.server().admin_endpoint()->port;
    for (int i = 0; i < 25; ++i) {  // far more requests than slots, one after the other
        ASSERT_EQ(get(port, "GET /healthz HTTP/1.1\r\n\r\n").rfind("HTTP/1.1 200 OK\r\n", 0), 0U)
            << i;
    }
}

TEST(AdminServer, AnAdminPortThatIsAlreadyTakenIsAStartupError) {  // EC-N20
    SilentFactory factory;
    RunningServer running{with_admin(factory)};
    wsrv::ServerBuilder clash;
    clash.listen("127.0.0.1", 0).handler_factory(factory).admin("127.0.0.1", running.port());
    EXPECT_THROW(static_cast<void>(clash.build()), wsrv::ConfigError);
}

TEST(AdminServer, TheConfigurationBoundsAreChecked) {
    SilentFactory factory;
    wsrv::ServerBuilder zero = with_admin(factory);
    zero.config().admin_max_connections = 0;
    EXPECT_THROW(static_cast<void>(zero.build()), wsrv::ConfigError);
    wsrv::ServerBuilder many = with_admin(factory);
    many.config().admin_max_connections = 1000;
    EXPECT_THROW(static_cast<void>(many.build()), wsrv::ConfigError);
    wsrv::ServerBuilder never = with_admin(factory);
    never.config().admin_request_timeout = 0ms;
    EXPECT_THROW(static_cast<void>(never.build()), wsrv::ConfigError);
}

// ADR-0041: the optional bearer token on /metrics, on a running server and real sockets.

const std::string kAdminToken =
    "wsrv1_4f2a9c0b7e1d3a5c8b6f0e2d4a6c8e0b1d3f5a7c9e1b3d5f7a9c1e3b5d7f9a1c_deadbeef";

std::string metrics_request(const std::string& header = {}) {
    return "GET /metrics HTTP/1.1\r\nHost: wsrvd\r\n" + header + "\r\n";
}

// Audit finding G1: the daemon's health pages said nothing about the one thing a sidecar cannot
// work without, the application on the other end of its IPC link. The host that owns the server
// (wsrvd) may add lines to `/metrics` and may hold `/readyz` back; `/healthz` is liveness and never
// changes.
TEST(AdminServerExtension, ItsMetricLinesAreAppendedAndItsReadinessIsAndedWithTheServers) {
    SilentFactory factory;
    std::atomic<bool> up{true};
    wsrv::AdminExtension extension;
    extension.metrics_text = [&up] {
        return std::string{
                   "# HELP wsrv_test_flag A flag the host owns.\n# TYPE wsrv_test_flag gauge\n"
                   "wsrv_test_flag "} +
               (up.load() ? "1\n" : "0\n");
    };
    extension.ready = [&up] { return up.load(); };
    wsrv::ServerBuilder builder = with_admin(factory);
    builder.admin_extension(extension);
    RunningServer running{builder};
    const std::uint16_t port = running.server().admin_endpoint()->port;

    const std::string metrics = get(port, "GET /metrics HTTP/1.1\r\n\r\n");
    EXPECT_NE(metrics.find("wsrv_connections_current"), std::string::npos)
        << "the server's own lines stay";
    EXPECT_NE(metrics.find("\nwsrv_test_flag 1\n"), std::string::npos) << metrics;
    EXPECT_EQ(get(port, "GET /readyz HTTP/1.1\r\n\r\n").rfind("HTTP/1.1 200 OK\r\n", 0), 0U);

    up = false;
    EXPECT_NE(get(port, "GET /metrics HTTP/1.1\r\n\r\n").find("\nwsrv_test_flag 0\n"),
              std::string::npos);
    EXPECT_EQ(get(port, "GET /readyz HTTP/1.1\r\n\r\n").rfind("HTTP/1.1 503 ", 0), 0U)
        << "the host says it is not ready";
    EXPECT_EQ(get(port, "GET /healthz HTTP/1.1\r\n\r\n").rfind("HTTP/1.1 200 OK\r\n", 0), 0U)
        << "liveness is the process, not the host's readiness";
}

TEST(AdminServerExtension, WithoutOneThePagesAreWhatTheyWere) {
    SilentFactory factory;
    wsrv::ServerBuilder builder = with_admin(factory);
    RunningServer running{builder};
    const std::uint16_t port = running.server().admin_endpoint()->port;
    EXPECT_EQ(get(port, "GET /readyz HTTP/1.1\r\n\r\n").rfind("HTTP/1.1 200 OK\r\n", 0), 0U);
    EXPECT_EQ(get(port, "GET /metrics HTTP/1.1\r\n\r\n").find("wsrv_test_flag"), std::string::npos);
}

TEST(AdminServerToken, MetricsNeedTheTokenAndTheProbesDoNot) {
    SilentFactory factory;
    wsrv::ServerBuilder builder;
    builder.listen("127.0.0.1", 0).handler_factory(factory).admin("127.0.0.1", 0, kAdminToken);
    builder.config().handshake.allowed_origins = {"https://app.example.com"};
    RunningServer running{builder};
    const std::uint16_t port = running.server().admin_endpoint()->port;

    const std::string refused = get(port, metrics_request());
    EXPECT_EQ(refused.rfind("HTTP/1.1 401 Unauthorized\r\n", 0), 0U) << refused;
    EXPECT_NE(refused.find("WWW-Authenticate: Bearer\r\n"), std::string::npos);
    EXPECT_EQ(refused.find("wsrv_connections_current"), std::string::npos)
        << "no counter reaches a peer without the credential";

    const std::string wrong = get(port, metrics_request("Authorization: Bearer wrong\r\n"));
    EXPECT_EQ(wrong, refused) << "a wrong credential gets the very same bytes";

    const std::string allowed =
        get(port, metrics_request("Authorization: Bearer " + kAdminToken + "\r\n"));
    EXPECT_EQ(allowed.rfind("HTTP/1.1 200 OK\r\n", 0), 0U) << allowed;
    EXPECT_NE(allowed.find("wsrv_connections_current"), std::string::npos);

    // The reason the token is on one page only: a kubelet probe and `wsrvd --healthcheck` send
    // none.
    EXPECT_EQ(get(port, "GET /healthz HTTP/1.1\r\n\r\n").rfind("HTTP/1.1 200 OK\r\n", 0), 0U);
    EXPECT_EQ(get(port, "GET /readyz HTTP/1.1\r\n\r\n").rfind("HTTP/1.1 200 OK\r\n", 0), 0U);
}

TEST(AdminServerToken, WithoutATokenEveryPageIsOpenAsBefore) {
    SilentFactory factory;
    RunningServer running{with_admin(factory)};
    const std::uint16_t port = running.server().admin_endpoint()->port;
    EXPECT_EQ(get(port, metrics_request()).rfind("HTTP/1.1 200 OK\r\n", 0), 0U);
}

TEST(AdminServerToken, ARefusedRequestIsLoggedWithTheFirstSecondAndFourthOnly) {
    SilentFactory factory;
    wsrv::test::SharedLogger logs;
    wsrv::ServerBuilder builder;
    builder.listen("127.0.0.1", 0).handler_factory(factory).admin("127.0.0.1", 0, kAdminToken);
    builder.logger(logs);
    builder.config().handshake.allowed_origins = {"https://app.example.com"};
    RunningServer running{builder};
    const std::uint16_t port = running.server().admin_endpoint()->port;
    for (int i = 0; i < 3; ++i) {
        static_cast<void>(get(port, metrics_request()));
    }
    const std::string seen = logs.everything();
    std::size_t lines = 0;
    for (std::size_t at = seen.find("admin_unauthorized|"); at != std::string::npos;
         at = seen.find("admin_unauthorized|", at + 1)) {
        ++lines;
    }
    EXPECT_EQ(lines, 2U) << "refusals 1 and 2 are logged, 3 is not (rate limit): " << seen;
    EXPECT_EQ(seen.find(kAdminToken), std::string::npos) << "the token is never logged";
    EXPECT_EQ(seen.find("Bearer"), std::string::npos) << "nor is any credential a peer sent";
}

// With a token, an exposed bind no longer says "has no authentication" (it would be untrue for
// /metrics); without one the warning is exactly as before.
TEST(AdminServerToken, TheExposedWarningIsKeptWithoutATokenAndReplacedByAnInfoLineWithOne) {
    SilentFactory factory;
    {
        wsrv::test::SharedLogger logs;
        wsrv::ServerBuilder builder;
        builder.listen("127.0.0.1", 0).handler_factory(factory).admin("0.0.0.0", 0);
        builder.logger(logs);
        builder.config().handshake.allowed_origins = {"https://app.example.com"};
        RunningServer running{builder};
        EXPECT_TRUE(logs.wait_for("admin_exposed").has_value());
    }
    wsrv::test::SharedLogger logs;
    wsrv::ServerBuilder builder;
    builder.listen("127.0.0.1", 0).handler_factory(factory).admin("0.0.0.0", 0, kAdminToken);
    builder.logger(logs);
    builder.config().handshake.allowed_origins = {"https://app.example.com"};
    RunningServer running{builder};
    const auto listening = logs.wait_for("admin_listening");
    ASSERT_TRUE(listening.has_value());
    EXPECT_NE(listening->message.find("/metrics needs the admin token"), std::string::npos)
        << listening->message;
    EXPECT_EQ(logs.everything().find("admin_exposed"), std::string::npos);
}

TEST(AdminServerToken, AGuessableTokenStopsTheServerFromStarting) {
    SilentFactory factory;
    for (const char* weak : {"", "short", "a-chosen-but-too-short-token"}) {
        const std::string token{weak};
        wsrv::ServerBuilder builder;
        builder.listen("127.0.0.1", 0).handler_factory(factory).admin("127.0.0.1", 0, token);
        EXPECT_THROW(static_cast<void>(builder.build()), wsrv::ConfigError) << weak;
    }
}

}  // namespace
