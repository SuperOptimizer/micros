#!/bin/sh
# run.sh ESP DIR: boots the kernel in the directory ESP (tools/qemu.sh) three times, with one new volume; that, the logs and the
# test disk are in DIR. With `test` it runs its self tests (kernel/test.c), which include the programs of tests/user and
# tests/glibc, and leaves QEMU through isa-debug-exit, status 1 for "all passed" (the device gives 2 * code + 1). One of those
# programs reads the terminal: each time it asks, this types at the serial port. With `test=disk`, the second time, it has only the
# disk tests, which find what they left on the volume the first time, and little memory for what is on disks, so that they have to
# be read; between the two and after them tools/mfs.py, which shares no code with the kernel, looks at the volume and puts more
# files on it. With `test=panic` the kernel faults on purpose: status 3 and a report with a backtrace are the pass.
esp=$1 b=$2 vol=$2/testvol.img again=$2/again.img tools=$(dirname "$0")/../tools
mfs="python3 $tools/mfs.py"
$mfs image "$vol" 300 --label test > /dev/null && $mfs put "$vol" "$tools/../tests/root/etc" / > /dev/null || exit 1
# (300 MiB: more than two of the 128 MiB pieces the kernel keeps account of, so that one of them has never been touched when the first trims come.)
# A third disk, without partitions, has a volume that tests/glibc/mount.c makes anew over and over, and leaves four files on, two of them the two ends of the disk as it was with partitions.
rm -f "$again" && truncate -s 96M "$again" && $mfs mkfs "$again" --label again > /dev/null || exit 1
boot() { # NAME CMDLINE [WHEN KEYS]...: the log, firmware's screen controls out, into $b/NAME.log; the status in $status.
         # Each KEYS is typed at the serial port once the log says WHEN. The port is a pipe we hold open, so it never ends.
    name=$1 cmdline=$2
    shift 2
    rm -f "$b/$name.in" "$b/$name.done"
    mkfifo "$b/$name.in"
    : > "$b/$name.raw"
    (
        exec 3> "$b/$name.in"
        while [ ! -e "$b/$name.done" ]; do
            if [ $# -ge 2 ] && grep -aq "$1" "$b/$name.raw"; then
                printf "$2" >&3
                shift 2
            fi
            sleep 0.2
        done
    ) &
    timeout "${TEST_TIMEOUT:-300}" sh "$tools/qemu.sh" "$esp" "$b" "$vol" -fw_cfg name=opt/micros/cmdline,string="$cmdline " \
        -drive file="$again",format=raw,discard=unmap,if=none,id=nvm2 -device nvme,serial=micros2,drive=nvm2 < "$b/$name.in" > "$b/$name.raw" 2>&1
    status=$?
    : > "$b/$name.done"
    wait
    rm -f "$b/$name.in" "$b/$name.done"
    sed 's/\x1b\[[0-9;=?]*[A-Za-z]//g; s/\r//g' "$b/$name.raw" | sed -n '/^\[ *[0-9.]*\] micros$/,$p' > "$b/$name.log"
}
said() { grep -aq "^$1" "$b/test.log"; }           # a program
ksaid() { grep -aq "^\\[[ 0-9.]*\\] $1" "$b/test.log"; } # the kernel, which says when
# What becomes free is trimmed at once this time, by a disk that takes 5 ms for it: what is written there next has to wait for that.
boot test "test tty trim=0:5 $TEST_CMDLINE" 'tty: type a line' 'hello micros\n' 'tty: type keys' 'abc' 'signals: type ^C' '\003'
grep -a -e '\] test' -e '^glibc' -e '^files' -e '^procs: [oF]' -e '^threads' -e '^signals: [oF]' -e '^net: [oF]' -e '^local: [oF]' -e '^locks: [oF]' -e '^tty: ok' -e 'panic' -e 'backtrace' -A6 "$b/test.log" |
    grep -av '\] proc \|^sys: \|^--' | tail -n 40
if [ "$status" -ne 1 ] || ! ksaid 'tests: all passed$' || ! ksaid 'test: nvme0n1 ok (the test disk: written and read back' || ! said 'glibc: hello from glibc, 2 arguments, PATH=/bin:/usr/bin, sum 2088960, sqrt 21097.456, ' ||
    ! said 'files: ok$' || ! said 'files: ok in /test$' || ! said 'shared: ok, ' || ! said 'disk: ok, left for the next start' || ! ksaid 'test: nvme1n1p1 ok (a volume' || ! ksaid 'test: nvme2n1 ok (mounted, unmounted' || ! said 'procs: ok$' || ! said 'threads: ok ' || ! said 'signals: ok$' || ! said 'net: ok$' || ! said 'tty: ok, a line and then the keys abc$'; then
    echo "FAIL (qemu status $status; the log: $b/test.log)"
    exit 1
fi
if ! $mfs check "$again" || [ "$($mfs get "$again" /left -)" != "left on it" ] || [ "$($mfs get "$again" "/a dir/big" - | wc -c)" -ne 3000001 ]; then
    echo "FAIL: the volume that micros made ($again)"
    exit 1
fi
# The partitions it had made meanwhile, by a reader of ours that shares no code with vol, and by Linux's own tool where there is one.
rm -f "$b/gpt.img" && truncate -s 96M "$b/gpt.img" && $mfs get "$again" /first - | dd of="$b/gpt.img" conv=notrunc status=none &&
    $mfs get "$again" /final - | dd of="$b/gpt.img" conv=notrunc status=none bs=512 seek=$((96 * 2048 - 33))
if [ "$(PYTHONPATH=$tools python3 -c 'import mfs, sys; print([(i, a >> 20, n >> 20) for i, a, n in mfs.partitions(open(sys.argv[1], "rb"))])' "$b/gpt.img")" != "[(1, 1, 20), (2, 21, 29), (3, 51, 10), (4, 61, 34)]" ] ||
    { command -v sfdisk > /dev/null && ! sfdisk --verify "$b/gpt.img" | grep -q 'No errors detected'; }; then
    echo "FAIL: the partitions that micros made ($b/gpt.img)"
    exit 1
fi
printf 'from the host\n' > "$b/host.txt"
if ! $mfs check "$vol" || [ "$($mfs get "$vol" /etc/hostname -)" != micros ] || ! $mfs put "$vol" "$b/host.txt" "$(dirname "$0")/../kernel" /; then
    echo "FAIL: the volume, as the first start left it ($vol)"
    exit 1
fi
boot disk "test=disk $TEST_CMDLINE cache=16"
grep -a '^disk: \|\] nvme.*volume' "$b/disk.log"
rm -rf "$b/back"
if [ "$status" -ne 1 ] || ! grep -aq '^shared: ok, ' "$b/disk.log" || ! grep -aq '^disk: ok, all as it was left' "$b/disk.log" || ! grep -aq 'nvme2n1: volume /again: 4 files, 1 directories' "$b/disk.log" || ! $mfs check "$vol" || ! $mfs get "$vol" / "$b/back" ||
    ! diff -r "$(dirname "$0")/../kernel" "$b/back/kernel" || [ "$(ls "$b/back" | tr '\n' ' ')" != "etc host.txt kernel " ]; then
    echo "FAIL: the disk after a restart (qemu status $status; the log: $b/disk.log)"
    exit 1
fi
if ! grep -aq '^disk: trimmed, 29[0-9] of 298' "$b/disk.log" || [ "$(du -k "$vol" | cut -f1)" -gt 8192 ]; then
    echo "FAIL: nearly all of the volume is free, and its image has $(du -k "$vol" | cut -f1) KiB: the disk was not told, or not of all (the log: $b/disk.log)"
    exit 1
fi
boot panic "test=panic $TEST_CMDLINE"
if [ "$status" -ne 3 ] || ! grep -aq 'panic: page fault .* address 8$' "$b/panic.log" || ! grep -aq 'backtrace: ffffffff8' "$b/panic.log"; then
    echo "FAIL: the deliberate fault was not reported (qemu status $status; the log: $b/panic.log)"
    exit 1
fi
echo "PASS"
