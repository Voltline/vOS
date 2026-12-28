# FILE: user/share/test-tls/serve.py
# An HTTPS server on 127.0.0.1 for https_test and ws_test: /hello with Content-Length, /chunked in
# chunks, and /ws, a WebSocket that answers each chat.proto Hello with a Reply.
# Usage: python3 serve.py <port> <cert.pem> <key.pem>
import base64
import hashlib
import http.server
import ssl
import struct
import sys


def varint(data, pos):
    v = shift = 0
    while True:
        b = data[pos]
        pos += 1
        v |= (b & 0x7F) << shift
        shift += 7
        if b < 0x80:
            return v, pos


def put_varint(v):
    v &= (1 << 64) - 1
    out = bytearray()
    while v >= 0x80:
        out.append((v & 0x7F) | 0x80)
        v >>= 7
    out.append(v)
    return bytes(out)


def signed(v):
    return v - (1 << 64) if v >= 1 << 63 else v


# A Hello (name 1, seq 2, packed or unpacked nums 3, kind 4) by hand: the guest has no protobuf package
def parse_hello(data):
    name, seq, nums, kind, pos = "", 0, [], 0, 0
    while pos < len(data):
        tag, pos = varint(data, pos)
        field, wire = tag >> 3, tag & 7
        if wire == 0:
            v, pos = varint(data, pos)
            if field == 2:
                seq = signed(v)
            elif field == 3:
                nums.append(signed(v))
            elif field == 4:
                kind = v
        elif wire == 2:
            n, pos = varint(data, pos)
            chunk = data[pos:pos + n]
            pos += n
            if field == 1:
                name = chunk.decode()
            elif field == 3:
                p = 0
                while p < len(chunk):
                    v, p = varint(chunk, p)
                    nums.append(signed(v))
        else:
            raise ValueError("wire type %d" % wire)
    return name, seq, nums, kind


def reply(text, total):
    t = text.encode()
    return b"\x0a" + put_varint(len(t)) + t + b"\x10" + put_varint(total)


def frame(op, payload):
    n = len(payload)
    if n < 126:
        head = struct.pack("!BB", 0x80 | op, n)
    elif n < 65536:
        head = struct.pack("!BBH", 0x80 | op, 126, n)
    else:
        head = struct.pack("!BBQ", 0x80 | op, 127, n)
    return head + payload


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def read_frame(self):
        b0, b1 = self.rfile.read(2)
        n = b1 & 0x7F
        if n == 126:
            n = struct.unpack("!H", self.rfile.read(2))[0]
        elif n == 127:
            n = struct.unpack("!Q", self.rfile.read(8))[0]
        if not b1 & 0x80:
            raise ValueError("an unmasked client frame")
        key = self.rfile.read(4)
        data = bytearray(self.rfile.read(n))
        for i in range(n):
            data[i] ^= key[i & 3]
        return b0 & 0x0F, bytes(data)

    def websocket(self):
        key = self.headers.get("Sec-WebSocket-Key", "")
        accept = base64.b64encode(hashlib.sha1((key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest())
        self.send_response(101)
        self.send_header("Upgrade", "websocket")
        self.send_header("Connection", "Upgrade")
        self.send_header("Sec-WebSocket-Accept", accept.decode())
        self.end_headers()
        self.wfile.flush()
        self.close_connection = True
        # A ping first: the client answers it on its own
        self.wfile.write(frame(9, b"are you there"))
        self.wfile.flush()
        ponged = False
        while True:
            op, data = self.read_frame()
            if op == 10:
                ponged = data == b"are you there"
            elif op == 2:
                name, seq, nums, kind = parse_hello(data)
                text = "hello %s #%d%s" % (name, seq, " (pong)" if ponged else "")
                if kind == 1:
                    text = text.upper()
                self.wfile.write(frame(2, reply(text, seq + sum(nums))))
                self.wfile.flush()
            elif op == 8:
                self.wfile.write(frame(8, data[:2]))
                self.wfile.flush()
                return

    def do_GET(self):
        if self.path == "/ws":
            self.websocket()
            return
        if self.path == "/chunked":
            self.send_response(200)
            self.send_header("Transfer-Encoding", "chunked")
            self.end_headers()
            for part in (b"vOS ", b"speaks ", b"TLS"):
                self.wfile.write(b"%x\r\n%s\r\n" % (len(part), part))
            self.wfile.write(b"0\r\n\r\n")
            return
        body = b"hello over tls"
        self.send_response(200)
        self.send_header("Content-Type", "text/plain")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args):
        pass


server = http.server.ThreadingHTTPServer(("127.0.0.1", int(sys.argv[1])), Handler)
ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
ctx.load_cert_chain(sys.argv[2], sys.argv[3])
server.socket = ctx.wrap_socket(server.socket, server_side=True)
print("serve.py: ready", flush=True)
server.serve_forever()
