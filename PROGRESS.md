# Progress

What is done, what is next, open questions and decisions, so a new session can continue. Read this, [ROADMAP.md](ROADMAP.md) and `git log` first.

## State (2026-12-25)

- **Base:** `develop` (R2, R3, R4, R5, D3 and PR #141 merged), 1.3.0 released from `main` at `2724ace` (tag `v1.3.0`).
- **Now:** nothing in progress; see Next.

## Done

- **R1, the PROXY protocol v1/v2** (ADR-0045, Accepted 2026-12-22 after a three-lens design review that split the balancer list into `proxy_protocol_from`). Parser `src/http/proxy_header.*`, transport `src/server/proxy_header_transport.*`, wiring in `Server::on_accept`, `LoopShard::adopt`, `Connection::resolve_client`/`release`, config key in `ServerConfig`, `EmbeddedConfig` and `wsrvd --help`, two counters, two log events, `fuzz_proxy_header`, docs (OPERATIONS 1.2.4, DEPLOYMENT 5, SECURITY_DESIGN T28, EC-N21, EVIDENCE, README, CHANGELOG), lesson 61.
  - A review found that a PROXY header naming nobody (LOCAL, UNKNOWN) let the client's own `X-Forwarded-For` be believed (the balancer is a trusted proxy); fixed in `Connection::forwarded_client()`, test written red first.
  - Evidence: full dev suite (GCC 15, ASan+UBSan) 1720 of 1720 (including `php_unit`, which caught that the new root files needed `export-ignore`); clang-tidy (dev image, clang 18, libc++) clean on `wsrv_http`, `wsrv_server`, `wsrv_capi`, `wsrv_wsrvd`; `format-check`, `check-banned`, `check-includes`, `header-check` clean; `fuzz_proxy_header` 33.1 million runs in 121 s, clean; two mutations (drop the bytes behind the header; do not insert the layer) each made the new tests fail.
  - ThreadSanitizer (dev image, clang 18): the new tests and the neighbouring `ClientIpServer`, `IpLimitsServer` and `TlsServer` suites pass with no report. The full TSan suite was not run.
  - CI parity in the dev image at the R1 commit (clang 18 and GCC 14 as in CI): `dev-clang` 1717 of 1718, `release` (LTO) 1720 of 1721, `tsan` 1716 of 1717. The one failure in each is `php_unit` refusing a skipped test: run from a `git worktree`, `.git` is a file and PackageTest skips with "not a git checkout"; in a normal checkout it passes. These presets were not re-run with D1 on top (D1's libraries were compiled by clang 18 with libc++ under clang-tidy; its tests ran with GCC 15 only).
  - Not run: the JS suite on Node in the dev image (no Node there; it passes natively), Autobahn (the change is off by default and does not touch the protocol path; worth a run before a release).

- **D1, `wsrvd --check-config`** (ROADMAP section 2). `ServerBuilder::check()` (shares `resolved_config()` with `build()`), `EmbeddedServer::check()` (shares `configure()` with `build_server()`), `apps/wsrvd/check_config.*` (`describe`, `config_warnings`), the mode in `main.cpp`, `is_loopback` moved to `net/endpoint` (the two private copies in `server.cpp` and `ipc_server.cpp` removed), docs (OPERATIONS 7, DEPLOYMENT 3, CHANGELOG), lesson 62.
  - A review compared the check with real starts of the same settings and found one gap (a socket directory others can write to passed the check, a start refused it): `UnixListener::check()` now holds steps 1 and 2 of `open()`, and the check calls it.
  - Evidence: 20 new tests (builder 2, embedded 4, daemon 8, `UnixListener::check` 1, `is_loopback` 1, the real binary 4, exit codes and reasons included); full dev suite 1740 of 1740; gates clean; clang-tidy clean on net, server, capi, wsrvd and the `wsrvd` binary.

## Released: 1.3.0 (2026-12-25)

Tag `v1.3.0` on `main` at `2724ace`, the commit of `v1.3.0-rc.1`. Contents: #141 and #150 to #158. Record and evidence: docs/RELEASE.md section 10.

## Released: 1.2.0 (2026-12-23)

Tag `v1.2.0` on `main` at `ef6f7c1`, reached through `v1.2.0-rc.2` (`rc.1` was stopped by the release's image scan; fixed in #146). Contents: #139, #140, #142, #143, #144, #146. Record and evidence: docs/RELEASE.md section 9. PR #141 is not in it.

## Done in 1.3.0

- **R2** merged into `develop` as #150 (`4755675`): fuzz targets for the client-address parsers; two bugs found and fixed (see CHANGELOG [Unreleased]).
- **D3, the `Forwarded` header (RFC 7239)**, merged as #151 (`fff915b`): ADR-0029 amendment A1; `src/http/forwarded.*` (quote-aware element splitter, strict pair grammar); `ForwardedStyle::Forwarded` and the shared walk in `client_ip.cpp` (an element the walk reaches without a usable `for` gives no answer); `fuzz_client_address` extended (per-style hops, "that hop or nothing" for same-line appends, the RFC 7239 7.4 rewrite relation, seeds re-encoded); docs (OPERATIONS 1.2, wsrv.h, `wsrvd --help`, EC-N21, SECURITY_DESIGN 7, CHANGELOG, UPGRADING), lesson 64.
  - Tests first: 8 of 10 syntax tests and 3 walk tests red against stubs. One real bug found by them: a line ending in `\` inside an open quote lost its last element.
  - Mutations: a splitter that ignores quotes, and a walk that steps over unusable elements, each fail their unit test and `fuzz_client_address`.
  - Evidence: `fuzz_client_address` 600 s clean on the final code (4.5 million runs; slower per input than R2 because each input now checks more relations); full dev suite (GCC 15, ASan+UBSan) 1763 of 1763, 2 skipped by design; gates clean; clang-tidy clean on `wsrv_http` and `wsrv_server` (it first asked for `forwarded.cpp` to be split into smaller functions, done without a change in behaviour, then re-tested and re-fuzzed).

- **R5, `handshake_timeout_ms`**, merged as #152 (`5f35b9d`): the embedded key (so also `--handshake-timeout-ms` and `WSRVD_HANDSHAKE_TIMEOUT_MS`), shown by `--check-config`; C ABI 1.3; tests first (config key, check-config by flag and by environment). Evidence: full dev suite 1765 of 1765; gates clean; clang-tidy clean on `wsrv_capi` and `wsrv_wsrvd` (the key sits in the second key table, like the 1.2 keys, to keep `set` under the size limit).
- **R5, no cleartext refusal on a TLS port**, merged as #153 (`811c824`): ADR-0021 amendment A1; `Server::answer_if_plain` sends the prebuilt 429/503 only when there is no transport wrapper. Test first (`TlsServer.AnAddressOverItsLimitIsClosedWithoutACleartextAnswer`, red: it received `HTTP/1.1 429 ...` on the TLS port). New row EC-T08. Evidence: full dev suite 1762 of 1764, the two failures passing 3 of 3 alone (see the flake note below); gates and clang-tidy on `wsrv_server` clean.
  - **Flake seen once:** `ProxyProtocolServer.AHeaderSplitAcrossSegmentsIsWaitedFor` got no `101` within 5 s during that full-suite run (the machine was loaded: another test took 12 s). It passed 3 of 3 alone and 480 of 480 in a stress run (8 processes, 60 repeats each). Tracing `ProxyHeaderTransport` for three segments found no bug. The cause is not known; watch for it in CI.

- **R5, the answer at the PROXY header** (merged as #154, `792794f`): a client the header names that is over its per-IP limit gets the prebuilt 429/503 on a plain listener (`refusal_answer()` in `ip_limits.hpp`, shared with the accept path), the close alone behind TLS. `ThePerIpLimitCountsTheClientTheHeaderNamesNotTheBalancer` now expects the 429 (red first); `TlsServerProxyProtocol.AClientOverItsLimitIsClosedWithoutACleartextAnswer` guards the TLS side. Evidence: full dev suite 1767 of 1767; gates and clang-tidy on `wsrv_server` clean.

- **R3, histograms and worker gauges**, merged as #155 (`40025de`): ADR-0046; the bucket bounds are the maintainer assistant's proposal, asked for by the owner. Mutation: `>` to `>=` in `bucket_of` fails the boundary test. Lesson 65.
- **R4, the IPC conformance suite**, merged as #156 (`39c215a`): ADR-0047; `tests/conformance/` with a fake daemon (12 scenarios) and the real `wsrvd` (6). The PHP client and the reference application pass both; a deliberately broken client fails. Lesson 66.
- **R5, the last item**, merged as #157 (`891faf4`): `fuzz-long` runs weekly on `develop` once the file is on `main`; `bindings/php/tests/fuzz_decoder.php` (9.9 million inputs in 60 s without a finding; a decoder with a broken size check fails at input 421).

## Next

1. Draft the Hashnode article; publishing it is the owner's call.
2. After every release: update the site in `../wsrv_website` (`WSRV_REPO=../wsrv npm run sync`, the version and figures in `src/data/facts.ts`, `npm run check`).
3. Small follow-up found by the R2 review: `wsrvd`'s `--config` reader (`read_config_file`, `apply_file_text`) accepts NUL and other control bytes anywhere in the file. Address values are now safe (`parse_endpoint` refuses NUL), but the file as a whole could be refused with a line number instead.
4. Small follow-up found during the 1.3.0 release: `wsrvd --help` does not list 17 settings (TLS, the broker limits, the handshake hook, `handshake_timeout_ms`, ...) and does not say so; list them or point to OPERATIONS 1.

## Open questions for the owner

- Publish the JavaScript client on npm (ROADMAP D4)?
- "Next major release": read as the next release (1.3, additive roadmap items) until the owner says a 2.0 with breaking changes is wanted.
- After the next major release is published: a Hashnode article about the project (owner, 2026-12-24). Draft it then; publishing it is the owner's call.

## Decisions made (by the maintainer assistant, open to the owner)

- 2026-12-22: ADR-0045 revised and accepted on the owner's instruction ("the most matching way for our goal"): separate `proxy_protocol_from` (never every address), DGRAM falls back to the TCP peer, the parser's reason in `proxy_header_refused`; the plain-listener 429 and the other follow-ups are ROADMAP R5. 1.2.0 to be released (owner, same day) without PR #141 unless the owner says otherwise.

- 2026-12-22: the work starts from the 2026-12-15 audit roadmap and adds compatibility items; secret scans are out of scope (owner's instruction).
- 2026-12-22: the PROXY header is read by a transport decorator under TLS (not `MSG_PEEK`), the parser lives in `http/` (sans-I/O, depends on `base` only); see ADR-0045 options.

## Notes for the next session

- Native build works without Docker: `cmake --preset dev && cmake --build --preset dev -j12 && ctest --preset dev -j4`. With `-j8` on a loaded machine, gtest discovery could hit its 5 s timeout (a CMake error naming a test binary, no test run); the limit is 60 s since 1.3.0. An idle 20-core machine runs the suite in about 40 s with `-j10`. `js_interop` flaked once under `-j8` and passed 3 of 3 alone (pre-existing).
- clang-format and clang-tidy are not installed on the host: format with clang-format 18 (CI's version; `pip install clang-format==18.1.8` in a scratch venv works), and run tidy in the dev image: `docker run --rm --user "$(id -u):$(id -g)" -v "$PWD:$PWD" -w "$PWD" wsrv-dev:latest bash -c 'cmake --preset tidy && cmake --build --preset tidy --target <libs>'`.
- `tools/format.sh` covers `src include tests examples` only; do not run clang-format on `apps/` (it uses longer lines).
- Docker Desktop cannot mount `/tmp`; keep scratch output under `build/` (ignored). Its DNS can fail for GitHub release assets: pass `-DFETCHCONTENT_SOURCE_DIR_GOOGLETEST=$PWD/build/dev/_deps/googletest-src` to `cmake --preset fuzz` inside the container.
