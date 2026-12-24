# Independent audit of wsrv: architecture, security, limits, performance, product

Date: 2026-12-15. Subject: `develop` at `0c9b74b` (release 1.1.1). Work branch: `audit/independent-audit` (local, not pushed). Companion documents: [SECURITY_FINDINGS](SECURITY_FINDINGS.md), [LIMITATIONS](LIMITATIONS.md), [INDUSTRY_RESEARCH](INDUSTRY_RESEARCH.md), [ROADMAP](ROADMAP.md), [IMPLEMENTATION_REPORT](IMPLEMENTATION_REPORT.md), [ADR-0044](../adr/0044-findings-of-the-independent-audit.md).

The reviewer works inside the project, with the maintainer's repository, tools and test environment. That is *not* an independent third party, and nothing here replaces one; the document says what was and was not examined so that a reader can weigh it.

## 1. Verdict

wsrv is a better-engineered project than its age suggests, and the audit's honest summary is **"sound where it was looked at, thin where nobody has looked yet, and with one design ceiling that decides who should adopt it"**.

- **Security.** No memory-safety, concurrency or protocol-conformance defect was found by reading, by the ASan/UBSan and TSan runs of the full suite (1,635 and 1,634 tests before the changes, 1,643 and 1,642 after, all passing), by clang-tidy, or by 180 seconds of fuzzing per target. Two real defects were found by treating the documentation as a claim and attacking it from outside, in the code that is *around* the protocol core (the admin and publish listeners; the Laravel integration), not in the core. Both are fixed with tests that fail on the old code, and review of the first fix for F1 found that it would have opened a worse hole (a replayable signature) unless connection numbers stopped restarting at 1, which is now also fixed ([SECURITY_FINDINGS](SECURITY_FINDINGS.md) F1b). See [SECURITY_FINDINGS](SECURITY_FINDINGS.md).
- **Operability.** The one fact a sidecar cannot work without, whether its application is connected, was invisible to every probe. It is now a metric and an optional readiness condition.
- **The design ceiling.** One daemon serves **one application process**. That is a deliberate, tested, documented choice and the source of the product's best property (the application cannot stall the sockets), but it is also why a database-bound PHP handler cannot use more than one core of PHP behind one daemon. This, not per-core echo speed, is what a team will outgrow first, together with the missing story across several daemons and the absence of any delivery guarantee. See [LIMITATIONS](LIMITATIONS.md) and [ROADMAP](ROADMAP.md).
- **Trust.** What would stop a team: no third-party audit, one maintainer, no continuous fuzzing, and plain-text control ports. What would earn it: the evidence page, the sanitiser-clean suite, signed releases, and a maintainer who fixes what an audit finds within the day.

## 2. What was done, and with which tool

| Method | What | Result |
|---|---|---|
| Source reading | HTTP parser, handshake rules, Host and proxy-address code, publish and admin endpoints and their request parsers, broker, IPC server and token files, Pusher gateway, signature, Laravel broadcaster, library installer, daemon main (about a fifth of `src/` and `apps/`) | two defects (F1, F2), one gap (G1), six observations |
| Baseline build and suite | `cmake --preset dev` (ASan + UBSan, GCC 14): build, 1,635 tests, 2 skipped by design (allocation-failure tests); 1,643 after the changes | passed |
| ThreadSanitizer | `tsan` preset, the whole suite | passed, before and after the changes |
| Static analysis | clang-tidy with warnings as errors on the production code (`tidy` preset), `format-check`, `check-banned`, `check-includes`, `header-check` | clean, before and after |
| Fuzzing | the 14 libFuzzer targets, clang 18, ASan+UBSan, 180 s each on the committed corpus, new inputs to a scratch directory | see [IMPLEMENTATION_REPORT](IMPLEMENTATION_REPORT.md) |
| Live attack on a real daemon | a script holding 16 idle connections against the publish port | 48 of 48 publishes failed (F2), 0 after the fix |
| End-to-end check of the new signals | a real `wsrvd` and a real PHP client connecting and leaving | `readyz` 503, 200, 503; `healthz` 200 throughout |
| PHP | `php tests/run.php`: 251 tests before, 254 after (host PHP 8.5.4, container 8.3.6) | passed |
| Research | ten web searches; no downloads, no image pulls | [INDUSTRY_RESEARCH](INDUSTRY_RESEARCH.md), with its limits stated |

