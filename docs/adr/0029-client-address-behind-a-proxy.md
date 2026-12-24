# ADR-0029: The client address behind a reverse proxy

- Status: **Accepted** (2026-11-23; the owner asked for the production gaps to be closed before the stable release, and this was the first of them)
- Date: 2026-11-23
- Deciders: project owner, maintainer assistant

## Context
Almost every production deployment puts `wsrvd` behind something: nginx, Caddy, a cloud load balancer, a Kubernetes ingress. Then the TCP peer of every connection is the proxy. Three things break:
- **Per-IP limits (ADR-0021)** see one address for all users, so the default 100 connections per IP refuses real users; the documented workaround was to switch the limits off, which removes the defence.
- **The application** (`open` event, the handshake hook) is told the proxy's address as the client's.
- Logs name the proxy.

`docs/OPERATIONS.md` and `PROTOCOL_EDGE_CASES` (EC-N21) said `trusted_proxies`, PROXY protocol and `X-Forwarded-For` were supported. None was implemented: the documents promised what the code did not do. This ADR builds the first, most common part and corrects the text for the rest.

## Options considered
1. **PROXY protocol (v1/v2).** The proxy prepends a small binary or text header to the TCP stream; it is known at accept time, so the per-IP limits work unchanged. Used by AWS NLB, HAProxy, nginx `stream`. But it needs a pre-handshake read stage in the connection, and does not help the most common PHP setup: an HTTP reverse proxy (nginx `proxy_pass`, Caddy, ingress-nginx, ALB, Cloudflare) that forwards the client in a header.
2. **A forwarded header (`X-Forwarded-For`, or a single-valued one such as `X-Real-IP`, `CF-Connecting-IP`)** read from the upgrade request, trusted only from configured proxies (this ADR).
3. **Trust the header from anyone.** Rejected: a client could then claim any address, and with it any other user's per-IP budget or the address the application logs. The whole value of the feature is that it cannot be spoofed.

## Decision (header first; PROXY protocol is a later, separate decision)

### 1. Configuration
- `trusted_proxy`: a repeated key, each value an address or a CIDR (`10.0.0.0/8`, `192.168.1.5`, `::1`, `fd00::/8`). At most 64 entries. **Empty (the default) switches the feature off**: no header is ever read.
- `client_ip_header`: the header name, default `X-Forwarded-For`. That one is read as a **list** (RFC 7239 style, comma separated, several header lines joined in order); any other name is read as a **single value** (`X-Real-IP`, `CF-Connecting-IP`, `True-Client-IP`).
- Both are keys of `ServerConfig`, of the embedded text configuration and so of `wsrvd`.

### 2. Who may be believed
The header is read **only if the TCP peer is inside `trusted_proxy`**. From any other peer it is ignored without a log line and without error: a client that sends `X-Forwarded-For` straight to the daemon gains nothing.

### 3. Which entry is the client (list header)
Walk the list **from the right**. The rightmost entry was appended by the proxy that talked to us. While an entry is itself a trusted proxy, move one step left; the first entry that is not trusted is the client. Everything left of it is controlled by whoever sits there, so it is never used. If **every** entry is trusted (an internal caller going through the same proxy), the leftmost is the client. This is the usual "rightmost untrusted" rule.
For a single-valued header the one value is the client; two header lines of the same name are not accepted.

### 4. Fail safe
Anything unusable falls back to the **proxy's own address**, so the limits get stricter, never weaker: no header, an entry that is not an address, more than 32 entries, a value over 1 KiB, an empty list. An entry may be `1.2.3.4`, `1.2.3.4:5678`, `2001:db8::1`, `[2001:db8::1]` or `[2001:db8::1]:443`; no zone ids, no names.

