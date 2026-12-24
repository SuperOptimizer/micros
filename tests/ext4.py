"""ext4.py: ext4 volumes for the tests, as Linux's own tools see them: mke2fs makes one, e2fsck recovers its journal and must find nothing wrong with it, and what
is read here then is only what a small reader needs: files by name, and their contents."""
import os
import struct
import subprocess
import tempfile

BLOCK = 4096


class Bad(Exception):
    pass


def run(*cmd):
    env = dict(os.environ, PATH=os.environ.get("PATH", "") + ":/usr/sbin:/sbin")
    r = subprocess.run(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env)
    return r.returncode, r.stdout.decode(errors="replace")


def mkfs(path, size, label, source, *options):
    status, out = run("mke2fs", "-q", "-F", "-t", "ext4", "-b", "4096", "-L", label, "-J", "size=4", "-d", source, *options, path, "%dk" % (size >> 10))
    if status:
        raise Bad(out)


class File:
    def __init__(self, mode, size, extents, link, attrs):
        self.mode, self.size, self.extents, self.link, self.attrs = mode, size, extents, link, attrs

    def isdir(self):
        return self.mode >> 12 == 4


class Volume:
    def __init__(self, disk, size=None):
        disk.seek(0)
        with tempfile.NamedTemporaryFile(dir=os.environ.get("TMPDIR")) as f:
            f.write(disk.read(size or 1 << 30))
            f.flush()
            status, out = run("e2fsck", "-p", f.name)  # recovers the journal, and gives up if there is more to do than that
            if status:
                raise Bad("e2fsck -p: %d: %s" % (status, out))
            status, out = run("e2fsck", "-fn", f.name)
            if status:
                raise Bad("e2fsck: %d: %s" % (status, out))
            f.seek(0)
            self.b = f.read()
        self.sb = self.b[1024:2048]
        self.per_group, self.isize, self.dsize = self.u32(self.sb, 0x28), self.u16(self.sb, 0x58), self.u16(self.sb, 0xFE) if self.u32(self.sb, 0x60) & 0x80 else 32
        self.names = {}
        self.walk("", 2)
        journal = self.data_of(self.inode(self.u32(self.sb, 0xE0)))
        self.gen = struct.unpack_from(">I", journal, 24)[0]  # its next change's number: how far the journal had been emptied

    @staticmethod
    def u16(b, at):
        return struct.unpack_from("<H", b, at)[0]

    @staticmethod
    def u32(b, at):
        return struct.unpack_from("<I", b, at)[0]

    def block(self, n):
        return self.b[n * BLOCK : (n + 1) * BLOCK]

    def tree_at(self, b):
        magic, n, _, depth = struct.unpack_from("<4H", b)
        if magic != 0xF30A:
            raise Bad("no extents")
        for i in range(n):
            if depth:
                _, lo, hi = struct.unpack_from("<IIH", b, 12 + 12 * i)
                yield from self.tree_at(self.block(hi << 32 | lo))
            else:
                at, count, hi, lo = struct.unpack_from("<IHHI", b, 12 + 12 * i)
                if count <= 32768:
                    yield at, hi << 32 | lo, count

    def inode(self, ino):
        g, i = divmod(ino - 1, self.per_group)
        table = self.u32(self.b, BLOCK + g * self.dsize + 8)
        raw = self.b[table * BLOCK + i * self.isize :][: self.isize]
        mode, size = self.u16(raw, 0), self.u32(raw, 4) | self.u32(raw, 0x6C) << 32
        attrs, block = {}, self.u32(raw, 0x68)
        more = 128 + self.u16(raw, 0x80) if self.isize > 128 else 0
        if more and self.u32(raw, more) == 0xEA020000:
            self.attributes(attrs, raw[more + 4 :], 0)
        if block:
            self.attributes(attrs, self.block(block), 32)
        if mode >> 12 == 10 and size < 60:
            return File(mode, size, [], raw[0x28 : 0x28 + size], attrs)
        return File(mode, size, list(self.tree_at(raw[0x28:0x64])) if mode >> 12 in (4, 8, 10) else [], None, attrs)

    def attributes(self, attrs, b, at):  # those that are the user's
        while self.u32(b, at):
            n, kind, value, _, size = struct.unpack_from("<BBHII", b, at)
            if kind == 1:
                attrs[b"user." + b[at + 16 : at + 16 + n]] = b[value : value + size]
            at += 16 + n + 3 & ~3

    def data_of(self, f):
        if f.link is not None:
            return f.link
        out = bytearray(-(-f.size // BLOCK) * BLOCK)
        for at, disk, count in f.extents:
            out[at * BLOCK : (at + count) * BLOCK] = self.b[disk * BLOCK : (disk + count) * BLOCK]
        return bytes(out[: f.size])

    def walk(self, path, ino):
        f = self.names[path or "/"] = self.inode(ino)
        d = self.data_of(f) if f.isdir() else b""
        for start in range(0, len(d), BLOCK):
            at = start
            while at < start + BLOCK:
                child, size, n = struct.unpack_from("<IHB", d, at)
                name = d[at + 8 : at + 8 + n]
                if child and name not in (b".", b".."):
                    self.walk(path + "/" + name.decode(), child)
                at += size

    def tree(self):
        return [(p, f) for p, f in self.names.items() if p != "/" and p != "/lost+found"]

    def data(self, path):
        return self.data_of(self.names[path])

    def check(self):
        pass  # (it has been)
