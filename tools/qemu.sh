#!/bin/sh
# qemu.sh ESP DIR VOLUME [QEMU'S ARGUMENTS]: a machine that starts from the directory ESP: q35 with UEFI firmware, the test disk
# and VOLUME on NVMe, the serial port here. DIR keeps the firmware's variables and the test disk, made if they are not there.
# What the kernel trims goes from the images too, which are holes there again. TRIM_UNIT= (bytes): VOLUME can only do so much at once.
# SMP=, MEM=, CPU= and OVMF= (where the firmware is) from the environment. The status is QEMU's: 2 * code + 1 from isa-debug-exit.
esp=$1 dir=$2 vol=$3 ovmf=${OVMF:-/usr/share/OVMF}
shift 3
[ -f "$dir/vars.fd" ] || cp "$ovmf/OVMF_VARS_4M.fd" "$dir/vars.fd" || exit 1
[ -f "$dir/disk.img" ] || python3 "$(dirname "$0")/mkdisk.py" "$dir/disk.img" || exit 1
exec qemu-system-x86_64 -machine q35 -cpu "${CPU:-max}" -smp "${SMP:-4}" -m "${MEM:-2G}" -net none -no-reboot \
    -drive if=pflash,format=raw,readonly=on,file="$ovmf/OVMF_CODE_4M.fd" -drive if=pflash,format=raw,file="$dir/vars.fd" \
    -drive format=raw,file=fat:rw:"$esp" \
    -drive file="$dir/disk.img",format=raw,discard=unmap,if=none,id=nvm0 -device nvme,serial=micros0,drive=nvm0 \
    -drive file="$vol",format=raw,discard=unmap,if=none,id=nvm1 -device nvme,serial=micros1,drive=nvm1${TRIM_UNIT:+,discard_granularity=$TRIM_UNIT} \
    -device isa-debug-exit,iobase=0xf4,iosize=4 -serial stdio -display none "$@"
