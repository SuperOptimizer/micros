#!/bin/sh
# run.sh MICROC MICROBUILD BUILD_DIR OVMF: mcc, microbuild and git on micros. MICROC and MICROBUILD are their source trees, MICROC with
# its static root file system built (`STATIC=1 sh rootfs/mkhostfs.sh`: build/hostfs/rootfs). That goes on a volume `usr`,
# the sources with work.sh on a volume `work`, and micros runs work.sh; so does Linux at the same time, in a chroot of
# the same files. (git, if it is there: microc's rootfs/mkgit.sh before mkhostfs.sh.)
# Every line of the two logs that begins with "= " (exit codes, messages, hashes of what was made) must agree.
set -e
here=$(cd "$(dirname "$0")" && pwd) mfs="python3 $(dirname "$0")/../../tools/mfs.py" b=$(cd "$3" && pwd)/tools root=$1/build/hostfs/rootfs
[ -x "$root/usr/bin/microbuild" ] || { echo "no static root file system in $root: in $1, STATIC=1 sh rootfs/mkhostfs.sh"; exit 1; }
rm -rf "$b"
mkdir -p "$b/work/microc/rootfs" "$b/work/microc/sass" "$b/linux/dev" "$b/linux/tmp"
cp "$here/work.sh" "$b/work/" && chmod +x "$b/work/work.sh"
cp -a "$1/src" "$1/libc" "$b/work/microc/"
cp -a "$1"/sass/*.[ch] "$b/work/microc/sass/"
mkdir "$b/work/micros" && (cd "$here/../.." && cp -a Makefile boot include kernel tests "$b/work/micros/")
mkdir "$b/work/microbuild"
(cd "$2" && tar cf - --exclude=./build --exclude=./.git .) | tar xf - -C "$b/work/microbuild"
# The script that builds the C library takes any x86-64 Linux to have glibc's headers. This one has none, there or here.
sed -i 's/if \[ -n "$GS" \] || { \[ "$(uname -s)" = Linux \]/if [ -n "$GS" ] || { [ -d \/usr\/include ] \&\& [ "$(uname -s)" = Linux ]/' "$b/work/microc/libc/mklxlibc.sh"
$mfs image "$b/usr.img" 128 --label usr > /dev/null
$mfs put "$b/usr.img" "$root"/usr/* / > /dev/null
$mfs image "$b/work.img" 1024 --label work > /dev/null
$mfs put "$b/work.img" "$b"/work/* / > /dev/null
cp -a "$root/usr" "$b/work" "$b/linux/"
ln -s usr/bin "$b/linux/bin"
mknod -m 666 "$b/linux/dev/null" c 1 3 # not a file: what one program throws away would be another's empty input
chroot "$b/linux" /usr/bin/sh /work/work.sh > "$b/linux.log" 2>&1 < /dev/null &
linux=$!
cp "$4/OVMF_VARS_4M.fd" "$b/vars.fd"
status=0
timeout "${TEST_TIMEOUT:-900}" qemu-system-x86_64 -machine q35 -cpu "${CPU:-max}" -smp "${SMP:-4}" -m "${MEM:-2G}" -net none -no-reboot \
    -drive if=pflash,format=raw,readonly=on,file="$4/OVMF_CODE_4M.fd" -drive if=pflash,format=raw,file="$b/vars.fd" -drive format=raw,file=fat:rw:"$b/../esp" \
    -drive file="$b/usr.img",format=raw,if=none,id=n0 -device nvme,serial=usr0,drive=n0 -drive file="$b/work.img",format=raw,if=none,id=n1 -device nvme,serial=work0,drive=n1 \
    -device isa-debug-exit,iobase=0xf4,iosize=4 -serial stdio -display none -fw_cfg name=opt/micros/cmdline,string="init=/work/work.sh exit " < /dev/null > "$b/micros.raw" 2>&1 || status=$?
wait $linux || true
sed 's/\x1b\[[0-9;=?]*[A-Za-z]//g; s/\r//g' "$b/micros.raw" > "$b/micros.log"
grep -a '^= ' "$b/micros.log" > "$b/micros.txt" || true
grep -a '^= ' "$b/linux.log" > "$b/linux.txt" || true
if ! grep -q '^= done$' "$b/linux.txt" || ! diff "$b/linux.txt" "$b/micros.txt"; then
    echo "FAIL: not what Linux makes (< Linux, > micros; qemu status $status; logs: $b/linux.log $b/micros.log)"
    exit 1
fi
if grep -aE 'panic|does not (know|have)|system call [0-9]+' "$b/micros.log" || ! $mfs check "$b/work.img" || ! $mfs check "$b/usr.img"; then
    echo "FAIL (the log: $b/micros.log)"
    exit 1
fi
cat "$b/micros.txt"

# the micros that micros made, as a machine starts from it, through all the tests of any other (tests/run.sh)
echo "micros built on micros:"
mkdir -p "$b/self/esp/EFI/BOOT"
$mfs get "$b/work.img" /micros/build/mcc/esp/EFI/BOOT/BOOTX64.EFI "$b/self/esp/EFI/BOOT/BOOTX64.EFI"
cp "$4/OVMF_VARS_4M.fd" "$b/self/vars.fd"
python3 "$here/../../tools/mkdisk.py" "$b/self/disk.img"
$mfs image "$b/self/vol.img" 160 --label test > /dev/null
$mfs put "$b/self/vol.img" "$here/../root/etc" / > /dev/null
sh "$here/../run.sh" "qemu-system-x86_64 -machine q35 -cpu ${CPU:-max} -smp ${SMP:-4} -m ${MEM:-2G} -net none -no-reboot
    -drive if=pflash,format=raw,readonly=on,file=$4/OVMF_CODE_4M.fd -drive if=pflash,format=raw,file=$b/self/vars.fd -drive format=raw,file=fat:rw:$b/self/esp
    -drive file=$b/self/disk.img,format=raw,if=none,id=nvm0 -device nvme,serial=micros0,drive=nvm0
    -drive file=$b/self/vol.img,format=raw,if=none,id=nvm1 -device nvme,serial=micros1,drive=nvm1
    -device isa-debug-exit,iobase=0xf4,iosize=4 -serial stdio" "$b/self" "$b/self/vol.img"
git=; [ -x "$root/usr/bin/git" ] || git=" (no git in $root: not tried, and microbuild tests that want it FAIL on both)"
echo "PASS: $(grep -c . "$b/micros.txt") results, the same as on Linux$git"
