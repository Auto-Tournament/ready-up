#!/usr/bin/env python3
"""Print the public-branch buildid of CS2 (app 730), read from Steam itself.

  scripts/ci/cs2-buildid.py            -> 25492732

Logs on to Steam anonymously over its public WebSocket servers and asks for the app info, the
same data steamcmd's app_info_print shows. Standard library only. Third-party mirrors of that
data can be weeks behind, so there is no fallback to one: no answer from Steam is an error.
"""
import base64
import gzip
import json
import os
import re
import socket
import ssl
import struct
import sys
import time
import urllib.request
import zlib

APP = 730
CM_LIST = "https://api.steampowered.com/ISteamDirectory/GetCMListForConnect/v1/?cellid=0&cmtype=websockets"
TIMEOUT = 15          # seconds, per server
MAX_SERVERS = 5
MAX_MESSAGE = 64 << 20

PROTO = 0x80000000
MULTI, LOGON_RESPONSE, LOGON = 1, 751, 5514
PRODUCT_INFO, PRODUCT_INFO_RESPONSE, HELLO = 8903, 8904, 9805
PROTOCOL_VERSION = 65580
ANONYMOUS_USER = (1 << 56) | (10 << 52)  # public universe, account type AnonUser


# --- protobuf wire format: only what these five messages use ---

def varint(n):
    out = bytearray()
    while n > 0x7F:
        out.append(n & 0x7F | 0x80)
        n >>= 7
    out.append(n)
    return bytes(out)


def field_int(num, value):
    return varint(num << 3) + varint(value)


def field_fixed64(num, value):
    return varint(num << 3 | 1) + struct.pack("<Q", value)


def field_bytes(num, value):
    return varint(num << 3 | 2) + varint(len(value)) + value


def read_varint(buf, pos):
    value = shift = 0
    while True:
        byte = buf[pos]
        pos += 1
        value |= (byte & 0x7F) << shift
        shift += 7
        if byte < 0x80:
            return value, pos


def parse(buf):
    """{field number: [values]}; ints for varint/fixed fields, bytes for the rest."""
    fields, pos = {}, 0
    while pos < len(buf):
        key, pos = read_varint(buf, pos)
        kind = key & 7
        if kind == 0:
            value, pos = read_varint(buf, pos)
        elif kind == 1:
            value, pos = struct.unpack_from("<Q", buf, pos)[0], pos + 8
        elif kind == 2:
            size, pos = read_varint(buf, pos)
            value, pos = buf[pos:pos + size], pos + size
        elif kind == 5:
            value, pos = struct.unpack_from("<I", buf, pos)[0], pos + 4
        else:
            raise ValueError("unexpected protobuf wire type %d" % kind)
        fields.setdefault(key >> 3, []).append(value)
    return fields


# --- Steam messages: u32 type | flag, u32 header size, header, body ---

def pack_message(emsg, body, steamid=0, session=0):
    header = field_fixed64(1, steamid) + field_int(2, session)
    return struct.pack("<II", emsg | PROTO, len(header)) + header + body


def unpack_messages(data):
    """Yield (type, header, body) for one packet, opening the bundles Steam packs replies in."""
    emsg, size = struct.unpack_from("<II", data)
    if not emsg & PROTO:
        return
    header, body = parse(data[8:8 + size]), data[8 + size:]
    if emsg & ~PROTO != MULTI:
        yield emsg & ~PROTO, header, body
        return
    multi = parse(body)
    inner = multi.get(2, [b""])[0]
    if multi.get(1, [0])[0]:
        inner = gzip.decompress(inner)
    pos = 0
    while pos < len(inner):
        size = struct.unpack_from("<I", inner, pos)[0]
        yield from unpack_messages(inner[pos + 4:pos + 4 + size])
        pos += 4 + size


