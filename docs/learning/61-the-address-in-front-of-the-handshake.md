# Lesson 61 — The address in front of the handshake

## Goal
After this lesson you can explain what a TCP (layer 4) load balancer does to client addresses, what the PROXY protocol is and why it must be *required* rather than *accepted*, why its header has to be read underneath TLS, how a decorator transport can strip a prefix from a stream without an inbound buffer, why edge-triggered epoll makes "the bytes behind the header" the hard part, and how to prove with mutation that a test can fail. It builds on lesson 30 (per-IP limits) and ADR-0029 (the client address behind an HTTP proxy).

## The problem
wsrv limits each client address: 100 live connections and 50 new ones per second by default (ADR-0021). Behind an HTTP reverse proxy (nginx, Caddy, an ALB) every connection comes from the proxy, so ADR-0029 taught the server to read `X-Forwarded-For` from proxies it was told to trust.

A **TCP load balancer** cannot do that. It forwards bytes without parsing HTTP: AWS Network Load Balancer, HAProxy in `mode tcp`, nginx `stream`, the TLS-passthrough mode of an ingress. With TLS end to end it cannot even *see* the request, because it is encrypted. Every client then looks like the balancer, and the documentation's only advice was "switch the per-IP limits off". That turns a security default off in exactly the deployments that are exposed to the internet.

