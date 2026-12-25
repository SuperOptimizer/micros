#!/bin/sh
# ext4.sh ESP DIR: volumes that Linux's mke2fs made, of several ages, are put through the disk tests here (each in a machine of its own, beside the others);
# files with attributes from Linux are among what is there (ext4attrs.py). Then e2fsck must recover the journal and find nothing else to do, and what was on the volume from the start must be as it was (debugfs).
esp=$1 b=$2 tools=$(dirname "$0")/../tools PATH=$PATH:/usr/sbin:/sbin
command -v mke2fs > /dev/null && command -v debugfs > /dev/null || { echo "FAIL: needs e2fsprogs"; exit 1; }
one() { # NAME [mke2fs's OPTIONS]...
    d=$b/ext4-$1 name=$1
    shift
    rm -rf "$d" && mkdir -p "$d/out" && cp -r "$esp" "$d/esp" && cp -r "$tools/../kernel" "$d/in" && python3 "$tools/../tests/ext4attrs.py" give "$d/in" &&
        mke2fs -q -t ext4 -b 4096 -L test -d "$d/in" "$@" "$d/ext4.img" 400M > "$d/log" 2>&1 && python3 "$tools/../tests/ext4attrs.py" share "$d/ext4.img" || { cat "$d/log"; echo "FAIL: $name: mke2fs"; return 1; }
    timeout "${TEST_TIMEOUT:-300}" sh "$tools/qemu.sh" "$d/esp" "$d" "$d/ext4.img" -fw_cfg name=opt/micros/cmdline,string="test=disk mount=all " < /dev/null > "$d/log" 2>&1
    status=$?
    grep -aq 'files: ok in /test' "$d/log" && grep -aq 'shared: ok, ' "$d/log" && grep -aq 'disk: ok, ' "$d/log" && grep -aq 'attrs: ok' "$d/log" && [ $status -eq 1 ] || { grep -a 'FAILED\|panic\|ext4' "$d/log"; echo "FAIL: $name (qemu status $status; the log: $d/log)"; return 1; }
    e2fsck -p "$d/ext4.img" > "$d/fsck" 2>&1 && e2fsck -fn "$d/ext4.img" >> "$d/fsck" 2>&1 || { cat "$d/fsck"; echo "FAIL: $name: e2fsck ($d/ext4.img)"; return 1; }
    python3 "$tools/../tests/ext4attrs.py" look "$d/ext4.img" || { echo "FAIL: $name: attributes ($d/ext4.img)"; return 1; }
    for f in "$tools"/../kernel/*; do
        [ -f "$f" ] || continue
        debugfs -R "dump /$(basename "$f") $d/out/f" "$d/ext4.img" > /dev/null 2>&1
        cmp "$f" "$d/out/f" || { echo "FAIL: $name: $f is another there ($d/ext4.img)"; return 1; }
        rm -f "$d/out/f"
    done
    echo "$name: ok"
    rm -rf "$d"
}
pids=
one now & pids="$pids $!"
one new -O metadata_csum_seed,orphan_file & pids="$pids $!"
r=0
for p in $pids; do wait "$p" || r=1; done
pids=
one before -O '^metadata_csum,^64bit' & pids="$pids $!"
one small -O 'meta_bg,^resize_inode' -N 8000 -I 128 & pids="$pids $!"
one fewer -g 32168 & pids="$pids $!" # (as mke2fs has it for some sizes: a group is less than its bits are for)
for p in $pids; do wait "$p" || r=1; done
exit $r
