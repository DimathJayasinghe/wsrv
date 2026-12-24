# ADR-0046: Latency histograms, loop lag and worker-queue gauges

- Status: **Accepted** (2026-12-24; ROADMAP R3, approved by the owner for 1.3.0)
- Date: 2026-12-24
- Deciders: project owner, maintainer assistant

## Context

ADR-0023 gave the server counters and named three histograms as planned: `wsrv_handshake_seconds`,
`wsrv_loop_lag_seconds`, `wsrv_outbound_queue_bytes`. A counter cannot answer "what is the slow 1 %",
"is a loop blocked", or "how far behind is the PHP worker". NFR-O2 asks for all three, and
SECURITY_DESIGN T16 relies on a loop-lag signal.

## Decision

1. **A closed set of distributions.** `enum class Distribution` beside `Metric`. Each has a compile-time
   array of upper bounds (`src/base/histogram_bounds.hpp`) plus `+Inf`. Peer data can never add a
   bucket or a series (the ADR-0023 rule).
2. **Recording is two relaxed adds** in the loop's own bank: one bucket, one sum. No lock, no
   allocation, no floating point. Values are integers: microseconds for time, bytes for size.
3. **Exposition** is the Prometheus histogram form: cumulative `_bucket{le=...}`, `_sum`, `_count`.
   `_count` is computed from the buckets, so it always equals the `+Inf` bucket, also while other
   threads are recording. `_sum` is read separately and may be one observation ahead or behind.
4. **What is measured.**
   - `wsrv_handshake_seconds`: from the moment a loop takes the accepted connection to the `101`
     answer being queued. PROXY header, TLS and the application's handshake hook are inside it; the
     hand-off from the accepting loop to another is not (a blocked loop shows in the loop lag). Refused and timed-out handshakes are not observed;
     `wsrv_connections_total{result}` counts them.
   - `wsrv_loop_lag_seconds`: each loop arms a timer for a fixed period and records how late it
     fired (never negative). The timer wheel has 10 ms resolution, so lag below that is not visible.
   - `wsrv_outbound_queue_bytes`: the size of a connection's outbound queue after a data message was
     queued on it.
5. **No `{loop}` label.** ADR-0023 planned `wsrv_loop_lag_seconds{loop}`. A series set per loop makes
   the page grow with the machine's core count and breaks the fixed bound on its size. A blocked loop
   still shows as observations in the high buckets.
6. **Two gauges from `wsrvd`** (not from the library), through the existing admin extension:
   `wsrv_ipc_events_pending` (events waiting for the application) and `wsrv_ipc_output_bytes` (bytes
   encoded for the IPC socket and not yet written).
7. **Experimental until 2.0:** names and bounds of the new series may still change in a minor
   release, and OPERATIONS says so. No C ABI change and no new configuration key.

## Consequences

+ p99 handshake time, blocked loops and a slow worker become visible to any Prometheus.
- One clock read per successful handshake and per lag period; two atomic adds per queued data message,
  the same order of cost as the existing `wsrv_messages_total` add.
- Each loop wakes once per lag period even when idle.
- `IMetrics` gains `observe()`; every implementation must provide it.
- The page grows; its bound (`kMaxMetricsTextBytes`) is checked by a worst-case test.

## Alternatives considered

- **Quantiles computed in the server** (summaries): cannot be added across loops or instances.
- **Configurable bounds:** more surface for little gain; dashboards work best when every deployment
  has the same buckets.
- **A histogram library:** ADR-0005 (no third-party code in the core).
