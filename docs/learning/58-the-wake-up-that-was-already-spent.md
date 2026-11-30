# Lesson 58 — The wake-up that was already spent

## Goal
Learn how an edge-triggered wake-up can be lost on the consumer's side, how a stall like that is found in a live process, and how to write a test that makes a race happen every time instead of one run in two.

## The problem
After a burst of thousands of browsers connecting and leaving, the daemon said it had 0 connections while the PHP worker still held thousands. The Close events had been created and queued, and never reached the worker. No error, no log line, no crash: the daemon was simply idle, with events waiting in its queue. The load harness failed about half of its 5,000-browser runs (some of those failures were a different matter: connections refused by a full accept queue), so it was easy to blame the machine. In the failing runs that were inspected, this stall was there.

## 1. Edge-triggered means "told once"
The queue tells the daemon's loop that events are waiting by making an event fd readable, and the loop watches it **edge-triggered** (`EPOLLET`): epoll reports the fd when it *becomes* readable, once, and not again while it stays readable. Pushing onto a queue that already has events writes nothing, because the first write already counts.

That is efficient, and it comes with a rule for the reader: **if you stop reading while events remain, you must have arranged to be called again yourself.** The queue will not do it. Lesson 13 and ADR-0035 are about the writer's half of the deal (never lose the wake-up). This lesson is the reader's half.

## 2. How the pump arranges to come back
The IPC pump moves events from the queue to the worker's socket. It can stop early for two reasons, and each has its restart:

| It stopped because | What brings it back |
|---|---|
| it used up its rounds for this turn | `rearm_event_source()`: ask for a fresh edge |
| the socket refused a write (`EAGAIN`) | the socket's **Write** event (`EPOLLOUT`), armed while `blocked_` |

The Write interest is armed when the write blocks and dropped when the output buffer is empty again.

## 3. The second writer
The output buffer has two writers: the pump (events) and the command handler (the answers to the worker's commands). Both call `flush()`. Walk through this iteration of the loop:

1. `epoll_wait` returns two ready fds: the event fd, then the worker's socket (it sent a command).
2. The event fd's handler runs the pump. The socket is full, the write fails with `EAGAIN`, `blocked_` becomes true, the Write interest is armed. Events are still queued.
3. The socket's handler runs: it reads the command, writes the answer, and calls `flush()`. This time the socket takes everything, so `flush()` empties the buffer, sets `blocked_ = false` and **drops the Write interest**.
4. Nobody calls the pump. The Write event that was going to restart it has been disarmed. The event fd's edge was spent in step 2.

Now the events wait forever. The state has no loose end that looks wrong: no blocked write, an empty buffer, a quiet socket. Only the queue is not empty, and nothing is watching it.

The fix is two lines: `feed()` remembers whether the pump was blocked before its flush, and restarts the pump if that flush ended the block, as the Write event handler does.

## 4. Finding it in a live process
Logs said nothing, so the stalled daemon had to be read directly:

- `/proc/<pid>/fdinfo/<fd>` for an eventfd shows `eventfd-count`: it was 1 and never fell, so a wake-up had been written and not taken.
- `ss -xn` showed the IPC socket with nothing in either queue: nothing was blocked at the kernel.
- `/proc/<pid>/task/*/wchan` showed every thread idle in `ep_poll`: nobody was working.
- gdb on a build with symbols (`RelWithDebInfo`: release speed, debug info) gave the exact state of the objects: 13,302 events in the queue, the peer `blocked_` false, its buffer empty, its only interest Read.

Attaching gdb to a process you did not start is refused on many systems (`ptrace_scope=1`). A tiny preloaded library that calls `prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY)` in its constructor allowed it for the test run without changing the system's setting.

The ASan build of the daemon (the `dev` preset) did not show the stall signature in 8 storm runs. It is much slower, which changes the timing a race depends on, so it is the wrong tool for looking at one. Use a build with symbols and release timing to look at a race, and a sanitizer build to look for memory and data-race bugs.

## 5. A test that makes the race happen every time
A race that shows up in one of two storm runs cannot be a unit test. A test can *make* the conditions:

- The test posts a task to the loop thread that waits, so the loop is busy.
- While it is busy, the test pushes events (the event fd becomes ready) and then sends a `PING` (the socket becomes ready). Epoll reports ready fds in the order they became ready, so the next iteration meets them in the order of step 1.
- The fake syscall layer fails the pump's first `send` with `EAGAIN` (step 2).
- The test then expects every event and the `PONG`.

Before the fix it failed 3 of 3 times with `stuck after 256 of 1001 events (pong: true)`. 256 is one batch of the pump (`kMaxEventsPerFill`): the batch that was already in the buffer left with the answer, and the other 745 did not. After the fix it passes, and it passes under ThreadSanitizer.

## Pitfalls
- A test that sleeps and hopes cannot prove a race fixed. Make the order of events part of the test.
- The scripted failure goes to *the next* call of that syscall. If the order of events in the iteration were different, the `EAGAIN` would hit the answer's write instead and the test would pass on the broken code. A test of a race should be seen to fail on the old code.
- An early `return` from a function that "finishes the work" (`flush()` here) is a place where a promise to a later step (restart the pump) can be dropped. Look at every caller of a function that changes the state a restart depends on.

## Exercises
1. In `ipc_server.cpp`, list every caller of `flush()`. For each, say whether the pump could have stopped on a blocked write just before it. Which of them restart the pump?
2. Change the test so the worker's command is read *before* the event fd in the iteration. Does it still fail on the old code? Why not? What does that say about the test's setup?
3. The fix restarts the pump only when `flush()` ended a block. What would change if it restarted the pump after every successful flush in `feed()`? Is that better, or only simpler?
