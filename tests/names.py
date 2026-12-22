#!/usr/bin/env python3
"""names.py DIRECTORY: what a network has besides wires, for tests/git.sh: DHCP, DNS, and git over HTTPS.

Beside linux.py, in its network namespace, at 192.0.2.2.
  DHCP   gives the one guest 192.0.2.77 and names itself, twice (a server that does not answer, 192.0.2.3, comes first)
  DNS    git.test, and wrong.test and stranger.test for the same address; of any other name it says that there is none
  HTTPS  on 443 DIRECTORY/git.git by `git http-backend`, to read and to push to, and /hello; its certificate is for git.test and
         by an authority that the guest knows (DIRECTORY/ca.pem). On 444 the same by one that it does not know.
Certificates are made here, new each time. "names: ready" once all of it answers.
"""
import http.server
import os
import socket
import ssl
import struct
import subprocess
import sys
import threading

here = sys.argv[1]
US, GUEST = socket.inet_aton("192.0.2.2"), socket.inet_aton("192.0.2.77")


def dhcp():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_BINDTODEVICE, b"tap0\0")
    s.bind(("", 67))
    while True:
        m = s.recv(2000)
        at, kind = 240, 0
        while at + 1 < len(m) and m[at] != 255:
            if not m[at]:
                at += 1
                continue
            if m[at] == 53:
                kind = m[at + 2]
            at += 2 + m[at + 1]
        if kind in (1, 3):  # an offer for a discover, an acknowledgement for a request
            head = bytes([2, 1, 6, 0]) + m[4:8] + bytes(8) + GUEST + US + bytes(4) + m[28:44] + bytes(192)
            options = bytes([99, 130, 83, 99, 53, 1, 2 if kind == 1 else 5, 54, 4]) + US + b"\x01\x04\xff\xff\xff\0\x33\x04" + struct.pack(">I", 3600)
            options += b"\x06\x08" + socket.inet_aton("192.0.2.3") + US + b"\xff"
            s.sendto(head + options, ("255.255.255.255", 68))


def dns():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("192.0.2.2", 53))
    while True:
        m, who = s.recvfrom(2000)
        at, name = 12, []
        while m[at]:
            name.append(m[at + 1 : at + 1 + m[at]].decode().lower())
            at += 1 + m[at]
        question, (kind,) = m[12 : at + 5], struct.unpack_from(">H", m, at + 1)
        known = ".".join(name) in ("git.test", "wrong.test", "stranger.test")
        answer = b"\xc0\x0c\0\x01\0\x01\0\0\0\x3c\0\x04" + US if known and kind == 1 else b""
        s.sendto(m[:2] + struct.pack(">HHHHH", 0x8180 | (0 if known else 3), 1, bool(answer), 0, 0) + question + answer, who)


class Git(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def body(self):
        if self.headers.get("Transfer-Encoding", "").lower() != "chunked":
            return self.rfile.read(int(self.headers.get("Content-Length") or 0))
        b = b""
        while n := int(self.rfile.readline().split(b";")[0], 16):
            b += self.rfile.read(n)
            self.rfile.readline()
        self.rfile.readline()
        return b

    def answer(self, code, kind, b):
        self.send_response(code)
        self.send_header("Content-Type", kind)
        self.send_header("Content-Length", str(len(b)))
        self.end_headers()
        self.wfile.write(b)

    def do_GET(self):
        body, (path, _, query) = self.body(), self.path.partition("?")
        if path == "/hello":
            return self.answer(200, "text/plain", b"hello over TLS\n")
        env = dict(os.environ, GIT_PROJECT_ROOT=here, GIT_HTTP_EXPORT_ALL="1", PATH_INFO=path, QUERY_STRING=query, REQUEST_METHOD=self.command,
                   CONTENT_TYPE=self.headers.get("Content-Type", ""), CONTENT_LENGTH=str(len(body)), REMOTE_USER="guest", REMOTE_ADDR="192.0.2.77")
        for name, var in (("Content-Encoding", "HTTP_CONTENT_ENCODING"), ("Git-Protocol", "GIT_PROTOCOL")):
            if name in self.headers:
                env[var] = self.headers[name]
        out = subprocess.run(["git", "http-backend"], input=body, stdout=subprocess.PIPE, env=env).stdout
        head, _, out = out.partition(b"\r\n\r\n")
        said = dict(line.split(": ", 1) for line in head.decode().split("\r\n") if ": " in line)
        self.answer(int(said.get("Status", "200").split()[0]), said.get("Content-Type", "text/plain"), out)

    do_POST = do_GET


def openssl(*a):
    subprocess.run(["openssl", *a], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, cwd=here)


def https(port, ca):
    openssl("req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", ca + ".key", "-out", ca + ".pem", "-days", "2", "-subj", "/CN=an authority " + ca,
            "-addext", "basicConstraints=critical,CA:TRUE", "-addext", "keyUsage=critical,keyCertSign")
    with open(os.path.join(here, ca + ".ext"), "w") as f:
        f.write("subjectAltName=DNS:%s\nbasicConstraints=CA:FALSE\n" % ("git.test" if ca == "ca" else "stranger.test"))
    openssl("req", "-new", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256", "-nodes", "-keyout", ca + "-server.key", "-out", ca + ".csr", "-subj", "/CN=server")
    openssl("x509", "-req", "-in", ca + ".csr", "-CA", ca + ".pem", "-CAkey", ca + ".key", "-CAcreateserial", "-days", "2", "-extfile", ca + ".ext", "-out", ca + "-server.pem")
    if port:
        c = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        c.load_cert_chain(os.path.join(here, ca + "-server.pem"), os.path.join(here, ca + "-server.key"))
        s = http.server.ThreadingHTTPServer(("192.0.2.2", port), Git)
        s.socket = c.wrap_socket(s.socket, server_side=True, do_handshake_on_connect=False)
        return s


servers = [https(443, "ca"), https(444, "other")]
for work in (dhcp, dns, *(s.serve_forever for s in servers)):
    threading.Thread(target=work, daemon=True).start()
print("names: ready", flush=True)
threading.Event().wait()
