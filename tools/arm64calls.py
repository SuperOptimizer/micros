#!/usr/bin/env python3
"""arm64calls.py ARM64_UNISTD X86_64_UNISTD: kernel/arm64/calls.h, the x86-64 number of each of AArch64's system calls, by their names."""
import re, sys
def read(p):
    return {m[1]: int(m[2]) for m in re.finditer(r'#define __NR(?:3264)?_(\w+)\s+(\d+)', open(p).read())}
arm, x86 = read(sys.argv[1]), read(sys.argv[2])
other = {'sync_file_range2': 'sync_file_range', 'fstatat': 'newfstatat'}
print("/* Made by tools/arm64calls.py from Linux's headers: AArch64's system calls by number, as x86-64 counts them. 0xffff: it has none such. */")
top = max(v for k, v in arm.items() if k != 'syscalls')
at = {v: k for k, v in arm.items() if k != 'syscalls'}
for n in range(top + 1):
    k = at.get(n)
    x = x86.get(other.get(k, k)) if k else None
    print(f"[{n}] = {x if x is not None else 0xffff:>5},{'' if k is None else f' /* {k} */'}")
