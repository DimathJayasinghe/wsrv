// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "base/histogram_bounds.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace wsrv {

/// Every counter the server keeps, one enumerator per (metric name, label values) pair (ADR-0023
/// section 1). The set is closed at compile time, so no peer-supplied text can ever become a label
/// and the number of time series is a constant. Enumerators of one metric name stay together:
/// the exposition declares a name once, before its first series.
enum class Metric : std::uint8_t {
    // wsrv_connections_total{result}
    ConnectionsAccepted,
    RejectedGlobalCap,
    RejectedIpConnections,
    RejectedIpRate,
    RejectedIpTable,
    RejectedBufferBudget,
    RejectedProxyUntrusted,  ///< a PROXY listener closed a peer outside proxy_protocol_from
                             ///< (ADR-0045)
    RejectedProxyHeader,     ///< a missing, malformed or oversized PROXY header (ADR-0045)
    HandshakeFailed,
    // wsrv_messages_total{direction,type}
    MessagesInText,
    MessagesInBinary,
    MessagesOutText,
    MessagesOutBinary,
    // wsrv_bytes_total{direction}: bytes at the socket (ciphertext when TLS is on)
    BytesIn,
    BytesOut,
    // wsrv_close_total{class}
    CloseNormal,
    CloseProtocolError,
    ClosePolicy,
    CloseAbnormal,
    CloseOther,
    // wsrv_close_code_total{code}: the exact code the connection ended with (roadmap P1.2: "why did
    // this client leave"). A closed set: the RFC 6455 codes, one bucket for the application range
    // 3000-4999 and one for anything else, so a peer's choice of code cannot create a series.
    CloseCode1000,
    CloseCode1001,
    CloseCode1002,
    CloseCode1003,
    CloseCode1005,
    CloseCode1006,
    CloseCode1007,
    CloseCode1008,
    CloseCode1009,
    CloseCode1010,
    CloseCode1011,
    CloseCode1012,
    CloseCode1013,
    CloseCode1014,
    CloseCode1015,
    CloseCodeApplication,
    CloseCodeOther,
    // single series
    SlowConsumerDrops,
    // wsrv_accept_errors_total{errno}
    AcceptErrorsEmfile,
    AcceptErrorsOther,
    TlsHandshakeFailures,
    // wsrv_broker_publishes_total
    BrokerPublishes,
    // wsrv_broker_deliveries_total{result}
    BrokerDeliveriesAccepted,
    BrokerDeliveriesRefused,
    // wsrv_publish_http_total{status}: answers of the publish endpoint (ADR-0028), by HTTP status
    PublishHttp200,
    PublishHttp400,
    PublishHttp401,
    PublishHttp404,
    PublishHttp405,
    PublishHttp411,
    PublishHttp413,
    PublishHttp415,
    PublishHttp417,
    PublishHttp429,
    PublishHttp501,
    PublishHttp503,
    Count  ///< not a metric: the size of the enumeration
};

inline constexpr std::size_t kMetricCount = static_cast<std::size_t>(Metric::Count);

/// The histograms the server keeps (ADR-0046): a closed set, like Metric, with compile-time bounds.
enum class Distribution : std::uint8_t {
    HandshakeSeconds,    ///< wsrv_handshake_seconds, observed in microseconds
    LoopLagSeconds,      ///< wsrv_loop_lag_seconds, observed in microseconds
    OutboundQueueBytes,  ///< wsrv_outbound_queue_bytes
    Count                ///< not a histogram: the size of the enumeration
};

inline constexpr std::size_t kDistributionCount = static_cast<std::size_t>(Distribution::Count);
/// The bounded buckets and `+Inf`.
inline constexpr std::size_t kHistogramBuckets = kHistogramBounds + 1;

/// One histogram as plain numbers. Buckets are per range here; the exposition makes them
/// cumulative.
struct HistogramSnapshot {
    std::array<std::uint64_t, kHistogramBuckets> buckets{};
    std::uint64_t sum = 0;
};

/// The bucket `value` belongs to: the first whose upper bound is not below it (a bound is
/// inclusive).
[[nodiscard]] std::size_t bucket_of(Distribution distribution, std::uint64_t value) noexcept;

/// Up to two labels per series; empty strings mean "no label".
struct MetricInfo {
    std::string_view name;
    std::string_view help;
    bool gauge;
    std::string_view label1_key;
    std::string_view label1_value;
    std::string_view label2_key;
    std::string_view label2_value;
};

[[nodiscard]] const MetricInfo& metric_info(Metric metric) noexcept;

/// Where the server and its connections report events (ADR-0023 section 1). Counting is a single
/// relaxed add: never blocks, never allocates, never throws.
/// Thread-affinity: any thread.
class IMetrics {
public:
    IMetrics() = default;
    IMetrics(const IMetrics&) = delete;
    IMetrics& operator=(const IMetrics&) = delete;
    IMetrics(IMetrics&&) = delete;
    IMetrics& operator=(IMetrics&&) = delete;
    virtual ~IMetrics() = default;

    virtual void add(Metric metric, std::uint64_t amount = 1) noexcept = 0;

