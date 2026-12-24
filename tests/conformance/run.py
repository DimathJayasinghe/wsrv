# SPDX-License-Identifier: Apache-2.0
"""Black-box conformance runner for IPC clients (ADR-0047). The contract of the application under
test is in README.md.

    python3 run.py --client "<command>"                      # mode A: against a fake daemon
    python3 run.py --client "<command>" --wsrvd <binary>     # mode B: against the real wsrvd
"""
import argparse
import base64
import os
import queue
import shlex
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import codec  # noqa: E402

WAIT = 10.0  # seconds: generous, a loaded CI machine must not fail a correct client


class Failure(Exception):
    pass


def expect(condition, what):
    if not condition:
        raise Failure(what)


class Stream:
    """A socket read in exact amounts; every wait is bounded."""

    def __init__(self, sock):
        sock.settimeout(WAIT)
        self.sock, self.buffer = sock, b""

    def read(self, count):
        while len(self.buffer) < count:
            data = self.sock.recv(65536)
            expect(data, "the other side closed the connection")
            self.buffer += data
        out, self.buffer = self.buffer[:count], self.buffer[count:]
        return out

    def until_closed(self):
        """What still arrives before the other side closes; None if it does not close."""
        rest = self.buffer
        try:
            while data := self.sock.recv(65536):
                rest += data
        except socket.timeout:
            return None
        except ConnectionError:
            pass
        return rest


class Client:
    """The application under test as a child process."""

    def __init__(self, command, directory, path, token):
        self.log = open(os.path.join(directory, "client.log"), "ab")
        environment = dict(os.environ, WSRV_CONF_SOCKET=path, WSRV_CONF_TOKEN=token)
        self.process = subprocess.Popen(command, env=environment, stdin=subprocess.DEVNULL,
                                        stdout=self.log, stderr=self.log)

    def stop(self):
        self.process.kill()
        self.process.wait()
        self.log.close()


# ---- mode A: the runner is the daemon -------------------------------------------------------------


class Link:
    """One connection of the application to the fake daemon."""

    def __init__(self, sock):
        self.stream = Stream(sock)
        self.requests = set()
        # One writer thread, so that reading never waits for a write (the real daemon does both).
        self.outgoing = queue.Queue()
        threading.Thread(target=self.write, daemon=True).start()

    def write(self):
        while True:
            data = self.outgoing.get()
            try:
                self.stream.sock.sendall(data)
            except OSError:
                pass  # the reader reports what became of the link
            finally:
                self.outgoing.task_done()

    def flush(self):
        self.outgoing.join()

    def receive(self):
        head = self.stream.read(4)
        length = struct.unpack(">I", head)[0]
        expect(2 <= length <= 2 << 20, f"a frame with length field {length}")
        try:
            kind, fields = codec.decode(head + self.stream.read(length))
        except codec.ProtocolError as error:
            raise Failure(f"malformed frame: {error}") from error
        expect(kind not in (codec.HELLO_OK, codec.PONG, codec.EVENT, codec.STATUS),
               f"the application sent a daemon-only frame, type {kind}")
        if "request" in fields:
            expect(fields["request"] != 0, "request id 0 is reserved")
            expect(fields["request"] not in self.requests, "a request id was used twice")
            self.requests.add(fields["request"])
        return kind, fields

    def command(self, kind):
        """The next command of this type; PING is answered on the way."""
        while True:
            got, fields = self.receive()
            if got == codec.PING:
                self.send(codec.encode(codec.PONG))
                continue
            expect(got == kind, f"expected frame type {kind}, got {got}")
            if "request" in fields:
                self.send(codec.encode(codec.STATUS, request=fields["request"], status=0))
            return fields

    def send(self, data):
        self.outgoing.put(data)

    def event(self, kind, conn, data=b"", close_code=0, clean=0):
        self.send(codec.encode(codec.EVENT, data, kind=kind, conn=conn, close_code=close_code, clean=clean))

    def hello(self, token):
        kind, fields = self.receive()
        expect(kind == codec.HELLO, "the first frame must be HELLO")
        expect(fields["major"] == 0, "HELLO major must be 0")
        expect(fields["minor"] >= 3, "the suite uses broker frames: HELLO minor must be 3 or higher")
        expect(fields["token"] == token.encode(), "HELLO carries the wrong token")


