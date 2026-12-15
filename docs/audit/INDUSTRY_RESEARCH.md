# Industry research: what developers struggle with, and where wsrv stands

Part of the [independent audit](COMPREHENSIVE_AUDIT.md), 2026-12-15. This page is analysis of positioning, written to decide what wsrv builds next; it does not recommend any other product, and nothing here belongs in the README, the quickstart or the Docker Hub overview.

## How much to trust this page

The research was done with a small number of web searches (the maintainer is on a metered connection), so it rests on **search-result summaries and some community posts, not on a systematic reading of each project's documentation and issue tracker**. Each claim below names its source. Three limits to keep in mind:

- Vendor pages (Ably, Evil Martians) argue for their own product. They are cited for what they describe, not for their verdicts.
- Blog posts and forum threads are anecdotes. Where one is the only source, the claim is marked *anecdotal*.
- Several items are from general knowledge of the products and were **not re-verified**; they are marked *(not re-verified)*.

Before any of this is quoted publicly, read the primary pages linked here. Nothing in this page was measured on wsrv's behalf: performance numbers are in [BENCHMARKS](../BENCHMARKS.md) and [IMPLEMENTATION_REPORT](IMPLEMENTATION_REPORT.md).

## 1. The layer wsrv sits in

A real-time application has four layers, and the products below solve different ones:

| Layer | The question it answers | Examples in this research |
|---|---|---|
| Connection | Who holds the sockets, enforces limits, speaks the protocol | wsrv's daemon, Reverb, Workerman, Swoole, uWebSockets, AnyCable-Go |
| Routing | Which connection gets which message (rooms, presence, fan-out) | wsrv's broker, Socket.IO adapters, Centrifugo channels |
| Durability | What a client that was away missed | Centrifugo history and recovery, Socket.IO connection state recovery, Redis Streams, NATS JetStream |
| Application | Who is allowed to do what, and what a message means | the app itself (Laravel, Rails, Django) |

wsrv is a **connection layer with a small routing layer** (rooms, a publish endpoint) that deliberately hands the application layer to another process. It has no durability layer.

## 2. What the evidence says developers repeatedly hit

### 2.1 Scaling past one machine is the first wall