**Run after the owner's go-ahead (2026-12-15):** Autobahn plain and over `wss://` (1,021 OK, the same seven documented NON-STRICT cases, 0 failed, both) and `testssl.sh` pinned to the project's commit (A+, score 96): both reproduce [EVIDENCE](../EVIDENCE.md). **Still not run:** MemorySanitizer and CodeQL. The cross-product benchmark is in [IMPLEMENTATION_REPORT](IMPLEMENTATION_REPORT.md).

## 3. The architecture, as it actually is

```
 browser ──TLS?──▶ Acceptor ─▶ per-IP / global caps ─▶ Connection (one loop for life)
                    (loop 0)      (IpLimits, budget)     │ HTTP parse ─▶ handshake rules ─▶ 101
                                                          │ ProtocolSession (sans-I/O): frames, UTF-8, deflate,
                                                          │   fragments, control frames, timers
                                                          ▼
                                            HostBridge: bounded event queue (high-water mark pauses reads)
                                                          │  (eventfd, one wake per loop iteration)
 ┌────────────────────────── wsrvd ───────────────────────┴──────────────┐
 │ IpcServer (loop of the daemon): ONE application, framed binary IPC 0.3 │◀── Unix socket 0600 + uid check
 │   HELLO(version, token) ─▶ HELLO_OK; events out, commands in           │◀── or TCP + generated token (plain text)
 └─────────────────────────────────┬──────────────────────────────────────┘
                                   │ events: OPEN TEXT BINARY CLOSE HANDSHAKE?     commands: SEND CLOSE SUBSCRIBE PUBLISH ACCEPT/REJECT
                                   ▼
                        PHP Worker (one process): Client, Worker, Gateway (Pusher/Echo), Supervisor
 controller / queue job ─▶ Publisher ─▶ POST /publish (bearer token, loop 0) ─▶ Broker ─▶ per-loop bulk lane ─▶ subscribers
 operator ─▶ admin listener (loop 0): /metrics /healthz /readyz
```

Trace of the two paths the brief asked about:

1. **Browser to PHP and back.** Accept (descriptor budget, per-address bucket, global cap) → optional TLS transport → `HttpRequestParser` (8 KiB head, 64 headers) → `HandshakeNegotiator` rule chain (method, version, Host, no body, upgrade tokens, key, version 13, Origin allowlist, subprotocol, extensions) → optional asynchronous decision from the application (`handshake_hook`) → 101 → `ProtocolSession` → events into a bounded queue → the daemon's pump encodes them into one bounded output buffer → the application reads them; its `SEND` comes back as a command, is posted to the owning loop (`EventLoop::post`, bounded), queued in the connection's outbound scheduler (bounded, `max_queued_bytes`) and written. Every hop has a bound and a defined overflow action; the application can be slow without stopping a ping or a handshake.
2. **Publisher to subscribers.** `Publisher` (HTTP) → publish listener (head parsed, **then** token compared in constant time, **then** length checked, **then** a body buffer reserved) → `Broker::publish` copies the recipient handles under a mutex, sends outside it in chunks to each loop's reserved lane → each loop frames once and writes. Concurrency: a single mutex in the broker and the loops' task queues are the only locks; the connection and protocol code have none.

Ownership changes: bytes belong to the loop's shared read scratch until a frame is complete; a message view lives until the next `next_event`; a published message is one immutable shared buffer referenced by every recipient; the C ABI copies at the boundary.

## 4. Findings by area

### 4.1 Security
See [SECURITY_FINDINGS](SECURITY_FINDINGS.md): F2 (a full admin or publish port was held by idle connections), F1 (`toOthers()` believed the browser), six observations, and the list of what was checked and found sound. The broader assessment: the *protocol core* is exceptionally defensive and its tests are mutation-minded; the weaker places are the **edges that grew later** (the admin and publish listeners, the Laravel integration, the installer) because each is a new small parser or a new trust relationship, and the 1.1 line added all three. A reasonable rule for the project: **every new listener or trust relationship gets a threat-model row and an adversarial test before the release it ships in**; the rows exist (T21 to T27) and this audit added two.