class Fake:
    TOKEN = "conformance-token"

    def __init__(self, command, directory):
        path = os.path.join(directory, "ipc.sock")
        self.listener = socket.socket(socket.AF_UNIX)
        self.listener.bind(path)
        self.listener.listen(8)
        self.listener.settimeout(WAIT)
        self.client = Client(command, directory, path, self.TOKEN)

    def accept(self, ready=True):
        sock, _ = self.listener.accept()
        link = Link(sock)
        link.hello(self.TOKEN)
        if ready:
            link.send(codec.encode(codec.HELLO_OK, major=0, minor=3, max_frame=1 << 20))
        return link

    def close(self):
        self.client.stop()
        self.listener.close()


def a_hello(fake):
    fake.accept()


def a_refused_hello_sends_nothing_more_and_does_not_hammer(fake):
    links = []
    deadline = time.monotonic() + 2.0
    fake.listener.settimeout(0.25)
    while time.monotonic() < deadline:
        try:
            sock, _ = fake.listener.accept()
        except socket.timeout:
            continue
        link = Link(sock)
        link.hello(fake.TOKEN)
        link.send(codec.encode(codec.STATUS, request=0, status=2))
        link.flush()
        sock.shutdown(socket.SHUT_WR)
        expect(link.stream.until_closed() == b"", "bytes after a refused HELLO, or the link kept open")
        links.append(link)
        expect(len(links) <= 8, "more than 8 attempts in 2 s after a refusal: back off")
    expect(links, "the application never connected")


def a_echo(fake):
    link = fake.accept()
    link.event(codec.OPEN, 7, b"127.0.0.1:5")
    link.event(codec.TEXT, 7, "h\u00e9llo".encode())
    fields = link.command(codec.SEND_TEXT)
    expect((fields["conn"], fields["data"]) == (7, "h\u00e9llo".encode()), "wrong text echo")
    link.event(codec.BINARY, 7, bytes(range(256)))
    expect(link.command(codec.SEND_BINARY)["data"] == bytes(range(256)), "wrong binary echo")


def a_frames_split_and_joined(fake):
    link = fake.accept()
    frames = b"".join(codec.encode(codec.EVENT, data, kind=kind, conn=7, close_code=0, clean=0)
                      for kind, data in ((1, b"p"), (2, b"one"), (2, b"two")))
    for i in range(20):
        link.send(frames[i : i + 1])
        time.sleep(0.005)
    link.send(frames[20:])
    expect([link.command(codec.SEND_TEXT)["data"] for _ in range(2)] == [b"one", b"two"],
           "frames split or joined by the socket were not reassembled")


def a_close_command(fake):
    link = fake.accept()
    link.event(codec.OPEN, 7)
    link.event(codec.TEXT, 7, b"close")
    fields = link.command(codec.CLOSE)
    expect((fields["conn"], fields["code"], fields["reason"]) == (7, 4000, b"bye"), "wrong CLOSE")
    link.event(codec.CLOSED, 7, b"bye", close_code=4000, clean=1)


def a_handshake_accept_and_reject(fake):
    link = fake.accept()
    link.event(codec.HANDSHAKE, 7, codec.handshake_blob())
    expect(link.command(codec.ACCEPT)["conn"] == 7, "wrong connection accepted")
    link.event(codec.HANDSHAKE, 8, codec.handshake_blob(b"deny=1"))
    fields = link.command(codec.REJECT)
    expect((fields["conn"], fields["http_status"]) == (8, 401), "wrong REJECT")


def a_broker_commands(fake):
    link = fake.accept()
    link.event(codec.OPEN, 7)
    link.event(codec.TEXT, 7, b"join room")
    expect(link.command(codec.SUBSCRIBE)["topic"] == b"room", "wrong SUBSCRIBE topic")
    link.event(codec.TEXT, 7, b"publish room news")
    fields = link.command(codec.PUBLISH)
    expect((fields["topic"], fields["payload"], fields["except_conn"], fields["kind"])
           == (b"room", b"news", 7, 1), "wrong PUBLISH")
    link.event(codec.TEXT, 7, b"leave room")
    expect(link.command(codec.UNSUBSCRIBE)["topic"] == b"room", "wrong UNSUBSCRIBE topic")


