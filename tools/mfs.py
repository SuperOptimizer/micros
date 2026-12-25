#!/usr/bin/env python3
"""mfs.py: micros's file system (include/mfs.h) from Linux. DISK is a partition, a disk or an image of either; in a disk
with partitions the one that holds a volume is found, or named: DISK@3. Not while micros has it.

  mfs.py mkfs DISK [--label NAME] [--force]    an empty volume on all of it; --force: whatever is there now
  mfs.py image FILE MIB [--label NAME]         a new disk image: a partition table and a volume in partition 1
  mfs.py ls DISK [PATH]                        everything under PATH
  mfs.py put DISK SOURCE... PATH [--owners]    files and directories from here into directory PATH there; --owners: they stay whose they are, with their attributes, and are not root's
  mfs.py get DISK PATH OUT                     a file, or a directory with all that is in it, out of it ("-": to stdout)
  mfs.py attrs DISK PATH                       its attributes: a name and a value in hexadecimal each
  mfs.py check DISK                            reads all of the volume's log and says whether it adds up
"""
import os
import stat
import struct
import sys
import time
import zlib

BLOCK = 4096
MAGIC, CHUNK_MAGIC, MORE, CHUNK_BLOCKS = 0x316C6F7673666D, 0x474F4C4D, 1, 256
INODE, MAP, CUT, TARGET, NAME, UNNAME, ATTR, UNATTR, PUNCH, MARKS = range(1, 11)
SUPER, CHUNK, HEAD = struct.Struct("<QIIQQQQQ16s32s"), struct.Struct("<QQQIIIIQQQ"), struct.Struct("<HHIQ")


class Bad(Exception):
    pass


class File:
    def __init__(self, ino, mode, size=0, mtime=0):
        self.ino, self.mode, self.size, self.mtime = ino, mode, size, mtime
        self.ext, self.target, self.names, self.nlink = [], None, {}, 0  # ext: (at, disk, count), by at
        self.uid = self.gid = self.rdev = 0
        self.attrs, self.marks = {}, 0

    def isdir(self):
        return stat.S_ISDIR(self.mode)


def rec(kind, arg, ino, body):
    body = body.ljust((len(body) + 7) & ~7, b"\0")
    return HEAD.pack(kind, 16 + len(body), arg, ino) + body


def attrs_of(path):
    try:
        return {os.fsencode(k): os.getxattr(path, k, follow_symlinks=False) for k in os.listxattr(path, follow_symlinks=False)}
    except OSError:  # a file system that has none
        return {}


