# Security findings of the independent audit

Part of the [independent audit](COMPREHENSIVE_AUDIT.md), 2026-12-15, against `develop` at `0c9b74b` (release 1.1.1). Reporting policy: [SECURITY.md](../../SECURITY.md).

**This page describes only issues that are fixed on the same branch.** If you are reading it on a branch that does not contain the fixes, do not publish it before they ship ([ADR-0044](../adr/0044-findings-of-the-independent-audit.md)). Nothing here is a working exploit; the reproduction notes say what was done, not how to repeat it at scale.

## Summary

| ID | Severity | Class | Component | Status |
|---|---|---|---|---|
| F2 | **Medium** (availability; needs reach to a port that is loopback by default) | confirmed defect, reproduced | admin and publish listeners (`src/server/admin_endpoint.cpp`, `publish_endpoint.cpp`) | fixed, regression tests |
| F1 | **Low to Medium** (integrity of one feature; needs a signed-in user) | confirmed defect, reproduced by test | PHP gateway and Laravel broadcaster (`bindings/php/src/Pusher/SocketId.php`, `Laravel/WsrvBroadcaster.php`) | fixed, regression tests |
| G1 | operability, not a vulnerability | missing signal | `/readyz`, `/metrics` (`apps/wsrvd`) | added, tested end to end |

No memory-safety defect (overflow, use-after-free, data race, undefined behaviour, leak) was found. That statement has limits, set out under "What was not covered".

Severity scale: *Medium* = a remote party with the network reach the documentation allows can degrade a service the operator depends on, or a signed-in user can affect others; *Low* = needs unusual preconditions or has a narrow effect. Likelihood is stated separately because it depends on how an operator exposed the port.

## F2. A full publish or admin port could be held by idle connections

- **Where:** `PublishEndpoint::on_accept` and `AdminEndpoint::on_accept` closed the *new* connection when every slot (publish: 16, admin: 8, each for up to 5 seconds) was in use.
- **Problem:** a slot is taken by a connection that has sent nothing, and the credential cannot be checked before the head is read, so any party that can reach the port can hold every slot by opening that many idle connections and reopening them as the 5 second deadline closes them.
- **Scenario and evidence:** against a real `wsrvd` with a publish port, a script holding 16 idle connections (renewed as they expired) made **48 of 48** authenticated publishes fail over 12 seconds, and the same script before the attack made them succeed. The admin port has the same shape with 8 slots, and `/healthz` is what a liveness probe calls: 8 idle connections to an admin port reachable from the network would make a healthy server fail its probe and be restarted, which turns a connection flood into a restart loop.
- **Likelihood:** both listeners bind to loopback by default and the documentation says to keep them on a private network; the risk is real where an operator bound the admin port to `0.0.0.0` for a Prometheus scrape (the documented Kubernetes setup) or exposed the publish port to a network that is not trusted. The daemon warns (`admin_exposed`, `publish_exposed`) in that case.
- **Impact:** server-to-browser pushes stop (publish), or the orchestrator restarts the server (admin); the WebSocket port itself is not affected.
- **Fix:** a full port closes its **oldest client that has not finished its head** to make room for the newcomer. A publisher that has passed the token check (it is sending its body) is never closed for a newcomer; if every slot holds one, the newcomer is closed as before. Alternatives and why they lost are in ADR-0044 (a per-address cap would refuse legitimate publishers that share an address; a shorter head deadline shrinks the window without removing it).
- **Residual risk:** an attacker that opens as many new connections as there are slots inside the milliseconds one honest request needs still wins that request. The effect is degradation in proportion to the attacker's connection rate, not a lock-out; the honest client's retry succeeds.
- **Verification:** `AdminServer.AFullPortMakesRoomForANewcomerByDroppingTheOldestClient`, `AdminServer.ASteadyStreamOfSilentClientsDoesNotKeepProbesOut` (40 rounds, 0 refused after the fix, 40 of 40 refused before), `PublishServer.AFullPortMakesRoomByDroppingTheOldestClientThatHasNotFinishedItsHead`, `PublishServer.AClientSendingItsBodyAfterTheTokenCheckIsNeverDroppedForANewcomer` (passes before and after: it pins the property the fix must keep), `PublishServer.ASteadyStreamOfSilentClientsDoesNotKeepARealPublisherOut` (39 of 40 refused before, 0 after). The whole suite passes under ASan, UBSan and TSan.

## F1. `toOthers()` believed a number the browser wrote

