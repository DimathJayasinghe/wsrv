# Upgrading

What to do when you move from one release to the next. The full list of changes is in [CHANGELOG.md](../CHANGELOG.md); this page is only what can break or needs a decision.

## From 1.2.0 to 1.3.0

Nothing to change for most installations. No protocol field, C function or PHP method was removed or changed: the IPC protocol is still 0.3 and the C ABI goes from 1.2 to 1.3 (one new configuration key). Four behaviours change:

- **`client_ip_header = Forwarded`** was accepted before but never worked: every client behind the proxy counted as the proxy. It now reads RFC 7239, so each client gets its own per-IP slot after its upgrade request. If you had raised `max_connections_per_ip` to make up for the shared budget, you can lower it again. If your proxy writes `X-Forwarded-For`, nothing changes.
- **A Host header such as `[::ffff:096.0.2.1]`**, an IPv6 literal whose IPv4 part has a leading zero, now gets 400 (RFC 3986). No real client sends one.
- **Behind a PROXY protocol balancer**, a client over its per-IP limit gets the 429 (or 503) on a plain port, where the connection was closed without an answer before.
- **On a TLS port**, a connection refused at accept is closed without a cleartext HTTP answer, which no TLS client could read.

New, and off or harmless until you use it:

| Setting or output | What it does | Read |
|---|---|---|
| `handshake_timeout_ms` | How long a client may take to finish its handshake | OPERATIONS 1.2 |
| `/metrics`: three histograms, the close codes, two worker-queue gauges | Slow handshakes, blocked loops, slow clients, and how far behind the PHP worker is. About 60 more series per daemon; experimental names (ADR-0046) | OPERATIONS 3 |

Rolling back: nothing is stored, so the previous release can be put back as it was. A 1.2.0 daemon refuses a configuration that sets `handshake_timeout_ms`; remove the key first.

## From 1.1.1 to 1.2.0

No setting is required and no protocol field, C function or PHP method was removed or changed: the IPC protocol is still 0.3 and the C ABI goes from 1.1 to 1.2 (new configuration keys only). Upgrade the daemon first, then the PHP package. Four things to know from the independent audit (ADR-0044), then what is new and off by default:

1. **Upgrade the worker before Laravel.** The gateway (`php artisan wsrv:echo`, or `Gateway::forWorker`) now puts a tag in the second number of every socket id it gives a browser, and the Laravel broadcaster (`broadcast(...)->toOthers()`) only honours an id that carries the right tag. With the new gateway and the old broadcaster nothing changes. With the old gateway and the new broadcaster `toOthers()` does not leave the sender out (the event reaches everyone, the sender included) until the worker is upgraded. Browsers connected before the worker restarted keep their old ids until they reconnect.
2. **Connection numbers are large now.** Each daemon run starts numbering connections at a random point in [1, 2^40], so a number is not handed out again by the next run (a signature, a log line or a socket id that names it cannot meet a different connection). `conn=` in the logs and the connection id your application sees are numbers of up to 13 digits instead of 1, 2, 3. Nothing documented promised small ones; if a test or a script does, set `first_connection_id = 1` (`WSRVD_FIRST_CONNECTION_ID=1`). Do not set it in production.
3. **The admin and publish ports make room for a newcomer** instead of always refusing it (ADR-0044): a flood of idle connections can no longer keep `/healthz` or a real publisher out. Nothing to do; a monitor that relied on "the ninth connection to the admin port is closed" will see it served instead.
4. **New and off by default:** `ready_requires_application` (with `admin_port`): `/readyz` is 503 while no application is connected; and the gauge `wsrv_ipc_application_connected` on `/metrics`. See [DEPLOYMENT.md](DEPLOYMENT.md) section 3 for when to turn the setting on.

New and off by default (each changes nothing until you set it):

| Setting or command | What it does | Read |
|---|---|---|
| `proxy_protocol`, `proxy_protocol_from` | Behind a TCP load balancer (AWS NLB, HAProxy, nginx `stream`), read the PROXY v1/v2 header so the per-IP limits and your application see the client; required from the listed balancers only (ADR-0045) | OPERATIONS 1.2.4 |
| `log_format = json`, `log_stream = stdout` | One JSON object per log line, on stdout, for a container's log collector (ADR-0037 A1). The reference Kubernetes manifest now sets `json` | OPERATIONS 2.5 |
| `wsrvd --check-config` | Print the settings a start would use (secrets as `<set>`) and what it would warn about, open nothing, exit 0 or 1 | OPERATIONS 7 |
| `first_connection_id` | Pin the first connection number (tests only) | item 2 above |

