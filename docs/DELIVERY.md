# What wsrv promises about delivery (and what it does not)

Read this before you design on wsrv. It is short on purpose: every row says what the code does, and the test or the code that shows it. If a row disagrees with the code, the code wins and this page is the bug.

**The one-line version: a message reaches a client that is connected and able to take it at that moment, at most once. wsrv stores nothing, numbers nothing and acknowledges nothing.** For notifications, live dashboards, presence and chat where the page can fetch the truth again, that is the right trade. For anything where a lost message is a bug, keep the truth in your database and use wsrv to say "go and look".

## What is promised

| Promise | Where it comes from |
|---|---|
| **One connection, in order.** Messages queued for one connection leave in the order they were queued, and one message is never interleaved with another's frames | the outbound scheduler (ADR-0007, [FRAGMENTATION](FRAGMENTATION.md)); `OutboundScheduler` tests |
| **Bounded, never silent growth.** Each connection's outbound queue has a limit (`max_queued_bytes`, twice `max_message_size` by default). A client that does not read is closed with 1008 (`slow_consumer`) or, if you chose `DropMessage`, loses messages; either way it is counted (`wsrv_slow_consumer_drops_total`) | [OPERATIONS](OPERATIONS.md) 1.2, `ConnectionTest.ASlowConsumer*` |
| **A message that can never fit is refused where you can see it.** A send or publish larger than a connection's queue can ever hold answers `InvalidArgument` / HTTP 413 instead of being dropped later | ADR-0043 |
| **A publish tells you how far it got.** `POST /publish` and `Broker::publish` answer with `subscribers`, `accepted` and `refused` (a delivery whose loop could not take it is *refused*, and counted in `wsrv_broker_deliveries_total{result="refused"}`) | [OPERATIONS](OPERATIONS.md) section 3 |
| **A close ends every connection exactly once.** The application sees one `close` for each `open`, and a daemon restart closes every connection (1001 for a graceful stop; 1012 for the connections of an application that did not come back within `restart_grace`) | [ARCHITECTURE](ARCHITECTURE.md) section 7, IPC server tests |

## What is not promised

| You might assume | What is true |
|---|---|
| A message sent to a room reaches every member | It reaches the members that are connected and whose loop accepts it now. The answer says how many were not reached (`refused`); nothing is retried |
| A client that reconnects catches up | It rejoins its rooms (the JavaScript client does this by itself) and receives **nothing sent while it was away**. There is no history, no sequence number, no resume |
| `send` means delivered | `SessionHandle::send_*` returns Ok for "accepted by the loop". A message that fits and then meets a dead socket is lost |
| Order across senders is kept | **Not promised.** Two publishers that publish to one room at about the same time may be seen in different orders by different subscribers. If order across publishers matters, put a sequence number in your payload |
| Publishing from a job is transactional | It is not. `Publisher` makes one HTTP request; if it fails you get an exception (`PublishFailed`); if it succeeds some subscribers may still have been refused |
| Presence survives a worker restart | The member list of the Echo gateway lives in the PHP worker's memory. A worker restart empties it while browsers stay connected; it is rebuilt as they resubscribe ([LARAVEL_ECHO](LARAVEL_ECHO.md)) |
| Several daemons share rooms | They do not. A publish goes to the daemon you send it to; `ClusterPublisher` sends it to each of a list ([DEPLOYMENT](DEPLOYMENT.md) section 7) |

## Patterns that work on at-most-once

1. **Say "look again", not "here is the data".** Publish a small event (`order.42 changed`) and let the page fetch the current state. A lost event then costs one stale screen until the next event, not a wrong ledger.
2. **Resync on `open`.** A page fetches its state when its connection opens, including after every reconnect. The JavaScript client's `open` and `reconnecting` events are the hooks.
3. **Put a counter in the payload** when order or loss matters to the page: it can then see a gap (3, 5) and fetch what it missed, and drop a duplicate.
4. **Make handlers idempotent.** A browser that reconnects may be told the same thing twice by two different paths.
5. **Keep the truth elsewhere.** Anything you would be unhappy to lose (a payment confirmation, a message in a conversation) is written to your database first; the push is the notification.
6. **Watch the numbers.** Alert on `wsrv_broker_deliveries_total{result="refused"}`, `wsrv_slow_consumer_drops_total` and `wsrv_ipc_application_connected` (OPERATIONS 3). They are how you learn that delivery is degrading before a user does.

## What may come

Optional per-room history with a sequence number and a resume point, and a way for several daemons to share rooms, are on the [audit roadmap](audit/ROADMAP.md) (P2.2 and P2.3) with their costs. Neither exists; do not design as if it did.