- **Where:** `WsrvBroadcaster::broadcast` turned the connection number in the `X-Socket-ID` header into the `except` argument of the publish. The number came from `SocketId`, which was `<connection>.<random>` with the random half ignored.
- **Problem:** the header is written by the browser, and the connection number is the daemon's connection counter. A signed-in user sees their own socket id, so knows roughly which numbers are in use, and can send another user's connection number in the header of a request that triggers a broadcast. The daemon then leaves that connection out. Pusher, whose protocol this follows, is not exposed because its socket id is two large random numbers that must both match; wsrv excludes by connection number only because that is all the daemon knows.
- **Scenario:** user A posts a chat message with `X-Socket-ID: <B's connection>.1`; B's browser never receives the message although B is in the room. A can do this for any message A causes with `toOthers()`, and B cannot tell.
- **Likelihood:** needs a signed-in user and an application that uses `toOthers()` for something whose absence matters. Narrow, but cheap and invisible when it works.
- **Impact:** integrity of what one user sees (messages hidden from a chosen user). No disclosure of data and no access to a channel.
- **Fix:** the second number of the socket id now carries a 12-bit salt and a 21-bit HMAC-SHA256 tag keyed with the app secret; the broadcaster ignores an id whose tag is wrong (the event is then delivered to everyone, the safe way to be wrong). A forger guesses a tag with probability 2^-21 per request and cannot tell whether it worked.
- **Trade-off, stated:** the salt is shorter than the 30-bit random half it replaced, which makes socket-id reuse across a daemon restart more likely (2^-12 for the same connection number). A signature is bound to the socket id and never expires (the Pusher protocol has no timestamp), so reuse matters only to a user who holds an old signature for a channel they have lost access to and gets a new connection with the same number and salt; they cannot choose the number. Judged far less likely than the forgery removed; recorded in [LIMITATIONS](LIMITATIONS.md).
- **Compatibility:** a gateway older than the fix hands out ids the new broadcaster does not honour, so `toOthers()` stops excluding the sender until the worker is upgraded. Upgrade the worker first ([UPGRADING](../UPGRADING.md)).
- **Verification:** `pusher socket id with a secret: ...` in `bindings/php/tests/PusherCoreTest.php`: a neighbour's connection number with the same second half, another secret, each of the 21 tag bits flipped, a made-up second number and 5,000 guesses are all refused; the id still has the shape `pusher-js` expects. Before the fix the test that names the neighbour's connection number failed ("expected NULL, got 4243").

## G1. The worker's absence was invisible (operability)

Not a vulnerability: a crashed PHP worker left a daemon that `/healthz` and `/readyz` called healthy and that kept accepting browsers it could not serve. Added `wsrv_ipc_application_connected` and `ready_requires_application` (default off). Verified end to end: a real `wsrvd` and a real PHP client, `readyz` 503, then 200 while connected, then 503 after it left, `healthz` 200 throughout, the gauge 0, 1, 0. See ADR-0044 for the reasoning on why `/healthz` does not follow the worker.

## Observations that are not findings

These were examined and are either documented decisions or too weak to call defects; each could change if the deployment assumptions change.

| ID | Observation | Why it is not a finding |
|---|---|---|
| O1 | The TCP IPC link, the publish endpoint and the admin listener are plain text, so their tokens travel unencrypted | documented, warned at start on a non-loopback bind, and the token is a generated 256-bit one that cannot be guessed ([ADR-0038](../adr/0038-tcp-transport-for-the-ipc-link.md), [0039](../adr/0039-generated-token-for-the-publish-endpoint.md)); sniffing needs a position on the path |
| O2 | The TCP IPC waiting room (8 places) evicts its oldest unauthenticated connection when full, so a party that can reach the port can delay a reconnecting worker's `HELLO` | the real worker is accepted the moment its `HELLO` is read, and the attacker needs more than 8 connections inside that window; the effect is a retry, and an *established* application can never be displaced. Read from the code; not measured |
| O3 | The admin listener has no `Host` check (DNS rebinding of a loopback port) | exposes aggregate counters only, `admin_token_file` closes it, and a Host allowlist would break scrapes that use a service name |
| O4 | `wsrv-install-lib` takes its checksum from the release it downloads, so the checksum proves integrity, not authenticity | documented; `--sha256=` with a hash from `gh attestation verify` closes it. It follows up to five redirects through PHP's HTTP stream wrapper without restricting the scheme of the target (*read, not tested*): GitHub does not redirect to plain HTTP, but refusing any non-HTTPS redirect would be a small hardening worth making (roadmap, not done here) |
| O5 | A Pusher signature never expires | a property of the protocol; see F1's trade-off |
| O6 | `Origin` is not authentication | RFC 6455 section 10.2; the daemon says so |

