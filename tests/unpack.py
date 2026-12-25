#!/usr/bin/python3
"""Blocks as squashfs has them, packed by the real libraries, for kernel/unpack.c: DIR/N.KIND is what was packed, DIR/N.raw what it was.
What is not installed here is left out."""
import lzma, os, random, sys, zlib
out = sys.argv[1]
os.makedirs(out, exist_ok=True)
packers = {1: [lambda d: zlib.compress(d, 9), lambda d: zlib.compress(d, 1), lambda d: zlib.compress(d, 0)]}
def xz(*f): return lambda d: lzma.compress(d, lzma.FORMAT_XZ, check=lzma.CHECK_CRC32, filters=list(f))
L = {"id": lzma.FILTER_LZMA2, "preset": 6}
packers[4] = [xz(L), xz({"id": lzma.FILTER_X86}, L), xz({**L, "lc": 0, "lp": 2, "pb": 0, "dict_size": 1 << 20}), xz({**L, "lc": 4, "lp": 0, "pb": 4})]
try:
    import lzo
    packers[3] = [lambda d: lzo.compress(d, 1, False), lambda d: lzo.compress(d, 9, False)]
except ImportError: print("no lzo here")
try:
    import lz4.block
    packers[5] = [lambda d: lz4.block.compress(d, store_size=False), lambda d: lz4.block.compress(d, mode="high_compression", store_size=False)]
except ImportError: print("no lz4 here")
try:
    import zstandard
    packers[6] = [(lambda n: lambda d: zstandard.ZstdCompressor(level=n).compress(d))(n) for n in (1, 3, 15, 22)]
except ImportError: print("no zstandard here")
r = random.Random(int(sys.argv[2]) if len(sys.argv) > 2 else 1)
def text(n): return " ".join(r.choice(["the", "kernel", "of", "a", "file", "is", "not", "what", str(r.randrange(999))]) for _ in range(n)).encode()
files = [open(p, "rb").read() for p in (sys.executable, "/bin/sh", __file__) if os.path.exists(p)]
blocks = [b"x", b"ab" * 3, bytes(131072), os.urandom(5000), text(9000)[:65536], b"abcdefgh" * 9000]
for size in (4096, 30000, 131072, 1 << 20):
    for f in files:
        at = r.randrange(max(1, len(f) - size))
        blocks.append(f[at:at + size])
blocks += [bytes(r.choices(range(k), k=r.randrange(1, 131072))) for k in (2, 5, 17, 60, 200, 256)]
blocks += [text(3000) + os.urandom(r.randrange(3000)) + bytes(r.randrange(9000)) + text(500) for _ in range(6)]
n = 0
for b in blocks:
    for kind, how in packers.items():
        for p in how:
            open(f"{out}/{n}.{kind}", "wb").write(p(b)), open(f"{out}/{n}.raw", "wb").write(b)
            n += 1
print(f"{n} blocks")
