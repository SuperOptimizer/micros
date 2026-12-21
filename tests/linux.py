#!/usr/bin/env python3
"""linux.py SOCKET LOSS: Linux's TCP as the other end of microemu's -net cable, for tests/linux.sh.

Run in a network namespace of its own. It makes a TAP device there, 192.0.2.2 on the guest's network, and carries frames
between that and the cable. With LOSS n, of the TCP frames in each direction one in n is lost and one in n is held back
until a few later ones have gone. What tests/glibc/peer.c asks for is answered through ordinary sockets, so the TCP the
guest meets is this machine's kernel's. It runs until it is killed.
  7001  everything back with every byte changed, as it comes
  7002  nothing read for three seconds; then all of it, and how much it was
  7003  four megabytes of the pattern
  7004  twenty connections to the guest's port 5000 at once, 100000 bytes there and back on each; then how many went well
"""
import fcntl
import os
import random
import select
import socket
import struct
import sys
import threading
import time

path, loss = sys.argv[1], int(sys.argv[2])
rng = random.Random(1)

tap = os.open("/dev/net/tun", os.O_RDWR)
fcntl.ioctl(tap, 0x400454CA, struct.pack("16sH22x", b"tap0", 0x1002))  # TUNSETIFF: TAP, no header
ctl = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
for request, address in ((0x8916, "192.0.2.2"), (0x891C, "255.255.255.0")):  # SIOCSIFADDR, SIOCSIFNETMASK
    fcntl.ioctl(ctl, request, struct.pack("16sHH4s8x", b"tap0", socket.AF_INET, 0, socket.inet_aton(address)) + b"\0" * 8)
fcntl.ioctl(ctl, 0x8914, struct.pack("16sH22x", b"tap0", 0x41))  # SIOCSIFFLAGS: up, running

cable = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
cable.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 1 << 22)
cable.bind(path + ".peer")


class Way:  # one direction, and what goes wrong on it
    def __init__(self, put):
        self.put, self.held, self.after = put, None, 0

    def carry(self, f):
        if loss and len(f) > 34 and f[12:14] == b"\x08\0" and f[23] == 6:
            luck = rng.randrange(loss)
            if luck == 0:
                return
            if luck == 1 and self.held is None:
                self.held, self.after = f, rng.randrange(1, 12)
                return
        self.put(f)
        if self.held is not None:
            self.after -= 1
            if self.after <= 0:
                f, self.held = self.held, None
                self.put(f)


def to_guest(f):
    try:
        cable.sendto(f.ljust(60, b"\0"), path)
    except OSError:
        pass  # not there yet, or gone


def carry():
    out, back = Way(to_guest), Way(lambda f: os.write(tap, f))
    while True:
        for fd in select.select([tap, cable], [], [])[0]:
            if fd == tap:
                out.carry(os.read(tap, 65536))
            else:
                back.carry(cable.recv(65536))


PATTERN = bytes((i * 31 + (i >> 9) + 7) & 255 for i in range(4 << 20))
CHANGE = bytes(b ^ 0x5A for b in range(256))


def changed(c):
    while d := c.recv(65536):
        c.sendall(d.translate(CHANGE))


def slow(c):
    time.sleep(3)
    got = bytearray()
    while d := c.recv(65536):
        got += d
    c.sendall(struct.pack("<I", len(got) if got == PATTERN else 0))


def much(c):
    c.sendall(PATTERN)


def calls(c):
    good = []

    def call(k):
        s = socket.create_connection(("192.0.2.15", 5000))
        data = PATTERN[k : k + 100000]
        w = threading.Thread(target=lambda: (s.sendall(data), s.shutdown(socket.SHUT_WR)))
        w.start()
        got = bytearray()
        while d := s.recv(65536):
            got += d
        w.join()
        if got == data:
            good.append(k)

    ts = [threading.Thread(target=call, args=(k,)) for k in range(20)]
    for t in ts:
        t.start()
    for t in ts:
        t.join()
    c.sendall(struct.pack("<I", len(good)))


def serve(port, what):
    ls = socket.create_server(("192.0.2.2", port))

    def one(c):
        with c:
            what(c)

    while True:
        threading.Thread(target=one, args=(ls.accept()[0],), daemon=True).start()


for port, what in ((7001, changed), (7002, slow), (7003, much), (7004, calls)):
    threading.Thread(target=serve, args=(port, what), daemon=True).start()
print("linux: ready", flush=True)
carry()
