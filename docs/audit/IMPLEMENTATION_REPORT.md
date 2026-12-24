# Implementation report of the independent audit

Part of the [independent audit](COMPREHENSIVE_AUDIT.md), 2026-12-15. Base: `develop` at `0c9b74b` (1.1.1). Work: branch `audit/independent-audit`, ten commits, **local only**: nothing was pushed, tagged, released or published. Decisions that need the owner are listed at the end.

## 1. What changed, and why

| Change | Why | Files | Interface effect |
|---|---|---|---|
| **F2** a full admin or publish port closes its **oldest** client that has not finished its head instead of refusing the newcomer | idle connections starved publishers (48 of 48 failed) and liveness probes | `src/server/admin_endpoint.cpp`, `publish_endpoint.cpp`, `publish_endpoint.hpp` | none in the C ABI, IPC or PHP API; the behaviour of a full port changes (ADR-0044 item 1) |
| **F1** the second number of a socket id carries a 12-bit salt and a 21-bit HMAC tag; `toOthers()` honours only an id with the right tag | any user could hide their broadcasts from a chosen user | `bindings/php/src/Pusher/SocketId.php`, `GatewayConfig.php`, `Gateway.php`, `Laravel/WsrvBroadcaster.php` | `SocketId::generate/connection` take an optional secret (old calls behave as before); rolling upgrade: worker first, Laravel second ([UPGRADING](../UPGRADING.md)) |
| **F1b** connection numbers no longer restart at 1 with every daemon run: the embedded server (`wsrvd`, the PHP embedded server) starts each run at a random point in [1, 2^40]; new key `first_connection_id` | **a flaw in my first F1 fix, found in review:** a 12-bit salt would have made replaying an old, never-expiring signature easy (2^-12 per attempt) for any number a user once held, which reaches private channels | `src/server/config.*`, `server.cpp`, `src/capi/embedded_config.*`, `embedded_server.cpp` | `conn=` in logs and the id an application sees are large numbers (up to 13 digits); `ServerConfig::first_connection_id` defaults to 1, so library users and tests are unchanged; nothing in the C ABI, IPC or PHP API changes |
| **G1** `AdminExtension` hook; `wsrv_ipc_application_connected` gauge; `ready_requires_application` (default `false`, needs `admin_port`) | a dead worker was invisible to every probe | `src/server/admin_http.hpp`, `server.*`, `server_builder.*`, `src/capi/embedded_server.*`, `apps/wsrvd/{config,ipc_server,main,startup}.*` | one new metric, one new daemon key, one new C++ builder method; **no** change to `wsrv.h`, IPC 0.3 or the PHP API |
| **D1** `wsrv_load` switches the per-address limits off | the documented benchmark command failed on every client since M10 | `tests/bench/load.cpp` | none (a test tool) |
| Documentation | ADR-0044 (accepted by the owner on 2026-12-15), the six audit documents, lesson 59, and updates to OPERATIONS, DEPLOYMENT, UPGRADING, CHANGELOG, LARAVEL_ECHO, SECURITY_DESIGN (T26, T27), EVIDENCE, PERFORMANCE | `docs/` | none |

Commits (oldest first): `27346d1` F2, `f02171f` F1, `cce9c46` G1, `9c6d28c` documents, `00c3425` a gateway-to-broadcaster test, `404f079` D1 and the benchmark reproduction, `84d4b82` changelog, `16e4d68` this report's first version, `2a05e00` the F1b rework, and a last commit for the final counts. 52 files, about 1,400 lines added, about 700 of them documentation.

**Compatibility checked:** the C ABI (`include/wsrv/wsrv.h`) and its symbol check were not touched and `check_c_api` passes in the suite; IPC 0.3 frames and fields are unchanged; PHP changes are additive (optional parameters, new `GatewayConfig` methods). The behaviour changes are the two stated in ADR-0044 and in UPGRADING.

## 2. Tests executed, with the result

Every line was run in the dev container (Ubuntu 24.04, GCC 14, Clang 18) unless stated.

