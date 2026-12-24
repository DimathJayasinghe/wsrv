// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace wsrv {

/// Upper bounds of the histogram buckets (ADR-0046). `+Inf` is added by the renderer. Every array
/// must be strictly increasing. Time is in microseconds, size in bytes.
inline constexpr std::size_t kHistogramBounds = 10;
using HistogramBounds = std::array<std::uint64_t, kHistogramBounds>;

// TODO(human): choose the bounds. They become a public contract: dashboards and alerts are written
// against the `le` values. The values below are provisional so that the code builds and is
// testable.

/// wsrv_handshake_seconds: accept to `101`, TLS and the application's hook included.
inline constexpr HistogramBounds kHandshakeBoundsMicros{
    1'000, 2'500, 5'000, 10'000, 25'000, 50'000, 100'000, 250'000, 1'000'000, 5'000'000};

/// wsrv_loop_lag_seconds: how late a loop's timer fired (10 ms resolution).
inline constexpr HistogramBounds kLoopLagBoundsMicros{
    10'000, 20'000, 50'000, 100'000, 250'000, 500'000, 1'000'000, 2'500'000, 5'000'000, 10'000'000};

/// wsrv_outbound_queue_bytes: a connection's queue after a data message was queued on it.
inline constexpr HistogramBounds kOutboundQueueBoundsBytes{1U << 10U,
                                                           4U << 10U,
                                                           16U << 10U,
                                                           64U << 10U,
                                                           256U << 10U,
                                                           512U << 10U,
                                                           1U << 20U,
                                                           2U << 20U,
                                                           4U << 20U,
                                                           16U << 20U};

}  // namespace wsrv
