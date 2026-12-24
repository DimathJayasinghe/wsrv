# 66. A test that plays the other side

## Goal
Define "a correct wsrv client" as something that runs.

## Background
A protocol document is read differently by different people. A conformance suite settles it.

## Design
ADR-0047. The client is a child process, so any language fits. The runner can be the daemon (fake
mode) or drive the real one. The fake one exists for the unhappy paths: a real server rarely refuses a
login or sends garbage when a test asks.

## Walkthrough
`tests/conformance/codec.py` (frames, written from the document), `vectors.txt` (the shared truth),
`run.py` (`a_` scenarios against the fake daemon, `b_` against `wsrvd`), `reference_app.py`.

## Tests
`conformance_fake`, `conformance_real`, `conformance_broken_client_fails`, `php_conformance_*`,
`IpcVectors.*`.

## Pitfalls
- A test that has never failed proves little: keep a broken client around.
- A fake that only reads after it has written can deadlock with a busy client. Write on one thread,
  read on another, as the real daemon does with non-blocking sockets.
- The suite found that the first reference client retried a refused login ten times a second.

## Exercises
1. Add a scenario: a command answered with `LIMIT`. What must a client do?
2. Write the conformance application with `Wsrv\Client` alone, without `Worker`.
