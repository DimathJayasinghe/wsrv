# Lesson 59 — Who earns a slot, and a number you cannot trust

## Goal
After this lesson you can explain why "refuse the newcomer" is the wrong rule for a small pool that anyone can fill, how to choose who loses a slot instead, why a number that a browser sends back to you must carry proof that you made it, and why a health check should not follow a dependency it cannot repair. Three small changes from the independent audit (ADR-0044), one idea each.

## The problem
The audit treated the documentation as claims and tried to break them from the outside. Three claims gave way.

1. The publish endpoint serves 16 clients at once and the admin endpoint 8, each for at most 5 seconds. When all slots were taken, the next connection was closed.
2. `broadcast(...)->toOthers()` leaves the sender's own browser out of a broadcast, using the socket id the browser sends in a header.
3. `/readyz` said "ready" while the PHP worker, the thing every message needs, was not there.

## 1. A pool that anyone can fill must not refuse the newcomer
The slot limit is a defence: it bounds memory and file descriptors. "Refuse the newcomer" looks like the safe way to enforce it, and it is what most servers do. The flaw is that **a slot is free to take**. To hold one a client sends nothing; no credential can be checked before the request head is read, so there is nothing to check. Anyone who can reach the port opens 16 idle connections, and when the 5 second deadline closes them, opens 16 more. Real clients are refused for as long as that continues. We measured it: 48 of 48 authenticated publishes failed. For the admin port the victim is the liveness probe, so the orchestrator restarts a healthy server: a connection flood becomes a restart loop.

The fix changes **who loses**, not how many fit. When the pool is full:

- the oldest client that has not yet *earned* its slot is dropped and the newcomer takes the place;
- a client that earned it is never dropped for a newcomer.

What counts as earning is different for the two ports. On the admin port nobody can earn a slot early (a request is answered the moment its head is complete), so age alone decides. On the publish port, passing the token check earns the slot: a publisher that is sending its body has proved it holds the secret, and dropping it would let a newcomer undo real work. The code reads like the sentence: `awaiting_head()` is `!done_ && phase_ == Phase::Head`, and `make_room()` finds the first such client in arrival order and finishes it.

