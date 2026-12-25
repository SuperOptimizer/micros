"""exfat.py: as vfat.py, for exFAT. The files are in one piece, or in several and in any order; some of the map, the capital letters and the root lie in between.
A name whose entries are in two sectors may have one of them as it was before a power cut: then the sum over them is wrong, and nothing else."""
import os
import struct
import subprocess

from vfat import SEC, Bad, File, alone


def shape(rnd):  # (sectors' size, clusters' size, the volume's in MiB)
    return rnd.choice([(512, 512, 8), (512, 2048, 12), (512, 4096, 16), (512, 4096, 40), (512, 32768, 64), (512, 131072, 64)])


UP = [ord(u) if len(u := chr(c).upper()) == 1 and ord(u) < 65536 and not 0xD800 <= c < 0xE000 else c for c in range(65536)]


def roll(data, bits, skip=()):  # the sums that all of it has
    s, mask = 0, (1 << bits) - 1
    for i, b in enumerate(data):
        if i not in skip:
            s = ((s << (bits - 1) | s >> 1) + b) & mask
    return s


def entries(name, attr, cluster, size, solid):
    w = [c for c, in struct.iter_unpack("<H", name.encode("utf-16-le"))]
    parts = (len(w) + 14) // 15
    now = 0x5A215A21
    out = struct.pack("<BBHHHIIIBBBBB7x", 0x85, 1 + parts, 0, attr, 0, now, now, now, 0, 0, 0x80, 0x80, 0x80)
    out += struct.pack("<BBBBHHQIIQ", 0xC0, 3 if solid else 1, 0, len(w), roll(struct.pack("<%dH" % len(w), *(UP[c] for c in w)), 16), 0, size, 0, cluster, size)
    for i in range(parts):
        out += struct.pack("<BB15H", 0xC1, 0, *(w[i * 15 : i * 15 + 15] + [0] * 15)[:15])
    return out[:2] + struct.pack("<H", roll(out, 16, (2, 3))) + out[4:]


