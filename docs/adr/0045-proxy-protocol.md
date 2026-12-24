# ADR-0045: The PROXY protocol (v1 and v2) on the WebSocket listener

- Status: **Accepted** (2026-12-22; the owner asked for the decisions that fit the project's goals best for the long term and approved the release that carries them; revised the same day after a three-lens design review, see "Revision")
- Date: 2026-12-22
- Deciders: project owner, maintainer assistant

## Context

ADR-0029 made the per-IP limits (ADR-0021) work behind an HTTP reverse proxy by reading a forwarded-address header from trusted proxies, and left the PROXY protocol as "a later, separate decision". A whole class of deployments has no header to read.

A **TCP (layer 4) load balancer** forwards the byte stream without understanding HTTP: AWS Network Load Balancer, HAProxy in `mode tcp`, nginx `stream`, the TCP or TLS-passthrough modes of Kubernetes ingress controllers. It is also the only way to run **TLS end to end**. Behind one, every client's TCP peer is the balancer, so the per-IP limits see one address (OPERATIONS 1.2 told operators to switch them off, removing the defence of SECURITY_DESIGN T4 and T7), and the application and the logs see the balancer.

These balancers name the client with the PROXY protocol (HAProxy, "The PROXY protocol, Versions 1 & 2", 2020/03/05, `doc/proxy-protocol.txt`, cited as *spec*): one header before the first application byte; version 1 is a text line, version 2 binary (AWS NLB sends version 2).

Forces:
- The header arrives **before the TLS ClientHello**, so it is read below TLS. `TlsTransport` reads its ciphertext through the inner `ITransport` (memory BIOs, ADR-0019).
- The spec forbids guessing ("MUST not try to guess whether the protocol header is present", section 2) and asks for access filtering ("only trusted proxies are allowed to use this protocol").
- Whoever may send the header chooses the address the server believes. That is a different power from "whose `X-Forwarded-For` is believed", and the two are held by different machines (a TCP balancer versus an HTTP proxy or CDN).
- Every wire-derived length is bounded; an idle connection holds no inbound buffer (NFR-P1).
- At 1.2.0 the key names and their meaning become a promise for all of 1.x.

## Options considered

Where the header is read:
1. **In the connection's handshake stage.** Sees only decrypted bytes: works for `ws://`, breaks every `wss://` connection. Rejected.
2. **Peek at the socket** (`recv(MSG_PEEK)`). No buffer at all, but needs a `recv` with flags in `ISyscalls` and every fake. Kept as the fallback if a transport ever binds the descriptor directly.
3. **A transport layer under TLS** (chosen): `PlainTransport` -> `ProxyHeaderTransport` -> TLS (if any).

Who may send it:
4. **Reuse `trusted_proxy`** (the first version of this ADR; nginx's single `set_real_ip_from` works this way). Rejected in review: it merges two powers. A balancer subnet listed to authorise the PROXY header also made every address in it a trusted forwarded-header proxy, so a client inside that range, connecting through an internal balancer, could name itself with its own `X-Forwarded-For` and walk past the per-IP limits; and a CDN range listed for `X-Forwarded-For` could send a PROXY header directly.
5. **A separate key that defaults to `trusted_proxy`.** Makes the merged list the zero-configuration path, freezing option 4's problem.
6. **A separate, required key `proxy_protocol_from`** (chosen), as Traefik (`proxyProtocol.trustedIPs` apart from `forwardedHeaders.trustedIPs`) and Caddy (the `proxy_protocol` listener's own allow list) do.

## Decision

### 1. Configuration (frozen at 1.2.0)
- `proxy_protocol` (boolean, default `false`; `--proxy-protocol`, `WSRVD_PROXY_PROTOCOL`, the embedded key, `ServerConfig::proxy_protocol`). `true` means: a PROXY v1 or v2 header is **required** on every connection of the WebSocket listener, the version told apart by its signature, and only peers in `proxy_protocol_from` may connect. **Never** a "use the header if present" mode. Version pinning or a mixed port, if ever wanted, gets a new key; this one does not widen.
- `proxy_protocol_from` (repeatable address or CIDR, at most 64, `ServerConfig::proxy_protocol_from`): the TCP load balancers allowed to send the header. Required with `proxy_protocol`, refused without it, never a range that covers every address (`0.0.0.0/0`, `::/0`, `::ffff:0:0/96` or anything wider), so one line cannot turn the filter off. It never falls back to `trusted_proxy`.
- `trusted_proxy` keeps its one meaning, "whose forwarded header is believed" (ADR-0029). On a PROXY listener it is consulted only for the **source the header names** (a CDN or HTTP proxy in front of the balancer), never for the TCP peer, and it is normally empty.
- New text keys, so `WSRV_ABI_VERSION` is 1.2 (ADR-0016 A4: a minor only adds keys).
- The WebSocket listener only. The admin, publish and IPC listeners never read a header; a per-listener switch, if needed, is a new key.

### 2. Who may send it
On a PROXY listener a TCP peer outside `proxy_protocol_from` is closed at accept, before a byte is read (`wsrv_connections_total{result="rejected_proxy_untrusted"}`, log `proxy_untrusted`). A listed balancer **must** begin with a valid header; anything else is closed without an answer (`result="rejected_proxy_header"`, log `proxy_header_refused` with the parser's reason: fixed text, never header bytes, T14). The balancers take no per-IP slot at accept (`accept_takes_ip_slot`, the one predicate the accept path and the release share).

### 3. The header (sans-I/O parser in `http/`)
- Version 2 by its 12-byte signature, version 1 by `PROXY `, anything else invalid at once.
- Version 1 (spec 2.1): single spaces, `TCP4` or `TCP6` with literals of that family (no leading zeros in IPv4), ports 0 to 65535 without leading zeros, CRLF within **107 bytes**, a bare CR or LF invalid; `UNKNOWN` keeps the TCP peer.
- Version 2 (spec 2.2): version nibble 2, command LOCAL or PROXY, family 0 to 3, transport 0 to 2, `16 + len` at most **536 bytes** (refused from the 16 fixed bytes, not waited for). 536 is this project's cap (the size the spec designs both formats to fit), not a spec maximum: a later minor may raise it, never lower it within 1.x. LOCAL keeps the TCP peer. PROXY over TCP4 or TCP6 needs an address block of 12 or 36 bytes and names the source. UNSPEC, AF_UNIX and the DGRAM transport fall back to the TCP peer (spec 2.2: an unsupported protocol "falls back to the UNSPEC mode").
- TLVs: walked for TCP4/TCP6 (each must fit inside `len`), **not used in this version**; LOCAL, UNSPEC, AF_UNIX and DGRAM discard the block. A CRC32c TLV is **not verified in this version**; a later version may verify it and close a connection whose checksum is wrong (spec 2.2.3).

### 4. Reading it (`server/ProxyHeaderTransport`)
- Within `handshake_timeout` (default 5 s; one pre-open deadline armed at accept that also covers TLS and the HTTP head; a `ServerConfig` field, not a `wsrvd` key today; since ROADMAP R5 also the key `handshake_timeout_ms`).
- A split header is tolerated until that deadline or end of stream, then refused; its bytes are kept in at most 536 bytes, allocated then and freed once judged.
- Bytes behind the header (the ClientHello or the `GET`) are returned in the same `read()` call: edge-triggered epoll does not report them again.
- Nothing passes upward before the header is complete and valid (spec: "MUST NOT start processing the connection before…").

### 5. Which address the server believes
- A header that names a source outside `trusted_proxy`: that source and port are the client (`Session::peer()`, the handshake hook, the per-IP limits, `log_peer`); its `X-Forwarded-For` is ignored.
- A source inside `trusted_proxy` (a CDN in front of the balancer): its `X-Forwarded-For` is read with the ADR-0029 rules.
- LOCAL, `UNKNOWN`, UNSPEC, AF_UNIX, DGRAM: the balancer is the client and `X-Forwarded-For` is **never** read (a TCP balancer neither writes nor strips it, so it would be the client's own claim). Such a connection takes a per-IP slot under the balancer's address only if it completes an upgrade; a balancer's TCP health check takes none.

### 6. When the per-IP limits are applied
A source outside `trusted_proxy` is admitted through the per-IP table **as soon as the header is parsed**, before any byte reaches TLS or the HTTP parser, so one client behind the balancer cannot make the server do TLS handshakes faster than its rate. A refusal closes the connection (counted in the existing `rejected_ip_*` results); since ADR-0021 amendment A1 a plain listener first sends the prebuilt 429 or 503, a TLS listener nothing. A CDN-named client and the balancer itself are admitted after the upgrade request, as in ADR-0029.

### 7. Not in this decision (each additive later)
An HTTP 429 with `Retry-After` for a header-time refusal on a listener without TLS (never cleartext on a TLS listener); exposing the destination address or a bounded allow-list of identity TLVs (AWS `0xEA` VPC endpoint id, Azure link id) to the application through new handshake-hook and IPC fields; CRC32c verification; PROXY on the admin, publish or IPC listeners; the `Forwarded` header (RFC 7239). The SSL and AUTHORITY TLVs are the balancer's claims and must never become an authentication signal without their own ADR.

## Consequences

+ The per-IP limits work behind TCP load balancers and with TLS end to end, applied before TLS.
+ The application and the logs see the client, not the balancer.
+ Two lists, two powers: a balancer cannot vouch for a forwarded header, and a forwarded-header proxy cannot send a PROXY header.
+ Off by default; with it off the layer is not inserted and nothing changes.
- One more key to explain; OPERATIONS 1.2.4 gives the recipes (AWS NLB needs `proxy_protocol_v2.enabled` and client-IP preservation off, or IP targets, so the TCP peer is the balancer).
- A balancer that does not send the header makes every connection fail (the spec's intent); `rejected_proxy_header` and `proxy_header_refused` show it at once.
- A connection that never sends a header holds a global slot for up to `handshake_timeout` before any per-IP accounting, bounded by `max_connections` (the exposure ADR-0029 accepts for HTTP proxies).
- On a PROXY listener `wsrv_connections_total{result="accepted"}` also counts connections later refused at the header.

Revisit if: a real sender needs more than 536 bytes; an operator needs the destination address or TLV data; a mixed port (header from balancers, direct clients served) is requested; a health check must reach the admin listener through the balancer; or a transport appears that does not read through its inner `ITransport` (then option 2).

## Revision (2026-12-22, before release)

The first version reused `trusted_proxy` for the PROXY senders, refused DGRAM headers and logged a fixed refusal text. A design review with three lenses (security, operator, evolution) and a judge found the spoofing path of option 4, so: the separate `proxy_protocol_from` with its catch-all refusal, DGRAM falling back as the spec says, the parser's reason in the log line, the explicit admission of a balancer-named connection, and the wording on TLVs, CRC32c, the size cap and refusals as "not in this version". An earlier review of the same day had already removed the case where a header that named nobody let the client's own `X-Forwarded-For` be believed.
