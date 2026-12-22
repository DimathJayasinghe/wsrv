# ADR-0045: The PROXY protocol (v1 and v2) on the WebSocket listener

- Status: **Proposed** (2026-12-22; the owner asked for the missing compatibility features to be built, this is the first)
- Date: 2026-12-22
- Deciders: project owner, maintainer assistant

## Context

ADR-0029 made the per-IP limits (ADR-0021) work behind an HTTP reverse proxy by reading a forwarded-address header from trusted proxies, and left the PROXY protocol as "a later, separate decision". That later is now: a whole class of deployments has no header to read.

A **TCP (layer 4) load balancer** forwards the byte stream without understanding HTTP: AWS Network Load Balancer, HAProxy in `mode tcp`, nginx `stream`, the TCP or TLS-passthrough modes of Kubernetes ingress controllers, and the TCP load balancers of most clouds. It is also the only way to run **TLS end to end** (the balancer cannot add a header to bytes it cannot read). Behind one, every client's TCP peer is the balancer, so:

- the per-IP limits see one address for every user; OPERATIONS section 1.2 tells the operator to raise them or set them to `0`, which removes the defence against one client opening thousands of connections or handshakes (SECURITY_DESIGN T4, T7);
- the application (`open` event, handshake hook) and the logs are given the balancer's address.

These balancers solve it with the PROXY protocol (HAProxy, "The PROXY protocol, Versions 1 & 2", 2020/03/05, `doc/proxy-protocol.txt`; cited below as *spec*): before any application byte, the balancer sends one small header naming the original source and destination. Version 1 is a text line, version 2 a binary block; AWS NLB sends version 2.

Forces:
- The header arrives **before the TLS ClientHello**, so it has to be read below TLS. `TlsTransport` reads its ciphertext through the inner `ITransport` (memory BIOs, ADR-0019), so a layer between the socket and TLS sees the header first.
- The spec forbids guessing: "The receiver MUST be configured to only receive the protocol described in this specification and MUST not try to guess whether the protocol header is present or not" (spec section 2). A port either requires the header or does not have it.
- Whoever can send the header chooses the address the server believes. It must come only from configured balancers ("The receiver SHOULD ensure proper access filtering so that only trusted proxies are allowed to use this protocol", spec section 2), or it becomes a way around the per-IP limits.
- Every wire-derived length is bounded (CLAUDE.md); version 2 declares a 16-bit length.
- An idle connection holds no inbound buffer (NFR-P1, the shared per-loop read buffer of ADR-0013).

## Options considered

1. **Parse the header in the connection's handshake stage** (next to the HTTP parser). Simple, but the connection only ever sees bytes that TLS has decrypted: it works for `ws://` and breaks every `wss://` connection. Rejected.
2. **Peek at the socket** (`recv(MSG_PEEK)` up to the cap, parse, then consume exactly the header). No buffer at all, and independent of how a wrapper reads. It needs a `recv` with flags in the system-call seam (`ISyscalls`) and every fake that implements it, for a gain that matters only when a header is split across TCP segments, which the spec asks senders to avoid ("The sender must always ensure that the header is sent at once", spec section 2). Kept as the fallback if a transport ever binds the descriptor directly.
3. **A transport layer under TLS** (this ADR): `PlainTransport` -> `ProxyHeaderTransport` -> TLS (if any). It reads the header through the plain transport into the caller's buffer, moves the bytes behind the header to the front and returns them in the same call, then passes everything through. A small buffer (at most the header cap) exists only while a header is split across reads.

## Decision

Option 3, switched on per server with one setting, accepted only from `trusted_proxy`.

### 1. Configuration
- `proxy_protocol` (boolean, default `false`): a key of `ServerConfig`, of the embedded text configuration and so of `wsrvd` (`--proxy-protocol=true`, `WSRVD_PROXY_PROTOCOL=true`). A new text key, so `WSRV_ABI_VERSION` goes from 1.1 to 1.2 (ADR-0016 A4: a minor only adds keys).
- `proxy_protocol=true` with an empty `trusted_proxy` is a configuration error: the header would be believed from nobody, so every connection would be closed.
- It applies to the WebSocket listener only. The admin, publish and IPC listeners never read a header (they are reached by monitoring, publishers and the worker, not through the balancer).

### 2. Who may send it
On a PROXY listener:
- a TCP peer **outside** `trusted_proxy` is closed at accept, before a byte is read, and counted (`wsrv_connections_total{result="rejected_proxy_untrusted"}`). It cannot be served without a header (no guessing) and must not be allowed to send one (it would name any address it likes);
- a TCP peer inside `trusted_proxy` **must** begin with a valid header. Anything else closes the connection without an answer (the stream is not HTTP yet; under TLS there is no way to answer in clear) and is counted (`result="rejected_proxy_header"`).

### 3. The header (sans-I/O parser in `http/`)
The two versions are told apart by their first bytes, as spec section 2.2 allows on one port: the 12-byte version 2 signature `\r\n\r\n\0\r\nQUIT\n`, else `PROXY ` for version 1, else invalid.

Version 1 (spec section 2.1):
- `PROXY TCP4|TCP6 <source> <destination> <source port> <destination port>\r\n`, single spaces; the line, CRLF included, ends within **107 bytes**, else invalid; a bare CR or LF is invalid.
- Addresses must match the token's family (`TCP4` an IPv4 literal, `TCP6` an IPv6 literal); ports are decimal 0 to 65535 without leading zeros; IPv4 literals without leading zeros (spec: "Heading zeroes are not permitted").
- `PROXY UNKNOWN ...\r\n`: whatever follows `UNKNOWN` up to the CRLF is ignored and the TCP peer's address is kept (spec: "SHOULD accept the connection and use the real connection's parameters").

