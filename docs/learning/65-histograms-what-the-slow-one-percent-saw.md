# 65. Histograms: what the slow one percent saw

## Goal
Answer three questions a counter cannot: how slow is the slowest 1 % of handshakes, is an event loop
blocked, and how far behind is the PHP worker.

## Background
A counter only goes up. An average hides the tail: 99 handshakes of 2 ms and one of 3 s average 32 ms,
and no user saw 32 ms. A **histogram** counts how many observations fell at or below each of a fixed
list of bounds (`le`, "less or equal"). Prometheus estimates percentiles from those counts, and counts
from many servers can simply be added.

## Design
ADR-0046. Bounds are compile-time constants, so peer data cannot create series. Recording is two
relaxed atomic adds into the loop's own bank: no lock, no allocation. Time is an integer number of
microseconds and is written as seconds digit by digit, so no floating point is involved.

`_count` is computed from the buckets instead of being its own counter. Two counters updated by
another thread can disagree for a moment; one computed from the other cannot.

## Walkthrough
1. `src/base/histogram_bounds.hpp`: the bounds. They are a public contract.
2. `src/base/metrics.cpp`: `bucket_of`, `CounterBank::read`, `append_histogram` (cumulative buckets).
3. `src/server/connection.cpp`: handshake time from `start()` to `establish()`; queue depth after a
   message is queued and before the socket is written.
4. `src/server/loop_shard.cpp`, `arm_lag_probe`: ask for a timer in 100 ms, see how late it fires. A
   loop that is busy in a callback cannot run timers, so lateness is exactly the blockage. The first
   probe is armed from inside the loop, so start-up time is not counted.
5. `apps/wsrvd`: the two worker gauges. The daemon's thread writes an atomic, the admin listener's
   thread reads it.

## Tests
`MetricsHistogram.*` (inclusive bounds, cumulative buckets, seconds), `ServerHistograms.*` (a real
server; a handler that sleeps 400 ms must show in the lag histogram), `IpcServerTest.BytesThe...`
(the gauge rises while the application does not read and returns to 0 when it leaves; this test
caught a reset that had been put in the destructor instead of in `application_lost`).

## Pitfalls
- A gauge needs a reset on **every** path that ends what it describes.
- Changing a bound later breaks dashboards: the old `le` series stops.
- A lag probe samples. A block shorter than the period can fall between two probes.

## Exercises
1. Write the PromQL for the 99th percentile handshake time.
2. Why is there no `{loop}` label? What would it cost on a 64-core machine?
3. Add a fourth distribution. Which files must change, and which test would notice if one were missed?