class WebSocket:
    def __init__(self, endpoint):
        host, _, port = endpoint.partition(":")
        raw = socket.create_connection((host, int(port or 443)), timeout=TIMEOUT)
        self.deadline = time.monotonic() + TIMEOUT
        try:
            self.sock = ssl.create_default_context().wrap_socket(raw, server_hostname=host)
        except Exception:
            raw.close()
            raise
        self.buf = b""
        key = base64.b64encode(os.urandom(16)).decode()
        self.sock.sendall(("GET /cmsocket/ HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                           "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n" % (endpoint, key)).encode())
        while b"\r\n\r\n" not in self.buf:
            self._fill()
        head, self.buf = self.buf.split(b"\r\n\r\n", 1)
        if b" 101 " not in head.split(b"\r\n", 1)[0] + b" ":
            raise OSError("no websocket upgrade: %r" % head[:80])

    def close(self):
        self.sock.close()

    def _fill(self):
        left = self.deadline - time.monotonic()
        if left <= 0:
            raise OSError("timed out")
        self.sock.settimeout(left)
        chunk = self.sock.recv(65536)
        if not chunk:
            raise OSError("connection closed")
        self.buf += chunk

    def _take(self, size):
        while len(self.buf) < size:
            self._fill()
        out, self.buf = self.buf[:size], self.buf[size:]
        return out

    def send(self, data, opcode=2):
        mask = os.urandom(4)
        size = len(data)
        if size < 126:
            head = bytes([0x80 | opcode, 0x80 | size])
        else:
            head = bytes([0x80 | opcode, 0x80 | 126]) + struct.pack(">H", size)
        self.sock.sendall(head + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(data)))

    def recv(self):
        message = b""
        while True:
            first, second = self._take(2)
            size = second & 0x7F
            if size == 126:
                size = struct.unpack(">H", self._take(2))[0]
            elif size == 127:
                size = struct.unpack(">Q", self._take(8))[0]
            if size + len(message) > MAX_MESSAGE:
                raise OSError("message too large")
            data, opcode = self._take(size), first & 0x0F
            if opcode == 8:
                raise OSError("closed by the server")
            if opcode == 9:
                self.send(data, 10)
            elif opcode in (0, 2):
                message += data
                if first & 0x80:
                    return message


def wait_for(ws, wanted):
    while True:
        for emsg, header, body in unpack_messages(ws.recv()):
            if emsg == wanted:
                return header, parse(body)


def app_info(endpoint):
    ws = WebSocket(endpoint)
    try:
        ws.send(pack_message(HELLO, field_int(1, PROTOCOL_VERSION)))
        ws.send(pack_message(LOGON, field_int(1, PROTOCOL_VERSION), steamid=ANONYMOUS_USER))
        header, body = wait_for(ws, LOGON_RESPONSE)
        result = body.get(1, [2])[0]
        if result != 1:
            raise OSError("anonymous logon refused (EResult %d)" % result)
        ws.send(pack_message(PRODUCT_INFO, field_bytes(2, field_int(1, APP)),
                             steamid=header[1][0], session=header[2][0]))
        while True:
            _, body = wait_for(ws, PRODUCT_INFO_RESPONSE)
            for app in map(parse, body.get(1, [])):
                if app.get(1) == [APP] and app.get(5):
                    return app[5][0].rstrip(b"\0").decode("utf-8", "replace")
            if not body.get(6, [0])[0]:  # response_pending
                raise OSError("no app info in the answer")
    finally:
        ws.close()


def parse_vdf(text):
    root = {}
    stack, key = [root], None
    for quoted, brace in re.findall(r'"((?:[^"\\]|\\.)*)"|([{}])', text):
        if brace == "{":
            child = {}
            stack[-1][key] = child
            stack.append(child)
            key = None
        elif brace == "}":
            stack.pop()
        elif key is None:
            key = quoted
        else:
            stack[-1][key] = quoted
            key = None
    return root


def public_buildid(text):
    build = parse_vdf(text)["appinfo"]["depots"]["branches"]["public"]["buildid"]
    if not re.fullmatch(r"[0-9]+", build):
        raise ValueError("unexpected buildid %r" % build)
    return build


def servers():
    with urllib.request.urlopen(CM_LIST, timeout=TIMEOUT) as answer:
        found = json.load(answer)["response"]["serverlist"]
    return pick([s for s in found if s.get("type") == "websockets"])


def pick(found):
    """The best server of each data center first, so one that is down does not use up every try."""
    seen, first, rest = set(), [], []
    for server in found:
        (rest if server.get("dc") in seen else first).append(server["endpoint"])
        seen.add(server.get("dc"))
    return (first + rest)[:MAX_SERVERS]


def main():
    try:
        endpoints = servers()
    except (OSError, ValueError, KeyError) as error:
        sys.exit("cs2-buildid: could not list the Steam servers: %s" % error)
    for endpoint in endpoints:
        try:
            print(public_buildid(app_info(endpoint)))
            return
        except (OSError, EOFError, ValueError, KeyError, IndexError, TypeError,
                struct.error, zlib.error) as error:
            print("cs2-buildid: %s: %s" % (endpoint, error or type(error).__name__), file=sys.stderr)
    sys.exit("cs2-buildid: no Steam server gave the buildid")


if __name__ == "__main__":
    main()