### 5. What changes for the limits (ADR-0021)
- A connection from a trusted proxy takes **no per-IP slot at accept** (the proxy is the operator's own and would otherwise exhaust its own budget), but still counts against the global `max_connections`.
- When the upgrade request is valid, the client address is resolved and **admitted through the same `IpLimits` at that moment**; over the limit the answer is `429` (or `503` if the table is full) and the connection ends, like any refusal of the handshake. The slot is released under the address it was admitted under.
- The address handed to the application (`ConnectionInfo.peer`, `Session::peer()`, the handshake hook, the `Open` event) is the resolved client, with port 0 (the port of a client behind a proxy is not known). Without a trusted proxy nothing changes.
- The new-connection rate limit now counts the handshakes of that client address, not the accepts of the proxy.

### 6. What is not here
PROXY protocol v1/v2 (a later decision; its place in the connection is before the handshake; decided in [ADR-0045](0045-proxy-protocol.md), where `trusted_proxy` applies only to the source a PROXY header names and the balancers have their own list, `proxy_protocol_from`), `Forwarded` (RFC 7239) parsing (decided in Amendment A1 below), and trusting a header on the admin or publish listeners (they do not read client addresses).

## Consequences
+ Per-IP limits and the application's view of the client are right behind nginx, Caddy, ALB, Cloudflare and ingress controllers, with the limits left on.
+ Nothing is trusted by default, and a spoofed header from an untrusted peer has no effect.
− A connection from a trusted proxy is limited per client only after its upgrade request arrived, not at accept: the proxy can have many handshakes in flight (bounded by the global cap and the handshake timeout).
− A misconfigured proxy that forgets the header makes all its users share the proxy's budget: that shows up as `429`s, which is the safe direction.
− PROXY-protocol-only environments (TCP load balancers without HTTP awareness) still need the limits raised or switched off until the follow-up.

## Amendment A1 (2026-12-24): the `Forwarded` header (RFC 7239)

- Status: **Accepted** (ROADMAP D3; the owner asked for the compatibility gaps to be worked through after 1.2.0).
- **Problem.** Section 6 left the standard header out. Some proxies write only `Forwarded`. Worse, `client_ip_header = Forwarded` was accepted and then read as a single value: `for=192.0.2.1` is not an address, so every connection fell back to the proxy and shared one per-IP budget, without a word.
- **The format** (RFC 7239 section 4; the list rule of RFC 9110 section 5.6.1): elements separated by commas, each element `pair *( ";" pair )` with `pair = token "=" ( token / quoted-string )`, no whitespace inside an element. `for` names the node the proxy received the request from: `192.0.2.60`, `"192.0.2.60:4711"`, `"[2001:db8::17]"`, `"[2001:db8::17]:4711"`, `unknown`, or an obfuscated `_name` (section 6). An IPv6 address, and anything with a port, must be a quoted-string, because `:` and `[ ]` are not token characters.
- **Decision.**
  1. `client_ip_header = Forwarded` (any letter case) reads the header as `Forwarded`; other names keep their meaning. No new key, so no ABI change (ADR-0016: a minor adds keys; this changes how a value of an existing key is read, and only for the value that never worked).
  2. **Elements are found per field line, at the commas outside quoted-strings** (RFC 9110 section 5.6.4, with quoted-pairs). A quoted-string left open runs to the end of its line, and that tail is one element. This is the only state that crosses a comma.
  3. **The walk is section 3's**: from the right, skip a node that is a trusted proxy, and the first that is not is the client. An element the walk *reaches* that cannot name an address gives **no answer** (the proxy's own address, section 4). That covers an element that is empty, breaks the grammar, has no `for`, has `for` twice (section 4: a parameter MUST NOT occur more than once), or names `unknown`, an obfuscated node, an obfuscated or out-of-range port, an unquoted IPv6 address, or an IPv6 address without brackets. Such an element is never skipped: the element to its left may have been written by the client. Elements left of where the walk stops are never read, so what a client writes there cannot change the answer, as for `X-Forwarded-For`, with one exception: on the line its proxy appends to, a quote the client leaves open can turn the answer into none (point 4).
  4. **Why this cannot be steered by the client.** RFC 7239 section 4 lets a proxy append its element to the client's line (`, for=X`). The client controls only the text before it. If that text ends outside quotes, the proxy's element is an element of its own. If it ends inside an open quote, the proxy's comma is inside the quote, and the proxy's text joins the client's element. A token node has no quote, so the quote never closes. A quoted node's first quote closes the client's, and the next character is `[` or a digit, where the grammar allows only `;` or the end. Either way, the rightmost element is invalid, and there is no answer. So a client can force the proxy's address, as it already can with an oversized `X-Forwarded-For`. It cannot name an address of its choice. `fuzz_client_address` checks this as a property.
  5. **The caps of section 4, in elements**: at most 32 elements across all lines, and at most 1 KiB in all. `Forwarded` spends more bytes per hop than `X-Forwarded-For` (`for=`, quotes), so a chain reaches 1 KiB sooner. That is still far above any real chain.
  6. **Parameters other than `for`** (`by`, `host`, `proto`, extensions) are checked for syntax and otherwise ignored. They are the proxy's claims, and nothing here needs them.
- **Options rejected.**
  - *Whole-header fail-closed* (any syntax error anywhere: no answer). This is simpler, but it would let every client choose to be seen as the proxy by sending one bad byte on the left. Point 4 shows the per-element rule is no weaker.
  - *Splitting at every comma*, like `X-Forwarded-For`. A quoted-string may hold a comma (`by="a,b"`), so the elements would be wrong.
  - *Accepting whitespace around `;` and `=`.* This is outside the grammar. A proxy that writes it gets the fail-safe answer, which `wsrv_connections_total` and the logs make visible as clients sharing the proxy's budget.
- **Consequences.**
  - Behind a proxy that writes `Forwarded`, the per-IP limits and the application see the client.
  - An operator who had set `client_ip_header = Forwarded` sees clients counted one by one after the upgrade. Before, they were all counted as the proxy, so the limits only become fairer (CHANGELOG *Changed*).

