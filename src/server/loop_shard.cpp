// SPDX-License-Identifier: Apache-2.0
#include "server/loop_shard.hpp"

#include "net/plain_transport.hpp"

#include <algorithm>
#include <chrono>
#include <new>
#include <string_view>
#include <utility>

#include <sys/socket.h>

namespace wsrv {

namespace {

/// One read buffer shared by all connections of the loop (see ConnectionContext::scratch).
constexpr std::size_t kScratchSize = std::size_t{16} * 1024;

/// Slack on top of max_connections for the loop's own registrations (listener, signals).
constexpr std::size_t kLoopSlack = 16;

/// How often a loop samples its own lag (ADR-0046): one timer, ten wake-ups a second when idle.
constexpr std::chrono::milliseconds kLoopLagPeriod{100};

/// A connection holds at most a handshake or tick timer plus a write-stall timer.
constexpr std::size_t kTimersPerConnection = 3;

/// Every shard is sized for the whole cap, not cap / threads: the distribution is not guaranteed
/// to be even (ADR-0014 section 3), and an unused slot costs little.
[[nodiscard]] EventLoopConfig loop_config_for(std::size_t max_connections) {
    EventLoopConfig loop;
    loop.max_watches = max_connections + kLoopSlack;
    loop.max_deferred = max_connections + kLoopSlack;  // one retire per connection
    loop.max_timers = kTimersPerConnection * max_connections + kLoopSlack;
    return loop;
}

}  // namespace

Result<std::unique_ptr<LoopShard>> LoopShard::create(const ShardShared& shared,
                                                     std::function<void()> on_drained) {
    auto loop =
        EventLoop::create(shared.sys, shared.clock, loop_config_for(shared.config.max_connections));
    if (!loop) {
        return std::unexpected{loop.error()};
    }
    try {
        return std::make_unique<LoopShard>(Key{}, shared, std::move(*loop), std::move(on_drained));
    } catch (const std::bad_alloc&) {
        return fail(ErrorCode::ResourceExhausted, "server: out of memory creating a loop");
    }
}

LoopShard::LoopShard(Key /*unused*/,
                     const ShardShared& shared,
                     std::unique_ptr<EventLoop> loop,
                     std::function<void()> on_drained)
    : shared_{shared}, bank_{shared.banks.claim()}, on_drained_{std::move(on_drained)},
      loop_{std::move(loop)} {
    loop_->set_iteration_end([factory = &shared_.factory] { factory->on_loop_iteration_end(); });
    table_ = std::make_unique<ConnectionTable>(*loop_,
                                               [this](const Endpoint& peer) { on_removed(peer); });
    host_ = std::make_unique<LoopHost>(*loop_, shared_.clock, shared_.logger, *table_);
    scratch_.resize(kScratchSize);
    link_ = std::make_shared<LoopLink>(*loop_,
                                       *table_,
                                       shared_.config.max_pending_send_bytes,
                                       largest_message(shared_.config.session.outbound));
    context_ = std::make_unique<ConnectionContext>(ConnectionContext{*host_,
                                                                     shared_.config,
                                                                     shared_.negotiator,
                                                                     shared_.factory,
                                                                     MutableByteView{scratch_},
                                                                     link_,
                                                                     shared_.decider,
                                                                     shared_.pending,
                                                                     &bank_,
                                                                     shared_.ip_limits,
                                                                     &shared_.buffered});
    // Armed from the first iteration, not now: the time until the loop starts is not lag.
    if (!loop_->post([this] { arm_lag_probe(); })) {
        shared_.logger.log(
            LogLevel::Warn,
            "lag_probe_stopped",
            "server: cannot start the loop lag sample; wsrv_loop_lag_seconds stays empty");
    }
}

void LoopShard::arm_lag_probe() {
    const TimePoint due = shared_.clock.now() + kLoopLagPeriod;
    const auto armed = loop_->run_after(kLoopLagPeriod, [this, due] {
        const auto late = std::max(shared_.clock.now() - due, TimePoint::duration::zero());
        bank_.observe(Distribution::LoopLagSeconds,
                      static_cast<std::uint64_t>(
                          std::chrono::duration_cast<std::chrono::microseconds>(late).count()));
        arm_lag_probe();
    });
    if (!armed) {
        shared_.logger.log(LogLevel::Warn,
                           "lag_probe_stopped",
                           "server: no timer for the loop lag sample; wsrv_loop_lag_seconds stops");
    }
}

LoopShard::~LoopShard() {
    // A connection that is still open here (forced shutdown, stop(), a loop that failed) owes its
    // handler one on_close: "every Open is followed by exactly one Close" is part of the host
    // contract (wsrv.h). Only this thread may run the handler, so each shard reports its own
    // connections, whatever way the server ended. The loop is no longer running: the retirements
    // this queues are never executed, the table below frees the connections. The link is closed
    // first (see the class comment): a foreign thread's handle gets Closing from now on.
    link_->close();
    abort_all();
}

void LoopShard::adopt(Fd client, const Endpoint& peer, ConnectionId id) {
    Connection* connection = nullptr;
    try {
        std::unique_ptr<ITransport> transport =
            std::make_unique<PlainTransport>(std::move(client), shared_.sys);
        std::shared_ptr<ProxiedClient> proxied;
        if (shared_.config.proxy_protocol) {
            // Directly on the socket, under TLS: the header comes before the ClientHello
            // (ADR-0045).
            proxied = std::make_shared<ProxiedClient>();
            const int socket = transport->fd();  // owned by the transport, which outlives the call
            transport = std::make_unique<ProxyHeaderTransport>(
                std::move(transport), [this, id, proxied, socket](const ProxyHeaderResult& header) {
                    return on_proxy_header(header, id, *proxied, socket);
                });
        }
        if (shared_.wrapper != nullptr) {
            transport = shared_.wrapper->wrap(std::move(transport));
            if (!transport) {
                give_back(peer);  // the socket was closed with the failed wrapper
                shared_.logger.log(LogLevel::Error,
                                   "transport_failed",
                                   "server: cannot wrap a connection's transport");
                return;
            }
        }
        connection = &table_->insert(
            std::make_unique<Connection>(id, peer, std::move(transport), *context_, proxied));
    } catch (const std::exception&) {
        give_back(peer);  // never reached the table: nothing else will give the slots back
        shared_.logger.log(
            LogLevel::Error, "out_of_memory", "server: out of memory accepting a connection");
        return;
    }
    bank_.add(Metric::ConnectionsAccepted);
    static_cast<void>(connection->start().has_value());  // on failure it is already retired
}

void LoopShard::begin_shutdown() {
    shutting_down_ = true;
    table_->for_each([](Connection& connection) { connection.begin_shutdown(); });
    if (table_->empty()) {
        report_drained();
    }
}

void LoopShard::abort_all() {
    table_->for_each([](Connection& connection) { connection.abort(); });
}

/// A client outside `trusted_proxy` is admitted through the per-IP table as soon as its header is
/// read, so one client behind the balancer cannot make the server do TLS handshakes faster than its
/// rate allows. A client inside it (a CDN in front of the balancer) is admitted later, from its
/// forwarded header, by the connection (ADR-0029). The texts are fixed: header bytes are never
/// logged (T14).
Result<void> LoopShard::on_proxy_header(const ProxyHeaderResult& header,
                                        ConnectionId id,
                                        ProxiedClient& proxied,
                                        int socket) {
    if (header.status != ProxyHeaderStatus::Complete) {
        bank_.add(Metric::RejectedProxyHeader);
        // The parser's reason is fixed text naming the rule, never header bytes (T14).
        host_->log(LogRecord{LogLevel::Warn, "proxy_header_refused", header.reason, id, {}});
        return fail(ErrorCode::ConnectionClosed, "PROXY header refused");
    }
    proxied.source = proxy_source_endpoint(header.source);
    if (!proxied.source || shared_.ip_limits == nullptr ||
        is_trusted_proxy(shared_.config.trusted_proxies, *proxied.source)) {
        return {};
    }
    const Admission verdict = shared_.ip_limits->admit(*proxied.source);
    if (verdict != Admission::Admitted) {
        bank_.add(refusal_metric(verdict));
        std::string peer;  // the client the header named, only with log_peer (ADR-0037 section 4)
        if (shared_.config.log_peer) {
            peer = format_endpoint(*proxied.source);
        }
        host_->log(LogRecord{LogLevel::Warn,
                             "ip_limit",
                             "per-IP limit reached behind a PROXY balancer, closing the connection",
                             id,
                             peer});
        // Nothing was written yet, so the prebuilt answer fits; only in clear on a plain listener
        // (ADR-0021 amendment A1).
        if (shared_.wrapper == nullptr) {
            const std::string_view answer = refusal_answer(verdict);
            static_cast<void>(shared_.sys.send(
                socket, answer.data(), answer.size(), MSG_NOSIGNAL | MSG_DONTWAIT));
        }
        return fail(ErrorCode::ConnectionClosed, "per-IP limit reached");
    }
    proxied.slot = proxied.source;
    return {};
}

/// The global slot and the per-IP slot a connection took at accept (Server::on_accept). A trusted
/// proxy took none (ADR-0029): the connection gives back the slot of the client it admitted.
void LoopShard::give_back(const Endpoint& peer) {
    shared_.live.fetch_sub(1);
    if (shared_.ip_limits != nullptr && accept_takes_ip_slot(shared_.config, peer)) {
        shared_.ip_limits->release(peer);
    }
}

void LoopShard::on_removed(const Endpoint& peer) {
    give_back(peer);
    if (shutting_down_ && table_->empty()) {
        report_drained();
    }
}

void LoopShard::report_drained() {
    if (!drained_reported_ && on_drained_) {
        drained_reported_ = true;
        on_drained_();
    }
}

}  // namespace wsrv