class Volume:
    """f: a file to read and write; the volume starts `off` bytes into it."""

    def __init__(self, f, off=0):
        self.f, self.off = f, off
        best, self.slot = None, 0
        for i in (0, 1):
            b = self.read(i, 1)
            v = SUPER.unpack_from(b)
            if len(b) == BLOCK and v[0] == MAGIC and zlib.crc32(b[:12] + b"\0\0\0\0" + b[16:]) == v[2] and (best is None or v[3] > best[3]):
                best, self.slot = v, i
        if best is None:
            raise Bad("no volume here")
        _, version, _, self.gen, self.nblocks, self.log_id, start, blocks, self.uuid, label = best
        if version != 1:
            raise Bad("version %d, not known here" % version)
        self.label = label.split(b"\0")[0].decode()
        self.replay(start, blocks)

    def read(self, at, n):
        self.f.seek(self.off + at * BLOCK)
        return self.f.read(n * BLOCK)

    def write(self, at, data):
        self.f.seek(self.off + at * BLOCK)
        self.f.write(data)

    def sync(self):
        self.f.flush()
        if hasattr(self.f, "fileno"):
            os.fsync(self.f.fileno())

    def replay(self, at, left):
        self.files, self.changes, seq, prev, acc = {}, 0, 0, 0, b""
        runs, self.runs, self.log_blocks = [(at, left)], [], 0
        while True:
            if at < 2 or left < 1 or at + left > self.nblocks:
                raise Bad("a log past the end")
            b = self.read(at, 1)
            magic_crc, ident, s, n, flags, p, _, nxt, nxt_blocks, _ = CHUNK.unpack_from(b)
            nb = (64 + n + BLOCK - 1) // BLOCK
            if magic_crc & 0xFFFFFFFF != CHUNK_MAGIC or (ident, s, p) != (self.log_id, seq, prev) or not n or n > CHUNK_BLOCKS * BLOCK - 64 or nb > left:
                break
            if nb > 1:
                b += self.read(at + 1, nb - 1)
            crc = magic_crc >> 32
            if zlib.crc32(b[:4] + b"\0\0\0\0" + b[8 : 64 + n]) != crc:
                break
            acc += b[64 : 64 + n]
            seq, prev, at, left, self.log_blocks = seq + 1, crc, at + nb, left - nb, self.log_blocks + nb
            if nxt:
                at, left = nxt, nxt_blocks
                runs.append((at, left))
            elif not left:
                raise Bad("a log that does not say where it goes on")
            if not flags & MORE:
                self.apply(acc)
                acc, self.runs = b"", list(runs)
                self.changes += 1
        if not self.runs:
            raise Bad("its log is not there")
        self.damaged = self.goes_on(at, seq)
        root = self.files.get(1)
        if root is None or not root.isdir():
            raise Bad("no root directory")
        root.nlink = 1
        self.files = {i: f for i, f in self.files.items() if f.nlink}

    def goes_on(self, at, seq):  # after what seemed the log's end: then a block of it has gone bad
        b, last = self.read(at, min(self.nblocks - at, 512)), None
        for i in range(0, len(b), BLOCK):
            magic_crc, ident, s, n, flags, p, *_ = CHUNK.unpack_from(b, i)
            if magic_crc & 0xFFFFFFFF != CHUNK_MAGIC or ident != self.log_id or s < seq or zlib.crc32(b[i : i + 4] + b"\0\0\0\0" + b[i + 8 : i + 64 + n]) != magic_crc >> 32:
                continue
            if last and last[0] + 1 == s and last[1] == p and not last[2] & MORE:
                return True
            last = s, magic_crc >> 32, flags
        return False

    def apply(self, b):
        at = 0
        while at < len(b):
            kind, size, arg, ino = HEAD.unpack_from(b, at)
            if size < 16 or size % 8 or at + size > len(b):
                raise Bad("a record of no size")
            d, f = b[at + 16 : at + size], self.files.get(ino)
            at += size
            if kind == INODE:
                size, mtime = struct.unpack_from("<QQ", d)
                owner = struct.unpack_from("<II", d, 16) if len(d) >= 24 else (0, 0)
                if f is None:
                    f = self.files[ino] = File(ino, arg)
                if stat.S_IFMT(f.mode) != stat.S_IFMT(arg):
                    raise Bad("file %d turned into something else" % ino)
                f.mode, f.size, f.mtime = arg, size if stat.S_ISREG(arg) else f.size, mtime
                (f.uid, f.gid), f.rdev = owner, size if stat.S_ISCHR(arg) or stat.S_ISBLK(arg) else 0
            elif kind == MAP:
                a, disk, n = struct.unpack_from("<QQQ", d)
                if disk < 2 or not n or disk + n > self.nblocks:
                    raise Bad("blocks past the end")
                if f is None:
                    continue
                i = len(f.ext)
                while i and f.ext[i - 1][0] > a:
                    i -= 1
                if (i and f.ext[i - 1][0] + f.ext[i - 1][2] > a) or (i < len(f.ext) and f.ext[i][0] < a + n):
                    raise Bad("a part of file %d in two places" % ino)
                f.ext.insert(i, (a, disk, n))
            elif kind == CUT:
                a, = struct.unpack_from("<Q", d)
                if f is not None:
                    f.ext = [(x, y, min(n, a - x)) for x, y, n in f.ext if x < a]
            elif kind == PUNCH:
                a, n = struct.unpack_from("<QQ", d)
                if f is not None:
                    f.ext = [e for x, y, m in f.ext for e in ((x, y, min(m, a - x)), (max(x, a + n), y + max(a + n - x, 0), min(m, x + m - a - n))) if e[2] > 0]
            elif kind == TARGET:
                if f is not None:
                    f.target, f.size = d[:arg], arg
            elif kind == NAME:
                to, name = self.files.get(struct.unpack_from("<Q", d)[0]), d[8 : 8 + arg]
                if f is None or to is None or not f.isdir() or not name or len(name) != arg or name in f.names:
                    raise Bad("a name for nothing: %r" % name)
                f.names[name] = to
                to.nlink += 1
            elif kind == UNNAME:
                if f is None or d[:arg] not in f.names:
                    raise Bad("a name gone that never was: %r" % d[:arg])
                f.names.pop(d[:arg]).nlink -= 1
            elif kind == ATTR:
                n, = struct.unpack_from("<Q", d)
                if not 0 < arg < 256 or 8 + arg + n > len(d):
                    raise Bad("a short record")
                if f is not None:
                    f.attrs[d[8 : 8 + arg]] = d[8 + arg : 8 + arg + n]
            elif kind == MARKS:
                if f is not None:
                    f.marks = arg
            elif kind == UNATTR:
                if f is not None:
                    f.attrs.pop(d[:arg], None)
            else:
                raise Bad("a record of kind %d" % kind)

    # ---- what is there ----

    def used(self):  # every run of blocks that is somebody's, in order
        r = [(0, 2)] + self.runs + [(d, n) for f in self.files.values() for _, d, n in f.ext]
        r.sort()
        for (a, n), (b, _) in zip(r, r[1:]):
            if a + n > b:
                raise Bad("block %d belongs to two" % b)
        return r

    def check(self):
        if self.damaged:
            raise Bad("a block in the middle of its log has gone bad: ls and get show what was there before it")
        seen, todo = set(), [self.files[1]]
        while todo:
            d = todo.pop()
            if d.ino in seen:
                raise Bad("directory %d is in two places" % d.ino)
            seen.add(d.ino)
            for f in d.names.values():
                if f.isdir():
                    todo.append(f)
                else:
                    seen.add(f.ino)
        if seen != set(self.files):
            raise Bad("files that cannot be reached: %s" % sorted(set(self.files) - seen)[:5])
        for f in self.files.values():
            if f.ext and f.ext[-1][0] + f.ext[-1][2] > (f.size + BLOCK - 1) // BLOCK:
                raise Bad("file %d has blocks past its end" % f.ino)
        return self.nblocks - sum(n for _, n in self.used())

    def find(self, path):
        f = self.files[1]
        for p in path.encode().split(b"/"):
            if p:
                f = f.names.get(p) if f.isdir() else None
                if f is None:
                    raise Bad("%s: not there" % path)
        return f

    def contents(self, f):  # in pieces
        at, end = 0, (f.size + BLOCK - 1) // BLOCK
        for a, d, n in [*f.ext, (end, 0, 0)]:
            for kind, start, count in ((0, 0, a - at), (1, d, n)):
                for i in range(0, count, 1024):
                    k = min(1024, count - i)
                    b = self.read(start + i, k) if kind else bytes(k * BLOCK)
                    yield b[: max(f.size - at * BLOCK, 0)]
                    at += k

    def data(self, path):
        return b"".join(self.contents(self.find(path)))

    def tree(self, f=None, path=""):
        f = f or self.files[1]
        for name in sorted(f.names):
            c = f.names[name]
            p = path + "/" + name.decode(errors="surrogateescape")
            yield p, c
            if c.isdir():
                yield from self.tree(c, p)

    # ---- and what is put there ----

    def writing(self):
        self.gaps, at = [], 0
        for a, n in self.used() + [(self.nblocks, 0)]:
            if a > at:
                self.gaps.append([at, a - at])
            at = a + n

    def alloc(self, want):  # some of it, in one run
        g = next((g for g in self.gaps if g[1] >= want), None) or max(self.gaps, key=lambda g: g[1], default=None)
        if g is None:
            raise Bad("the volume is full")
        at, n = g[0], min(want, g[1])
        g[0], g[1] = g[0] + n, g[1] - n
        if not g[1]:
            self.gaps.remove(g)
        return at, n

    def add(self, d, name, mode, mtime):
        f = File(max(self.files) + 1, mode, 0, mtime)
        self.files[f.ino] = d.names[name] = f
        f.nlink = 1
        return f

    def put(self, d, source, name, owners=False):
        st, name = os.lstat(source), os.fsencode(name)
        old = d.names.get(name)
        if stat.S_ISDIR(st.st_mode):
            f = old or self.add(d, name, stat.S_IFDIR | stat.S_IMODE(st.st_mode), st.st_mtime_ns)
            if not f.isdir():
                raise Bad("%s: a file is in the way" % source)
            if owners and not old:
                f.uid, f.gid, f.attrs = st.st_uid, st.st_gid, attrs_of(source)
            for n in sorted(os.listdir(source)):
                self.put(f, os.path.join(source, n), n, owners)
            return
        if old:
            raise Bad("%s: there already" % source)
        if stat.S_ISLNK(st.st_mode):
            f = self.add(d, name, stat.S_IFLNK | 0o777, st.st_mtime_ns)
            f.target = os.fsencode(os.readlink(source))
            f.size = len(f.target)
        elif stat.S_ISREG(st.st_mode):
            f = self.add(d, name, stat.S_IFREG | stat.S_IMODE(st.st_mode), st.st_mtime_ns)
            left, at = (st.st_size + BLOCK - 1) // BLOCK, 0
            with open(source, "rb") as src:
                while left:
                    disk, n = self.alloc(left)
                    for i in range(0, n, 1024):
                        k = min(1024, n - i)
                        self.write(disk + i, src.read(k * BLOCK).ljust(k * BLOCK, b"\0"))
                    f.ext.append((at, disk, n))
                    at, left = at + n, left - n
            f.size = st.st_size
        else:
            print("mfs: %s: neither a file, a directory nor a link: left out" % source, file=sys.stderr)
            return
        if owners:
            f.uid, f.gid, f.attrs = st.st_uid, st.st_gid, attrs_of(source)

    def describe(self):
        out = []
        for f in self.files.values():
            owner = struct.pack("<II", f.uid, f.gid) if f.uid or f.gid else b""
            out.append(rec(INODE, f.mode, f.ino, struct.pack("<QQ", f.size if stat.S_ISREG(f.mode) else f.rdev, f.mtime) + owner))
            if f.target is not None:
                out.append(rec(TARGET, len(f.target), f.ino, f.target))
            out += [rec(ATTR, len(k), f.ino, struct.pack("<Q", len(v)) + k + v) for k, v in f.attrs.items()]
            out += [rec(MAP, 0, f.ino, struct.pack("<QQQ", *e)) for e in f.ext]
        out += [rec(NAME, len(n), d.ino, struct.pack("<Q", f.ino) + n) for d in self.files.values() for n, f in d.names.items()]
        return b"".join(out)

    def commit(self):  # all of it as a new log, and then the other super block, which names it
        p = self.describe()
        self.sync()
        want = max(len(p) // (BLOCK * CHUNK_BLOCKS - 64) + len(p) // BLOCK + 2, min(256, max(self.nblocks // 64, 4)))
        at, left = self.alloc(want)
        first, ident, seq, prev = (at, left), int.from_bytes(os.urandom(8), "little"), 0, 0
        while p:
            nb = min((len(p) + 64 + BLOCK - 1) // BLOCK, left, CHUNK_BLOCKS)
            part, p = p[: nb * BLOCK - 64], p[nb * BLOCK - 64 :]
            nxt = self.alloc(want) if nb == left else (0, 0)
            h = CHUNK.pack(CHUNK_MAGIC, ident, seq, len(part), MORE if p else 0, prev, 0, *nxt, 0)
            prev = zlib.crc32(h + part)
            self.write(at, (h[:4] + struct.pack("<I", prev) + h[8:] + part).ljust(nb * BLOCK, b"\0"))
            seq, at, left = seq + 1, *(nxt if nxt[0] else (at + nb, left - nb))
        self.sync()
        self.gen += 1
        for slot in (self.slot ^ 1, self.slot):
            self.write(slot, super_block(self.gen, self.nblocks, ident, first, self.uuid, self.label))
            self.sync()


def super_block(gen, nblocks, ident, run, uuid, label):
    b = SUPER.pack(MAGIC, 1, 0, gen, nblocks, ident, *run, uuid, label.encode()[:31]).ljust(BLOCK, b"\0")
    return b[:12] + struct.pack("<I", zlib.crc32(b)) + b[16:]


def mkfs(f, off, size, label):
    v = Volume.__new__(Volume)
    v.f, v.off, v.nblocks, v.gen, v.uuid, v.label, v.runs, v.slot = f, off, size // BLOCK, 0, os.urandom(16), label, [], 0
    if v.nblocks < 1024:
        raise Bad("too small: 4 MiB at least")
    v.files = {1: File(1, stat.S_IFDIR | 0o755, 0, time.time_ns())}
    v.write(0, bytes(2 * BLOCK))  # so that nothing old counts, nor the copy of a partition table that is a disk's last block
    f.seek(off + size - BLOCK)
    f.write(bytes(BLOCK))
    v.writing()
    v.commit()


def size_of(f):
    f.seek(0, 2)
    return f.tell()


def partitions(f):  # (number, first byte, bytes) by the GPT at the start
    for sec in (512, 4096):
        f.seek(sec)
        h = f.read(92)
        if h[:8] != b"EFI PART":
            continue
        table, n, size = struct.unpack_from("<QII", h, 72)
        f.seek(table * sec)
        t = f.read(n * size)
        out = []
        for i in range(n):
            e = t[i * size : (i + 1) * size]
            if any(e[:16]):
                first, last = struct.unpack_from("<QQ", e, 32)
                out.append((i + 1, first * sec, (last - first + 1) * sec))
        return out
    return []


def place(disk, write=False):  # the file, where in it, how many bytes
    path, _, part = disk.rpartition("@") if "@" in disk else (disk, "", "")
    flags = (os.O_RDWR if write else os.O_RDONLY) | (os.O_EXCL if write and stat.S_ISBLK(os.stat(path).st_mode) else 0)
    f = os.fdopen(os.open(path, flags), "r+b" if write else "rb")  # O_EXCL on a device: refused if anything has it mounted
    parts = partitions(f)
    if part:
        for i, off, n in parts:
            if i == int(part):
                return f, off, n
        raise Bad("no partition %s" % part)
    return f, 0, size_of(f)


def volume(disk, write=False):
    f, off, n = place(disk, write)
    if "@" in disk:
        return Volume(f, off)
    for o in [0] + [p[1] for p in partitions(f)]:
        f.seek(o)
        b = f.read(BLOCK * 2)
        if struct.pack("<Q", MAGIC) in (b[:8], b[BLOCK : BLOCK + 8]):
            v = Volume(f, o)
            if v.damaged:
                print("mfs: %s: a block in the middle of its log has gone bad: this is what was there before it" % disk, file=sys.stderr)
            return v
    raise Bad("%s: no volume there" % disk)


def option(a, name, value=False):
    if name not in a:
        return "" if value else False
    i = a.index(name)
    a.pop(i)
    return a.pop(i) if value else True


def get(v, f, out):
    if f.isdir():
        os.makedirs(out, exist_ok=True)
        for n, c in f.names.items():
            get(v, c, os.path.join(out, os.fsdecode(n)))
    elif f.target is not None:
        os.symlink(f.target, out)
    elif stat.S_ISFIFO(f.mode):
        os.mkfifo(out, stat.S_IMODE(f.mode))
    elif not stat.S_ISREG(f.mode):
        print("mfs: %s: a device or a socket: left out" % out, file=sys.stderr)
    else:
        with sys.stdout.buffer if out == "-" else open(out, "wb") as o:
            for b in v.contents(f):
                o.write(b)
        if out != "-":
            os.chmod(out, stat.S_IMODE(f.mode))
            os.utime(out, ns=(f.mtime, f.mtime))


def main(a):
    label, force, owners = option(a, "--label", True) or "disk", option(a, "--force"), option(a, "--owners")
    if "/" in label or len(label.encode()) > 31:
        raise Bad("a label is a directory's name of at most 31 bytes")
    if len(a) == 2 and a[0] == "mkfs":
        f, off, n = place(a[1], True)
        f.seek(off)
        if not force and (any(f.read(min(n, 1 << 20))) or (not off and partitions(f))):
            raise Bad("%s: there is something there already; --force if it can go" % a[1])
        mkfs(f, off, n, label)
        print("%s: an empty volume, %s, of %d MiB" % (a[1], label, n >> 20))
    elif len(a) == 3 and a[0] == "image":
        import mkusb

        total = int(a[2]) * 2048
        last = (total - 33) // 2048 * 2048 - 1
        kind = bytes.fromhex("af3dc60f838472478e793d69d8477de4")  # "Linux filesystem data": what other tools leave alone
        head, tail = mkusb.gpt(total, [(kind, "micros volume", label, 2048, last)])
        with open(a[1], "wb+") as f:
            f.write(head)
            f.seek((total - 33) * 512)
            f.write(tail)
            mkfs(f, 2048 * 512, (last - 2047) * 512, label)
    elif len(a) in (2, 3) and a[0] == "ls":
        v = volume(a[1])
        for p, f in v.tree(v.find(a[2]) if len(a) > 2 else None):
            print("%s %3d %5d %5d %12d %s %s%s" % (stat.filemode(f.mode), f.nlink, f.uid, f.gid, f.size, time.strftime("%Y-%m-%d %H:%M", time.gmtime(f.mtime / 1e9)), p,
                                         " -> " + os.fsdecode(f.target) if f.target else ""))
    elif len(a) >= 4 and a[0] == "put":
        v = volume(a[1], True)
        v.check()
        d = v.find(a[-1])
        if not d.isdir():
            raise Bad("%s: not a directory" % a[-1])
        v.writing()
        for s in a[2:-1]:
            v.put(d, s, os.path.basename(os.path.abspath(s)), owners)
        v.commit()
    elif len(a) == 4 and a[0] == "get":
        v = volume(a[1])
        get(v, v.find(a[2]), a[3])
    elif len(a) == 3 and a[0] == "attrs":
        for k, x in sorted(volume(a[1]).find(a[2]).attrs.items()):
            print(k.decode(errors="replace"), x.hex())
    elif len(a) == 2 and a[0] == "check":
        v = volume(a[1])
        free = v.check()
        print("%s: ok: %s, %d files and directories, %d of %d MiB free, %d extents, a log of %d KiB in %d changes" %
              (a[1], v.label, len(v.files) - 1, free * BLOCK >> 20, v.nblocks * BLOCK >> 20, sum(len(f.ext) for f in v.files.values()), v.log_blocks * 4, v.changes))
    else:
        sys.exit(__doc__)


if __name__ == "__main__":
    try:
        main(sys.argv[1:])
    except (Bad, OSError) as e:
        sys.exit("mfs: %s" % e)