def a_refused_command_does_not_stop_the_application(fake):
    link = fake.accept()
    link.event(codec.OPEN, 7)
    link.event(codec.TEXT, 7, b"first")
    kind, fields = link.receive()
    expect(kind == codec.SEND_TEXT, "expected SEND_TEXT")
    link.send(codec.encode(codec.STATUS, request=fields["request"], status=5))  # NO_SUCH_CONN
    link.event(codec.TEXT, 7, b"second")
    expect(link.command(codec.SEND_TEXT)["data"] == b"second", "stopped after an error STATUS")


def a_backpressure(fake):
    link = fake.accept()
    link.event(codec.OPEN, 7)
    sent = [(b"%06d" % i) + b"x" * 4000 for i in range(600)]
    for message in sent:
        link.event(codec.TEXT, 7, message)
    time.sleep(1.0)  # read nothing: the application's writes back up
    got = [link.command(codec.SEND_TEXT)["data"] for _ in sent]
    expect(got == sent, "messages lost or reordered while the daemon was slow")


def a_reconnect(fake):
    link = fake.accept()
    link.stream.sock.shutdown(socket.SHUT_RDWR)
    again = fake.accept()
    again.event(codec.OPEN, 9)
    again.event(codec.TEXT, 9, b"back")
    expect(again.command(codec.SEND_TEXT)["data"] == b"back", "no service after reconnecting")


def closes_on(fake, bad_bytes, what):
    link = fake.accept()
    link.send(bad_bytes)
    expect(link.stream.until_closed() == b"", f"{what}: the application must close and send nothing")


def a_unknown_frame_type_closes_the_link(fake):
    closes_on(fake, bytes.fromhex("000000020f00"), "unknown type")


def a_oversized_length_closes_the_link_before_the_body(fake):
    closes_on(fake, bytes.fromhex("7fffffff0800"), "oversized length")


# ---- mode B: the real daemon ----------------------------------------------------------------------


class Browser:
    """A minimal RFC 6455 client."""

    def __init__(self, port, query=""):
        self.stream = Stream(socket.create_connection(("127.0.0.1", port), WAIT))
        key = base64.b64encode(os.urandom(16)).decode()
        self.stream.sock.sendall(
            (f"GET /chat{query} HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
             f"Origin: https://app.example.com\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: {key}\r\n\r\n").encode())
        head = b""
        while not head.endswith(b"\r\n\r\n"):
            head += self.stream.read(1)
        self.status = int(head.split()[1])

    def send(self, payload, opcode=1):
        mask = os.urandom(4)
        size = len(payload)
        head = bytes([0x80 | opcode])
        head += bytes([0x80 | size]) if size < 126 else bytes([0x80 | 126]) + struct.pack(">H", size)
        self.stream.sock.sendall(head + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(payload)))

    def receive(self):
        first, second = self.stream.read(2)
        size = second & 0x7F
        if size == 126:
            size = struct.unpack(">H", self.stream.read(2))[0]
        elif size == 127:
            size = struct.unpack(">Q", self.stream.read(8))[0]
        return first & 0x0F, self.stream.read(size)


class Real:
    def __init__(self, command, directory, wsrvd, client_token=None):
        token_file = os.path.join(directory, "token")
        with open(os.open(token_file, os.O_WRONLY | os.O_CREAT, 0o600), "w") as handle:
            handle.write(Fake.TOKEN + "\n")
        self.path = os.path.join(directory, "ipc.sock")
        self.log_path = os.path.join(directory, "wsrvd.log")
        self.arguments = [wsrvd, f"--ipc-socket={self.path}", f"--ipc-token-file={token_file}",
                          "--listen-port=0", "--allow-origin=https://app.example.com", "--broker=true",
                          "--handshake-hook=true", "--shutdown-grace-ms=500", "--max-connections-per-ip=0",
                          "--max-new-connections-per-ip-per-second=0"]
        self.daemon = None
        self.start_daemon()
        self.client = Client(command, directory, self.path, client_token or Fake.TOKEN)

    def start_daemon(self):
        with open(self.log_path, "wb") as log:
            self.daemon = subprocess.Popen(self.arguments, stdin=subprocess.DEVNULL, stdout=log, stderr=log)
        deadline = time.monotonic() + WAIT
        while time.monotonic() < deadline:
            with open(self.log_path, "rb") as log:
                text = log.read()
            marker = b"listening on port "
            if marker in text:
                digits = text.split(marker, 1)[1]
                self.port = int(digits[: next(i for i, c in enumerate(digits) if not chr(c).isdigit())])
                return
            expect(self.daemon.poll() is None, "wsrvd did not start: " + text.decode(errors="replace"))
            time.sleep(0.02)
        raise Failure("wsrvd did not start in time")

    def stop_daemon(self):
        self.daemon.terminate()
        try:
            self.daemon.wait(WAIT)
        except subprocess.TimeoutExpired:
            self.daemon.kill()
            self.daemon.wait()

    def browser(self, query=""):
        """A browser once an application is there to judge it (503 until then)."""
        deadline = time.monotonic() + WAIT
        while True:
            browser = Browser(self.port, query)
            if browser.status != 503:
                return browser
            expect(time.monotonic() < deadline, "no application accepted the handshake hook")
            time.sleep(0.05)

    def close(self):
        self.client.stop()
        self.stop_daemon()