    /// Record one value of a histogram, in its unit (ADR-0046).
    virtual void observe(Distribution distribution, std::uint64_t value) noexcept = 0;
};

/// Discards everything: the default for code that is not being observed.
class NullMetrics final : public IMetrics {
public:
    void add(Metric /*metric*/, std::uint64_t /*amount*/ = 1) noexcept override {}
    void observe(Distribution /*distribution*/, std::uint64_t /*value*/) noexcept override {}
};

/// The counters of one loop (ADR-0023 section 2): normally one writer (the shared bank has several;
/// the adds are atomic either way), any number of readers, no lock.
/// Aligned to a cache line so two loops' banks never share one.
/// Thread-affinity: any thread (relaxed atomics; totals are exact, order across counters is not).
class alignas(64) CounterBank final : public IMetrics {
public:
    void add(Metric metric, std::uint64_t amount = 1) noexcept override {
        values_[static_cast<std::size_t>(metric)].fetch_add(amount, std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t read(Metric metric) const noexcept {
        return values_[static_cast<std::size_t>(metric)].load(std::memory_order_relaxed);
    }
    void observe(Distribution distribution, std::uint64_t value) noexcept override {
        AtomicHistogram& histogram = histograms_[static_cast<std::size_t>(distribution)];
        histogram.buckets[bucket_of(distribution, value)].fetch_add(1, std::memory_order_relaxed);
        histogram.sum.fetch_add(value, std::memory_order_relaxed);
    }
    [[nodiscard]] HistogramSnapshot read(Distribution distribution) const noexcept;

private:
    struct AtomicHistogram {
        std::array<std::atomic<std::uint64_t>, kHistogramBuckets> buckets{};
        std::atomic<std::uint64_t> sum{0};
    };

    std::array<std::atomic<std::uint64_t>, kMetricCount> values_{};
    std::array<AtomicHistogram, kDistributionCount> histograms_{};
};

/// A point-in-time sum over the banks of all loops. Counter by counter, not atomic across counters.
class MetricsSnapshot {
public:
    /// Add every counter of `bank`; a sum that would pass the maximum stays at the maximum.
    void accumulate(const CounterBank& bank) noexcept;
    [[nodiscard]] std::uint64_t value(Metric metric) const noexcept {
        return values_[static_cast<std::size_t>(metric)];
    }
    [[nodiscard]] const HistogramSnapshot& histogram(Distribution distribution) const noexcept {
        return histograms_[static_cast<std::size_t>(distribution)];
    }

private:
    std::array<std::uint64_t, kMetricCount> values_{};
    std::array<HistogramSnapshot, kDistributionCount> histograms_{};
};

/// The banks of one server: one per loop, claimed by each loop as it starts, plus one spare so a
/// miscounted loop shares instead of failing. Owned by the server, which outlives its loops, so a
/// scrape can read every bank whatever state the loops are in.
/// Thread-affinity: claim() and snapshot() any thread.
class MetricBanks {
public:
    /// Allocates `loops + 1` banks. May throw std::bad_alloc (construction only).
    explicit MetricBanks(std::size_t loops);
    MetricBanks(const MetricBanks&) = delete;
    MetricBanks& operator=(const MetricBanks&) = delete;
    MetricBanks(MetricBanks&&) = delete;
    MetricBanks& operator=(MetricBanks&&) = delete;
    ~MetricBanks() = default;

    /// The next unclaimed bank; the spare once all `loops` are taken.
    [[nodiscard]] CounterBank& claim() noexcept;
    /// The shared bank, for writers that are not a loop (the broker, ADR-0024 section 6): several
    /// threads add to it at once, which the relaxed atomics allow. A loop that claims it after
    /// the others are taken shares it the same way. It is reference counted so a holder that
    /// outlives these banks (a broker used from an embedder's thread while the server is being
    /// destroyed) writes to valid memory, never to freed memory (ADR-0024 A3).
    [[nodiscard]] std::shared_ptr<CounterBank> shared() const noexcept {
        return shared_;
    }
    [[nodiscard]] MetricsSnapshot snapshot() const noexcept;

private:
    std::size_t loops_;
    std::vector<CounterBank> banks_;       // one per loop; never resized
    std::shared_ptr<CounterBank> shared_;  // the spare, see shared()
    std::atomic<std::size_t> next_{0};
};

/// Values that are state, not events.
struct MetricsGauges {
    std::uint64_t connections_current = 0;
    std::uint64_t buffered_bytes = 0;  ///< what the connections hold together (ADR-0040)
};

/// The text of the `/metrics` page never exceeds this (the enumeration is fixed and every value
/// has at most 20 digits), so the admin endpoint can size its response without asking the peer.
inline constexpr std::size_t kMaxMetricsTextBytes = std::size_t{16} * 1024;

/// Prometheus text exposition format 0.0.4: HELP and TYPE once per name, then one line per series.
[[nodiscard]] std::string render_prometheus(const MetricsSnapshot& snapshot,
                                            const MetricsGauges& gauges);

}  // namespace wsrv
