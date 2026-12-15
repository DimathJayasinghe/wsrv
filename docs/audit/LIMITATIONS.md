# What wsrv cannot do, does poorly, or leaves to you

Part of the [independent audit](COMPREHENSIVE_AUDIT.md), 2026-12-15. Every row was checked against the code or a test, not only against the documentation; the evidence column says which. Rows marked **fixed in this audit** are listed because they were limitations until the change in [ADR-0044](../adr/0044-findings-of-the-independent-audit.md).

"Limitation" here means a boundary a developer will meet, not a defect: a defect would be in [SECURITY_FINDINGS](SECURITY_FINDINGS.md). Where a limitation is a real production risk, the last column points at the [roadmap](ROADMAP.md) item or at the operating practice that contains it.

## 1. Delivery semantics (read this before you design on wsrv)

The promises, the non-promises and the patterns that work are now one page for developers: [DELIVERY.md](../DELIVERY.md). The table below is the audit's evidence for it.

| What you might assume | What is true | Evidence | Contain it by |
|---|---|---|---|
| A message sent to a room reaches every member | It reaches every member **connected and able to take it at that moment**, at most once. A member whose outbound queue is full is closed with 1008 (default) or loses the message (`DropMessage`); a broker delivery whose loop's task queue is full is *refused* and counted (`wsrv_broker_deliveries_total{result="refused"}`) | `Broker::publish` returns `accepted` and `refused`; `slow_consumer` policy ([OPERATIONS](../OPERATIONS.md) section 1.2) | Read the publish answer (`accepted`/`refused`); keep payloads small; alert on the refused counter |
| A client that reconnects catches up | It rejoins its rooms (the JavaScript client does this) and receives **nothing sent while it was away**. There is no history, sequence number, acknowledgement or replay | no such code exists; `clients/js/src/client.js` rejoins only | Refetch state over HTTP after `open`; or roadmap P2 "history and resume" |
| `send` means delivered | `send` means *accepted for delivery by the loop*; a message that can never fit is refused at the door (ADR-0043) but one that fits and then meets a dead socket is simply lost | `SessionHandle::send_*` documentation | Treat WebSocket as a notification channel, not a ledger |
| Order is kept | Per connection, yes (one queue). Across two publishers to one room, the order seen by different subscribers can differ, because publishes are posted to several loops | inferred from the design (ADR-0014, ADR-0034), **not tested** | Put a sequence number in your payload if order across publishers matters |
| A daemon restart is invisible | Every connection ends (1001 on graceful stop; the worker's connections get 1012 after `restart_grace` if the worker does not return); clients reconnect with jittered backoff | soak test in [EVIDENCE](../EVIDENCE.md) | Expect a reconnect wave; size `max_new_connections_per_ip_per_second` and TLS CPU for it |

## 2. Scale

| Limitation | Detail | Evidence | Contain it by |
|---|---|---|---|
| **One application (one PHP worker process) per daemon** | The IPC link has exactly one consumer; a second connection is refused with `BACKPRESSURE`. All application events (`open`, `message`, `close`, the handshake hook) are handled by that one process, so a handler that takes 50 ms caps that daemon near 20 messages per second *for application-handled traffic*, and a slow handler pauses every connection through backpressure | `IpcServer::claim`; `app_rejected` log line "a second application was refused" | Keep handlers short and push work to a queue; broadcasts do not pass through the worker (they go from `Publisher` to the daemon), so Echo-style fan-out is not limited by it; roadmap P2 "several applications per daemon" |
| No backplane: **one daemon is one failure domain** | Rooms, presence and `toOthers()` are per daemon. Two daemons behind a load balancer do not share them | [LARAVEL_ECHO](../LARAVEL_ECHO.md) section 1; `ClusterPublisher` fans a publish out to each daemon from the sender | One daemon per site until you need more; publish to every daemon; roadmap P2 "adapter" |
| Presence lives in the worker's memory | A worker restart empties every presence list while browsers stay connected; there is no reconciliation on reconnect | `PresenceTable` is a PHP object; `Gateway::closed()` is the only removal | Run `wsrv:echo` under the supervisor (it reconnects) and accept that `here()` is rebuilt as browsers resubscribe; roadmap P2 |
| Broker bounds are global, not per tenant or per user | `max_topics`, `max_subscriptions` etc. are one budget; one user can use a topic quota | `Broker::add_locked` | Per-user quota in your application (ADR-0024 A4) |
| Compression multiplies broadcast cost | permessage-deflate compresses once per recipient (ADR-0024 A2), and its zlib state is **outside** `max_buffered_bytes`: with it on, 10,000 connections cost about 10,000 x (2^(window+2) + 2^(memLevel+9) + 32 KiB) which at the defaults (window 12, memLevel 8) is about 1.8 GB beyond the budget (computed from zlib's formula in zconf.h as OPERATIONS section 1.1 does; **not measured in this audit**) | [OPERATIONS](../OPERATIONS.md) section 1.1 states the formula; `BufferLedger` is bytes of messages only | Leave it off for broadcast-heavy sites (it is off by default); or lower `max_connections` |
| Linux only | epoll; macOS and Windows run a worker against a daemon in Docker over TCP IPC | [RELEASE](../RELEASE.md) section 3 | Docker or WSL2 |
| Prebuilt native library is glibc only | `wsrv-install-lib` has no musl (Alpine) build | `LibraryInstaller::assetName` | Use the `wsrvd` image and the sidecar client (no extension needed) |

## 3. Security boundaries that are by design, and what that costs you

| Boundary | What it means in practice | Evidence |
|---|---|---|
| IPC over TCP, the publish endpoint and the admin listener are **plain text** | The tokens and every message cross the wire unencrypted. The daemon warns (`ipc_plaintext`, `publish_exposed`, `admin_exposed`) on a non-loopback bind, but does not stop you | `IpcServer::create`; `Server::start_admin` |
| One publish token publishes to **any** topic | There is no per-topic or per-tenant scope: whoever holds the token can write to every room, including a room used for private data | `interpret_publish` takes `topic` from the query; one `sources.token` |
| The admin listener has **no Host check** | A page in a browser on the same machine can reach a loopback admin port by DNS rebinding and read `/metrics` (aggregate counters, no user data). Set `admin_token_file` to close it | known limitation, [RELEASE](../RELEASE.md) section 3; a Host allowlist was left out on purpose because scrapes that use a service name would break (ADR-0044 "not decided") |
| A Pusher signature **never expires** | It is bound to the socket id and the channel, not to a time. A user who lost access keeps a signature that works for any connection that is given the same socket id. A signature is good for any connection that is given the same socket id, which is why connection numbers do not repeat from one run to the next (ADR-0044 item 3): a number a user once held is handed out again only when two runs' random starts land within a run's connection count of each other (about 2 in 10^6 for a million connections) and the 12-bit salt matches as well. Set `first_connection_id` yourself and that protection is yours to keep | `Signature::authorize`; the Pusher protocol itself has no timestamp |
| `Origin` is a browser defence | It protects a logged-in user's browser from a hostile page; a script or `curl` sets any `Origin` it likes. It is not authentication | RFC 6455 section 10.2; `check_origin` |
| The installer's checksum comes from the same place as the file | `wsrv-install-lib` verifies SHA-256 against the release's own `SHA256SUMS`, which proves the download was not corrupted but not that the release is genuine. `--sha256=` with a hash obtained elsewhere (`gh attestation verify`) closes it | `LibraryInstaller::install` |
| Per-address limits are off behind a proxy unless you set `trusted_proxy` | Every user is one address to the daemon otherwise, so the defaults (100 connections, 50 handshakes per second) refuse real users, and operators are told to raise or disable them | [OPERATIONS](../OPERATIONS.md) section 1.2; `IpLimits` |

## 4. Observability

| Missing | Why it matters | Status |
|---|---|---|
| Latency histograms (handshake, loop lag, outbound queue depth) | A p99 problem is invisible: you can see counts, not tails. `wsrv_loop_lag_seconds` was planned to catch a blocking handler and does not exist | planned since ADR-0023, not built; roadmap P1 |
| Per-connection diagnostics ("why was this client closed?") | `conn_close` with its code is a **debug-level** log line; the metrics aggregate closes by class (`normal`, `protocol_error`, `policy`, `abnormal`, `other`) | [OPERATIONS](../OPERATIONS.md) sections 2.3 and 3; roadmap P1 |
| Tracing (OpenTelemetry) | The IPC protocol carries no trace context, so a browser message cannot be followed into the PHP handler | not built; roadmap P3 |
| Worker health | A crashed worker was invisible to `/healthz` and `/readyz` | **fixed in this audit**: `wsrv_ipc_application_connected` and `ready_requires_application` (ADR-0044) |
| Worker lag | There is no metric for how far behind the worker is (events waiting in the daemon's queue); the symptom is the daemon pausing clients | roadmap P1 |

## 5. Operations

| Limitation | Detail | Contain it by |
|---|---|---|
| A configuration change needs a restart | Only the TLS certificate is reloaded (SIGHUP). Changing a limit ends every connection (they reconnect) | Rolling restart behind a balancer ([DEPLOYMENT](../DEPLOYMENT.md) section 10); keep jitter on clients |
| No built-in zero-downtime handover | `SO_REUSEPORT` exists as an option for several loops in one process, but there is no old-to-new process handover | Two daemons behind a balancer, drain one at a time (`/readyz` goes 503 at shutdown) |
| One shared token for all of a daemon's HTTP publishers, no rotation without a restart | A token is read once at start | Roll it with the daemon; roadmap P2 "tokens with scopes" |
| No built-in rate limit per publisher or per topic | The publish endpoint is bounded by connections and body size, not by rate | Limit in the application or at the proxy |

## 6. Language support

| Item | State |
|---|---|
| PHP | first class: sidecar client, `Publisher`, Laravel and Echo (Laravel 13.43 tried by hand, 11 and 12 not run) |
| Embedded PHP server through FFI | no rooms (the C ABI has no `wsrv_publish`/`wsrv_subscribe` yet, ADR-0027 slice 2) |
| JavaScript | a browser client in the repository; **not on npm**, you copy one file |
| Any other language | possible through the documented IPC protocol or the C ABI, but there is **no conformance suite for a client**, so a new client's correctness rests on its author |

## 7. Maturity

- No external audit; this document set is an internal independent review, not a third party's.
- One maintainer. CI minutes are finite, so a slow CI is a risk to the release cadence.
- No continuous fuzzing service (the CI runs each target for 5 seconds per change). This audit ran each of the 14 targets for 180 seconds; see [IMPLEMENTATION_REPORT](IMPLEMENTATION_REPORT.md).
- Benchmarks are one laptop, the project's own load generator, small messages, no TLS, no deflate ([BENCHMARKS](../BENCHMARKS.md)); a capacity plan needs your hardware and your handler.