def b_echo_and_close(real):
    browser = real.browser()
    expect(browser.status == 101, f"accept expected, got {browser.status}")
    browser.send("h\u00e9llo".encode())
    expect(browser.receive() == (1, "h\u00e9llo".encode()), "wrong text echo")
    browser.send(bytes(range(200)), opcode=2)
    expect(browser.receive() == (2, bytes(range(200))), "wrong binary echo")
    browser.send(b"close")
    expect(browser.receive() == (8, struct.pack(">H", 4000) + b"bye"), "wrong close")


def b_handshake_reject(real):
    real.browser()
    expect(real.browser("?deny=1").status == 401, "the upgrade with deny=1 must get 401")


def b_broker(real):
    listener, speaker = real.browser(), real.browser()
    listener.send(b"join room")
    listener.send(b"joined")
    expect(listener.receive() == (1, b"joined"), "no echo after join")
    speaker.send(b"publish room news")
    expect(listener.receive() == (1, b"news"), "the publish did not reach the subscriber")
    listener.send(b"leave room")
    listener.send(b"left")
    expect(listener.receive() == (1, b"left"), "no echo after leave")
    speaker.send(b"publish room more")
    speaker.send(b"done")
    expect(speaker.receive() == (1, b"done"), "the speaker got its own publish")
    listener.send(b"last")
    expect(listener.receive() == (1, b"last"), "a message arrived after leaving the room")


def b_volume(real):
    browser = real.browser()
    sent = [(b"%06d" % i) + b"x" * 4000 for i in range(200)]
    for message in sent:
        browser.send(message)
    expect([browser.receive()[1] for _ in sent] == sent, "messages lost or reordered")


def b_daemon_restart(real):
    real.browser()
    real.stop_daemon()
    real.start_daemon()
    browser = real.browser()
    browser.send(b"back")
    expect(browser.receive() == (1, b"back"), "no service after the daemon restarted")


def b_wrong_token_is_never_served(real):
    deadline = time.monotonic() + 2.0
    while time.monotonic() < deadline:
        expect(Browser(real.port).status == 503, "a browser was served with a wrong token")
        time.sleep(0.1)


def scenarios(prefix):
    return [(name[2:], function) for name, function in globals().items() if name.startswith(prefix)]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--client", required=True, help="command that starts the application under test")
    parser.add_argument("--wsrvd", help="run against this daemon instead of the fake one")
    parser.add_argument("--only", help="run the scenarios whose name contains this")
    options = parser.parse_args()
    command = shlex.split(options.client)
    mode, prefix = ("real", "b_") if options.wsrvd else ("fake", "a_")
    failed = 0
    for name, scenario in scenarios(prefix):
        if options.only and options.only not in name:
            continue
        directory = tempfile.mkdtemp(prefix="wsrvconf")
        subject = None
        try:
            if options.wsrvd:
                token = "not-the-token" if "wrong_token" in name else None
                subject = Real(command, directory, options.wsrvd, token)
            else:
                subject = Fake(command, directory)
            scenario(subject)
            print(f"ok   {mode}.{name}", flush=True)
        except (Failure, OSError) as error:
            failed += 1
            print(f"FAIL {mode}.{name}: {error}", flush=True)
            log = os.path.join(directory, "client.log")
            if os.path.exists(log):
                with open(log, "rb") as handle:
                    print(handle.read()[-2000:].decode(errors="replace"), flush=True)
        finally:
            if subject is not None:
                subject.close()
            shutil.rmtree(directory, ignore_errors=True)
    print(f"{mode}: {failed} failed", flush=True)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
