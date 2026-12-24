#!/usr/bin/env python3
"""six.py BUILD_DIR: IPv6 on a wire. Micros in QEMU with tests/glibc/six.c as its first program, and here the rest of the network, made
of frames alone (the machine that runs this needs no IPv6): a router that says what the network is called and whom to ask for names, a machine beside
it, 2001:db8:6::2, and two far away, 2001:db8:ffff::1 and ::2, on the way to which nothing longer than 1300 bytes goes.
  7781 (UDP)  sends back what comes, turned round, in pieces that come in any order, one of them twice; and before that a datagram whose pieces contradict each other
  7777 (TCP)  sends back what comes, every byte turned round; any other port refuses
  7778 (UDP)  answers "polo"; 7779: nobody is there; 7780: sends "group" to ff02::1:7 port 5007
Three times: over QEMU's plain wire; over a TAP device, where segments go uncut, with their checksums still to be made, each way (root; left
out if there is none); and with somebody who has the guest's address already, which it must then not use.
Every checksum that comes is looked at, and at the end whether the guest asked before it used an address, and told the switches of its groups."""
import fcntl
import multiprocessing
import os
import random
import select
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time

here = os.path.dirname(os.path.abspath(__file__))
build = os.path.abspath(sys.argv[1])
A = lambda t: socket.inet_pton(socket.AF_INET6, t)
MAC, GUEST = bytes.fromhex("020000000001"), bytes.fromhex("02006d656d75")
ROUTER, NEAR, FAR, FARTHER, ALL = A("fe80::1"), A("2001:db8:6::2"), A("2001:db8:ffff::1"), A("2001:db8:ffff::2"), A("ff02::1")
HOST = bytes([GUEST[0] ^ 2]) + GUEST[1:3] + b"\xff\xfe" + GUEST[3:]
LINK, GLOBAL = A("fe80::")[:8] + HOST, A("2001:db8:6::")[:8] + HOST
NARROW = 1300
FIN, SYN, RST, PSH, ACK = 1, 2, 4, 8, 16