A configuration written for 1.2.0 does not start a 1.1.x daemon if it uses one of these keys: the older daemon refuses an unknown key (and an unknown `WSRVD_*` variable). Roll back the configuration together with the daemon.

## From 1.1.0 to 1.1.1

Nothing to change: no setting, no protocol field and no API moved. Upgrade the `wsrvd` image or binary and the `wsrv/client` package to the same `1.1.1`. **Do it soon:** 1.1.1 fixes a stall in which the daemon stopped delivering events to the worker after a burst of connections, with no log line (CHANGELOG, Security). If you cannot upgrade at once, a worker that stops receiving events from a running daemon is fixed by restarting the worker.

## From 1.0 to 1.1

**Do this before you start the new daemon:**

1. **Publish token.** If your deployment uses the publish endpoint (`publish_port`, the HTTP endpoint behind `Publisher`) and its token file was made by hand, with `openssl rand`, `head -c 32 /dev/urandom` or anything other than the wsrvd generator, **the 1.1 daemon refuses to start** (ADR-0039). The message names the fix. Make a new token and give the new file to both the daemon and the publishers:

   ```
   wsrvd --generate-token=/run/wsrv/publish.token
   ```

   A token a person chose can be guessed; the generated form (`wsrv1_`, 64 hex digits, a checksum) cannot be, and the endpoint is reachable from the network. There is no switch to turn the rule off. The Unix-socket IPC token is not affected.

2. **Image tag.** `wsrvd` images and the `wsrv/client` package are versioned together; use the same `1.1.x` for both. The IPC protocol is unchanged (0.3) and the C ABI is 1.1 (additive), so a 1.0 worker still talks to a 1.1 daemon and the other way round, but the guides assume both are 1.1.

3. **Message size and the outbound queue (ADR-0043).** A message larger than `2 x max_message_size - 16` bytes can never be sent to one browser. Before 1.1 such a send was accepted and silently dropped; now `wsrv_send_*`, an IPC `SEND_*` and a publish are refused (`INVALID_ARGUMENT`, HTTP 413), and `wsrvd` lowers `ipc_max_frame` to that size plus 14 bytes (it logs `ipc_max_frame_lowered` if you had set a larger one; the daemon still starts). If your worker sends messages near `max_message_size`, check that it handles the error. With **no** `max_message_size` set, the per-connection outbound queue is now 2 MiB, not 1 MiB (the same as `--max-message-size=1048576` always gave), so a message of 1 MiB - 15 bytes or more can be echoed; if you size memory by connections times queue, add 1 MiB per connection (the `max_buffered_bytes` budget bounds the sum).

**What is new and off by default (nothing to do unless you want it):**

| New | Setting | Read |
|---|---|---|
| IPC over TCP, for a worker on macOS, Windows or another machine | `ipc_port`, `ipc_host` (exactly one of `ipc_socket` and `ipc_port`); needs a generated token | [OPERATIONS.md](OPERATIONS.md) section 7, ADR-0038 |
| A global budget for buffered bytes | `max_buffered_bytes` (default 1 GiB) | OPERATIONS section 1.2.3, ADR-0040 |
| A token for `/metrics` | `admin_token_file` | OPERATIONS section 3.1, ADR-0041 |
| Laravel Echo support | `php artisan wsrv:echo` and the `wsrv` broadcasting driver | [LARAVEL_ECHO.md](LARAVEL_ECHO.md), ADR-0042 |

**One default that changed without a setting:** the official image no longer sets `WSRVD_IPC_SOCKET`; the built-in default path is the same (`/run/wsrv/ipc.sock`) and applies when neither `ipc_socket` nor `ipc_port` is set, so every existing way of running the image behaves as before.

**If you adopt Laravel Echo, read this first:** public channels need no signature, so the gateway limits them (`max_public_channels`, default 512), a quarter of that budget is kept for signed-in users (`public_channels_reserved`), and a site that knows its public channel names should list them (`public_channels`); unset means any name. The daemon's `broker_max_topics` (1 024 by default) is global and must be sized for a channel per user. Both are in section 2 of the Echo guide, with the numbers.

## Rolling back

A 1.1 worker and a 1.0 daemon, and the reverse, work with each other, so the daemon and the workers can be upgraded one at a time in either order. Going back to 1.0 after a 1.1 deployment needs only the 1.0 image; a publish token made by the generator is valid for 1.0 too.