Version 2 (spec section 2.2):
- Byte 13: the version nibble must be `2`; command `0` (LOCAL) or `1` (PROXY); anything else is invalid.
- Byte 14: family `0` to `3` and transport `0` to `2`, anything else invalid.
- Bytes 15-16: `len`, big-endian. The whole header is `16 + len` bytes and must be at most **536 bytes** (the size the spec designs both formats to fit: "the smallest TCP segment that any TCP/IP host is required to support (576 - 40 = 536 bytes)"). A larger `len` is refused as soon as the 16 fixed bytes are in, before waiting for the rest.
- LOCAL (the balancer's own health checks): the address block is skipped and the TCP peer's address is kept.
- PROXY with `TCP over IPv4` (`0x11`, at least 12 address bytes) or `TCP over IPv6` (`0x21`, at least 36): the source address and port are used. `len` shorter than the block is invalid.
- PROXY with `UNSPEC` or `AF_UNIX` (family `0` or `3`): the TCP peer's address is kept (the spec lets the receiver use the real endpoints).
- PROXY with the `DGRAM` transport is invalid: this is a TCP listener, so a datagram header is a misconfigured sender.
- TLVs after the address block are walked, not interpreted: each needs 3 bytes of type and length and a value inside `len`, else the header is invalid. The CRC32c TLV is **not verified** (the spec makes verification conditional on supporting it).

### 4. Reading it (`server/ProxyHeaderTransport`)
- The header must be complete within `handshake_timeout` (default 5 s; the spec suggests at least 3 s to cover a TCP retransmit). The existing handshake timer already runs from accept, so no new timer.
- A header split across reads is tolerated (spec section 2: "Recommendation is to be tolerant"): the bytes so far are kept in a buffer of at most 536 bytes, allocated only then and freed once the header is complete.
- Bytes behind the header (the ClientHello or the `GET`) are returned in the same `read()` call. Edge-triggered epoll does not report bytes already in the kernel again, so handing them out at once is what keeps the normal case (header and request in one segment) from waiting for the timeout.
- Nothing is passed upward before the header is complete and valid (spec: "MUST NOT start processing the connection before it receives a complete and valid PROXY protocol header").
- The header bytes are never logged (T14); the log line and the metric say only which rule refused it.

### 5. Which address the server believes
- The header's source address and port replace the TCP peer as the connection's address: `Session::peer()`, the handshake hook, the per-IP limits and `log_peer`.
- If that source is itself inside `trusted_proxy` (a CDN or an HTTP proxy in front of a TCP balancer), the forwarded-address header of ADR-0029 is read with the source as the peer, exactly as for a direct connection from that proxy. Otherwise the forwarded header is ignored, as it is for any untrusted peer.
- LOCAL, `UNKNOWN`, `UNSPEC` and `AF_UNIX` keep the TCP peer (the balancer) as the client, and the forwarded header is **not** read. A TCP balancer never writes or strips that header, so after a PROXY header that named nobody, a forwarded header in the request is the client's own claim; believing it because the balancer is in `trusted_proxy` would let the client choose its address. Such connections share the balancer's per-IP budget, which is the fail-safe direction. (Found in review of the first implementation, which did read it; `ProxyProtocolServer.AHeaderThatNamesNobodyNeverLetsTheClientNameItself` pins it.)

### 6. When the per-IP limits are applied
A source outside `trusted_proxy` is admitted through the per-IP table **as soon as the header is parsed**, before a single byte reaches TLS or the HTTP parser, so one client behind the balancer cannot make the server do TLS handshakes faster than `max_new_connections_per_ip_per_second`. A refusal closes the connection without an answer (no HTTP has been read; under TLS none can be written) and is counted in the existing `wsrv_connections_total{result="rejected_ip_connections|rejected_ip_rate|rejected_ip_table"}`. The connection gives the slot back when it ends. A source that is itself a trusted proxy is admitted later, by the ADR-0029 path, once the upgrade request names the client.

### 7. Not in this decision
Interpreting TLVs (TLS details, AWS VPC endpoint ids, Azure link ids), verifying CRC32c, sending the PROXY protocol, the PROXY protocol on the admin, publish or IPC listeners, and the `Forwarded` header (RFC 7239).

## Consequences

+ The per-IP limits work behind TCP load balancers and with TLS end to end, so the documented advice to switch them off no longer applies there.
+ Behind a balancer they are applied before TLS, which is earlier than ADR-0029 can (it needs the decrypted request).
+ The application and the logs see the client, not the balancer.
+ Off by default; with it off no code path changes (the layer is not inserted).
- One more stage on every connection of a PROXY listener, and one small allocation when a header is split.
- A balancer that does not send the header makes **every** connection fail. That is the spec's intent (no guessing); the `rejected_proxy_header` counter and the `proxy_header_refused` log line make the misconfiguration visible at once.
- `trusted_proxy` now means two things on a PROXY listener (who may send the PROXY header, and whose forwarded header is believed). Both are "a component of your own infrastructure", so one list is kept; the operations guide says so.
- A refusal by the per-IP limits behind a balancer is a closed connection, not a 429, because there is nothing to answer in yet.

Revisit if: a real balancer sends a header larger than 536 bytes (TLVs), an operator needs TLV data (client certificate details, VPC endpoint id) in the application, or a transport appears that does not read through its inner `ITransport` (then option 2).
