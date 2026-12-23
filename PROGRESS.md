# Progress

What is done, what is next, open questions and decisions, so a new session can continue. Read this, [ROADMAP.md](ROADMAP.md) and `git log` first.

## State (2026-12-22)

- **Base:** `develop` at `328e5ac` (PRs #139 and #140 merged there; `main` is behind it). PR #141 (`feat/audit-followups`, close-code metrics, DELIVERY.md, fuzz-long workflow) is open against `develop` and independent of the work below; expect small conflicts in `src/base/metrics.hpp`, `CHANGELOG.md` and `docs/OPERATIONS.md` when both land.
- **Branches** (local only, not pushed): `feat/proxy-protocol` (R1), and `feat/check-config` (D1) stacked on it.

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

## Release 1.2.0 (approved by the owner, in progress)

Review fixes are in #142 (`4273ac1`) and #143. Still to do: a release-prep PR with the versions (CMakeLists, `Version.php`), CHANGELOG `[1.2.0]`, UPGRADING "From 1.1.1 to 1.2.0" (new keys, JSON logs, ABI 1.2, `--check-config`), the Kubernetes manifest and OPERATIONS 2.5 example pinned to 1.2.0 (they set `WSRVD_LOG_FORMAT`, which 1.1.1 refuses), a RELEASE.md section; the PHP Echo and interop runs on the final sources; Autobahn plain and wss (needs Docker: since 2026-12-23 Docker runs natively, and this user needs the `docker` group and a rebuilt `wsrv-dev` image); then `v1.2.0-rc.1`, artifact checks, `v1.2.0`. PR #141 stays out unless the owner says otherwise.

## Next

1. Owner review of ADR-0045, `feat/proxy-protocol` and `feat/check-config`; push and open pull requests against `develop` (the second stacked on the first) when asked.
2. R2 (fuzz targets for `client_address`, `is_valid_host_header`, `parse_ip_net`), then D3 (`Forwarded`), which shares the parser.

## Open questions for the owner

- Publish the JavaScript client on npm (ROADMAP D4)?
- PR #141 (close-code metrics, DELIVERY.md, fuzz-long workflow): left out of 1.2.0 by default; merge it for the next release?

## Decisions made (by the maintainer assistant, open to the owner)

- 2026-12-22: ADR-0045 revised and accepted on the owner's instruction ("the most matching way for our goal"): separate `proxy_protocol_from` (never every address), DGRAM falls back to the TCP peer, the parser's reason in `proxy_header_refused`; the plain-listener 429 and the other follow-ups are ROADMAP R5. 1.2.0 to be released (owner, same day) without PR #141 unless the owner says otherwise.

- 2026-12-22: the work starts from the 2026-12-15 audit roadmap and adds compatibility items; secret scans are out of scope (owner's instruction).
- 2026-12-22: the PROXY header is read by a transport decorator under TLS (not `MSG_PEEK`), the parser lives in `http/` (sans-I/O, depends on `base` only); see ADR-0045 options.

## Notes for the next session

- Native build works without Docker: `cmake --preset dev && cmake --build --preset dev -j12 && ctest --preset dev -j4`. With `-j8` on a loaded machine, gtest discovery can hit its 5 s timeout (a CMake error naming a test binary); rerun with `-j4`. `js_interop` flaked once under `-j8` and passed 3 of 3 alone (pre-existing).
- clang-format and clang-tidy are not installed on the host: format with clang-format 18 (CI's version; `pip install clang-format==18.1.8` in a scratch venv works), and run tidy in the dev image: `docker run --rm --user "$(id -u):$(id -g)" -v "$PWD:$PWD" -w "$PWD" wsrv-dev:latest bash -c 'cmake --preset tidy && cmake --build --preset tidy --target <libs>'`.
- `tools/format.sh` covers `src include tests examples` only; do not run clang-format on `apps/` (it uses longer lines).
- Docker Desktop cannot mount `/tmp`; keep scratch output under `build/` (ignored). Its DNS can fail for GitHub release assets: pass `-DFETCHCONTENT_SOURCE_DIR_GOOGLETEST=$PWD/build/dev/_deps/googletest-src` to `cmake --preset fuzz` inside the container.