### 4.2 Architecture, concurrency, memory
- Shared-nothing loops with a connection on exactly one loop for life, no locks in connection or protocol code, cross-thread only through a bounded `post`: the design holds up under TSan and in the code read. The two shared structures (the broker and the IP table) are one mutex each, held for one bounded operation, and the code copies out of the broker lock before sending.
- Every queue and buffer has a bound and an action; the 20-row limits audit ([LIMITS_AUDIT](../LIMITS_AUDIT.md)) was **not** redone; what was read of the parser, the publish and admin listeners and the IPC server enforces the bounds the table describes. Where the audit found a *bound that existed but a policy that was wrong* (F2), the bug was in what happens at the bound, not in its absence.
- **Weak point:** bounds are per process and per address, not per tenant or per user; permessage-deflate state is outside the global byte budget (documented); and the broker's limits are one pool.
- **Design ceiling:** one application per daemon (section 1). A single `std::mutex`-guarded `Broker` is fine at the measured fan-out (5,000 subscribers in about 31 ms on four loops) and is not a scaling concern before the single worker is.

### 4.3 Developer experience and operations
- Strong: a five-minute quickstart that can be verified, an evidence page that lists what is *not* shown, a deployment guide with a go-live checklist, jittered reconnects in both clients, Prometheus metrics and graceful shutdown.
- Gaps: no latency histograms and no worker-lag signal (roadmap P1.1); "why was this client closed" is a debug-level log line (P1.2); configuration changes other than the TLS certificate need a restart; there is no single page on delivery semantics (P1.5); the JavaScript client is a file to copy, not a package.
- An SRE six months in would complain, in this order: *I cannot see the tail*; *I cannot see the worker's lag*; *a config change drops everyone*; *I cannot run two daemons*; *presence is lost when the worker restarts*.

### 4.4 Performance
See [IMPLEMENTATION_REPORT](IMPLEMENTATION_REPORT.md) for the numbers this audit measured and what they do and do not show. The headline from the project's own harness is that wsrv is ahead with several cores and 11 to 21 percent behind on one CPU on echo, and that the comparison is against single-process servers while wsrv runs two processes. The audit's judgement: **the number that matters for a real PHP application is not echo throughput but the throughput of the one worker**, which the benchmark does not stress because its handler is a no-op.

### 4.5 Product
See [INDUSTRY_RESEARCH](INDUSTRY_RESEARCH.md) and [ROADMAP](ROADMAP.md). Short form: wsrv's defensible advantage is the *boundary* (bounded C++ core, application in another process, a documented protocol). The next value is not more protocol features but removing the ceilings that decide adoption: several applications per daemon, a way across daemons, optional history and resume, and the observability an operator needs. What it should refuse to become is a broker, a Pusher clone with every feature, or a service.

## 5. The question the brief ends on

*If a backend engineer discovers wsrv today, what would make them trust it, choose it, integrate it and still use it in two years?*

1. **Trust:** a track record of bugs found and fixed in public, the way this audit's two were: reproduced, tested, documented, and shipped with a note on what the fix costs. Plus a third-party review, and fuzzing that runs for longer than a CI job.
2. **Choose:** for a PHP team that wants real-time without running Node or Swoole, the one-command Docker start, Echo compatibility and a boundary that keeps a slow handler from freezing the sockets are the pitch, and they are true today.
3. **Integrate:** a clear statement of what is *not* promised (delivery, ordering, multi-node) in one place, and an escape hatch (the C ABI and the IPC protocol) that is tested for other languages.
4. **Still use it in two years:** the ceilings of section 1 removed in the order the roadmap gives, without breaking the frozen interfaces; and an upgrade story that stays as boring as `UPGRADING.md` is now.

## 6. Limits of this audit

One reviewer, one session, about a fifth of the code read line by line, and a reviewer who works inside the project rather than a third party (a limit this audit cannot remove, only name). Findings are what the methods above could find; absence of a finding is not a proof. The safest use of this document is as a list of things to verify, starting with the two defects and the six observations.
