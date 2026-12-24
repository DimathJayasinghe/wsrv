# IPC client conformance suite

Checks a client of the `wsrvd` application link ([docs/IPC_PROTOCOL.md](../../docs/IPC_PROTOCOL.md), ADR-0047).

```sh
python3 -I tests/conformance/run.py --client "php my_app.php"                       # fake daemon
python3 -I tests/conformance/run.py --client "php my_app.php" --wsrvd path/to/wsrvd # real daemon
```

Python 3.10 or newer, standard library only. Unix sockets only.

## The application you write

A small program using your client library. It gets `WSRV_CONF_SOCKET` and `WSRV_CONF_TOKEN` in the
environment, stays running, reconnects with backoff, and does this:

| It receives | It does |
|---|---|
| a Handshake event whose query contains `deny=1` | reject with 401 |
| any other Handshake event | accept |
| a binary message | send it back |
| text `close` | close the connection: code 4000, reason `bye` |
| text `join <topic>` / `leave <topic>` | subscribe / unsubscribe the connection |
| text `publish <topic> <payload>` | publish the text payload to the topic, except to this connection |
| any other text | send it back |

It says `HELLO` with minor 3, uses a new non-zero request id for every command, closes the link on a
malformed frame, and after a refused `HELLO` sends nothing more and backs off (at most 8 attempts in
2 seconds).

Two examples: [reference_app.py](reference_app.py) and
[the PHP one](../../bindings/php/tests/conformance_app.php).

## The two modes

- **Fake daemon:** can refuse a login, split frames, stop reading, drop the link and send garbage.
- **Real `wsrvd`:** proves the same application works end to end, including a daemon restart.

[vectors.txt](vectors.txt) holds golden frames; the C++ codec and the fake daemon are both tested
against it.