- Laravel Reverb scales horizontally by pointing every node at one shared Redis; a broadcast from any HTTP node reaches every WebSocket node. Community write-ups describe the failure mode: Redis pub/sub is fire-and-forget, so a node that is slow to consume can have messages dropped at the Redis client buffer, and advise a dedicated Redis for broadcasting. *Anecdotal* ([DEV Community: Reverb in production, 50k connections](https://dev.to/gabrielanhaia/laravel-reverb-in-production-lessons-from-50k-concurrent-websocket-connections-2h6f); the Reverb scaling model is also in the [official Reverb documentation](https://laravel.com/docs/master/reverb)).
- The Reverb documentation states that connection limits come from the operating system (open files, available ports) and recommends scaling out; see [Laravel Reverb](https://laravel.com/docs/master/reverb).
- Socket.IO needs an adapter to cross nodes. Its own documentation lists connection state recovery as **not supported** by the Redis pub/sub adapter and supported by the Redis Streams adapter ([connection state recovery](https://socket.io/docs/v4/connection-state-recovery/), [Redis Streams adapter](https://socket.io/docs/v4/redis-streams-adapter/)). Sticky routing for the handshake is described in [Using multiple nodes](https://socket.io/docs/v4/using-multiple-nodes).
- Django Channels' in-memory layer is documented as not for production because each process becomes its own layer; the supported production layer is `channels_redis` ([Channel Layers](https://channels.readthedocs.io/en/3.x/topics/channel_layers.html), via the search results). Whether channel-layer messages can be dropped under load was **not confirmed** by this research.

**wsrv today:** no backplane. Presence and `toOthers()` are per daemon ([LARAVEL_ECHO](../LARAVEL_ECHO.md)), and a publish must go to each daemon (the PHP `ClusterPublisher` does that fan-out from the sender's side). This is the biggest gap against what teams outgrow into.

### 2.2 Delivery is at-most-once unless something stores messages

- Redis pub/sub is at-most-once (a message is lost if no subscriber is connected); Redis Streams with consumer groups give at-least-once with per-consumer tracking; core NATS is at-most-once and JetStream adds at-least-once ([Redis streaming docs](https://redis.io/docs/latest/develop/use-cases/streaming/index.html.md), NATS points from secondary blogs, so *the exactly-once claims some of them make are unverified*).
- Centrifugo can keep a bounded, time-limited publication history per channel, which it describes as helping clients survive mass reconnects ([Centrifugo highlights](https://centrifugal.dev/docs/5/getting-started/highlights)). The search results did not retrieve Centrifugo's own pages on recovery and permissions, so those details are *not verified here*.
- Guides on reconnection consistently recommend resynchronising after a reconnect (replay by sequence number, or fetch state over REST) instead of trusting the socket ([WebSocket Reconnection guide](https://websocket.org/guides/reconnection/)); vendor material makes the same point.

**wsrv today:** at-most-once, to connected sockets only. A browser that reconnects rejoins its rooms (the JavaScript client does it) and receives nothing sent while it was away. There is no history, no sequence number and no acknowledgement. For notifications, dashboards and chat where the page can refetch, that is acceptable if it is *said*; for anything where a lost message is a bug it is a blocker. The documentation says so in places ([EVIDENCE](../EVIDENCE.md) lists what is not shown) but there is no single honest "delivery semantics" page; [LIMITATIONS](LIMITATIONS.md) now has one.

### 2.3 Reconnect storms after a restart

A server restart disconnects every client at once; fixed or unjittered retry schedules reconnect them in lockstep, and the TLS handshake cost makes the herd expensive. Sources agree on capped exponential backoff **with jitter**, a reset only after a stable connection, honouring `Retry-After`, and server-side connection-rate limits ([websocket.org: reconnection](https://websocket.org/guides/reconnection/), [Evil Martians: connection avalanche](https://evilmartians.com/chronicles/connection-avalanche-safety-tips-and-prepping-for-realtime-applications), [websocket.org: connection limits](https://websocket.org/guides/connection-limits/)). The details of each are blog-level advice, but the consensus is strong.

**wsrv today:** this is a strength. The JavaScript client jitters its backoff to 50 to 100 percent and resets it only after a stable connection (`clients/js/src/client.js`), the PHP supervisor jitters, the daemon has a per-address handshake rate limit (default 50 per second per address, answered 429) and a global buffered-bytes budget answered 503 with `Retry-After`, and a 2-hour soak with 162 injected faults recovered all 200 clients every time ([EVIDENCE](../EVIDENCE.md)). The weak spot is the per-address limit behind a proxy (every user is one address), which the documentation says plainly.

### 2.4 Presence is where Pusher-protocol servers disagree

Reverb's tracker shows presence-channel consistency problems reported by users: join and leave events firing on every connect and disconnect (issue 213, fixed in PR 216), a proposal to emit `member_removed` on an unexpected disconnect (PR 345, a fork), and Echo not leaving a presence channel when the channel id changes (laravel/echo issue 450). These are *anecdotal* and from a search snippet, but they point at the right question: **what happens to presence when a connection dies without a close?** ([reverb issue 213](https://github.com/laravel/reverb/issues/213), [reverb PR 345](https://github.com/laravel/reverb/pull/345), [echo issue 450](https://github.com/laravel/echo/issues/450)).

**wsrv today:** the gateway removes a member when the daemon reports the connection closed, and a real-browser run covers join, leave and a daemon restart ([LARAVEL_ECHO](../LARAVEL_ECHO.md) section 9). The audit did not find a presence defect, but presence is held in the PHP worker's memory: **it is lost when the worker restarts** and not shared between daemons.

### 2.5 PHP-specific: the runtime that cannot hold a socket

- PHP-FPM keeps a fixed pool of workers that each handle one request at a time, which is why long-lived connections exhaust it ([Why a PHP-FPM worker is the wrong place for a WebSocket](https://levelup.gitconnected.com/why-a-php-fpm-worker-is-the-wrong-place-for-a-websocket-connection-447acbd1975c), *member-only, anecdotal*).
- Swoole and OpenSwoole move the application into a long-lived process, which brings the long-lived process problems: state leaking between requests, coroutine leaks that throw no error, blocking calls that stall a worker, and only partial coroutine support in some framework drivers ([Mezzio Swoole considerations](https://docs.mezzio.dev/mezzio-swoole/v3/considerations/), [Swoole coroutine leaks](https://www.besthub.dev/articles/why-swoole-coroutine-leaks-hide-and-how-to-prevent-them-78a53146ced5), the latter *anecdotal*). One 2019 post reported memory leaks with Symfony and Doctrine on Swoole (dated).
- Workerman's GatewayWorker splits Gateway processes (connections) from Worker processes (business logic), possibly on different servers, with a Register service for discovery; it does not support HTTP by default ([GatewayWorker on Packagist](https://packagist.org/packages/workerman/gateway-worker) and its documentation, via the search results).
- Reverb holds sockets and runs the application's broadcasting code in PHP's event loop, in one process per server *(not re-verified)*.

**The pattern:** the closer the application code is to the socket loop, the more a slow handler, a leak or a crash hurts every connection. **wsrv's design is the opposite and that is its clearest advantage**: the I/O threads never call the language runtime ([BINDINGS](../BINDINGS.md)), a handler that stalls cannot stop pings, handshakes or limits, and a worker that stalls for good is cut off after a timeout. GatewayWorker has the same shape (Gateway and Worker are separate), so the idea is not new to PHP; what wsrv adds is a C++ connection layer with measured bounds and a documented protocol that is not PHP-specific.

### 2.6 The sidecar model has a precedent, and it is in Ruby

AnyCable splits Rails real-time into a Go process that holds the WebSocket connections and a Rails process that stays the source of application logic, over gRPC or HTTP; connection state lives in the WebSocket server and the Rails side works with short-lived objects. Its stated reasons are memory and concurrency, its vendor reports up to 3 times less memory than Action Cable's default backend (vendor figures, *unverified*), and its own documentation says the protocol is well defined enough that any server implementing it can be used. The trade-off named by a third party is operational: two more services and logs split between Go and Ruby ([AnyCable architecture](https://docs.anycable.io/architecture), [Evil Martians: AnyCable](https://evilmartians.com/chronicles/anycable-actioncable-on-steroids)).

This is the closest evidence that **the architecture wsrv chose is demanded for runtimes that cannot hold sockets well**, and it shows what teams accept (two processes) and what they complain about (operating both).

## 3. Answers to the eight questions

1. **What problems do developers repeatedly encounter?** Crossing one machine (shared bus, dropped messages, sticky routing); losing messages across a reconnect or restart; reconnect storms; presence consistency; and, for PHP, keeping application code from stalling the socket loop. (Sections 2.1 to 2.5.)
2. **Which are poorly solved by existing solutions?** Durable recovery with a cheap bus (the Redis pub/sub adapters of the popular servers have none, per Socket.IO's own compatibility table); operating two processes (AnyCable's trade-off); and honest, bounded behaviour under overload, which most pages describe as advice rather than as enforced limits.
3. **Where could wsrv provide a meaningful advantage?** Isolation of the application from the socket loop with every queue bounded and the bounds tested (Autobahn 517 of 517, sanitizers, fuzzers); a small fixed memory per idle connection (8 KiB measured, see [BENCHMARKS](../BENCHMARKS.md)); a single dependency-free binary with a documented protocol. (Section 4.)
4. **Which features would make developers choose wsrv?** For the PHP audience: a drop-in for Echo that is measurably cheaper to run (shipped in 1.1); **more than one worker process behind one daemon** so a database-bound handler can use more than one core (not built); and **recovery of missed messages** (not built). For the operator: knowing the worker is alive (added by this audit, G1) and tail-latency metrics (not built).
5. **Which would make migration easier?** The Pusher protocol and `laravel-echo`/`pusher-js` compatibility (shipped), the `wsrv` broadcasting driver (shipped), and a migration guide with a rollback path (UPGRADING covers wsrv's own upgrades; there is no "from Reverb" guide, and writing one is a documentation task, not a feature).
6. **What would stop a team trusting wsrv in production?** No external audit and no continuous fuzzing service; a young project with one maintainer; no multi-node story; no delivery guarantees stated in one place; plain-text IPC over TCP, publish and admin (documented); and a release train that has had a stall bug in the daemon already (1.1.1). Each is addressed in [ROADMAP](ROADMAP.md) or [LIMITATIONS](LIMITATIONS.md).
7. **What is wsrv's strongest defensible technical advantage?** The boundary: connection handling in a bounded, sans-I/O C++ core and application code in another process, with the boundary measured (the 1.1.1 stall fix came from a load harness, not from a user report). A competitor in the same process as the application cannot copy that without a rewrite.
8. **What should wsrv deliberately avoid becoming?** A message broker or stream platform (Kafka, NATS and Redis Streams already do durability; wsrv should *use* one through an adapter, not be one); a general Pusher clone with every feature (cache channels, user authentication and webhooks are cost with little demand evidence); a framework; a managed service. And it should not trade its bounded-everything rule for throughput: the 11 to 21 percent single-core gap on echo was accepted by the maintainer for exactly that reason ([BENCHMARKS](../BENCHMARKS.md)).

## 4. The language question

The sidecar model pays off where the runtime **cannot or should not hold sockets**. That sorts the candidates:

| Language | Can it hold sockets itself? | What a wsrv client would add | Integration cost (IPC client) | Verdict |
|---|---|---|---|---|
| PHP | Only with an extension or a second runtime (Swoole, Workerman, Reverb's ReactPHP loop) | Everything | done | shipped |
| Ruby (Rails) | Yes (Action Cable) but memory-heavy, which is why AnyCable exists | The same case AnyCable makes | a pure-Ruby IPC client plus an Action Cable adapter | **strongest evidence of demand** (AnyCable); Rails is also a large audience; the adapter is the real work, not the protocol |
| Python (Django, Flask, FastAPI) | Yes with ASGI (Django Channels needs a channel layer, `channels_redis` in production) | Removes the Redis channel layer and ASGI requirement for the sync half of the ecosystem | a pure-Python IPC client (the protocol is length-prefixed binary frames) | **best value-to-cost next client**: small, no native extension, and the sync WSGI half of Django has no good answer |
| Node.js | Yes, natively and well | Little: Node already has strong WebSocket servers | trivial, but the audience that needs it is small | **low value**; the existing JavaScript *browser* client is the right Node deliverable |
| Go, Rust, Java, .NET | Yes, natively | Almost nothing; their own libraries are first class | n/a | **do not build**; the C ABI is there if somebody wants it |

**Recommendation:** next, a pure-Python IPC client with a Django integration as the proving ground (the PHP client's design is the template: no extension, reconnecting supervisor, `Publisher` over HTTP), then evaluate Ruby/Rails against the AnyCable precedent only if demand appears. The C ABI and the IPC protocol are already documented ([BINDINGS](../BINDINGS.md), [IPC_PROTOCOL](../IPC_PROTOCOL.md)), so a client written by someone else is possible today; what is missing is a **conformance test suite for IPC clients** (roadmap P1) so that such clients can be trusted.

## 5. Sources

Official pages: [Laravel Reverb](https://laravel.com/docs/master/reverb), [Socket.IO: connection state recovery](https://socket.io/docs/v4/connection-state-recovery/), [Socket.IO: Redis Streams adapter](https://socket.io/docs/v4/redis-streams-adapter/), [Socket.IO: using multiple nodes](https://socket.io/docs/v4/using-multiple-nodes), [Centrifugo highlights](https://centrifugal.dev/docs/5/getting-started/highlights), [AnyCable architecture](https://docs.anycable.io/architecture), [Django Channels: channel layers](https://channels.readthedocs.io/en/3.x/topics/channel_layers.html), [Redis streaming](https://redis.io/docs/latest/develop/use-cases/streaming/index.html.md), [Mezzio Swoole considerations](https://docs.mezzio.dev/mezzio-swoole/v3/considerations/), [GatewayWorker](https://packagist.org/packages/workerman/gateway-worker).

Issue trackers: [laravel/reverb 213](https://github.com/laravel/reverb/issues/213), [laravel/reverb PR 345](https://github.com/laravel/reverb/pull/345), [laravel/echo 450](https://github.com/laravel/echo/issues/450).

Community and vendor material (anecdotal or interested): [Reverb in production, DEV Community](https://dev.to/gabrielanhaia/laravel-reverb-in-production-lessons-from-50k-concurrent-websocket-connections-2h6f), [websocket.org reconnection](https://websocket.org/guides/reconnection/), [websocket.org connection limits](https://websocket.org/guides/connection-limits/), [Evil Martians: connection avalanche](https://evilmartians.com/chronicles/connection-avalanche-safety-tips-and-prepping-for-realtime-applications), [Evil Martians: AnyCable](https://evilmartians.com/chronicles/anycable-actioncable-on-steroids), [Swoole coroutine leaks](https://www.besthub.dev/articles/why-swoole-coroutine-leaks-hide-and-how-to-prevent-them-78a53146ced5), [Ably on scaling Socket.IO](https://ably.com/topic/scaling-socketio).

## 6. What this research did not do

It did not read the issue trackers systematically, did not run any other product, did not survey users, and did not verify vendor numbers. uWebSockets, NATS and managed services were considered only as reference points for the layers in section 1. The decision to build or not build any roadmap item should be confirmed with real user reports before it is scheduled; none of the roadmap's P2 items has user demand evidence from wsrv's own users yet, and the roadmap says so.
