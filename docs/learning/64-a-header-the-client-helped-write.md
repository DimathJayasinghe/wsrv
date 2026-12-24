# Lesson 64 — A header the client helped write

## Goal
Read the standard `Forwarded` header (RFC 7239) so that the server finds the real client behind a proxy, and see why a single quote character, written by the client, is the whole security problem.

## The problem
A reverse proxy tells the server who its client was. `X-Forwarded-For` (lesson 63, ADR-0029) is a plain comma-separated list of addresses. `Forwarded` is the standard form, and it is richer:

```
Forwarded: for=192.0.2.43, for="[2001:db8:cafe::17]:4711";proto=https;by=203.0.113.60
```

The list has one **element** per proxy, separated by commas. Each element is made of `name=value` **pairs**, separated by `;`. A value is either a **token** (letters, digits and a few symbols) or a **quoted-string** (`"..."`, in which `\"` is a quote). An IPv6 address, and anything with a port, must be quoted, because `:` and `[` are not token characters.

Who writes what matters. RFC 7239 section 4 lets a proxy **append its element to the line the client sent**:

```
client sent:      Forwarded: for=6.6.6.6
proxy forwards:   Forwarded: for=6.6.6.6, for=203.0.113.7
```

Everything left of the proxy's element was written by the client. The server's rule is the one from ADR-0029: walk from the right, skip our own proxies, and the first address that is not ours is the client.

## 1. Where an element ends
With `X-Forwarded-For`, every comma separates two entries. Here that is wrong, because a quoted-string may hold a comma (`by="a,b"`). So the splitter keeps one bit of state, *am I inside quotes?*, and splits only at commas outside them. After a backslash inside quotes, it skips one character (RFC 9110 section 5.6.4).

That bit of state is also the attack. Suppose the client sends an opening quote and nothing else:

```
client sent:      Forwarded: for="x
proxy forwards:   Forwarded: for="x, for=203.0.113.7
```

The proxy's comma is now inside the client's quote, so the proxy's element has been swallowed into the client's. A splitter that ignored quotes would find `for=203.0.113.7`, right by luck. A splitter that tried to recover would be guessing, and the client chose what it guesses from. What the server must not do is let the client's text choose the answer.

## 2. Why the client cannot steer it
The client controls only the text before the proxy's. When that text ends:

- **outside quotes**, the proxy's comma separates, and the proxy's element is its own;
- **inside quotes**, the proxy's text is swallowed into the client's element. If the proxy wrote a token (`for=203.0.113.7`), it has no quote, so the client's quote never closes. If it wrote a quoted node (`for="[2001:db8::7]"`), its first quote closes the client's quote, and the next character is `[` or a digit. After a closing quote the grammar allows only `;` or the end of the element, so the element is invalid.

Either way, the rightmost element of the line cannot be read, so the walk stops there with no answer, and the server uses the proxy's own address. The client can choose to be counted as its proxy, which it could already do by sending an oversized `X-Forwarded-For`. It cannot choose an address. So the guarantee for `Forwarded` is slightly narrower than for `X-Forwarded-For`: on the proxy's own line, what the client writes can turn the answer into "none", but never into another address.

## 3. Never step over what you cannot read
The second rule is about elements the walk *reaches* but cannot use:

```
client sent:      Forwarded: for=6.6.6.6
proxy forwards:   Forwarded: for=6.6.6.6, proto=https
```

The proxy's element has no `for`. If the walk skipped it, as an "empty" hop, the next element to the left would be the client's own claim, `6.6.6.6`. So an element without `for`, with `for` twice, with `for=unknown` or an obfuscated `_name`, or with broken grammar gives **no answer**, never a step past it. The same function walks `X-Forwarded-For`, so both headers follow one rule. Elements left of the stopping point are never read, so a client's garbage there costs nothing.

## Tests worth reading
- `tests/http/forwarded_test.cpp`: the grammar, from the RFC's own examples.
- `tests/server/client_ip_test.cpp`, `ClientIpForwarded.*`: the walk, including the two attacks above. Each attack test was checked against a mutation. A splitter that ignores quotes fails `AQuoteTheClientOpensCannotSteerTheAnswer`, and a walk that steps over unusable elements fails `AnElementTheWalkReachesWithoutAnAddressIsNeverSkipped`.
- `tests/server/client_ip_server_test.cpp`, `TheForwardedHeaderNamesTheClient`: a real server, where two clients behind one proxy get one slot each.
- `tests/fuzz/fuzz_client_address.cpp`: point 2 as a property. An untrusted hop appended to the client's line is that hop or no answer, never a third address. And RFC 7239 section 7.4 as a property: an `X-Forwarded-For` value rewritten as `for=` elements gives the same answer.

## Pitfalls
- **Splitting at every comma.** It passes every test that has no quotes in it.
- **Recovering from a syntax error by guessing.** Every recovery is a choice the client made for you.
- **Skipping what cannot be read.** "Ignore empty list elements" (RFC 9110 section 5.6.1.2) is about elements you never need. The walk stops at the first element it needs.
- **Being lenient about whitespace.** `for=a; proto=b` is outside the grammar. Accepting it would not be a hole, but every leniency is one more case to reason about. The strict answer is the proxy's address, which shows up as clients sharing a budget.
- **A backslash that ends the line.** Inside quotes it escapes nothing. The first version of the splitter skipped past the end and dropped the last element: exactly the "skip what cannot be read" mistake, one layer down. A unit test caught it.

## Exercises
1. Why can a client prefix that ends *outside* quotes never make the proxy's element invalid? And what does a prefix that ends inside quotes cost the client?
2. A proxy writes `for="[2001:db8::1]"` and another writes `for="2001:db8::1"`. Which one does the server accept, and which RFC rule decides?
3. Change `rightmost_untrusted` to step over an element it cannot parse. Which unit test fails, and which fuzz property finds it?
4. Why can a client always force the proxy's address, with either header? What would it take to prevent that, and what would it cost?
