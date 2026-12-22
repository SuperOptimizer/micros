#!/bin/sh
# usb.sh BUILD_DIR: starts QEMU the way a machine starts from the stick that `microbuild :usb` makes the image of. The image is a
# USB disk on an xHCI controller, found and started by the firmware with nothing said from outside; its command line
# is the file on it (test poweroff). The one NVMe disk is not the test disk but 64 MiB of noise standing for somebody's
# data. The pass: the tests pass, the kernel turns the machine off itself (QEMU ends with status 0, not through the
# test device), and the disk is bit for bit what it was.
b=$1 ovmf=${OVMF:-/usr/share/OVMF}
echo "test poweroff" > "$b/usbtest.txt"
python3 "$(dirname "$0")/../tools/mkusb.py" "$b/usbtest.img" EFI/BOOT/BOOTX64.EFI="$b/esp/EFI/BOOT/BOOTX64.EFI" CMDLINE.TXT="$b/usbtest.txt" || exit 1
head -c 67108864 /dev/urandom > "$b/foreign.img"
before=$(sha256sum < "$b/foreign.img")
cp "$ovmf/OVMF_VARS_4M.fd" "$b/usbvars.fd"
timeout "${TEST_TIMEOUT:-300}" qemu-system-x86_64 -machine q35 -cpu "${CPU:-max}" -smp "${SMP:-4}" -m "${MEM:-2G}" -net none -no-reboot \
    -drive if=pflash,format=raw,readonly=on,file="$ovmf/OVMF_CODE_4M.fd" -drive if=pflash,format=raw,file="$b/usbvars.fd" \
    -drive if=none,id=stick,format=raw,readonly=on,file="$b/usbtest.img" -device qemu-xhci -device usb-storage,drive=stick \
    -drive file="$b/foreign.img",format=raw,discard=unmap,if=none,id=nvm0 -device nvme,serial=foreign0,drive=nvm0 \
    -display none -serial stdio < /dev/null > "$b/usb.raw" 2>&1
status=$?
sed 's/\x1b\[[0-9;=?]*[A-Za-z]//g; s/\r//g' "$b/usb.raw" | sed -n '/^\[ *[0-9.]*\] micros$/,$p' > "$b/usb.log"
ksaid() { grep -aq "^\\[[ 0-9.]*\\] $1" "$b/usb.log"; }
grep -a -e 'cmdline:' -e '\] test: nvme' -e 'tests:' -e 'machine:' -e 'power:' -e 'panic' "$b/usb.log"
if [ "$status" -ne 0 ] || ! ksaid 'cmdline: test poweroff$' || ! ksaid 'test: nvme0n1 ok (not the test disk: read only' ||
    ! ksaid 'tests: all passed$' || ! ksaid 'nvme0: shut down$' || ! ksaid 'power: off$'; then
    echo "FAIL (qemu status $status; the log: $b/usb.log)"
    exit 1
fi
if [ "$(sha256sum < "$b/foreign.img")" != "$before" ]; then
    echo "FAIL: the disk was written to"
    exit 1
fi
echo "PASS"
