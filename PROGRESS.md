# Progress

What is done, what is next, open questions and decisions, so a new session can continue. Read this, [ROADMAP.md](ROADMAP.md) and `git log` first.

## State (2026-12-24)

- **Base:** `develop` at `c54eb30`, `main` at `e84c1d6` (1.2.0 released, both in step). PR #141 (`feat/audit-followups`, close-code metrics, DELIVERY.md, fuzz-long workflow) is still open against `develop`; expect small conflicts in `src/base/metrics.hpp`, `CHANGELOG.md` and `docs/OPERATIONS.md`.
- **Branches:** `feat/fuzz-address-parsers` (R2, local).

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

## Released: 1.2.0 (2026-12-23)

Tag `v1.2.0` on `main` at `ef6f7c1`, reached through `v1.2.0-rc.2` (`rc.1` was stopped by the release's image scan; fixed in #146). Contents: #139, #140, #142, #143, #144, #146. Record and evidence: docs/RELEASE.md section 9. PR #141 is not in it.

## In progress (after 1.2.0)

- **R2, fuzz targets for the client-address parsers** (branch `feat/fuzz-address-parsers`, from `develop`): `fuzz_client_address` (metamorphic relations: append trusted, append untrusted, prepend anything, split at a comma, caps), `fuzz_ip_net` (round trip, bit flips, `covers_every_address` exactly when both IPv4 extremes match), `fuzz_host_header` (both directions against `inet_pton`). Seeds in `tests/fuzz/corpus/{client_address,ip_net,host_header}` (the `client_address` seeds start with the selector byte). Both CI lists, docs (README, EVIDENCE, SECURITY_DESIGN section 7, EC-H03), lesson 63.
  - Found in the first minute and fixed, unit tests red first: `parse_endpoint` accepted an embedded NUL (`"10.0.0.1\0junk"`); the Host check accepted a leading zero in the IPv4 part of an IPv6 literal (`[::ffff:096.0.2.1]`, RFC 3986 3.2.2), a 400 now (CHANGELOG *Changed*).
  - Mutation: walking the list from the left made `fuzz_client_address` fail on its first corpus replay.
  - Evidence: 600 s each in the dev image (clang 18, ASan+UBSan) after the review changes, clean: `host_header` 124 million runs, `ip_net` 399 million, `client_address` 15 million. Full dev suite (GCC 15, ASan+UBSan) 1744 of 1746, 2 skipped by design (allocation-failure tests), before the review changes; `server_client_ip_test` 14 of 14 after; gates clean; clang-tidy clean on `wsrv_net`, `wsrv_http`, `wsrv_server`. (A first 600 s run of `client_address` used the binary still built with the mutation; it was discarded and repeated on a fresh build. Lesson 63, Pitfalls.)
  - A review agent found no unsound property and five weak spots, all handled: a Single list now gives no answer, malformed hops on the right must give none, a third probe form (`a.b.c.d:port`), `%XX` escapes in the Host check, the canonical prefix spelling in `fuzz_ip_net`; seeds at the 32/33-hop and 1024/1025-byte edges and a unit test for the byte edge (a `>=` mutation fails both). It also corrected the changelog (a `--config` file can carry a NUL) and the prepend claim (it holds for a client outside the trusted ranges).
  - Also corrected: SECURITY_DESIGN T28 still said "DGRAM refused" (ADR-0045 revision: it falls back to the TCP peer).

## Next

1. D3 (`Forwarded`, RFC 7239): one more entry in `kStyles` and `hop()` of `fuzz_client_address`.
2. R3, R4, R5 (ROADMAP).
3. When PR #141 lands: its fuzz-long workflow needs the three new targets in its list.
4. Small follow-up found by the R2 review: `wsrvd`'s `--config` reader (`read_config_file`, `apply_file_text`) accepts NUL and other control bytes anywhere in the file. Address values are now safe (`parse_endpoint` refuses NUL), but the file as a whole could be refused with a line number instead.

## Open questions for the owner

- Publish the JavaScript client on npm (ROADMAP D4)?
- PR #141 (close-code metrics, DELIVERY.md, fuzz-long workflow): left out of 1.2.0 by default; merge it for the next release?
- "Next major release": read as the next release (1.3, additive roadmap items) until the owner says a 2.0 with breaking changes is wanted.
- After the next major release is published: a Hashnode article about the project (owner, 2026-12-24). Draft it then; publishing it is the owner's call.

## Decisions made (by the maintainer assistant, open to the owner)

- 2026-12-22: ADR-0045 revised and accepted on the owner's instruction ("the most matching way for our goal"): separate `proxy_protocol_from` (never every address), DGRAM falls back to the TCP peer, the parser's reason in `proxy_header_refused`; the plain-listener 429 and the other follow-ups are ROADMAP R5. 1.2.0 to be released (owner, same day) without PR #141 unless the owner says otherwise.

- 2026-12-22: the work starts from the 2026-12-15 audit roadmap and adds compatibility items; secret scans are out of scope (owner's instruction).
- 2026-12-22: the PROXY header is read by a transport decorator under TLS (not `MSG_PEEK`), the parser lives in `http/` (sans-I/O, depends on `base` only); see ADR-0045 options.

## Notes for the next session

- Native build works without Docker: `cmake --preset dev && cmake --build --preset dev -j12 && ctest --preset dev -j4`. With `-j8` on a loaded machine, gtest discovery can hit its 5 s timeout (a CMake error naming a test binary); rerun with `-j4`. `js_interop` flaked once under `-j8` and passed 3 of 3 alone (pre-existing).
- clang-format and clang-tidy are not installed on the host: format with clang-format 18 (CI's version; `pip install clang-format==18.1.8` in a scratch venv works), and run tidy in the dev image: `docker run --rm --user "$(id -u):$(id -g)" -v "$PWD:$PWD" -w "$PWD" wsrv-dev:latest bash -c 'cmake --preset tidy && cmake --build --preset tidy --target <libs>'`.
- `tools/format.sh` covers `src include tests examples` only; do not run clang-format on `apps/` (it uses longer lines).
- Docker Desktop cannot mount `/tmp`; keep scratch output under `build/` (ignored). Its DNS can fail for GitHub release assets: pass `-DFETCHCONTENT_SOURCE_DIR_GOOGLETEST=$PWD/build/dev/_deps/googletest-src` to `cmake --preset fuzz` inside the container.
