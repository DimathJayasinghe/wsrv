# Lesson 60 — A log line a machine can read, and a peer cannot write

## Goal
After this lesson you can explain why a container wants JSON on a standard stream and rotation from the platform, how to turn arbitrary bytes into a valid JSON string without a library, why a log line needs a hard size bound that the fields share, and how to test that a format cannot be forged with something stronger than a list of nasty strings. It builds on lesson 51, which made the line safe for people; this one makes it safe and useful for programs.

## The problem
Lesson 51 gave wsrv one line per event, `ts=... level=... event=... msg="..."`, that a peer cannot forge. That is a good line for a person at a terminal and for `grep`. It is not what a log collector in a container wants. The collectors (Fluent Bit, Vector, Promtail, the Datadog agent, the Docker and Kubernetes loggers) parse JSON with no configuration and key-value text only with a pattern you write and keep in step with the program. Two more things go wrong in a container: some collectors mark everything on stderr as an error, so an `info` line trips an alert, and Docker's default logging driver never rotates, so a busy container fills the disk.

The owner asked for "an industry-standard logger for the Docker image, if and only if other libraries do it and it is common". So the first step was to list what others do, and to take only that:

| Practice | Common in containers? | Taken? |
|---|---|---|
| One JSON object per line | yes (Caddy, Traefik, Envoy, anything on zap, zerolog, pino, slog) | **yes**, `log_format = json` |
| A choice of stdout or stderr | yes | **yes**, `log_stream` |
| Rotation and shipping by the platform | yes (the twelve-factor rule, Docker logging drivers, the kubelet) | **yes**, by documenting it and setting it in the compose files |
| A log file with its own rotation | not in containers (it needs reopening on a signal and a second place to look) | no |
| Syslog or OTLP exporters inside the program | no, a collector does it | no |

Knowing what to leave out is half of a standard.

## 1. The same fields, a second spelling
The JSON line has the members of the key=value line, in the same order, under the same names: `ts`, `level`, `event`, then `conn`, `peer`, `suppressed`, `dropped` when they exist, then `msg`. The counters are JSON numbers; the rest are strings. Because the names are the same, the promise "field and event names are stable within 1.x" holds for both formats and an alert rule written for one carries over. The default stays key=value, because a parser written for 1.1 must keep working after an upgrade; a default that silently changes the format is a breaking change however small it looks.

## 2. Escaping without a library
Most of the fields cannot contain anything dangerous: `event` and `peer` are restricted to letters, digits and `. _ : [ ] % -` (anything else becomes `?`), so they need no escaping and cannot close their own string. Only `msg` holds free text, and it is escaped by one function that is a copy of lesson 51's with one change: where the key=value escaper writes `\xNN`, JSON has no `\x`, so every byte that is not printable ASCII (below 0x20, 0x7f, and everything from 0x80 up) is written `\u00NN`, the byte read as a character. The result is plain ASCII, so it is valid JSON, valid UTF-8, and cannot confuse a terminal or a browser, whatever bytes arrived. The price is that a Latin-1 or UTF-8 message shows up as escapes, which costs nothing because the messages are fixed English sentences.

## 3. A bound the fields share
A log line is written with one `write`, and a write to a pipe up to `PIPE_BUF` is never interleaved with another writer's. wsrv keeps lines under 512 bytes for that. In the key=value line the worst case was computed once and asserted at compile time. In JSON the quotes, braces and colons add bytes, so the worst case with every field full is a few bytes over 512. The fix is not a bigger bound but a shared one: the message gets *whatever room the other members left*, never more than 256 characters, and the three bytes the closing `"}` and newline need, and three more for a possible `...`, are reserved first. So the object always closes inside the bound and a line is never cut in the middle of itself. When two limits meet, make one of them a function of the other.

## 4. Testing a format you cannot forge
A list of hostile strings tests the attacks you thought of. These tests do three stronger things:
- A tiny *strict reader* (in the test) accepts only exactly what the format promises: one object, members that are strings or unsigned integers, printable ASCII only, one newline at the very end. A line that the reader accepts cannot have been split, closed early or extended.
- It is run over 20,000 random records, with arbitrary bytes in the event, the peer and the message, and asserts three things each time: the line is at most 512 bytes, the reader accepts it, and the decoded `msg` is a prefix of what was sent (so nothing was added and only the end was cut).
- The reader is *independent*: a running daemon's output was also read by Python's own `json` module (8 of 8 lines), including a connection that sent hostile bytes in a header, which never reached the log at all.

## 5. The platform's half
The image writes no file, so there is nothing to rotate or reopen. What the operator needs is told in one place (OPERATIONS 2.5) and done in the example compose files: Docker's `json-file` driver with `max-size: 10m` and `max-file: 3`. The Kubernetes manifest sets `WSRVD_LOG_FORMAT: "json"` and the kubelet does the rotation. An option that is documented and never exercised is a rumour, so the compose files are validated with `docker compose config`.

## Tests worth reading
- `LogJson.*` (`tests/base/log_format_test.cpp`): exact lines, every escape, a peer forging fields, the bound, the random records and the strict reader.
- `StreamLoggerTest.TheJsonFormat*`: the same one-write, rate-limited, burst-of-ten logger in the other format.
- `EmbeddedServerLogging.JsonOnStdoutIsOneObjectPerLineAndStderrStaysQuiet` and `...TheDefaultIsStillTheKeyValueLineOnStderr`: the real server on real descriptors, and the old behaviour intact.

## Pitfalls
- Changing a default format is a breaking change for everyone who parses it; add an option and say how to turn it on.
- `\xNN` is not JSON. A format copied from another format needs its escapes checked against the new grammar.
- A bound computed for one format is not a bound for the other; derive the message's room from what is left.
- Numbers above 2^53 are read inexactly by a JavaScript parser. `conn` stays far below that, which is one reason the connection numbers start in [1, 2^40] (lesson 59).
- Copying "standard" practice wholesale is its own mistake: a log file with rotation is standard on a VM and wrong in a container.

## Exercises
1. Add a `service` member with the daemon's version. Which of the five practices above argues for it and which against? Where does a collector already get the same information?
2. The key=value line escapes with `\xNN` and the JSON line with `\u00NN`. Write the five-line test that proves the two escapers agree on which bytes are *kept* as they are.
3. Make the strict reader reject a member that appears twice. (The shipped reader already does; find the line and delete it to see which test notices.)
4. A collector labels stderr lines as errors. Without `log_stream`, what else could the operator have done, and what would it have cost?
