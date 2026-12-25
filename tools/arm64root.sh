#!/bin/sh
# arm64root.sh [DIR]: the first files for the AArch64 kernel, DIR/initrd.tar: tests/root, and in /bin the tools and the test programs, built with ARMCC.
# The tests make many system calls by x86-64's numbers: those are turned into AArch64's as they are compiled.
set -e
cd "$(dirname "$0")/.."
o=${1:-build/arm64} cc=${ARMCC:-aarch64-linux-gnu-gcc}
rm -rf "$o/root" "$o/src"
mkdir -p "$o/root/bin" "$o/src/tests" "$o/obj"
cp -a tests/root/. "$o/root/"
cp -a tests/glibc "$o/src/tests/" && cp -a user include "$o/src/"
{
    sed -n 's/^\[\([0-9]*\)\] = *\([0-9]*\),.*/\1 \2/p' kernel/arm64/calls.h |
        awk '$2 != 65535 && !($2 in s) {s[$2] = 1; print "    case " $2 ": return " $1 ";"}
             BEGIN {print "static inline long nr_(long n)\n{\n    switch (n) {"} END {print "    }\n    return 9999;\n}"}'
    cat <<'C'
long syscall(long, ...);
[[maybe_unused]] static long old_(long n, ...) /* those that AArch64 has not got, by what took their place */
{
    __builtin_va_list ap;
    long a[6], t[4];
    __builtin_va_start(ap, n);
    for (int i = 0; i < 6; i++) a[i] = __builtin_va_arg(ap, long);
    __builtin_va_end(ap);
    const long *u = (long *)(n == 261 ? a[2] : a[1]);
    if (n == 132 && u) t[0] = u[0], t[1] = 0, t[2] = u[1], t[3] = 0;
    else if ((n == 235 || n == 261) && u) t[0] = u[0], t[1] = u[1] * 1000, t[2] = u[2], t[3] = u[3] * 1000;
    switch (n) {
    case 111: return syscall(155, 0L);
    case 132: case 235: return syscall(88, -100L, a[0], u ? t : 0, 0L);
    case 133: return syscall(33, -100L, a[0], a[1], a[2]);
    case 261: return syscall(88, a[0], a[1], u ? t : 0, 0L);
    }
    return syscall(nr_(n), a[0], a[1], a[2], a[3], a[4], a[5]);
}
C
} > "$o/src/nr.h"
perl -pi -e 's/\bsyscall\((?!SYS_|OWN_|g \?)(\w+)(?=\s*(?:\/\*.*?\*\/)?\s*[,)])/old_($1/g; s/\bsyscall\(g \? 120 : 118,/old_(g ? 120 : 118,/g; s/\b020200000\b/020040000/g' "$o"/src/tests/glibc/*.c "$o"/src/tests/glibc/*.h
for s in tests/user/*.c; do
    clang --target=aarch64-linux-gnu -std=c23 -ffreestanding -fno-stack-protector -O2 -march=armv8.2-a -mno-outline-atomics -fno-pic -static -nostdlib -fuse-ld=lld -Wl,--build-id=none -Wl,-e,_start \
        "$s" -o "$o/root/bin/$(basename "$s" .c)"
done
for s in "$o"/src/tests/glibc/*.c "$o"/src/user/*.c; do
    $cc -static -Wl,-z,separate-code -O2 -w -fsigned-char -include "$o/src/nr.h" "$s" -o "$o/root/bin/$(basename "$s" .c)" -lm -pthread || echo "arm64root: no $s" >&2 &
done
wait
cd "$o/root" && tar --format=ustar --owner=0 --group=0 --mtime=@0 --no-recursion -cf ../initrd.tar $(find . | LC_ALL=C sort)
