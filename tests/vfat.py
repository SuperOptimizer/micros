"""vfat.py: FAT volumes for the tests. make() lays one out as others might: with clusters of any size, the files' in any order and the first of them anywhere.
Volume reads one, and shares no code with the kernel. After a power cut it may have clusters that are nobody's, and a file more of them than it needs; not
fewer, and none that another has, but for a file that was being renamed, which may be there by both names."""
import os
import struct
import subprocess

SEC = 512


class Bad(Exception):
    pass


def shape(rnd):  # (bits, clusters' size, the volume's in MiB)
    return rnd.choice([(12, 4096, 8), (12, 8192, 8), (12, 2048, 7), (16, 512, 8), (16, 1024, 8), (32, 512, 36)])


def entries(name, attr, cluster, size, n):  # a long name's and the short one's
    short = ("X%d" % n).ljust(8).encode() + b"   "
    total = 0
    for c in short:
        total = ((total << 7 | total >> 1) + c) & 255
    w = name.encode("utf-16-le")
    parts = (len(w) // 2 + 12) // 13
    w = w + b"\0\0" if len(w) % 26 else w
    w = w.ljust(parts * 26, b"\xff")
    out = b""
    for i in reversed(range(parts)):
        p = w[i * 26 : i * 26 + 26]
        out += struct.pack("<B10sBBB12sH4s", i + 1 | (0x40 if i == parts - 1 else 0), p[:10], 15, 0, total, p[10:22], 0, p[22:])
    return out + struct.pack("<11sBBBHHHHHHHI", short, attr, 0, 0, 0, 0x5A21, 0x5A21, cluster >> 16, 0, 0x5A21, cluster & 0xFFFF, size)


def make(path, rnd, form, files):  # files: name -> contents
    bits, csize, mib = form
    total, spc, nfats = (mib << 20) // SEC, csize // SEC, rnd.choice([1, 2])
    reserved, roots = (32 + rnd.randrange(9) if bits == 32 else rnd.randrange(1, 9)), 0 if bits == 32 else 512
    fatsz = 1
    while (n := (total - reserved - nfats * fatsz - roots // 16) // spc) * bits // 8 + 2 * bits // 8 + 1 > fatsz * SEC:
        fatsz += 1
    if not (n < 4085 if bits == 12 else 4085 <= n < 65525 if bits == 16 else n >= 65525):
        raise Bad("%d clusters for a FAT%d" % (n, bits))
    fat, free = [0] * (n + 2), list(range(2, min(n + 2, 2 + (6 << 20) // csize)))
    tidy = bits == 12 and csize < 4096  # (an entry can lie in two sectors there, of which a power cut may leave one: nobody can change a scattered file safely then)
    fat[0], fat[1] = (1 << min(bits, 28)) - 8, (1 << min(bits, 28)) - 1
    data = {}

    def put(b, scattered):
        k = max(1, -(-len(b) // csize))
        if not b:
            return 0
        room = -(-len(b) // 4096) * 4096 // csize if tidy else k
        at = [i for i in range(len(free) - k) if free[i + k - 1] - free[i] == k - 1 and not (tidy and (free[i] - 2) % (4096 // csize))]
        if (scattered and not tidy) or not at:
            mine = [free.pop(rnd.randrange(len(free))) if rnd.random() < 0.1 else free.pop(0) for _ in range(k)]
        else:
            at = rnd.choice(at)
            mine = free[at : at + k]
            del free[at : at + room]
        for i, c in enumerate(mine):
            fat[c] = mine[i + 1] if i + 1 < k else fat[1]
            data[c] = b[i * csize : i * csize + csize]
        return mine[0]

    root = bytearray()
    for i, (name, b) in enumerate(files.items()):
        root += entries(name, 0x20, put(b, rnd.random() < 0.5), len(b), i)
        if rnd.random() < 0.2:
            root += b"\xe5" + bytes(31) * 1
    first = 0
    if bits == 32:
        first = put(bytes(root) + bytes(64), True)
    boot = struct.pack("<3s8sHBHBHHBHHHII", b"\xeb\x58\x90", b"somebody", SEC, spc, reserved, nfats, roots, total if total < 65536 else 0, 0xF8, fatsz if bits != 32 else 0, 63, 255, 0, total if total >= 65536 else 0)
    if bits == 32:
        boot += struct.pack("<IHHIHH12xBBBI11s8s", fatsz, 0, 0, first, 1, 6, 0x80, 0, 0x29, 0x12345678, b"NO NAME    ", b"FAT32   ")
    else:
        boot += struct.pack("<BBBI11s8s", 0x80, 0, 0x29, 0x12345678, b"NO NAME    ", b"FAT%d   " % bits)
    if bits == 32:
        table = struct.pack("<%dI" % len(fat), *fat)
    elif bits == 16:
        table = struct.pack("<%dH" % len(fat), *fat)
    else:
        table = b"".join((a | b << 12).to_bytes(3, "little") for a, b in zip(fat[::2], (fat + [0])[1::2]))
    base = rnd.choice([0, 63 * SEC])  # the whole disk, or a partition where the first one used to begin, in a table of the older kind
    with open(path, "wb") as f:
        f.truncate((mib << 20) + base)
        if base:
            f.write(bytes(446) + struct.pack("<B3xB3xII", 0x80, 12, 63, total) + bytes(48) + b"\x55\xaa")
        f.seek(base)
        boot = boot.ljust(510, b"\0") + b"\x55\xaa"
        info = struct.pack("<I480xIII12xI", 0x41615252, 0x61417272, fat.count(0), 2, 0xAA550000)
        f.write(boot + info + bytes(4 * SEC) + boot + info if bits == 32 else boot)
        for i in range(nfats):
            f.seek(base + (reserved + i * fatsz) * SEC)
            f.write(table)
        f.seek(base + (reserved + nfats * fatsz) * SEC)
        f.write(root)
        start = reserved + nfats * fatsz + roots // 16
        for c, b in data.items():
            f.seek(base + (start + (c - 2) * spc) * SEC)
            f.write(b)


class File:
    def __init__(self, dir, chain, size):
        self.dir, self.chain, self.size, self.attrs = dir, chain, size, {}

    def isdir(self):
        return self.dir


def alone(b):  # the volume without what is before it
    return b if b[0] else b[63 * SEC :]


class Volume:
    def __init__(self, disk):
        disk.seek(0)
        b = self.b = alone(disk.read(1 << 30))
        spc, reserved, nfats, roots = struct.unpack_from("<BHBH", b, 13)
        total = struct.unpack_from("<H", b, 19)[0] or struct.unpack_from("<I", b, 32)[0]
        small = struct.unpack_from("<H", b, 22)[0]
        fatsz = small or struct.unpack_from("<I", b, 36)[0]
        self.csize, self.start = spc * SEC, (reserved + nfats * fatsz) * SEC + roots * 32
        self.n = (total * SEC - self.start) // self.csize
        self.bits = 32 if not small else 12 if self.n < 4085 else 16
        self.fat = b[reserved * SEC : (reserved + fatsz) * SEC]
        self.gen, self.files = 0, {}
        if roots:
            raw = b[(reserved + nfats * fatsz) * SEC :][: roots * 32]
        else:
            raw = self.read(self.chain(struct.unpack_from("<I", b, 44)[0], None))
        self.walk("", raw, 0)

    def next(self, c):
        if self.bits == 32:
            return struct.unpack_from("<I", self.fat, c * 4)[0] & 0x0FFFFFFF
        if self.bits == 16:
            return struct.unpack_from("<H", self.fat, c * 2)[0]
        v = struct.unpack_from("<H", self.fat, c + c // 2)[0]
        return v >> 4 if c & 1 else v & 0xFFF

    def chain(self, c, most):  # most: what is after so many is no matter (None: up to the end)
        out, end = [], (1 << min(self.bits, 28)) - 8
        while most is None or len(out) < most:
            if most is None and c >= end:
                break
            if not 2 <= c < self.n + 2 or len(out) > self.n:
                raise Bad("a chain that leads nowhere: %#x after %d" % (c, len(out)))
            out.append(c)
            c = self.next(c)
        return out

    def read(self, chain):
        return b"".join(self.b[(at := self.start + (c - 2) * self.csize) : at + self.csize] for c in chain)

    def walk(self, path, raw, up):
        long, seen = {}, set()
        for at in range(0, len(raw), 32):
            e = raw[at : at + 32]
            if not e[0]:
                break
            if e[0] == 0xE5:
                long = {}
            elif e[11] == 15:
                if e[0] & 0x40:
                    long = {}
                long[e[0] & 63] = e[1:11] + e[14:26] + e[28:32]
                sum = e[13]
            else:
                total = 0
                for c in e[:11]:
                    total = ((total << 7 | total >> 1) + c) & 255
                if long and sorted(long) == list(range(1, len(long) + 1)) and sum == total:
                    name = b"".join(long[i] for i in sorted(long)).decode("utf-16-le").split("\0")[0]
                else:  # (what has lost its long name to a power cut has the short one still: the same here, in capitals)
                    name = (e[:8].rstrip() + (b"." + e[8:11].rstrip() if e[8] != 32 else b"")).decode("latin-1").lower()
                long = {}
                first, size = struct.unpack_from("<H", e, 26)[0] | (struct.unpack_from("<H", e, 20)[0] << 16 if self.bits == 32 else 0), struct.unpack_from("<I", e, 28)[0]
                if e[11] & 8:
                    continue
                if name in (".", ".."):
                    if first != (up if name == ".." else self.me):
                        raise Bad("%s in %s is %d" % (name, path, first))
                    continue
                if name.lower() in seen:
                    raise Bad("two of the name %s/%s" % (path, name))
                seen.add(name.lower())
                if e[11] & 16:
                    chain = self.chain(first, None)
                    self.files[path + "/" + name] = File(True, chain, 0)
                    self.me = first
                    self.walk(path + "/" + name, self.read(chain), 0 if not path else self.files[path].chain[0])
                    self.me = self.files[path].chain[0] if path else 0
                else:
                    self.files[path + "/" + name] = File(False, self.chain(first, -(-size // self.csize)), size)

    def check(self):
        owner = {}
        for p, f in self.files.items():
            for c in f.chain:
                o = owner.setdefault(c, f)
                if o is not f and o.chain != f.chain:
                    raise Bad("cluster %d has two files, and one is %s" % (c, p))

    def tree(self):
        return self.files.items()

    def data(self, p):
        f = self.files[p]
        return self.read(f.chain)[: f.size]


def fsck(path):  # what Linux's tool says of one that was unmounted, or None if there is no such tool here
    env = dict(os.environ, PATH=os.environ.get("PATH", "") + ":/usr/sbin:/sbin")
    with open(path, "rb") as f, open(path + ".vol", "wb") as g:
        g.write(alone(f.read()))
    try:
        r = subprocess.run(["fsck.fat", "-n", path + ".vol"], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env)
    except FileNotFoundError:
        return None
    finally:
        os.unlink(path + ".vol")
    return "" if not r.returncode else r.stdout.decode(errors="replace")
