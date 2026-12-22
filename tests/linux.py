#!/usr/bin/env python3
"""linux.py SOCKET LOSS: Linux's TCP as the other end of microemu's -net cable, for tests/linux.sh.

SOCKET can be "tap1" instead: the cable then goes to a TAP device of that name, which QEMU has the other end of, and frames keep what is
said before each of them: which checksums are not done yet, and that it is to be cut into segments. The first large frame each way is told of,
and what the guest asks for is looked at, since Linux takes it as it comes when it is for itself: a frame with a wrong request is lost.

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

big = path == "tap1"
HEAD = 10 if big else 0  # what is said before a frame
tap = os.open("/dev/net/tun", os.O_RDWR)
fcntl.ioctl(tap, 0x400454CA, struct.pack("16sH22x", b"tap0", 0x5002 if big else 0x1002))  # TUNSETIFF: TAP, with the header or without
if big:
    fcntl.ioctl(tap, 0x400454D0, 3)  # TUNSETOFFLOAD: checksums, segments of IPv4's TCP
ctl = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
for request, address in ((0x8916, "192.0.2.2"), (0x891C, "255.255.255.0")):  # SIOCSIFADDR, SIOCSIFNETMASK
    fcntl.ioctl(ctl, request, struct.pack("16sHH4s8x", b"tap0", socket.AF_INET, 0, socket.inet_aton(address)) + b"\0" * 8)
fcntl.ioctl(ctl, 0x8914, struct.pack("16sH22x", b"tap0", 0x41))  # SIOCSIFFLAGS: up, running

if big:
    end = os.open("/dev/net/tun", os.O_RDWR)
    fcntl.ioctl(end, 0x400454CA, struct.pack("16sH22x", b"tap1", 0x5002))
    fcntl.ioctl(end, 0x400454CB, 1)  # TUNSETPERSIST: it stays, for QEMU to open
    os.close(end)
    fcntl.ioctl(ctl, 0x8914, struct.pack("16sH22x", b"tap1", 0x41))
    cable = socket.socket(socket.AF_PACKET, socket.SOCK_RAW, socket.htons(3))  # everything that comes out of it
    cable.setsockopt(263, 15, 1)  # PACKET_VNET_HDR
    cable.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUFFORCE if hasattr(socket, "SO_RCVBUFFORCE") else 33, 1 << 24)
    cable.bind(("tap1", 3))
else:
    cable = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
    cable.bind(path + ".peer")
cable.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 1 << 22)


class Way:  # one direction, and what goes wrong on it
    def __init__(self, name, put):
        self.name, self.put, self.held, self.after, self.told = name, put, None, 0, False

    def carry(self, f):
        if len(f) > 2000 and not self.told:
            self.told = True
            print(f"linux: large frames {self.name} the guest", flush=True)
        if loss and len(f) > HEAD + 34 and f[HEAD + 12 : HEAD + 14] == b"\x08\0" and f[HEAD + 23] == 6:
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
        cable.send(f.ljust(70, b"\0")) if big else cable.sendto(f.ljust(60, b"\0"), path)
    except OSError:
        pass  # not there yet, or gone


def asked_well(f):
    """The guest's request (struct virtio_net_hdr): TCP's checksum, begun with the sum of the addresses, the protocol and the length."""
    flags, cut, head, mss, at, off = struct.unpack("<BBHHHH", f[:HEAD])
    ip, tcp = f[HEAD + 14 :], f[HEAD + 34 :]
    if not flags & 1:
        return cut == 0 and len(f) <= HEAD + 1514
    n = struct.unpack(">H", ip[2:4])[0] - 20
    s = sum(struct.unpack(">4H", ip[12:20])) + 6 + n
    while s >> 16:
        s = (s & 0xFFFF) + (s >> 16)
    if (at, off) != (34, 16) or n > len(tcp) or struct.unpack(">H", tcp[16:18])[0] != s:
        return False
    size = 34 + (tcp[12] >> 4) * 4
    return (cut, mss) == (1, 1460) and head >= size if len(f) > HEAD + 1514 else cut == 0  # (Linux puts its own idea into head)


def carry():
    out, back = Way("to", to_guest), Way("from", lambda f: os.write(tap, f))
    while True:
        for fd in select.select([tap, cable], [], [])[0]:
            if fd == tap:
                out.carry(os.read(tap, 1 << 17))
            else:
                f, who = cable.recvfrom(1 << 17)
                if big and who[2] == 4:  # (what we put in ourselves is shown us as well)
                    continue
                if big and not asked_well(f):
                    print("linux: a wrong request:", f[:80].hex(), flush=True)
                    continue
                back.carry(f)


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
