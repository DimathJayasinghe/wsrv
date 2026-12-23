# Lesson 62 — Checking a configuration without starting it

## Goal
After this lesson you can explain why a "dry run" must share code with the real start instead of imitating it, how to separate *judging* settings from *acting* on them, how to print a configuration without ever printing a secret, and which checks cannot be done before a real start (and why that should be said, not hidden).

## The problem
`wsrvd` takes its settings from three layers: `WSRVD_*` environment variables, then `--config` files, then flags, later ones winning. That is convenient in a container and confusing for a newcomer. Before this change, the only way to see what the daemon would actually use was to start it, and a mistake showed up in two bad ways: a start that failed with one line, or, worse, a start that *succeeded* with a configuration nothing could connect to (no `allow_origin`: every browser gets a 403) or one that exposed a plaintext port by accident.

`wsrvd --check-config` answers "what would a start do with this?" before anything is deployed.

## 1. Share the judgement, do not imitate it
The tempting implementation is a list of checks written for the new flag. It drifts: the next person adds a rule to the start and forgets the check, and the check then says "fine" about a configuration the daemon refuses. So the start path was split into its two halves:

- `ServerBuilder::check()` does what `build()` does to the settings (parse the addresses, apply the deflate policy, `validate()`, construct the handshake negotiator) and stops before `Server::create()` opens anything. `build()` now calls the same `resolved_config()`.
- `EmbeddedServer::check()` runs what `start()` runs before its thread exists (publish settings, loading the TLS files) and then the builder's check, through the same `configure()` that `build_server()` uses.
- The daemon's `--check-config` goes through `prepare()`, the same function a start uses, so the three layers and the token files are read exactly once, the same way.
- `UnixListener::check()` is the first two steps of `UnixListener::open()` (the path, then the ownership and permissions of its directory), and `open()` now calls it.

The test that proves it: a configuration a start refuses for a reason it can find before opening anything (`proxy_protocol` without `trusted_proxy`, `threads = 0`, a certificate that cannot be loaded, a socket directory others can write to) is refused by the check with the same message. The socket directory was not in the first version: a review compared the check with a real start of the same settings, found that one difference, and it became a test.

## 2. Judge, then act
The split is an instance of a general rule: keep *deciding* separate from *doing*. A function that both validates and binds a socket cannot be asked "would this work?" without side effects. Once the judgement is its own function, three callers can use it: the start, the check, and tests that need no ports.

## 3. Printing a configuration that holds secrets
The printout has one line per area (the WebSocket port, origins, the application link, admin, publish, limits, client address, compression, logging). Three tokens may be configured; none of them is ever printed. A token shows as `<set>` or `none`, a token file by its path. The test does not just look for the token: it also looks for a slice of it, and it checks the warnings as well as the settings, because a leak usually comes from the one line nobody thought held a secret.

## 4. Say what you cannot check
Three things can only be known by trying: whether the ports can be bound (another process may hold them; port 1 needs privileges), whether a live socket is already at the IPC path (finding out means connecting to it, and a stale one would be removed), and whether the descriptor limit is high enough. The check says so in its output and in the documentation, and one test uses port 1 on purpose to prove that the check never binds.

## Tests worth reading
- `tests/server/config_test.cpp`, `ServerBuilderCheck.*`: the builder's judgement, with the negotiator's own reason reaching the operator.
- `tests/capi/embedded_server_test.cpp`, `EmbeddedServerCheck.*`: what `start()` would refuse, refused without a thread.
- `tests/wsrvd/check_config_test.cpp`: the layers, the warnings, and no secret in any line.
- `wsrvd_check_config_usable` and `wsrvd_check_config_unusable` in `tests/CMakeLists.txt`: the real binary, exit codes included.

## Pitfalls
- **A second list of rules.** It will disagree with the start within a release.
- **"Valid" that means "parsed".** A configuration that parses but admits nobody (no `allow_origin`) is the most common first-deployment mistake; a check that stays silent about it has not done its job.
- **Printing a secret in a warning.** Warnings are written last and tested least.

## Exercises
1. Add the descriptor-limit check (`ensure_fd_budget`) to `--check-config`. What does it change on the machine, and is that acceptable for a command that promises to open nothing?
2. Make `--check-config` print the source of each value (environment, file, flag). What would `DaemonConfig` need to remember?
3. A setting is valid alone but wrong in combination (TLS on a port behind a proxy that also terminates TLS). Should the check warn? What evidence would it need?
