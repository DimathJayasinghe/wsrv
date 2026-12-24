# Roadmap proposed by the independent audit

Part of the [independent audit](COMPREHENSIVE_AUDIT.md), 2026-12-15. A proposal for the owner to accept, reorder or reject: nothing here is scheduled. It is ordered by impact against cost, and it is deliberately short. **A smaller, reliable product beats a long list**, so the rejected list at the end is part of the roadmap.

Priorities: **P0** correctness, security, production blockers; **P1** raises reliability, trust or adoption a lot for modest cost; **P2** opens a new use case or customer and costs a lot; **P3** needs validation before anyone writes code.

Evidence of demand is stated for each item as one of: *measured* (this audit or the project's own tests), *documented* (the project already says it is missing), *external* (see [INDUSTRY_RESEARCH](INDUSTRY_RESEARCH.md); anecdotal unless stated), or *none yet*. **No P2 item has demand evidence from wsrv's own users**, because there are not enough of them to ask; the first thing to do before building one is to ask the people who run wsrv.

## P0: done in this audit, waiting for the owner

| Item | Problem | State |
|---|---|---|
| **F2** a full admin or publish port drops its oldest silent client | idle connections starved publishers and `/healthz` probes (48 of 48 publishes failed in a repro) | fixed, tested, ADR-0044 (Accepted) |
| **F1** `toOthers()` honours only a tagged socket id | any user could hide broadcasts from another user | fixed, tested, ADR-0044; upgrade the worker before Laravel |
| **F1b** connection numbers do not repeat across daemon runs (found in review of the F1 fix) | a short salt plus numbers that restart at 1 would have made old signatures replayable | random start per run, `first_connection_id` pins it; ADR-0044 item 3 |
| **G1** the application link is visible | a crashed worker left a daemon every probe called healthy | `wsrv_ipc_application_connected`, `ready_requires_application`; tested end to end with a real daemon and a real PHP client |

ADR-0044 is Accepted (the owner said yes on 2026-12-15). What remains: merging `audit/independent-audit` into `develop`, and choosing a version (they add a metric and a setting and change no interface, so a patch or minor release is the owner's call). Nothing was pushed, tagged or released by the audit.

## P1: raises trust and operability, modest cost

Each item below lists: the problem, who it helps, evidence, the proposal, cost, risk, and the test that says it is done.

### P1.1 Tail latency and worker lag in the metrics

- **Problem:** counters cannot show a p99. `wsrv_handshake_seconds`, `wsrv_loop_lag_seconds{loop}` and `wsrv_outbound_queue_bytes` have been "planned" since ADR-0023; there is no number for how far behind the PHP worker is, so the first symptom of a slow handler is clients being paused.
- **Helps:** every operator; an SRE six months in asks for this first. *Documented* (OPERATIONS section 3, SECURITY_DESIGN T16 "loop-lag watchdog metric").
- **Proposal:** fixed-bucket histograms (no allocation, per-loop banks, summed on scrape like the counters), the loop-lag sample taken from the existing timer wheel tick, and two gauges for the daemon-to-worker queue (`wsrv_ipc_events_pending`, `wsrv_ipc_output_bytes`). Bucket bounds are compile-time constants so peer data cannot create series (the ADR-0023 rule).
- **Cost:** medium (about 400 lines and docs). **Architecture:** `base/metrics`, `net/event_loop`, `wsrvd`; no ABI change. **Security:** none new. **Maintenance:** buckets are a contract once published.
- **Done when:** a test drives a blocking handler and sees the lag histogram move; a scrape stays under 20 KB with all series; `wsrv_loop_lag_seconds` is documented as stable or experimental.

### P1.2 Why was this connection closed

- **Problem:** "why did my user disconnect" is the commonest support question, and the answer is a debug-level log line or a class counter.
- **Proposal:** `wsrv_close_total{code}` with the closed set of RFC 6455 codes (about 15 label values, bounded by construction) beside the existing `{class}`, and the `conn_close` log line at `info` for non-normal closes only (rate-limited by the existing log limiter).
- **Cost:** small. **Risk:** none for security (the code is chosen by the server, the reason text is never logged).
- **Done when:** a test per close path (idle, pong timeout, slow consumer, 1009, 1002) increments the right label.

### P1.3 A conformance suite for IPC clients

- **Problem:** the IPC protocol is the extension point for every future language, and the only test of a client is the PHP one. A Python or Ruby client written by someone else has nothing to be checked against.
- **Proposal:** golden frame vectors (encode and decode, including every malformed case the fuzzer found) as data files, plus a black-box runner that starts `wsrvd` and drives a client through connect, HELLO refusals, send, close, broker commands, backpressure and reconnect. The PHP client becomes the first customer.
- **Cost:** medium. **Helps:** whoever writes the second client (roadmap P2.4). *None yet* for demand, but it is also a regression guard for the frozen protocol, which is its own justification.
- **Done when:** the PHP client passes it in CI; a deliberately broken client (wrong length field) fails it.

### P1.4 Fuzzing that runs for longer than 5 seconds

- **Problem:** CI gives each of the 14 targets 5 seconds a change. This audit ran each for 180 seconds and found nothing, which is evidence the targets are good and not proof the code is.
- **Proposal:** a scheduled (weekly) CI job that runs each target for 10 minutes from the committed corpus and uploads any crash; apply to OSS-Fuzz when the project is ready for its disclosure rules. Add targets for what has none: `client_address` (a forwarded-for header parser fed by a trusted proxy), `is_valid_host_header`, `parse_ip_net`, and the PHP `Frame::decode` through `php-fuzzer` or a simple mutator.
- **Cost:** small to medium; CI minutes are the constraint. **Done when:** the job exists and its first run is green.

### P1.5 One honest "delivery semantics" page (done: [docs/DELIVERY.md](../DELIVERY.md); linking it from the README is the owner's call)

- **Problem:** at-most-once, no replay, no ordering across publishers: these are in LIMITATIONS now but a developer reads the README. A reviewer who finds a lost message after a reconnect should have been told.
- **Proposal:** move [LIMITATIONS section 1](LIMITATIONS.md#1-delivery-semantics-read-this-before-you-design-on-wsrv) to `docs/DELIVERY.md` and link it from GETTING_STARTED. The owner decides whether it is linked from the README (see the owner's rule on how the README talks).
- **Cost:** none (words). 

## P2: strategic, expensive; confirm demand first

### P2.1 Several applications behind one daemon

- **Problem:** one PHP process handles every application event, so a database-bound handler caps a daemon at one core of PHP. Swoole and Workerman scale by forking workers; wsrv scales the *sockets* with threads but not the *application*. This is the largest scaling ceiling in the product. *Measured*: the architecture (one `Peer`), and the benchmarks, which use a trivial echo handler.
- **Proposal:** opt-in `ipc_max_applications` (default 1, so today's exclusivity guarantee, which a hot-standby worker may rely on, does not change). With N > 1 each new connection is assigned to one application at `Open` (round-robin or consistent hash) and its events go only there; a command for a connection another application owns answers `NO_SUCH_CONN`; each application has its own grace timer; broker commands stay per application. Needs an ADR, no new frame (IPC 0.3 is enough: the protocol never promised exclusivity to the application, only to the daemon), a supervisor mode in the PHP client that starts N workers, and a rewrite of "one application" assumptions in `IpcServer`, `Relay` and the gateway (presence is per worker, so presence across workers needs a shared store: the real cost).
- **Cost:** high. **Risk:** presence and `toOthers()` (a per-worker `PresenceTable`) are wrong with N workers until they move to a shared place; ship it first for custom handlers, not for the Echo gateway.
- **Done when:** four workers serve a handler that sleeps 50 ms with four times the one-worker throughput; killing one worker closes only its connections; the soak test survives.

### P2.2 A way across daemons (an adapter, not a broker)

- **Problem:** two daemons do not share rooms. *Documented*; the first scaling wall in every product surveyed.
- **Proposal:** keep the daemon dependency-free (ADR-0005). A small separate relay process subscribes to a shared bus (Redis pub/sub or NATS) and republishes to its local daemon through the existing publish endpoint; the PHP `ClusterPublisher` is the in-process version of the same idea. Presence across daemons needs the shared store of P2.1.
- **Cost:** high; **risk:** it inherits the bus's semantics (fire-and-forget on Redis pub/sub, per [INDUSTRY_RESEARCH](INDUSTRY_RESEARCH.md)), so it must be documented as at-most-once. **Do not build a broker into wsrvd.**

### P2.3 History and resume for rooms

- **Problem:** a reconnecting client misses what it missed. External: Centrifugo and Socket.IO both offer a bounded recovery window and say so in their documentation.
- **Proposal:** opt-in per topic, a bounded ring of recent messages with a sequence number (memory only, counted in `max_buffered_bytes`), and a `since` argument on subscribe. For native clients; the Pusher protocol has no such concept, so Echo users do not get it.
- **Cost:** high (new IPC fields, which must be additive; broker memory accounting). **Risk:** the first stateful feature in the daemon, so every bound needs a test. Do it only if users ask for it.

### P2.4 A Python client (then, only if asked, Ruby)

See [INDUSTRY_RESEARCH section 4](INDUSTRY_RESEARCH.md#4-the-language-question). Pure Python, no extension, a reconnecting supervisor and a `Publisher`, proven with a Django project; gated on P1.3. Cost: medium. Do not build clients for Go, Rust, Java or .NET.

### P2.5 Scoped publish tokens, rotation and TLS for the plain ports

- **Problem:** one token publishes to every topic and is read once at start (LIMITATIONS section 3). Fine for one application; wrong for a platform with tenants.
- **Proposal:** a token file may list `token topic-prefix rate` lines, re-read on SIGHUP; optional TLS on the publish and admin listeners reusing the existing `TlsContext`. Cost: medium. **Risk:** more configuration surface to get wrong, so default behaviour must stay one token and no TLS.

## P3: experiments

| Idea | Why only an experiment | What would make it real |
|---|---|---|
| An optional trace-context field in IPC (OpenTelemetry) | Needs a client that uses it; additive to IPC 0.3 | an operator who runs a tracing backend and asks |
| An admin Host allowlist | Breaks scrapes that use service names; `admin_token_file` already closes the leak | a deployment where the token is not possible |
| A signature lifetime for Pusher auth | The protocol has none; both sides must agree | a real replay report |
| Kubernetes operator or Helm chart | the manifests exist (`kubernetes.yml` tests them) | demand for more than the examples |

## Rejected, with the reason

- **A native macOS or Windows server (kqueue, IOCP).** The user who needs it can run Docker; a second event-loop implementation doubles the surface that must stay bounded and tested. Revisit only on repeated requests.
- **Cache channels, `pusher:signin`/user authentication, Pusher webhooks.** Little demand evidence, real code, and each is one more place a bound can be missed.
- **Clients for Node, Go, Java, Rust, .NET.** Those runtimes hold sockets natively; the sidecar adds nothing to them.
- **A durable message queue inside the daemon.** Use a bus through the adapter (P2.2); do not become one.
- **Per-core throughput work before 1.x is settled.** The maintainer accepted the one-CPU echo gap in November. The loop is not what a real application will outgrow first: the benchmark handler is a no-op, so it cannot show the ceiling of one application process (P2.1), which is reached as soon as a handler does real work.
