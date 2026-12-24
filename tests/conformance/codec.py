# SPDX-License-Identifier: Apache-2.0
"""The IPC frames of docs/IPC_PROTOCOL.md 0.3, written from the document, not from the C++ code.

vectors.txt is read by this module and by tests/ipc/vectors_test.cpp, so the two cannot drift.
"""
import struct

HELLO, HELLO_OK, SEND_TEXT, SEND_BINARY, CLOSE, PING, PONG = 1, 2, 3, 4, 5, 6, 7
EVENT, STATUS, ACCEPT, REJECT, SUBSCRIBE, UNSUBSCRIBE, PUBLISH = 8, 9, 10, 11, 12, 13, 14
OPEN, TEXT, BINARY, CLOSED, ERROR, HANDSHAKE = 1, 2, 3, 4, 5, 6

# type: (fixed layout, names, name of the variable tail or None)
LAYOUT = {
    HELLO: (">HHH", ("major", "minor", "token_len"), "token"),
    HELLO_OK: (">HHI", ("major", "minor", "max_frame"), None),
    SEND_TEXT: (">IQ", ("request", "conn"), "data"),
    SEND_BINARY: (">IQ", ("request", "conn"), "data"),
    CLOSE: (">IQH", ("request", "conn", "code"), "reason"),
    PING: (">", (), None),
    PONG: (">", (), None),
    EVENT: (">BQHB", ("kind", "conn", "close_code", "clean"), "data"),
    STATUS: (">IB", ("request", "status"), None),
    ACCEPT: (">IQ", ("request", "conn"), "subprotocol"),
    REJECT: (">IQH", ("request", "conn", "http_status"), None),
    SUBSCRIBE: (">IQ", ("request", "conn"), "topic"),
    UNSUBSCRIBE: (">IQ", ("request", "conn"), "topic"),
    PUBLISH: (">IBQH", ("request", "kind", "except_conn", "topic_len"), "rest"),
}


class ProtocolError(Exception):
    pass


def encode(frame_type, tail=b"", /, **fields):
    layout, names, _ = LAYOUT[frame_type]
    body = struct.pack(layout, *(fields[n] for n in names)) + tail
    return struct.pack(">IBB", len(body) + 2, frame_type, 0) + body


def decode(frame):
    """One whole frame to (type, fields). Strict, as section 2 requires of a receiver."""
    if len(frame) < 6:
        raise ProtocolError("frame shorter than its header")
    length, kind, flags = struct.unpack_from(">IBB", frame)
    if length != len(frame) - 4:
        raise ProtocolError(f"length field {length} does not match {len(frame) - 4}")
    if flags:
        raise ProtocolError("flags must be 0")
    if kind not in LAYOUT:
        raise ProtocolError(f"unknown type {kind}")
    layout, names, tail = LAYOUT[kind]
    fixed = struct.calcsize(layout)
    body = frame[6:]
    if len(body) < fixed or (tail is None and len(body) != fixed):
        raise ProtocolError(f"wrong body size for type {kind}")
    fields = dict(zip(names, struct.unpack_from(layout, body)))
    if tail is not None:
        fields[tail] = body[fixed:]
    if fields.get("conn") == 0:
        raise ProtocolError("connection id 0")
    if kind == HELLO and (fields["token_len"] != len(fields["token"]) or fields["token_len"] > 256):
        raise ProtocolError("bad token length")
    if kind == CLOSE and len(fields["reason"]) > 123:
        raise ProtocolError("close reason too long")
    if kind == PUBLISH:
        rest = fields.pop("rest")
        if fields["topic_len"] > len(rest) or fields["kind"] not in (1, 2):
            raise ProtocolError("bad publish")
        fields["topic"], fields["payload"] = rest[: fields["topic_len"]], rest[fields["topic_len"] :]
    if kind == EVENT:
        if fields["kind"] not in range(1, 7):
            raise ProtocolError("unknown event kind")
        if fields["clean"] > 1 or (fields["kind"] != CLOSED and (fields["close_code"] or fields["clean"])):
            raise ProtocolError("inconsistent event fields")
    return kind, fields


def reencode(kind, fields):
    layout, names, tail = LAYOUT[kind]
    if kind == PUBLISH:
        data = fields["topic"] + fields["payload"]
    else:
        data = fields[tail] if tail else b""
    return encode(kind, data, **{n: fields[n] for n in names})


def vectors(path):
    """(verdict, name, bytes) of each line of vectors.txt."""
    with open(path, encoding="ascii") as handle:
        for line in handle:
            if line.strip() and not line.startswith("#"):
                verdict, name, data = line.split()
                yield verdict, name, bytes.fromhex(data)


def blob_string(value):
    return struct.pack(">I", len(value)) + value


def handshake_blob(query=b""):
    """The data of a Handshake event (section 9)."""
    strings = (b"127.0.0.1:5", b"/chat", query, b"https://app.example.com", b"x", b"")
    return b"".join(blob_string(s) for s in strings) + struct.pack(">HH", 0, 0)
