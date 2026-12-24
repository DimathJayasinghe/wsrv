# ADR-0047: A conformance suite for IPC clients

- Status: **Accepted** (2026-12-24; ROADMAP R4; the owner asked for both modes)
- Date: 2026-12-24
- Deciders: project owner, maintainer assistant

## Context

The IPC protocol is how every other language reaches wsrv, its frames are frozen for 1.x, and only
the PHP client was tested against it.

## Decision

1. The client under test is a **program** that implements a small behaviour table
   (`tests/conformance/README.md`) with its library. The suite is black-box and language-neutral.
2. **Two modes, one runner.** A fake daemon, written from the protocol document, produces the cases
   the real one rarely does (refused login, split frames, a stalled reader, a dropped link, garbage).
   The real `wsrvd` proves the behaviour end to end.
3. **Golden frames** (`vectors.txt`) are checked by the C++ codec and by the fake daemon's codec, so
   the two cannot drift.
4. The runner is Python, standard library only; Python is already needed to run the tests.
5. A deliberately broken reference client must fail, as a test.

## Consequences

+ A new client has a definition of "correct" that runs.
- A second implementation of the codec (Python) to keep in step; the protocol is frozen and the
  vectors check it.
- Unix sockets only; TCP transport is covered by the existing interop tests.

## Alternatives considered

- **Only the real daemon:** cannot produce most failure cases on demand.
- **Only a fake daemon:** could agree with a client about something the real daemon does not do.
