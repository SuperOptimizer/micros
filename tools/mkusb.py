#!/usr/bin/env python3
"""mkusb.py OUT [-s MiB] NAME=FILE...: a disk image a machine boots from, as written to a USB stick: a GPT with one EFI
system partition, FAT32, holding each FILE under NAME (EFI/BOOT/BOOTX64.EFI=build/..., CMDLINE.TXT=boot/cmdline.txt).
Names must be 8.3. Nothing is taken from the clock or at random: the same files give the same image."""
import hashlib, struct, sys, zlib

SEC = 512
RESERVED, NFATS, START = 32, 2, 2048  # sectors before the FATs; FAT copies; the partition's first sector (1 MiB)

def name83(n):
    base, _, ext = n.upper().partition(".")
    ok = set("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-~")
    if not base or len(base) > 8 or len(ext) > 3 or not set(base + ext) <= ok:
        sys.exit(f"mkusb: {n} is not an 8.3 name")
    return (base.ljust(8) + ext.ljust(3)).encode()

def dirent(n83, attr, cluster, size):
    date = (2025 - 1980) << 9 | 1 << 5 | 1  # one fixed day
    return struct.pack("<11sBBBHHHHHHHI", n83, attr, 0, 0, 0, date, date, cluster >> 16, 0, date, cluster & 0xffff, size)

class Fat:
    def __init__(self, nsec):
        self.fatsz = -(-(nsec + 2) * 4 // SEC)  # 4 bytes a cluster, and a cluster is a sector
        self.nclus = nsec - RESERVED - NFATS * self.fatsz
        if self.nclus < 65525: sys.exit("mkusb: too small for FAT32 (34 MiB at least)")
        self.fat = [0x0ffffff8, 0x0fffffff]
        self.data = bytearray()
    def put(self, content):  # its clusters, one after the other; the first one's number
        n = max(1, -(-len(content) // SEC))
        first = len(self.fat)
        self.fat += [first + i + 1 for i in range(n - 1)] + [0x0fffffff]
        self.data += content.ljust(n * SEC, b"\0")
        if len(self.fat) - 2 > self.nclus: sys.exit("mkusb: the files do not fit")
        return first
    def directory(self, tree, parent, label=b""):  # a dict: names to contents or to dicts. Its own clusters come first.
        me = len(self.fat)
        room = -(-(len(tree) + 2) * 32 // SEC) * SEC
        self.put(b"\0" * room)
        ents = label if parent is None else dirent(b".".ljust(11), 0x10, me, 0) + dirent(b"..".ljust(11), 0x10, parent, 0)
        for n in sorted(tree):
            if isinstance(tree[n], dict):
                ents += dirent(name83(n), 0x10, self.directory(tree[n], 0 if parent is None else me), 0)  # the root is 0 to its children
            else:
                ents += dirent(name83(n), 0x20, self.put(tree[n]) if tree[n] else 0, len(tree[n]))
        self.data[(me - 2) * SEC:(me - 2) * SEC + len(ents)] = ents
        return me

def volume(tree, nsec, hidden):
    f = Fat(nsec)
    assert f.directory(tree, None, dirent(b"MICROS".ljust(11), 0x08, 0, 0)) == 2
    used = len(f.fat) - 2
    bpb = struct.pack("<3s8sHBHBHHBHHHIIIHHIHH12sBBBI11s8s", b"\xeb\x58\x90", b"micros  ", SEC, 1, RESERVED, NFATS, 0, 0, 0xf8, 0, 63, 255,
                      hidden, nsec, f.fatsz, 0, 0, 2, 1, 6, b"", 0x80, 0, 0x29, zlib.crc32(f.data) & 0xffffffff, b"MICROS".ljust(11), b"FAT32   ")
    boot = bpb.ljust(510, b"\0") + b"\x55\xaa"
    info = struct.pack("<I480xIII12xI", 0x41615252, 0x61417272, f.nclus - used, 2 + used, 0xaa550000)
    head = (boot + info).ljust(6 * SEC, b"\0") + boot + info  # the copy at sector 6
    fat = struct.pack(f"<{len(f.fat)}I", *f.fat).ljust(f.fatsz * SEC, b"\0")
    return (head.ljust(RESERVED * SEC, b"\0") + fat * NFATS + bytes(f.data)).ljust(nsec * SEC, b"\0")

def guid(text):  # a GUID from a name
    h = bytearray(hashlib.sha256(text.encode()).digest()[:16])
    h[7] = h[7] & 0x0f | 0x40
    h[8] = h[8] & 0x3f | 0x80
    return bytes(h)

def gpt(total, parts):  # what goes at the start and in the last 33 sectors of a disk of `total`; parts: (type, what its GUID is made from, name, first, last)
    entries = b"".join(t + guid(g) + struct.pack("<QQQ", first, last, 0) + n.encode("utf-16le").ljust(72, b"\0") for t, g, n, first, last in parts)
    entries = entries.ljust(128 * 128, b"\0")
    def header(me, other, table):
        h = struct.pack("<8sIIIIQQQQ16sQIII", b"EFI PART", 0x10000, 92, 0, 0, me, other, 34, total - 34, guid("micros disk"), table, 128, 128,
                        zlib.crc32(entries) & 0xffffffff)
        return (h[:16] + struct.pack("<I", zlib.crc32(h) & 0xffffffff) + h[20:]).ljust(SEC, b"\0")
    mbr = bytearray(SEC)  # the protective MBR: one entry over the whole disk, so older tools see it as taken
    mbr[446:462] = struct.pack("<BBBBBBBBII", 0, 0, 2, 0, 0xee, 0xff, 0xff, 0xff, 1, min(total - 1, 0xffffffff))
    mbr[510:] = b"\x55\xaa"
    return bytes(mbr) + header(1, total - 1, 2) + entries, entries + header(total - 1, 1, total - 33)

def main(a):
    out, mib, tree = a[0], 64, {}
    a = a[1:]
    if a and a[0] == "-s": mib, a = int(a[1]), a[2:]
    for m in a:
        name, _, path = m.partition("=")
        d = tree
        *dirs, leaf = name.split("/")
        for p in dirs: d = d.setdefault(p, {})
        d[leaf] = open(path, "rb").read()
    total = mib * 2048
    last = (total - 33) // 2048 * 2048 - 1  # the partition ends on a MiB; 33 sectors of backup table and header come after
    fat = volume(tree, last - START + 1, START)
    esp = bytes.fromhex("28732ac11ff8d211ba4b00a0c93ec93b")  # C12A7328-F81F-11D2-BA4B-00A0C93EC93B, as GPT stores it
    head, tail = gpt(total, [(esp, "micros esp", "micros", START, last)])
    with open(out, "wb") as f:
        f.write(head)
        f.seek(START * SEC)
        f.write(fat)
        f.seek((total - 33) * SEC)
        f.write(tail)

if __name__ == "__main__":
    main(sys.argv[1:])
