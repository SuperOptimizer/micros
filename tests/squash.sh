#!/bin/sh
# squash.sh ESP DIR PACKED: squashfs, packed by Linux's mksquashfs in each of its ways, against what it was made of (PACKED: tests/glibc/packed.c, built for Linux); and damaged.
# Before that kernel/unpack.c by itself, with the sanitizers if gcc is there.
esp=$1 packed=$(realpath "$3") here=$(realpath "$(dirname "$0")") d=$(realpath "$2")/squash
py=python3
for p in /usr/bin/python3.*; do case $p in *config) ;; *) $p -c 'import lz4.block, lzo, zstandard' 2> /dev/null && py=$p;; esac; done # (the one that has the packers)
command -v mksquashfs > /dev/null && command -v mke2fs > /dev/null || { echo "FAIL: needs squashfs-tools and e2fsprogs"; exit 1; }
rm -rf "$d" && mkdir -p "$d/tree/many" "$d/small/dir" "$d/in" "$d/run" && cp -r "$esp" "$d/esp" || exit 1
$py "$here/unpack.py" "$d/blocks" "${SEED:-1}" || exit 1
if command -v gcc > /dev/null; then
    gcc -std=c2x -DUNPACK_ALONE -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -o "$d/unpack" "$here/unpack.c" "$here/../kernel/unpack.c" && ASAN_OPTIONS=detect_leaks=0 "$d/unpack" "$d/blocks" 15 || exit 1
fi
(
    set -e
    cd "$d/tree" && cp /bin/sh a && cp -r "$here/../kernel" .
    truncate -s 3M hole && echo end >> hole && : > empty && ln -s ../up/there link && ln empty second && mkfifo pipe && head -c 131072 /dev/urandom > exact && head -c 131073 /dev/urandom > over
    mknod null c 1 3 && mknod disk b 259 300
    for i in $(seq 600); do echo "$i" > "many/a-file-with-a-longer-name-$i"; done
    chown 1234:5678 over && chmod 4711 exact && setfattr -n user.x -v hello over && setfattr -n user.big -v "$(head -c 3000 /dev/zero | tr '\0' a)" empty
    cp exact ../small/dir/x && cp kernel/lib.c kernel/vdso.c ../small/ && ln -s dir ../small/l && setfattr -n user.x -v there ../small/lib.c
) || { echo "FAIL: what is to be packed (for root, with setfattr)"; exit 1; }
n=0
for how in "gzip" "xz" "lzo" "lz4" "zstd" "xz -Xbcj x86" "xz -b 1M" "zstd -b 4096" "gzip -noI -noD -noF -noX" "lz4 -Xhc -b 256K" "zstd -Xcompression-level 22 -no-fragments" "xz -no-xattrs -always-use-fragments"; do
    case $how in *no-xattrs*) setfattr -x user.x "$d/tree/over" && setfattr -x user.big "$d/tree/empty";; esac
    mksquashfs "$d/tree" "$d/in/$n.sqsh" -quiet -no-progress -comp $how > "$d/log" 2>&1 || { cat "$d/log"; echo "FAIL: mksquashfs $how"; exit 1; }
    "$packed" sum "$d/tree" > "$d/in/$n.sum"
    n=$((n + 1))
done
for how in gzip xz lzo lz4 zstd; do mksquashfs "$d/small" "$d/small.$how" -quiet -no-progress -comp $how > /dev/null 2>&1 || exit 1; done
$py - "$d" $n "${SEED:-1}" << 'P' || exit 1
import random, sys, struct
d, n, r = sys.argv[1], int(sys.argv[2]), random.Random(int(sys.argv[3]))
for how in ("gzip", "xz", "lzo", "lz4", "zstd"):
    good = open(f"{d}/small.{how}", "rb").read()
    used, tables = struct.unpack_from("<Q", good, 40)[0], struct.unpack_from("<Q", good, 64)[0]
    for k in range(40):
        b = bytearray(good)
        for _ in range(r.randrange(1, 4)):
            at = r.choice([r.randrange(96), r.randrange(tables, used), r.randrange(tables, used), r.randrange(used)])
            b[at] = r.choice([0, 255, b[at] ^ 1 << r.randrange(8), r.randrange(256)])
        if k % 13 == 0: b = b[:r.randrange(4097, len(b))]
        open(f"{d}/in/{n}.bad", "wb").write(b)
        n += 1
P
mke2fs -q -F -t ext4 -b 4096 -L test -d "$d/in" "$d/vol.img" 512M > "$d/log" 2>&1 || { cat "$d/log"; exit 1; }
timeout "${TEST_TIMEOUT:-300}" sh "$here/../tools/qemu.sh" "$d/esp" "$d/run" "$d/vol.img" -fw_cfg name=opt/micros/cmdline,string="init=/bin/packed mount=all exit=1 " < /dev/null > "$d/log" 2>&1
status=$?
grep -a 'packed: ' "$d/log"
grep -aq "packed: ok, 12 of them, and 200 that are damaged" "$d/log" && ! grep -aq panic "$d/log" || { grep -a 'panic\|backtrace' "$d/log"; echo "FAIL (qemu status $status; the log: $d/log)"; exit 1; }
echo PASS
rm -rf "$d"
