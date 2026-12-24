# SPDX-License-Identifier: Apache-2.0
"""The conformance application (README.md) in plain Python: it proves the suite can be passed without
the PHP client, and with --break it is the client that must fail."""
import argparse
import os
import socket
import struct
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import codec  # noqa: E402


class App:
    def __init__(self, sock, broken):
        self.sock, self.broken, self.request, self.buffer = sock, broken, 0, b""
        self.accepted = False

    def command(self, frame_type, tail=b"", **fields):
        self.request += 1
        frame = codec.encode(frame_type, tail, request=self.request, **fields)
        if self.broken == "length":
            frame = struct.pack(">I", len(frame) - 3) + frame[4:]  # one too many
        self.sock.sendall(frame)

    def frame(self):
        while True:
            if len(self.buffer) >= 4:
                length = struct.unpack_from(">I", self.buffer)[0]
                if length > 2 << 20:
                    raise codec.ProtocolError("frame above the limit")
                if len(self.buffer) >= 4 + length:
                    frame, self.buffer = self.buffer[: 4 + length], self.buffer[4 + length :]
                    return codec.decode(frame)
            data = self.sock.recv(65536)
            if not data:
                raise ConnectionError("daemon closed")
            self.buffer += data

    def serve(self, token):
        self.sock.sendall(codec.encode(codec.HELLO, token, major=0, minor=3, token_len=len(token)))
        kind, _ = self.frame()
        if kind != codec.HELLO_OK:
            raise ConnectionError("HELLO refused")
        self.accepted = True
        while True:
            kind, fields = self.frame()
            if kind == codec.EVENT:
                self.event(fields)
            elif kind not in (codec.STATUS, codec.PONG):
                raise codec.ProtocolError("frame only an application may send")

    def event(self, event):
        conn, data = event["conn"], event["data"]
        if event["kind"] == codec.HANDSHAKE:
            if b"deny=1" in data:
                self.command(codec.REJECT, conn=conn, http_status=401)
            else:
                self.command(codec.ACCEPT, conn=conn)
        elif event["kind"] == codec.BINARY:
            self.command(codec.SEND_BINARY, data, conn=conn)
        elif event["kind"] == codec.TEXT:
            word, _, rest = data.partition(b" ")
            if word == b"close":
                self.command(codec.CLOSE, b"bye", conn=conn, code=4000)
            elif word == b"join":
                self.command(codec.SUBSCRIBE, rest, conn=conn)
            elif word == b"leave":
                self.command(codec.UNSUBSCRIBE, rest, conn=conn)
            elif word == b"publish":
                topic, _, payload = rest.partition(b" ")
                self.command(codec.PUBLISH, topic + payload, kind=1, except_conn=conn, topic_len=len(topic))
            else:
                self.command(codec.SEND_TEXT, data, conn=conn)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--break", dest="broken", choices=["length"])
    broken = parser.parse_args().broken
    path = os.environ["WSRV_CONF_SOCKET"]
    token = os.environ.get("WSRV_CONF_TOKEN", "").encode()
    delay = 0.1
    while True:
        app = None
        try:
            with socket.socket(socket.AF_UNIX) as sock:
                sock.connect(path)
                app = App(sock, broken)
                app.serve(token)
        except (OSError, codec.ProtocolError) as error:
            print(f"reference app: {error}", file=sys.stderr)
        if app is not None and app.accepted:
            delay = 0.1  # a working link: start over; a refused one keeps backing off
        time.sleep(delay)
        delay = min(delay * 2, 1.0)


if __name__ == "__main__":
    main()