| What | Command | Result |
|---|---|---|
| Baseline, before any change | `ctest --preset dev` (ASan + UBSan) | **1,635 passed**, 2 skipped by design |
| Baseline TSan | `ctest --preset tsan` | **1,634 passed** |
| New tests red on the old code | `AdminServer.AFullPort*`, `ASteady*`; `PublishServer.AFullPort*`, `ASteady*`; the `pusher socket id with a secret` tests | failed before the fix (admin: 40 of 40 probes refused; publish: 39 of 40 publishes failed; "expected NULL, got 4243"), passed after |
| New test that pins the property the fix must keep | `PublishServer.AClientSendingItsBodyAfterTheTokenCheckIsNeverDroppedForANewcomer` | passes before and after, on purpose |
| After all changes | `ctest --preset dev` | **1,648 passed**, 2 skipped (a first full run during the review hit four timing-sensitive tests failing while another project's Jest run kept the machine at a load average of 33: `TimerWheel.DrainingAHugeBacklog...`, `PublishServer.WhileTheServerShutsDown...`, `HostBridgeTest.AHostThatDoesNotPoll...`, `php_pusher_interop`; each passed alone, 45 of 45 repetitions for the three unit tests, and a full run at load 20 to 28 passed 1,648 of 1,648. They are timing tests that need a quiet machine, which is a weakness of the suite, not a regression of the change) |
| After all changes, TSan | `ctest --preset tsan` | **1,647 passed** |
| Style and boundaries | `format-check`, `check-banned`, `check-includes`, `header-check`, clang-tidy (`tidy` preset, warnings as errors) | clean |
| PHP | `php bindings/php/tests/run.php` (host PHP 8.5.4; the container's PHP 8.3.6 gave 251 before the changes) | 251 before, **255 after**, 0 failed |
| Mutation check of F1 | revert the gateway to `SocketId::generate($conn)` | the new glue test fails ("toOthers() leaves the sender out: expected 41, got NULL"), then restored |
| F2 live attack, before | 16 idle connections renewed for 12 s against a real `wsrvd` publish port | **48 of 48** authenticated publishes failed |
| F2 live attack, after | the same script, the same machine, the fixed binary | **0 of 48** failed |
| G1 end to end | a real `wsrvd --ready-requires-application=true` and a real PHP `Client::connect` that connects and leaves | `readyz` 503, 200, 503; `healthz` 200 throughout; gauge 0, 1, 0; the log shows `app_connected` and `app_disconnected` |
| G1 by environment | `WSRVD_READY_REQUIRES_APPLICATION=true` with and without `WSRVD_ADMIN_PORT` | 503 with a port; start refused ("needs admin_port") without |

### Fuzzing

Clang 18, ASan + UBSan, libFuzzer, committed corpus as the seed, new inputs to a scratch directory (the committed corpus was not modified), 180 s wall-clock budget per target, seven targets at a time. **No crash, leak, timeout or out-of-memory was reported.**

| Target | Executions | | Target | Executions |
|---|---:|---|---|---:|
| `base64` | 14,218,516 | | `handshake_blob` | 17,677,778 |
| `utf8` | 7,915,952 | | `publish_request` | 7,932,404 |
| `sha1` | 4,980,227 | | `handshake` | 4,329,380 |
| `admin_http` | 3,424,406 | | `http_request` | 3,291,964 |
| `session` | 1,410,645 | | `inflate` | 945,444 |
| `frame_parser` | 723,783 | | `ipc_frame` | 684,555 (rerun alone) |
| `message_pipeline` | 277,272 | | `tls_server` | 113,403 |

The first `ipc_frame` run was killed (SIGKILL) and reported two "slow unit" inputs of 22 seconds while a link-time-optimised build was running on the same machine; both inputs run in 36 ms alone, and the target was rerun alone for 180 s, clean. That was machine contention, not a finding, and is recorded so that nobody has to wonder.

What this shows: the 14 existing targets hold up for about 68 million executions in total. What it does not show: continuous fuzzing, structure-aware fuzzing of the session state machine at depth (`session` and `message_pipeline` ran 1.4 M and 0.3 M executions: a few minutes), or any coverage numbers.

### Performance reproduction

Same machine class as the published tables (13th Gen Intel Core i7-13700H, 20 logical CPUs, Docker on Linux, GCC Release with LTO, the `bench` preset), 3 runs of 6 s, load average 1.6 at the start. `wsrv_load`: 256 loopback connections, 32 client threads, 64-byte text echo, C++ echo handler (no PHP, no IPC):

| Loops | Round trips per second (3 runs) | p50 | p99 |
|---:|---|---|---|
| 1 | 276,087 / 274,573 / 282,500 | 0.84 to 0.86 ms | 1.8 to 1.9 ms |
| 2 | 346,603 / 390,440 / 279,936 | 0.55 to 0.96 ms | 1.2 to 1.3 ms |
| 4 | 369,249 / 326,053 / 318,576 | 0.64 to 0.77 ms | 1.1 to 1.5 ms |

`wsrv_fanout`, 1,000 subscribers, 2,000 rounds, 128-byte payload, `refused` and failures 0 in every run:

| Loops | Deliveries per second (3 runs) | Round p50 | Round p99 |
|---:|---|---|---|
| 1 | 209,619 / 237,719 / 229,477 | 3.9 to 4.5 ms | 9.8 to 10.8 ms |
| 4 | 398,742 / 419,088 / 505,196 | 2.0 to 2.5 ms | 3.7 to 5.3 ms |

Against [PERFORMANCE](../PERFORMANCE.md): the fan-out numbers reproduce (published 212,000 and 484,000 deliveries per second); one loop of echo is 15 to 20 percent faster than the 2026-10-30 figures (later syscall and wake-up work, ADR-0035 and 0036); two and four loops are within the run-to-run spread (the spread is large: 280,000 to 390,000 for two loops), and **four loops are still no better than two**, the point the document already calls unexplained. Single-digit-percent differences between runs here mean nothing; a factor of 1.4 between two runs of the same configuration is normal on this setup because the load generator shares the machine.

**What was not reproduced:** the cross-product table of the README (Workerman, Swoole and Reverb against wsrv with a PHP worker): it builds four container images from the network, a large download that was not started without being asked. Memory per idle connection (8.3 KiB), TLS cost, permessage-deflate cost, slow-consumer and worker-restart behaviour under load were not re-measured; the maintainer's soak test (2 hours, 162 faults) was not re-run. p99.9 is not reported by the tools.

**What the numbers say about the product:** the connection layer is not where a real application will run out first. The cross-product benchmark's PHP worker answers a no-op handler at about 100,000 to 190,000 messages per second ([BENCHMARKS](../BENCHMARKS.md)); a handler that takes 1 ms per message caps one worker at 1,000 per second whatever the loops do, and a daemon accepts exactly one application (LIMITATIONS section 2). That is arithmetic about the design, not a measurement; no handler with real work was benchmarked.

## 2b. After the owner's go-ahead (2026-12-15)

The owner answered the questions of section 4 with "yes go ahead" and asked for more development and for a standard, industry-level logger for the Docker image where other servers do it and it is common. What followed:

| Step | Result |
|---|---|
| Branch pushed, **PR #139** into `develop`; ADR-0044 accepted | open; CI found one real clang-tidy finding on the audit changes (`validate_limits`, cognitive complexity 16 against a limit of 15) |
| **The local tidy run had been a false green.** The dev image sets `CMAKE_CXX_COMPILER_LAUNCHER=ccache`, the `tidy` presets did not override it, and a ccache-wrapped tidy build skips the check. `clang-tidy` run directly on every source then showed about a dozen findings in my changes (function size, a connection-counter initialiser, raw string literals, a five-parameter function) that CI would have raised one after another. All are fixed by splitting functions (`set_application_key`, `announce_ipc`, `extend_admin_pages`, `make_admin_sources`, `build_server`), and the presets now set the launcher empty | A fresh un-cached build of the `tidy` preset passes (324 steps, no finding) and the tool run directly passes on all 90 sources. **Every earlier "clang-tidy clean" in this report that came from a local run of the preset should be read as unverified; this is the verified result** |
| **Logging for containers (PR #140, stacked on #139; ADR-0037 amendment A1, lesson 60).** What other servers commonly do, and so what was taken: `log_format = json` (one JSON object per line, the fields of the key=value line under the same names), `log_stream = stdout`; rotation left to the platform. Not taken: a log file with rotation, syslog or OTLP exporters, a trace id | Defaults unchanged. Formatter: 20,000 random hostile records, each read back by a strict JSON reader; a running daemon's 8 stdout lines all parsed by Python's `json`; stderr empty. The example compose files set Docker's `max-size` and `max-file` (the default driver never rotates; both validated with `docker compose config`); the Kubernetes manifest sets `WSRVD_LOG_FORMAT: "json"`. Suite 1,664 pass; TSan 1,663 |
| **More development (branch `feat/audit-followups`):** `wsrv_close_code_total{code}` (roadmap P1.2), `docs/DELIVERY.md` (P1.5), a manual `fuzz-long` workflow (P1.4) | see below |

## 2c. Conformance, TLS and the cross-product benchmark (run after the go-ahead)

| What | Result |
|---|---|
| **Autobahn|Testsuite**, full, plain, against the C++ echo server built from the audit and logging branches | **1,021 OK, 7 NON-STRICT (3.2, 3.3, 4.1.3, 4.1.4, 4.2.3, 4.2.4, 5.15: the same seven the project documents in `tests/autobahn/EXCLUDED.md`), 6 INFORMATIONAL, 0 FAILED**. About 40 minutes |
| The same over `wss://` (TLS) | **1,021 OK, the same 7 NON-STRICT, 6 INFORMATIONAL, 0 FAILED** |
| **testssl.sh** against a real `wsrvd` with a throwaway CA, the tool pinned to commit `6f0afec` (the one the project used) | **Overall Grade A+, score 96**; TLS 1.2 and 1.3 only, forward-secret AEAD suites, no known vulnerability reported (CCS, Ticketbleed, ROBOT, CRIME, BREACH, POODLE, SWEET32, FREAK, DROWN, LOGJAM, BEAST, LUCKY13, Winshock, RC4 all "not vulnerable"). The tool needed `hexdump` and `host`, which the dev container lacked; both were installed in the container only |
| New fuzz targets (`fuzz_log_line`, `fuzz_client_ip`; the latter later replaced by `fuzz_client_address`, `fuzz_ip_net` and `fuzz_host_header`), 90 s each | 7.0 and 11.8 million executions, no finding |
| Cross-product benchmark (`bench/compare/run.py`, wsrv against Workerman 5, Swoole and Reverb) | BENCHMARK_RESULT |

## 3. Remaining risks

1. **Not verified by this audit:** certificate reload, the C ABI's ownership rules, and the line-by-line correctness of `connection.cpp`, `session.cpp`, the frame parser and the message assembler (they are covered by the sanitiser, TSan and fuzz runs, not reviewed).
2. **The F2 residual:** a burst of new connections that fills all slots inside the milliseconds one request needs still wins that request.
3. **The F1 design rests on two things:** a short salt (12 bits, because ten digits hold 33 and the tag needs 21) and connection numbers that do not repeat. If an operator pins `first_connection_id` (or the kernel's random source fails and the daemon falls back to 1), the replay protection is gone and the old 2^-12 per-attempt replay applies. A signature lifetime would remove the dependency; it is not in the Pusher protocol.
4. **G1 is off by default** (`ready_requires_application`), so an operator who does not read the guide still has the old probes. The metric is always on.
5. **Observation O4** (the installer follows a redirect without restricting the scheme) is a small hardening that was read but not tested, and not made.
6. **Tests that cannot run here:** the Laravel broadcaster (`WsrvBroadcaster`) is not unit-tested without Laravel installed; its changed line is covered through `GatewayConfig::connectionOfSocketId` (a gateway-to-config test and a mutation check) and by `tests/laravel_check.php`, which needs a Laravel application and was **not run**. A real-browser run with `pusher-js` and `laravel-echo` (the maintainer's `tests/echo_browser`) was **not run**; the socket id still has the shape `pusher-js` requires (checked by a regex over 200 ids), but the claim "Echo still works" rests on the 255 PHP tests and the real-daemon interop test in the suite (`php_pusher_interop`), not on a browser.
7. **A rolling upgrade in the wrong order** (Laravel before the worker) makes `toOthers()` echo to the sender until the worker is upgraded: harmless, annoying, documented.

## 4. What the owner has to decide

1. ~~Accept, change or reject ADR-0044~~ **Done:** accepted by the owner on 2026-12-15 ("yes go ahead"), with the four changes in it.
2. **Merge `audit/independent-audit` into `develop`**, and when to release it. The branch is local; the workflow is PRs into `develop` ([CONTRIBUTING](../../CONTRIBUTING.md)), so a PR is the next step, which was not taken without the owner. The full suite runs in about 40 seconds locally (1,635 tests, build excluded); CI minutes are finite.
3. **Whether `docs/audit/` is published as is.** `SECURITY_FINDINGS.md` describes two issues that are fixed on the branch; do not publish it on a branch that lacks the fixes. `INDUSTRY_RESEARCH.md` is an analysis of other products and is deliberately not linked from the README, the quickstart or the Docker Hub overview, in line with the rule not to promote other libraries; whether to keep it in the repository at all is the owner's call.
4. **Which roadmap items to start**, if any, and the version number of the release that carries this.
5. ~~Consent for downloads~~ **Given** ("yes go ahead") and used: Autobahn and `testssl.sh` ran (below); the cross-product benchmark is in section 2c.

## 5. What the brief asked for and this audit did not do

Stated plainly so that "the audit is done" is not read as "everything in the brief was done": no external-system testing (by design); no MemorySanitizer, CodeQL or dependency scan; no Kubernetes run beyond what CI's `kind` job does; no soak, no worker-restart or daemon-restart storm measurement; no TLS or compression overhead measurement; no new language binding, no new framework integration, no history or resume, no backplane, no several-application daemon (these are in the [roadmap](ROADMAP.md) with their cost); research from ten searches, not a systematic review.
