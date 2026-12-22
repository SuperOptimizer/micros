#!/bin/sh
# vfio.sh BUILD_DIR: a machine with devices for programs, and tests/glibc/vfio.c, which drives them; what that has to find is in its own words. Then
# the same machine again without `vfio` on the command line, where programs must not get any.
b=$1 t=$(mktemp -d) || exit 1
trap 'rm -rf "$t"' EXIT
tools=$(dirname "$0")/../tools
run() { # NAME CMDLINE: the log in $b/NAME.log, the status in $t/NAME.status
    mkdir "$t/$1" && python3 "$tools/mfs.py" image "$t/$1/vol.img" 64 > /dev/null || return 1
    timeout "${TEST_TIMEOUT:-300}" sh "$tools/qemu.sh" "$b/esp" "$t/$1" "$t/$1/vol.img" -fw_cfg name=opt/micros/cmdline,string="$2 " \
        -fw_cfg name=opt/ovmf/X-PciMmio64Mb,string=65536 -device edu,dma_mask=0xffffffffffff \
        -device pcie-root-port,id=p1,chassis=1 -device virtio-rng-pci,bus=p1 -device pcie-root-port,id=p2,chassis=2 -device virtio-rng-pci,bus=p2,x-pcie-flr-init=off \
        -object memory-backend-ram,id=card,size=64M,share=on -device ivshmem-plain,memdev=card -device pci-testdev,membar=16G \
        < /dev/null > "$t/raw.$1" 2>&1
    echo $? > "$t/$1.status"
    sed 's/\x1b\[[0-9;=?]*[A-Za-z]//g; s/\r//g' "$t/raw.$1" | sed -n '/^\[ *[0-9.]*\] micros$/,$p' > "$b/$1.log"
}
run vfio "init=vfio exit vfio=1af4:1044" & run vfio-off "init=vfio exit" & run vfio-gpu "init=gpu exit vfio" & wait
grep -a -h -e '^vfio' -e '\] vfio' -e panic -e '^sys:' "$b/vfio.log" "$b/vfio-off.log" "$b/vfio-gpu.log"
if [ "$(cat "$t/vfio.status")" != 1 ] || ! grep -aq '^vfio: ok$' "$b/vfio.log" || grep -aq 'no handler' "$b/vfio.log"; then echo "FAIL (qemu status $(cat "$t/vfio.status"); the log: $b/vfio.log)"; exit 1; fi
if [ "$(cat "$t/vfio-off.status")" != 1 ] || ! grep -aq '^vfio: programs have no devices here$' "$b/vfio-off.log"; then echo "FAIL ($b/vfio-off.log)"; exit 1; fi
if [ "$(cat "$t/vfio-gpu.status")" != 3 ] || ! grep -aq '^no NVIDIA GPU here$' "$b/vfio-gpu.log"; then echo "FAIL ($b/vfio-gpu.log)"; exit 1; fi
echo PASS
