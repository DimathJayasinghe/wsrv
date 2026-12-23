# Progress

What is done, what is next, open questions and decisions, so a new session can continue. Read this, [ROADMAP.md](ROADMAP.md) and `git log` first.

## State (2026-12-22)

- **Base:** `develop` at `328e5ac` (PRs #139 and #140 merged there; `main` is behind it). PR #141 (`feat/audit-followups`, close-code metrics, DELIVERY.md, fuzz-long workflow) is open against `develop` and independent of the work below; expect small conflicts in `src/base/metrics.hpp`, `CHANGELOG.md` and `docs/OPERATIONS.md` when both land.
- **Branch:** `feat/proxy-protocol` (local only, not pushed).

## Done

- **R1, the PROXY protocol v1/v2** (ADR-0045, Accepted 2026-12-22 after a three-lens design review that split the balancer list into `proxy_protocol_from`). Parser `src/http/proxy_header.*`, transport `src/server/proxy_header_transport.*`, wiring in `Server::on_accept`, `LoopShard::adopt`, `Connection::resolve_client`/`release`, config key in `ServerConfig`, `EmbeddedConfig` and `wsrvd --help`, two counters, two log events, `fuzz_proxy_header`, docs (OPERATIONS 1.2.4, DEPLOYMENT 5, SECURITY_DESIGN T28, EC-N21, EVIDENCE, README, CHANGELOG), lesson 61.
  - A review found that a PROXY header naming nobody (LOCAL, UNKNOWN) let the client's own `X-Forwarded-For` be believed (the balancer is a trusted proxy); fixed in `Connection::forwarded_client()`, test written red first.
  - Evidence: full dev suite (GCC 15, ASan+UBSan) 1720 of 1720 (including `php_unit`, which caught that the new root files needed `export-ignore`); clang-tidy (dev image, clang 18, libc++) clean on `wsrv_http`, `wsrv_server`, `wsrv_capi`, `wsrv_wsrvd`; `format-check`, `check-banned`, `check-includes`, `header-check` clean; `fuzz_proxy_header` 33.1 million runs in 121 s, clean; two mutations (drop the bytes behind the header; do not insert the layer) each made the new tests fail.
  - ThreadSanitizer (dev image, clang 18): the new tests and the neighbouring `ClientIpServer`, `IpLimitsServer` and `TlsServer` suites pass with no report. The full TSan suite was not run.
  - Not run: the full TSan suite, the release (LTO) preset, the PHP and JS suites on their own CI images, Autobahn (the change is off by default and does not touch the protocol path; Autobahn is still worth a run before a release).

## Paused (2026-12-22, owner asked to pause)

Uncommitted on `feat/proxy-protocol`: fixes from the pre-release review (log lines before the upgrade name the client the PROXY header named, the header-time `ip_limit` line carries the client with `log_peer`, stale comments in `proxy_header.hpp` and `metrics.hpp`, the PROXY threat row renumbered T28 with EVIDENCE at 28 rows, ABI 1.2 notes list all five new keys, the healthcheck caveat in OPERATIONS 1.2.4, a new `ConnectionTest` for the logged peer). Full suite 1724 of 1724; **one clang-tidy error left**: `connection.cpp:1077` unchecked optional access in `Connection::log` (rewrite the `unresolved` choice with `value_or`). Then: commit, push #142, rebase `feat/check-config` (#143) and do its two fixes (`UnixListener::check` also runs the read-only `lstat` part of `clear_stale`: a file or directory at the socket path; a `--check-config` warning for a PROXY listener without `admin_port`), push with `--force-with-lease`.

Release 1.2.0 (approved by the owner, not started): a release-prep PR with the versions (CMakeLists, `Version.php`), CHANGELOG `[1.2.0]`, UPGRADING "From 1.1.1 to 1.2.0" (new keys, JSON logs, ABI 1.2, `--check-config`), the Kubernetes manifest and OPERATIONS 2.5 example pinned to 1.2.0 (they set `WSRVD_LOG_FORMAT`, which 1.1.1 refuses), a RELEASE.md section; the PHP Echo and interop runs on the final sources; Autobahn plain and wss; then `v1.2.0-rc.1`, artifact checks, `v1.2.0`. PR #141 stays out unless the owner says otherwise.

## Next

1. Owner review of ADR-0045 and of `feat/proxy-protocol`; push and open a pull request against `develop` when asked.
2. **D1 `wsrvd --check-config`** (ROADMAP section 2).
3. R2 (fuzz targets for `client_address`, `is_valid_host_header`, `parse_ip_net`), then D3 (`Forwarded`), which shares the parser.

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
