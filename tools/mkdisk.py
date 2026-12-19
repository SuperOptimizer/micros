#!/usr/bin/env python3
"""mkdisk.py OUT [MiB]: the test disk. 512-byte sectors, sector s made of the 64 little-endian words mix(s * 64 + i):
the kernel's NVMe test recomputes them, so any sector it reads checks itself."""
import struct, sys

M = (1 << 64) - 1
def mix(x):  # splitmix64's finalizer
    x = (x + 0x9E3779B97F4A7C15) & M
    x = ((x ^ (x >> 30)) * 0xBF58476D1CE4E5B9) & M
    x = ((x ^ (x >> 27)) * 0x94D049BB133111EB) & M
    return x ^ (x >> 31)

def main(a):
    mib = int(a[1]) if len(a) > 1 else 16
    with open(a[0], "wb") as f:
        for s in range(mib * 2048):
            f.write(struct.pack("<64Q", *(mix(s * 64 + i) for i in range(64))))

if __name__ == "__main__":
    main(sys.argv[1:])
