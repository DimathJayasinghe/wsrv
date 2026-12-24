# Roadmap: compatibility, support and usability (from 2026-12-22)

The working order for the next releases. It builds on the independent audit of 2026-12-15 ([docs/audit/ROADMAP.md](docs/audit/ROADMAP.md), items P1.x and P2.x), whose evidence and rejections still stand, and adds the compatibility and usability gaps found on 2026-12-22. Progress and decisions are in [PROGRESS.md](PROGRESS.md).

Order: security, then hardening of what exists, then developer experience, then new features. Size: **S** hours, **M** one to two days, **L** a week or more. Nothing here changes the frozen IPC protocol, the C ABI symbols or the PHP API unless it says so.

## 1. Security and hardening

### R1. The PROXY protocol v1/v2 — **done on `feat/proxy-protocol`** (ADR-0045, Accepted)
- **Problem:** behind a TCP load balancer (AWS NLB, HAProxy `mode tcp`, nginx `stream`, TLS passthrough) every client is the balancer, and the documentation told operators to switch the per-IP limits off.
- **Approach:** a sans-I/O parser in `http/`, a transport decorator under TLS, header required from the balancers in `proxy_protocol_from` (a list of its own, never every address) and refused from anyone else, the named client admitted through the per-IP limits before TLS.
- **Acceptance:** `wss://` works behind a header; per-IP limits count the named client; untrusted peers and missing headers are closed; slots never leak. **Tests:** 24 parser, 9 transport, 13 end to end, 3 TLS, `fuzz_proxy_header`. **Size:** M. **Depends on:** nothing. **API:** additive (`proxy_protocol` and `proxy_protocol_from` keys, `WSRV_ABI_VERSION` 1.2).

### R2. Fuzz the parsers that have no target (audit P1.4, the remaining half)
- **Problem:** `client_address` (X-Forwarded-For), `is_valid_host_header` and `parse_ip_net` parse peer or operator text and are not fuzzed.
- **Approach:** three small libFuzzer targets with property assertions (no crash, rightmost-untrusted rule, round-trip of a canonical CIDR), corpus, and the two CI lists.
- **Acceptance:** each runs clean for 10 minutes locally; CI replays the corpus. **Size:** S. **API:** none.
- **Status:** done on `feat/fuzz-address-parsers` (2026-12-24); found and fixed two bugs (PROGRESS.md).

### R3. Tail latency and worker lag in the metrics (audit P1.1) - done (ADR-0046, 1.3.0)
- **Problem:** counters cannot show a p99 or a blocked loop; nothing says how far behind the PHP worker is.
- **Approach:** fixed-bucket histograms in per-loop banks, a loop-lag sample from the timer wheel, `wsrv_ipc_events_pending` and `wsrv_ipc_output_bytes` gauges; bucket bounds compile-time constants.
- **Acceptance:** a test with a blocking handler moves the lag histogram; a full scrape stays under 20 KB. **Size:** M. **API:** additive metrics (marked experimental first).

### R4. A conformance suite for IPC clients (audit P1.3) - done (ADR-0047, 1.3.0)
- **Problem:** the IPC protocol is the door for every other language and only the PHP client is tested against it.
- **Approach:** golden frame vectors as data files plus a black-box runner that drives a client through HELLO refusals, send, close, broker commands, backpressure and reconnect.
- **Acceptance:** the PHP client passes in CI; a deliberately broken client fails. **Size:** M. **Depends on:** nothing; unblocks F5. **API:** none.