## Checked and found sound

Each line is something that was read or run and held. "Read" means source reading by the reviewer; "ran" means a test or tool was executed.

- **Token handling.** Constant-time comparison for the IPC `HELLO`, the publish bearer and the admin bearer (ran: existing tests; read: `constant_time_equal`, `Signature::verify` uses `hash_equals`). The TCP IPC token must be a generated one with a checksum, so a chosen token is refused at start (read: `read_ipc_token`; this refuted a suspicion that a 1-byte token could reach a TCP listener). Token files must be mode `0600` and owned by the daemon's user; the generator uses `O_EXCL|O_NOFOLLOW`.
- **Publish endpoint ordering.** The head is parsed, then the token is compared, then the length is checked, then a body buffer is reserved: an unauthenticated peer cannot make the daemon allocate (read; tests `WrongTokenNeverReachesTheAction...`). `Transfer-Encoding`, `Expect`, repeated `Content-Length`, bytes after the body are refused.
- **HTTP request parser.** Rejects bare CR/LF, NUL, obsolete folding, oversize heads, a target that is not origin-form (read; 14 fuzz targets, below).
- **Handshake.** Method, version, exactly one `Host` (syntax checked), no body, `Upgrade`/`Connection` tokens, a 24-character key that decodes to 16 bytes, version 13, a single `Origin` against an allowlist with a **secure default** (no origin allowed until configured), subprotocol offers bounded and de-duplicated (read).
- **Proxy address.** `X-Forwarded-For` is read only from a peer inside `trusted_proxy`, walking from the right; a malformed entry spoils the whole list; a header from an untrusted peer is ignored (read; `ClientIpServer.AHeaderFromAnUntrustedPeerIsIgnored`).
- **Deflate.** Window bits range-checked, a decompression ratio cap enforced before the size cap, a restart after a final block allowed once per message, "message ends inside a block" refused (read; `ServerDeflate.ADecompressionBombIsRefusedWith1009...`; fuzz target `inflate`).
- **Pusher gateway.** Signature binds socket id, channel and `channel_data`; the user id in a whisper is the signed one; channel names are restricted to the daemon's alphabet and 128 bytes; the counters and tables that grow with peer input that were read are bounded (read; the 2,314-line `PusherGatewayTest` and the real-browser run).
- **Supply chain of the repository.** Every GitHub Action is pinned by commit SHA, every workflow starts with `contents: read`, release signing uses short-lived OIDC credentials, no `pull_request_target` (read: `.github/workflows`).
- **Runtime image.** The runtime image runs as uid 10001 with a private `0700` socket directory; the admin listener is loopback in the image; `HEALTHCHECK` needs no credential (read: `docker/wsrvd.Dockerfile`).

## What was not covered

- **No external or exhaustive review.** The reviewer read, in full, the HTTP parser, the handshake rules, the Host, publish, admin and proxy-address code, the broker, the IPC server, the token files, the Pusher gateway, the signature code, the Laravel broadcaster and the installer; and in part the zlib codec, the session and connection code. About a fifth of the 22,000 lines of `src/` and `apps/` was read line by line. The remaining modules (`connection.cpp`, `session.cpp`, `message_assembler.cpp`, `frame_parser.cpp`, `tls/`, `capi/`) were exercised by the sanitiser, TSan and fuzz runs below but **not** reviewed line by line.
- **TLS.** Not re-tested: the project's `testssl.sh` run (A+) was not repeated (it downloads a third-party tool; the maintainer's connection is metered). OpenSSL itself is out of scope.
- **Autobahn.** Not re-run (it pulls a Docker image). The 517-case result in [EVIDENCE](../EVIDENCE.md) is the maintainer's.
- **The C ABI** (`wsrv.h`, `capi/`) ownership rules were not audited beyond the existing C host test.
- **Active network testing** was limited to a local daemon; nothing was run against any external system.
- **Fuzzing** was 180 seconds per target on the 14 existing targets; the results are in [IMPLEMENTATION_REPORT](IMPLEMENTATION_REPORT.md).
- **MemorySanitizer, CodeQL and dependency scanning** were not run (MSan needs an instrumented libc++; the others need a service or a download). The image-scan and SBOM steps of `release.yml` exist.