Why not the usual alternatives:
- *A cap per source address* refuses honest publishers first when they share an address (a node's SNAT address, a proxy), and does nothing against many addresses.
- *A shorter head deadline* shrinks the attacker's window but also hurts a slow honest client, and does not remove the lock-out.

What is left: an attacker that opens as many connections as there are slots in the few milliseconds an honest request needs still wins that one request. The effect is degradation in proportion to the attacker's rate, not a lock-out, and the honest retry succeeds. State residual risk instead of claiming it is gone.

The tests have three jobs: one pins the new rule (the oldest silent client is dropped), one pins the property the fix must not break (an authenticated publisher is not dropped; it passes *before* the fix too, on purpose), and one is the attack itself in a loop (refill every slot, then ask for service, 40 times: 40 of 40 refused before, 0 after).

## 2. A number a browser sends back is a claim, not a fact
Laravel passes the `X-Socket-ID` header to the broadcaster, which turns the connection number in it into "leave this connection out". The header is written by the browser, and the connection number is the daemon's counter: small, increasing, and visible to the user in their own socket id. Any signed-in user could name another user's connection and hide from them every broadcast the first user causes.

The rule: **anything a client hands back to you must carry proof that you made it.** Pusher's own socket ids are two large random numbers that must both match, so guessing is hopeless. wsrv cannot ask the daemon to match the whole id (the daemon only knows connection numbers), so the id carries its own proof:

```
second number = salt (12 bits) << 21 | tag (21 bits)
tag = 21 bits of the first four bytes of HMAC-SHA256(app secret, "wsrv-socket-id-v1\0" . connection . "." . salt)
```

At most 33 bits fit the ten digits that `pusher-js` accepts. The broadcaster recomputes the tag; a wrong one means "not ours" and the broadcast goes to everyone, which is the safe way to be wrong. A forger guesses a tag with probability 2^-21 per request and never learns whether it worked.

Now look at what the first version of this fix gave up, because the review found it and a security change that hides its price is half a change. The old random half was about 30 bits and the new salt is 12. Signatures never expire and Laravel signs any id of the right shape, so a user who collected signatures for the numbers they had held, and later lost access, would need only a new connection with one of those numbers and the same 12-bit salt: 2^-12 per attempt, to get back into a private channel. The fix for an integrity bug had opened a confidentiality one. A salt cannot be both short enough to leave room for a tag and long enough to stop a replay; 33 bits are all that ten digits hold.

The remedy is to stop the *number* repeating: the daemon used to count from 1 at every start, so number 57 meant a different connection in every run. The embedded server now starts each run's count at a random point in [1, 2^40] (`first_connection_id` pins it, for tests). A number a user collected a signature for is almost never handed out again, and the salt only has to tell apart two connections of one run. The lesson: when two defences compete for the same bits, look for the invariant that makes one of them unnecessary.

A compatibility rule falls out of the design: an old gateway makes ids a new broadcaster does not honour. Upgrade the worker first, Laravel second; the opposite order only loses `toOthers()` for a while. When a change has an order, the upgrade guide must say it.

## 3. A health check must not follow a dependency it cannot repair
`/readyz` and `/healthz` answer different questions. Readiness: *should traffic come to me?* Liveness: *am I stuck, should I be restarted?* The worker's absence changes the first answer (a browser sent here cannot be served) and not the second (restarting `wsrvd` would not bring the worker back, and would drop every connection that is fine). So `ready_requires_application` affects `/readyz` only, defaults to off (a probe that meant "accepting" keeps meaning it), and `/healthz` stays about the process. The metric `wsrv_ipc_application_connected` is there for the alert that has to exist anyway.

The mechanism is worth reading because it keeps modules clean. The server does not know about the IPC link, and must not (it lives in `wsrvd`). So the server grows a small, general hook, `AdminExtension { metrics_text, ready }`, that its owner may fill in. The daemon fills it with a read of an `std::atomic<bool>` that the IPC loop writes: the admin page runs on another thread and must never wait for the IPC loop. The flag is a `shared_ptr`, so a scrape that arrives during shutdown reads "down" instead of freed memory, and the destructor sets it to false first.

## Tests worth reading
- `AdminServer.AFullPortMakesRoomForANewcomerByDroppingTheOldestClient`, `...ASteadyStreamOfSilentClientsDoesNotKeepProbesOut` and the same pair in `PublishServer.*`.
- `pusher socket id with a secret: *` in `PusherCoreTest.php`: flip each tag bit, borrow a neighbour's number, try 5,000 guesses.
- `AdminServerExtension.*` (the hook appends and ANDs; with none, the pages are what they were) and `IpcServerTest.TheApplicationFlagIsUpExactlyWhileAnApplicationHasBeenAccepted` (a refused HELLO never raises it).

## Pitfalls
- A limit that protects memory can itself be the attack. Ask, for every pool: *what does it cost to hold a slot, and who can pay it?*
- "Oldest first" is only fair when no one has earned anything. The moment a credential is checked, the checked client outranks the unchecked.
- A forged value that is *ignored* is safer than one that is *rejected*: the forger learns nothing from a refusal that looks like success.
- A readiness check that includes a dependency needs a switch and a default that keeps old probes meaning what they meant.

## Exercises
1. The admin port can be held by 8 idle connections. Before the fix, how many connections per second does an attacker need to keep it held? After? (Hint: the deadline is 5 seconds, and the fix lets any newcomer in.)
2. Write the test that would show an attacker winning one request anyway (open `max_connections` clients inside one loop iteration). Should it be a test, or a sentence in the ADR?
3. The salt is 12 bits and the tag 21. With the numbers no longer repeating, what would 16 and 17 change, and who pays? Re-balance the 33 bits and justify it in two sentences.
4. Why does the hook take `std::function` and not a pointer to the IPC server? (Hint: which module may include which.)