def make(path, rnd, form, files):  # files: name -> contents
    ssize, csize, mib = form
    total, spc = (mib << 20) // SEC, csize // SEC
    fat0, n = rnd.choice([24, 32, 128]), 0
    fatsz = (total // spc + 2) * 4 // SEC + 1
    heap = -(-(fat0 + fatsz) // 8) * 8 + rnd.choice([0, 1, 8])
    n = (total - heap) // spc
    fat, bits, data = [0] * (n + 2), bytearray((n + 7) // 8), {}
    fat[0], fat[1] = 0xFFFFFFF8, 0xFFFFFFFF
    free = list(range(2, min(n + 2, 2 + (8 << 20) // csize)))

    def put(b, how):  # how: solid (and not in the table), whole, scattered
        k = -(-len(b) // csize)
        if not k:
            return 0
        at = [i for i in range(len(free) - k) if free[i + k - 1] - free[i] == k - 1]
        if how == "scattered" or not at:
            how, mine = "scattered", [free.pop(rnd.randrange(len(free))) if rnd.random() < 0.1 else free.pop(0) for _ in range(k)]
        else:
            at = rnd.choice(at)
            mine = free[at : at + k]
            del free[at : at + k]
        for i, c in enumerate(mine):
            if how != "solid":
                fat[c] = mine[i + 1] if i + 1 < k else 0xFFFFFFFF
            bits[(c - 2) // 8] |= 1 << (c - 2) % 8
            data[c] = b[i * csize : i * csize + csize]
        put.solid = how == "solid"
        return mine[0]

    table = b""  # as Windows has it: 0xffff and a number are so many that are their own
    c = 0
    while c < 65536:
        k = c
        while k < 65536 and UP[k] == k:
            k += 1
        table += struct.pack("<HH", 0xFFFF, k - c) if k > c + 1 else struct.pack("<H", UP[c])
        c = k if k > c + 1 else c + 1
    upper = put(table, "whole")
    where = put(bytes(len(bits)), "whole")
    root = struct.pack("<BB11H8x", 0x83, 4, *(b"test" + bytes(7)))
    root += struct.pack("<BB18xIQ", 0x81, 0, where, len(bits)) + struct.pack("<B3xI12xIQ", 0x82, roll(table, 32), upper, len(table))
    for name, b in files.items():
        first = put(b, rnd.choice(["solid", "whole", "scattered"]))
        root += entries(name, 0x20, first, len(b), bool(b) and put.solid)
        if rnd.random() < 0.2:
            root += b"\x05" + bytes(31)
    top = put(bytes(root) + bytes(64), "scattered")
    for i, c in enumerate(chain_of(fat, where)):
        data[c] = bytes(bits[i * csize : i * csize + csize])
    for c in set(range(2, n + 2)) - set(data):  # what is free, and what is in one piece, may say anything in the table
        if rnd.random() < 0.1:
            fat[c] = rnd.randrange(n)
    boot = struct.pack("<3s8s53xQQIIIIIIHHBBBBB", b"\xeb\x76\x90", b"EXFAT   ", 0, total, fat0, fatsz, heap, n, top, 0x12345678, 0x100, 0, ssize.bit_length() - 1, spc.bit_length() - 1, 1, 0x80, 0xFF)
    head = boot.ljust(510, b"\0") + b"\x55\xaa" + (bytes(508) + b"\0\0\x55\xaa") * 8 + bytes(1024)
    head += struct.pack("<I", roll(head, 32, (106, 107, 112))) * 128
    base = rnd.choice([0, 63 * SEC])
    with open(path, "wb") as f:
        f.truncate((mib << 20) + base)
        if base:
            f.write(bytes(446) + struct.pack("<B3xB3xII", 0x80, 7, 63, total) + bytes(48) + b"\x55\xaa")
        f.seek(base)
        f.write(head + head)
        f.seek(base + fat0 * SEC)
        f.write(struct.pack("<%dI" % len(fat), *fat))
        for c, b in data.items():
            f.seek(base + (heap + (c - 2) * spc) * SEC)
            f.write(b)


def chain_of(fat, c):
    while c < 0xFFFFFFF8:
        yield c
        c = fat[c]


class Volume:
    def __init__(self, disk):
        disk.seek(0)
        b = self.b = alone(disk.read(1 << 30))
        fat0, fatsz, heap, self.n, top = struct.unpack_from("<IIIII", b, 80)
        self.csize, self.start = SEC << b[109], heap * SEC
        self.fat = b[fat0 * SEC : (fat0 + fatsz) * SEC]
        self.gen, self.files, self.own = 0, {}, {}
        raw = self.read(self.chain(top, None))
        self.own["the root"] = self.chain(top, None)
        for at in range(0, len(raw), 32):
            if raw[at] in (0x81, 0x82):
                first, size = struct.unpack_from("<IQ", raw, at + 20)
                self.own["%#x" % raw[at]] = c = self.chain(first, -(-size // self.csize))
                if raw[at] == 0x81:
                    self.map = self.read(c)
        self.walk("", raw)

    def chain(self, c, most):
        out = []
        while (most is None or len(out) < most) and not (most is None and c >= 0xFFFFFFF8):
            if not 2 <= c < self.n + 2 or len(out) > self.n:
                raise Bad("a chain that leads nowhere: %#x after %d" % (c, len(out)))
            out.append(c)
            c = struct.unpack_from("<I", self.fat, c * 4)[0]
        return out

    def read(self, chain):
        return b"".join(self.b[(at := self.start + (c - 2) * self.csize) : at + self.csize] for c in chain)

    def walk(self, path, raw):
        seen, at = set(), 0
        while at < len(raw) and raw[at]:
            e, at = raw[at : at + 32 * 19], at + 32
            if e[0] != 0x85:
                continue
            size = 32 * (1 + e[1])
            w, parts = e[35] if len(e) > 35 else 0, 2 + (e[35] + 14) // 15 if len(e) > 35 else 99
            if not 3 <= 1 + e[1] <= 19 or len(e) < size or e[32] != 0xC0 or not w or parts > 1 + e[1] or any(e[32 * i] != 0xC1 for i in range(2, parts)):
                continue  # (it was being made, or taken away)
            at += size - 32
            e = e[:size]
            if roll(e, 16, (2, 3)) != struct.unpack_from("<H", e, 2)[0] and (at - size) // SEC == (at - 1) // SEC:
                raise Bad("a wrong sum for something in %s" % path)
            name = b"".join(e[32 * i + 2 : 32 * i + 32] for i in range(2, parts))[: 2 * w].decode("utf-16-le")
            if name.lower() in seen:
                raise Bad("two of the name %s/%s" % (path, name))
            seen.add(name.lower())
            valid, first, length = struct.unpack_from("<Q4xIQ", e, 40)
            k = -(-length // self.csize)
            chain = list(range(first, first + k)) if e[33] & 2 and k else self.chain(first, k)
            isdir = bool(struct.unpack_from("<H", e, 4)[0] & 16)
            if valid != length:
                raise Bad("%s/%s has %d bytes of %d" % (path, name, valid, length))
            self.files[path + "/" + name] = File(isdir, chain, 0 if isdir else length)
            if isdir:
                self.walk(path + "/" + name, self.read(chain))

    def check(self):
        owner = {}
        for p, chain in [*((k, v) for k, v in self.own.items()), *((p, f.chain) for p, f in self.files.items())]:
            for c in chain:
                o = owner.setdefault(c, chain)
                if o != chain:
                    raise Bad("cluster %d has two files, and one is %s" % (c, p))
                if not self.map[(c - 2) // 8] >> (c - 2) % 8 & 1:
                    raise Bad("cluster %d is free, says the map, and %s has it" % (c, p))

    def tree(self):
        return self.files.items()

    def data(self, p):
        f = self.files[p]
        return self.read(f.chain)[: f.size]


def fsck(path):
    env = dict(os.environ, PATH=os.environ.get("PATH", "") + ":/usr/sbin:/sbin")
    with open(path, "rb") as f, open(path + ".vol", "wb") as g:
        g.write(alone(f.read()))
    try:
        r = subprocess.run(["fsck.exfat", "-n", path + ".vol"], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env)
    except FileNotFoundError:
        return None
    finally:
        os.unlink(path + ".vol")
    return "" if not r.returncode else r.stdout.decode(errors="replace")