def add(b):
    if len(b) & 1:
        b += b"\0"
    s = sum(struct.unpack(">%dH" % (len(b) // 2), b))
    while s >> 16:
        s = (s & 0xFFFF) + (s >> 16)
    return s


def fold(s):
    while s >> 16:
        s = (s & 0xFFFF) + (s >> 16)
    return s


def pseudo(src, dst, proto, n):
    return add(src + dst + struct.pack(">II", n, proto))


def summed(src, dst, proto, m, at):
    m = m[:at] + b"\0\0" + m[at + 2 :]
    c = ~fold(add(m) + pseudo(src, dst, proto, len(m))) & 0xFFFF
    return m[:at] + struct.pack(">H", c or 0xFFFF) + m[at + 2 :]


class Plain:  # QEMU's -netdev dgram
    big = False

    def __init__(self, d):
        self.s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.s.bind(d + "/us")
        self.them = d + "/them"
        self.s.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 4 << 20)
        self.qemu = ["-netdev", f"dgram,id=net,local.type=unix,local.path={d}/them,remote.type=unix,remote.path={d}/us"]

    def get(self):
        return None, self.s.recv(65536)

    def put(self, f, cut=0):
        try:
            self.s.sendto(f, self.them)
        except (ConnectionRefusedError, FileNotFoundError):
            pass

    def close(self):
        self.s.close()


class Tap:  # a TAP device, looked at from the other side, with what the cards leave to each other in a head before each frame
    big = True

    def __init__(self, d):
        self.name = "six%d" % (os.getpid() % 100000)
        self.tap = os.open("/dev/net/tun", os.O_RDWR)
        fcntl.ioctl(self.tap, 0x400454CA, struct.pack("16sH22x", self.name.encode(), 0x0002 | 0x1000 | 0x4000))  # TAP, NO_PI, VNET_HDR
        self.s = socket.socket(socket.AF_PACKET, socket.SOCK_RAW, socket.htons(3))
        fcntl.ioctl(self.s, 0x8914, struct.pack("16sH22x", self.name.encode(), 0x1 | 0x40 | 0x1000))  # up
        self.s.setsockopt(263, 15, 1)  # PACKET_VNET_HDR
        self.s.setsockopt(socket.SOL_SOCKET, 33, 4 << 20)  # SO_RCVBUFFORCE
        self.s.bind((self.name, 3))
        self.qemu = ["-netdev", f"tap,id=net,fd={self.tap}"]
        self.fds = (self.tap,)

    def get(self):
        b, who = self.s.recvfrom(70000)
        return (None, b"") if who[2] == 4 else (struct.unpack("<BBHHHH", b[:10]), b[10:])

    def put(self, f, cut=0):
        h = bytes(10)
        if cut:  # segments of so much, to be cut by whom they are for, if anybody; the checksum: only of what it covers besides
            h = struct.pack("<BBHHHH", 1, 4, 14 + 40 + 20, cut, 14 + 40, 16)
        self.s.send(h + f)

    def close(self):
        self.s.close()
        os.close(self.tap)


class Stream:
    def __init__(self, net, me, them, mine, theirs, seq, m):
        self.net, self.me, self.them, self.mine, self.theirs = net, me, them, mine, theirs
        self.got = seq + 1 & 0xFFFFFFFF
        self.una = self.start = 1000
        self.out, self.done, self.scale, self.window, self.end = bytearray(), False, 0, 0, False
        self.when = 0
        o = m[20 : (m[12] >> 4) * 4]
        self.mss, i = 536, 0
        while i < len(o) and o[i]:
            if o[i] == 1:
                i += 1
                continue
            if o[i] == 2:
                self.mss = struct.unpack_from(">H", o, i + 2)[0]
            if o[i] == 3:
                self.scale = o[i + 2]
            i += o[i + 1]
        self.size = min(self.mss, NARROW - 60) if me == FAR else self.mss
        self.nxt = 1001
        self.send(self.start, SYN | ACK, b"", b"\x02\x04" + struct.pack(">H", 1440) + b"\x01\x03\x03\x07")

    def send(self, seq, flags, data, options=b"", cut=0):
        m = struct.pack(">HHIIBBHHH", self.mine, self.theirs, seq & 0xFFFFFFFF, self.got, (20 + len(options)) << 2, flags, 0xFFFF, 0, 0) + options + data
        if cut and len(data) > cut:
            m = m[:16] + struct.pack(">H", fold(pseudo(self.me, self.them, 6, len(m)))) + m[18:]
            self.net.ip(self.me, self.them, 6, m, 64, cut)
        else:
            self.net.ip(self.me, self.them, 6, summed(self.me, self.them, 6, m, 16))

    def came(self, m):
        seq, ack, off, flags, window = struct.unpack_from(">IIBBH", m, 4)
        data = m[(off >> 4) * 4 :]
        if flags & RST:
            self.done = True
            return
        if flags & SYN:
            return self.send(self.start, SYN | ACK, b"", b"\x02\x04" + struct.pack(">H", 1440) + b"\x01\x03\x03\x07")
        self.window = window << self.scale
        if 0 < (ack - self.una & 0xFFFFFFFF) <= (self.nxt - self.una):
            n = ack - max(self.una, self.start + 1)
            del self.out[: max(n, 0)]
            self.una, self.when = ack, time.time()
        fresh = seq == self.got
        if fresh:
            self.got = self.got + len(data) & 0xFFFFFFFF
            self.out += bytes(data).translate(TURNED)
            if flags & FIN and not self.end:
                self.got, self.end = self.got + 1 & 0xFFFFFFFF, True
        if data or flags & FIN:
            self.send(self.nxt, ACK, b"")
        if self.end and self.una == self.start + 1 + self.total() + 1:
            self.done = True

    def total(self):
        return self.una - (self.start + 1) + len(self.out) if self.una > self.start else len(self.out)

    def work(self):
        base = max(self.una, self.start + 1)
        if self.una <= self.start:
            return
        if self.nxt > self.una and time.time() - self.when > 0.5:  # nothing for so long: again from there
            self.nxt, self.when = base, time.time()
        for _ in range(64):
            at = self.nxt - base
            most = self.size * (20 if self.net.wire.big else 1)
            n = min(len(self.out) - at, most, self.window - at)
            if n <= 0:
                break
            self.send(self.nxt, ACK | PSH, bytes(self.out[at : at + n]), cut=self.size)
            self.nxt += n
            self.when = self.when if at else time.time()
        if self.end and self.nxt == base + len(self.out):
            self.send(self.nxt, ACK | FIN, b"")
            self.nxt += 1


TURNED = bytes(i ^ 0x5A for i in range(256))


class Net:
    def __init__(self, wire, taken):
        self.wire, self.taken, self.streams, self.seen, self.bad, self.used = wire, taken, {}, set(), [], {}
        self.last, self.parts = 1, {}
        self.uncut = 0

    def ip(self, src, dst, proto, m, hops=64, cut=0):
        mac = b"\x33\x33" + dst[12:] if dst[0] == 0xFF else GUEST
        self.wire.put(mac + MAC + b"\x86\xdd" + struct.pack(">IHBB", 6 << 28, len(m), proto, hops) + src + dst + m, cut)

    def icmp(self, src, dst, m, hops=255):
        self.ip(src, dst, 58, summed(src, dst, 58, m, 2), hops)

    def router(self, to):
        m = struct.pack(">BBHBBHII", 134, 0, 0, 64, 0, 1800, 0, 0) + b"\x01\x01" + MAC
        m += struct.pack(">BBBBIII", 3, 4, 64, 0xC0, 7200, 3600, 0) + A("2001:db8:6::")
        m += struct.pack(">BBHI", 5, 1, 0, 1500) + struct.pack(">BBHI", 25, 3, 0, 1800) + A("2001:db8:6::53")
        self.icmp(ROUTER, to, m)

    def udp(self, src, dst, sport, dport, data):
        self.ip(src, dst, 17, summed(src, dst, 17, struct.pack(">HHHH", sport, dport, 8 + len(data), 0) + data, 6))

    def udp_parts(self, src, dst, sport, dport, data):
        m = summed(src, dst, 17, struct.pack(">HHHH", sport, dport, 8 + len(data), 0) + data, 6)
        size = 1232 if src == FARTHER else 1448
        for ident, bad in ((self.last, True), (self.last + 1, False)):
            parts = [struct.pack(">BBHI", 17, 0, i | (i + size < len(m)), ident) + m[i : i + size] for i in range(0, len(m), size)]
            if bad:  # what comes last says something else about a part of the first, and nothing is to come of it
                parts = parts[:-1] + [struct.pack(">BBHI", 17, 0, 8 | 1, ident) + bytes(16)] + parts[-1:]
            else:
                random.shuffle(parts)
                parts.insert(1, parts[0])
            for p in parts:
                self.ip(src, dst, 44, p)
        self.last += 2

    def came(self, head, f):
        if f[12:14] != b"\x86\xdd" or f[6:12] != GUEST:
            return
        n, proto, hops = struct.unpack_from(">HBB", f, 18)
        src, dst, m, now = f[22:38], f[38:54], f[54 : 54 + n], time.time()
        if len(m) != n:
            return self.bad.append("a frame that is too short")
        routed = 0
        if proto == 0:
            proto, m, routed = m[0], m[8 * m[1] + 8 :], m[2:4] == b"\x05\x02"
        if proto == 44:  # a piece of a datagram
            self.seen.add("pieces")
            if dst == FARTHER and len(m) + 40 > NARROW:
                self.seen.add("narrow for pieces")
                return self.icmp(A("2001:db8:6::1"), src, struct.pack(">BBHI", 2, 0, 0, NARROW) + (f[14:54] + m)[: 1280 - 48])
            proto, at, ident = struct.unpack_from(">BxHI", m)
            w = self.parts.setdefault((src, dst, ident), {})
            w[at & ~7] = m[8:]
            if not at & 1:
                w["all"] = (at & ~7) + len(m) - 8
            if sum(len(d) for k, d in w.items() if k != "all") != w.get("all"):
                return
            del w["all"], self.parts[src, dst, ident]
            m = b"".join(w[k] for k in sorted(w))
        cut = head[3] if head and head[1] else 0
        if head and head[0] & 1:  # its checksum is still to be made
            if (head[4], head[5]) != (54, 16) or fold(pseudo(src, dst, proto, len(m))) != struct.unpack_from(">H", m, 16)[0]:
                self.bad.append("what a checksum covers besides")
            if cut:
                self.uncut += 1
                if head[1] != 4:
                    self.bad.append("how it is to be cut")
        elif fold(add(m) + pseudo(src, dst, proto, len(m))) != 0xFFFF:
            return self.bad.append("a checksum (protocol %d, %d)" % (proto, m[0]))
        if src != bytes(16):
            self.used.setdefault(src, now)
        size = cut + 40 + (m[12] >> 4) * 4 if cut else 40 + len(m)
        if dst == FAR and size > NARROW:  # the router: that is too long for what comes after me
            self.seen.add("narrow")
            return self.icmp(A("2001:db8:6::1"), src, struct.pack(">BBHI", 2, 0, 0, NARROW) + (f[14:54] + m)[: 1280 - 48])
        if proto == 58:
            self.message(src, dst, hops, m, now, routed)
        elif proto == 17:
            sport, dport = struct.unpack_from(">HH", m)
            if dport == 7778:
                self.udp(dst, src, 7778, sport, b"polo")
            elif dport == 7781:
                self.udp_parts(dst, src, 7781, sport, bytes(m[8:]).translate(TURNED))
            elif dport == 7780:
                self.udp(NEAR, A("ff02::1:7"), 7780, 5007, b"group")
                self.icmp(NEAR, src, struct.pack(">BBHHH", 128, 0, 0, 7, 7) + b"are you there", 64)
                self.udp(NEAR, src, 9, 9, b"nobody")
            elif dst[0] != 0xFF:
                self.icmp(dst, src, struct.pack(">BBHI", 1, 4, 0, 0) + f[14:54] + m[:200], 64)
        elif proto == 6:
            sport, dport, seq = struct.unpack_from(">HHI", m)
            key = dst, sport, dport
            if m[13] & SYN and dport == 7777 and key not in self.streams:
                self.streams[key] = Stream(self, dst, src, dport, sport, seq, m)
            elif key in self.streams:
                self.streams[key].came(m)
            elif not m[13] & RST:
                r = struct.pack(">HHIIBBHHH", dport, sport, 0, seq + 1 & 0xFFFFFFFF, 0x50, RST | ACK, 0, 0, 0)
                self.ip(dst, src, 6, summed(dst, src, 6, r, 16))

    def message(self, src, dst, hops, m, now, routed):
        kind = m[0]
        if kind == 133:
            self.seen.add("router asked for")
            if hops != 255 or src != LINK or m[8:16] != b"\x01\x01" + GUEST:
                self.bad.append("how a router is asked for")
            self.router(ALL)
        elif kind == 135:
            whose = m[8:24]
            if hops != 255 or (dst[0] == 0xFF and dst != A("ff02::1:ff00:0")[:13] + whose[13:]):
                self.bad.append("how a neighbour is asked for")
            if src == bytes(16):
                self.used["tried", whose] = now
                if len(m) != 24:
                    self.bad.append("who asks, when nobody is to know")
                if self.taken and whose == GLOBAL:
                    self.icmp(GLOBAL, ALL, struct.pack(">BBHI", 136, 0, 0, 0x20 << 24) + whose + b"\x02\x01" + MAC)
            elif whose in (ROUTER, NEAR):
                self.icmp(whose, src, struct.pack(">BBHI", 136, 0, 0, 0x60 << 24 | (0x80 << 24 if whose == ROUTER else 0)) + whose + b"\x02\x01" + MAC)
        elif kind == 128:
            self.icmp(dst, src, b"\x81" + m[1:], 64)
        elif kind == 129 and m[8:] == b"are you there":
            self.seen.add("answers")
        elif kind == 1 and m[1] == 4 and m[8 + 48 :] == b"":
            self.seen.add("refuses")
        elif kind == 143:
            if not routed or hops != 1 or dst != A("ff02::16"):
                self.bad.append("how groups are told")
            for i in range(struct.unpack_from(">H", m, 6)[0]):
                self.seen.add(("in" if m[8 + 20 * i] == 4 else "out", m[12 + 20 * i : 28 + 20 * i]))

    def run(self, qemu, until, limit):
        end = time.time() + limit
        while qemu.poll() is None and time.time() < end and not until():
            for _ in range(200):
                if not select.select([self.wire.s], [], [], 0 if _ else 0.01)[0]:
                    break
                head, f = self.wire.get()
                if len(f) >= 54:
                    self.came(head, f)
            for s in self.streams.values():
                if not s.done:
                    s.work()


def boot(name, kind, taken, words):
    d = tempfile.mkdtemp(prefix="six")
    log = f"{build}/six-{name}.log"
    wire = kind(d)
    try:
        subprocess.run([sys.executable, here + "/../tools/mfs.py", "image", d + "/vol.img", "64"], check=True, stdout=subprocess.DEVNULL)
        with open(log, "wb") as out:
            q = subprocess.Popen(["sh", here + "/../tools/qemu.sh", build + "/esp", d, d + "/vol.img", "-fw_cfg", f"name=opt/micros/cmdline,string={words} "] + wire.qemu +
                                 ["-device", "virtio-net-pci,netdev=net,romfile=,mac=" + GUEST.hex(":")], stdin=subprocess.DEVNULL, stdout=out, stderr=out, pass_fds=getattr(wire, "fds", ()))  # fmt: skip
            net = Net(wire, taken)
            text = lambda: open(log, "rb").read()
            net.run(q, lambda: taken and b"another machine has the address 2001:db8:6::" in text(), 100)
            if taken:
                net.run(q, lambda: False, 2)
            q.poll() is None and q.terminate()
            q.wait()
    finally:
        wire.close()
        shutil.rmtree(d)
    said, bad = text().decode(errors="replace"), sorted(set(net.bad))
    if taken:
        if "another machine has the address" not in said:
            bad.append("it did not see that its address is taken")
        if GLOBAL in net.used:
            bad.append("it used the address of another")
    else:
        for w in ("six: wire ok", "six: ok"):
            if w not in said:
                bad.append(f"no '{w}'")
        for w in ("narrow", "pieces", "narrow for pieces", "router asked for", "answers", "refuses", ("in", A("ff02::1:7")), ("out", A("ff02::1:7")), ("in", A("ff02::1:ff00:0")[:13] + HOST[5:])):
            if w not in net.seen:
                bad.append(f"it was not seen: {w}")
        for a in (LINK, GLOBAL):
            if net.used.get(a, 0) - net.used.get(("tried", a), 1e18) < 0.9:
                bad.append("an address was used before it had been tried for a second")
        if wire.big and not net.uncut:
            bad.append("nothing was left to be cut")
    print(f"{name}: {'FAIL: ' + '; '.join(bad) + f' (the log: {log})' if bad else 'ok'}", flush=True)
    return not bad


runs = [("wire", Plain, False, "init=/bin/six exit"), ("taken", Plain, True, "")]
if os.access("/dev/net/tun", os.W_OK) and os.geteuid() == 0:
    runs.append(("tap", Tap, False, "init=/bin/six exit"))
else:
    print("tap: left out (root, /dev/net/tun)")
with multiprocessing.Pool(len(runs)) as pool:
    ok = all(pool.starmap(boot, runs, 1))
print("PASS" if ok else "FAIL")
sys.exit(not ok)