Those balancers have a standard answer, the **PROXY protocol** (HAProxy's specification, versions 1 and 2): before the first byte of the client's stream, the balancer sends one header naming the original source.

```
PROXY TCP4 203.0.113.7 192.0.2.10 56324 443\r\n        <- version 1, a text line
\r\n\r\n\0\r\nQUIT\n \x21 \x11 \x00\x0c <12 address bytes>  <- version 2, binary
```

## 1. Required, not accepted
The tempting design is "if the connection starts with a header, use it". It is wrong, and the specification says so: *the receiver MUST be configured to only receive the protocol … and MUST not try to guess whether the protocol header is present*. If a port accepted both, any client could type `PROXY TCP4 <your address> …` as its first line and become you: take your per-IP budget, or get a fresh address for every connection and walk past the limits altogether.

So `proxy_protocol = true` means two things at once:
- a peer outside `trusted_proxy` is closed at accept, before a byte is read (it may not name an address, and it cannot be served without one);
- a peer inside `trusted_proxy` **must** begin with a valid header, or it is closed.

Trust is a property of *who sent the bytes* (the TCP peer, which the kernel reports and the client cannot forge), never of *what the bytes say*.

**Two powers, two lists.** The first version reused `trusted_proxy` for "may send a PROXY header". A design review showed why that is wrong: `trusted_proxy` already means "whose `X-Forwarded-For` is believed". Balancers are usually listed as a subnet, say `10.0.0.0/16`. A client at `10.0.5.7` connecting through an internal balancer gets a header naming `10.0.5.7`, which is inside the list, so the server would read the `X-Forwarded-For` that client wrote itself, and believe any address it liked. The fix is least privilege: `proxy_protocol_from` lists who may send the header, `trusted_proxy` lists whose forwarded header is believed, and on a PROXY port the second is consulted only for the address a header names. One more line of configuration buys a trust model where every grant is for exactly one power.

## 2. Underneath TLS
The header arrives before the TLS ClientHello. If the server parsed it next to the HTTP parser, it would only ever see bytes that TLS had already decrypted: the `ws://` tests would pass and every `wss://` connection behind a balancer would fail. Before writing any code, the first question was therefore "how does `TlsTransport` get its ciphertext?". The answer (it pulls bytes through the `ITransport` it wraps, using OpenSSL memory BIOs) decided the design: the header reader is one more `ITransport` decorator, placed *under* TLS:

```
socket -> PlainTransport -> ProxyHeaderTransport -> TlsTransport (if any) -> Connection
```

The decorator pattern (lesson 23, TLS pumped through memory) pays off here: neither TLS nor the connection knows the layer exists.

## 3. Stripping a prefix without a buffer
An idle connection in wsrv holds no inbound buffer: every connection of a loop reads into one shared scratch buffer (NFR-P1). The decorator keeps that property:

- `read(out)` reads from the plain transport **into the caller's buffer** and parses it there. In the normal case the whole header is in that first read, so nothing is copied.
- When the header is complete, the bytes behind it are moved to the front of the same buffer (`std::copy` may overlap when the destination comes first) and returned.
- Only a header split across TCP segments needs memory of its own: at most 536 bytes, allocated then and freed as soon as the header is judged.

The parser itself is sans-I/O (`http/proxy_header`, ADR-0002): a pure function from "the bytes so far" to `NeedMore`, `Complete(length, source)` or `Invalid(reason)`. It refuses a hopeless prefix at once (a `G` from an HTTP client, a 64 KiB declared length from the first 16 bytes), so the server never waits for the timeout to learn something it already knows.

## 4. The edge that never comes back
Edge-triggered epoll reports "readable" when data *arrives*, not while data *is waiting*. A balancer usually sends its header and the client's first bytes in one segment. If the decorator consumed the header and returned "nothing for now", the request would sit in the kernel and epoll would never mention it again: the connection would hang until the handshake timeout. That is why the bytes behind the header are returned in the same `read()` call, and why the decorator reports `short_read_means_drained() == false` for that read (it was cut short by the header, not by an empty kernel buffer, so the connection must read on).

## 5. When to count the client
The per-IP limits are checked when the header is parsed, inside the decorator's callback, *before* any byte reaches TLS. A TLS handshake is the most expensive thing a client can make the server do; counting the client after the HTTP request (as ADR-0029 has to) would let one client behind the balancer force handshakes at any rate. The slot is recorded in a small object shared by the transport and the connection, and given back exactly once when the connection ends, whatever ended it.

One case goes the other way: if the header names an address that is itself a trusted proxy (a CDN in front of the balancer), the server reads that proxy's `X-Forwarded-For` after the request, exactly as ADR-0029 does for a direct connection from it.


The refusal answers in the protocol on the wire. On a plain port that is the same prebuilt `429` as at accept, written on the socket before anything else was. On a TLS port, where the client expects a TLS record, it is the close alone (ADR-0021 amendment A1).
## Tests worth reading
- `tests/http/proxy_header_test.cpp`: the grammar, one rule per case. *Every prefix of a valid header needs more* is the property the transport depends on.
- `tests/server/proxy_header_transport_test.cpp`: a fake transport shows the split header, the bytes behind the header, a refusal that stays final.
- `tests/server/proxy_protocol_server_test.cpp`: a real server on loopback; 127.0.0.1 plays the balancer.
- `tests/tls/tls_server_test.cpp`, `TlsServerProxyProtocol.*`: the header in clear, then a real TLS handshake. This is the test that proves the placement.
- `tests/fuzz/fuzz_proxy_header.cpp`: 33 million inputs in two minutes, checking properties, not examples.

**Proving the tests can fail.** All the new tests passed on their first run, which proves nothing by itself. So two deliberate breakages were tried: dropping the bytes behind the header made 9 end-to-end tests and 3 transport tests fail (each hanging until a 5 s timeout, exactly the epoll trap of section 4); not inserting the layer at all made the TLS test fail. A test you have never seen fail is a test you do not know works.

## Pitfalls
- **"Accept the header if present."** It is the forgery hole of section 1, not a convenience.
- **Parsing above TLS.** It passes every plain test.
- **Returning WouldBlock after consuming the header.** The request behind it is never announced again.
- **Trusting declared lengths.** Version 2 says how long it is in 16 bits; refuse more than you will ever accept before you wait for it.
- **Logging the header.** It is peer data (T14); the log line says which rule refused it, never what was in it.
- **A header that names nobody is not a licence to read `X-Forwarded-For`.** After `PROXY UNKNOWN` or a v2 LOCAL the TCP peer (the balancer) stays, and the balancer is a trusted proxy, so the ADR-0029 path would happily read the forwarded header. But a TCP balancer never writes one: whatever is there came from the client. The first version of this code made exactly that mistake and a review caught it; the fix is two lines and the test (`AHeaderThatNamesNobodyNeverLetsTheClientNameItself`) was written to fail first. Trust follows who *wrote* a value, not which component *delivered* it.
- **Counting the slot twice.** Admitted at the header, then admitted again from `X-Forwarded-For`, and released once: the table drifts. `resolve_client()` takes the slot over and skips the header lookup.

## Exercises
1. Why does `0.0.0.0/0` have prefix 96, not 0, inside the server, and what would a catch-all check that only tests `prefix == 0` miss?
2. Write a version 1 header that the parser refuses only when its CRLF arrives. Why can't every invalid line be refused early?
3. A balancer sends version 2 with a CRC32c TLV. What would it take to verify it, and what would it protect against that `trusted_proxy` does not?
4. Change `handshake_timeout` to 1 s (in C++; for `wsrvd` and embedders it is the key `handshake_timeout_ms`) and run `ABalancerThatSendsNothingIsClosedAtTheHandshakeTimeout`. The specification suggests at least 3 s; what goes wrong below that on a lossy network?
5. Move the per-IP check from the decorator's callback to `resolve_client()`. Which test still passes, and what attack does the change let back in?
6. Read option 2 of ADR-0045 (`recv` with `MSG_PEEK`). Sketch it. What would it change in `ISyscalls` and in the test fakes?