### R5. Follow-ups from the ADR-0045 review (each S, additive)
- A header-time per-IP refusal on a listener **without** TLS answers the prebuilt 429/503 with `Retry-After` (never cleartext on TLS). **Done** (2026-12-24, ADR-0021 A1).
- Pre-existing: the accept-time 429/503 of ADR-0021 and ADR-0040 is written in clear text on TLS listeners too; settle "answer in clear only on a plain listener" in an ADR-0021 amendment. **Done** (#153, ADR-0021 A1).
- `handshake_timeout` as a text key for `wsrvd` and embedders (today a fixed 5 s there). **Done** (2026-12-24): `handshake_timeout_ms`, C ABI 1.3.
- The rest of audit P1.4: a weekly scheduled 10-minute fuzz run, and a fuzz target for the PHP `Frame::decode`. **Done (1.3.0).**

## 2. Compatibility and developer experience

### D1. `wsrvd --check-config` — **done on `feat/check-config`** (stacked on `feat/proxy-protocol`)
- **Problem:** settings come from the environment, then `--config`, then flags; a newcomer cannot see the result, and a mistake shows up only as a failed start or a refused browser.
- **Approach:** a mode that loads exactly what a start would (environment, files, flags, token files' presence and mode), validates it, prints the effective settings one per line with secrets shown as `<set>`, prints the warnings a start would log (plaintext ports, missing `allow_origin`), and exits 0 or 2 without opening a socket.
- **Acceptance:** the same input that fails a start fails the check with the same message; no secret value is ever printed; usable in CI and in a container (`docker run ... wsrvd --check-config`). **Tests:** startup tests for every layer and for secret redaction. **Size:** M (it needed `ServerBuilder::check()` and `EmbeddedServer::check()` so the check shares the start's judgement instead of copying it). **API:** additive flag and two additive C++ methods; exit codes 0 and 1 as a start.

### D2. Laravel 11, 12 and 13 in CI
- **Problem:** `composer.json` says "Laravel 11 or newer"; only Laravel 13 was tried, by hand, and none runs in CI.
- **Approach:** a matrix job that installs each Laravel version in a scratch app and runs `laravel_check.php` against a real `wsrvd`.
- **Acceptance:** three green jobs, or the floor raised to what passes. **Size:** S to M (CI minutes). **API:** none (or a documented floor change).

### D3. The `Forwarded` header (RFC 7239)
- **Problem:** the standard header is documented as "not yet"; some proxies send only it.
- **Approach:** a `client_ip_header = Forwarded` mode in `client_ip`, reading the `for=` parameter (RFC 7239 section 4) with the same rightmost-untrusted rule and the same caps. An IPv6 node is always a quoted, bracketed string (`for="[2001:db8::1]"`, `for="[2001:db8::1]:4711"`; section 6, because `:` and `[ ]` are not token characters), so quoted values must be parsed, not refused; obfuscated identifiers (`_hidden`, section 6.3) and `unknown` fail safe to the proxy address.
- **Acceptance:** RFC 7239 section 4 examples in unit tests; fuzzed with R2. **Size:** S. **API:** additive value.
- **Status:** done on `feat/forwarded-header` (2026-12-24), ADR-0029 amendment A1.

### D4. The JavaScript client on npm (owner decision)
- **Problem:** users copy one file; the package (with TypeScript types) is ready but `"private": true`.
- **Approach:** owner publishes under a chosen name with provenance from CI; the README stops saying "copy the file".
- **Size:** S. **API:** the client becomes a promised surface (semantic versioning).

### D5. A prebuilt `libwsrv.so` for musl (Alpine)
- **Problem:** the embedded FFI mode has no library for Alpine images.
- **Approach:** one more release build on an Alpine runner, checksummed and attested like the others; `wsrv-install-lib` picks it by `ldd --version`.
- **Size:** S to M. **API:** none.

## 3. New features (confirm demand before starting; each needs an ADR)

| Item | Problem it solves | Size | API |
|---|---|---|---|
| F1. Several PHP workers per daemon (audit P2.1) | one PHP process handles every application event: the largest scaling ceiling | L | additive setting; presence must move to a shared store first |
| F2. Rooms across daemons through a relay (audit P2.2) | two daemons do not share rooms | L | none in the daemon (a separate relay process) |
| F3. The Pusher HTTP API (`POST /apps/{id}/events`, `batch_events`) | every Pusher server SDK (Node, Python, Ruby, Go) and Laravel's stock `pusher` driver could publish to wsrv unchanged: a drop-in move from Pusher, Soketi or Reverb | L | additive endpoint |
| F4. Rooms in the embedded FFI mode (ADR-0027 slice 2, ABI 1.x) | `Wsrv\Embedded\Server` has no rooms | M to L | additive C symbols |
| F5. A Python client (audit P2.4) | Django and Flask apps have no sidecar client | M | new package; needs R4 |
| F6. ReactPHP / Revolt loop adapters, a Symfony integration | the worker cannot live inside an existing async PHP app; Symfony has no guide | M each | additive PHP classes |
| F7. History and resume for rooms (audit P2.3) | a reconnecting client misses what was sent meanwhile | L | additive IPC fields |

Rejected by the audit and still rejected unless users ask: a native macOS or Windows server (Docker covers it), cache channels and Pusher webhooks, clients for languages that hold sockets natively, a durable queue inside the daemon.
