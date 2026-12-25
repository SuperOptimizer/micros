#!/bin/sh
# virtio.sh MICROEMU BUILD_DIR [MICROC]: the network of a virtual machine. What tests micros on microemu's network card tests it here on QEMU's
# virtio-net: linux.sh, git.sh (with MICROC) and, from microemu's own checkout, net.sh; and linux.sh once more over a TAP device, where the card takes over checksums and segments. They start a program that they take for microemu;
# here that is this very script, which starts QEMU for it with as much of microemu's command line as they use. Root, as for linux.sh.
here=$(cd "$(dirname "$0")" && pwd)
if [ "${1#-}" = "$1" ]; then
    emu=$1 b=$2 t=$(mktemp -d) || exit 1
    trap 'rm -rf "$t"' EXIT
    net=$(dirname "$emu")/../tests/net.sh
    ln -s "$(cd "$b" && pwd)" "$t/build"
    export LOG=virtio
    printf '#!/bin/sh\nexec sh "%s/virtio.sh" "$@"\n' "$here" > "$t/qemu" && chmod +x "$t/qemu"
    unset JIT
    sh "$here/linux.sh" "$t/qemu" "$b" > "$t/linux" 2>&1 & linux=$!
    sh "$net" "$t/qemu" "$t" > "$t/net" 2>&1 & net=$!
    # with checksums and the cutting into segments left to the other side, each way: only over a TAP device does QEMU offer that
    LOG=virtio-tap TAP=1 unshare -n sh "$here/linux.sh" "$t/qemu" "$b" > "$t/tap" 2>&1 & tap=$!
    # and by itself, with the network that QEMU makes up: an address by DHCP, and the cable pulled out and put back
    mkfifo "$t/m.in" "$t/m.out"
    : > "$b/virtio-link.log"
    cat "$t/m.out" > /dev/null & said=$!
    { n=0; while [ $n -lt 40 ] && [ "$(grep -c "answers in" "$b/virtio-link.log")" -lt 4 ]; do sleep 1; n=$((n + 1)); done; echo "set_link net off"; sleep 2; echo "set_link net on"; sleep 2; echo system_powerdown; sleep 1000; } > "$t/m.in" & hands=$!
    python3 "$here/../tools/mfs.py" image "$t/vol.img" 64 > /dev/null
    timeout 60 sh "$here/../tools/qemu.sh" "$b/esp" "$t" "$t/vol.img" -monitor "pipe:$t/m" -fw_cfg name=opt/micros/cmdline,string="ping=10.0.2.2 " \
        -netdev user,id=net -device virtio-net-pci,netdev=net,romfile= < /dev/null > "$b/virtio-link.log" 2>&1
    status=$?
    kill $hands $said
    did=$(tr -d '\r' < "$b/virtio-link.log" | sed -n 's/^.*\] net0: \(link [a-z]*\)$/\1/p; s/^.*\] net0: 10.0.2.15.24, gateway .* \(by DHCP\), .*/\1/p; s/^.*\] ping: 10.0.2.2 \(answers\) .*/\1/p' | tr '\n' ' ')
    echo "alone: $did"
    bad=0
    [ "$status $did" = "0 link up by DHCP answers answers answers answers link down link up " ] || { bad=1; echo "FAIL (status $status; the log: $b/virtio-link.log)"; }
    wait $linux || bad=1
    wait $net || bad=1
    wait $tap || bad=1
    echo "linux.sh:"; cat "$t/linux"
    echo "net.sh:"; cat "$t/net"
    echo "linux.sh, with offload:"; cat "$t/tap"
    if [ "$3" ]; then
        echo "git.sh:"
        sh "$here/git.sh" "$t/qemu" "$3" "$b" || bad=1
    fi
    [ $bad = 0 ] && echo "PASS: all of it" || echo "FAIL"
    exit $bad
fi

t=$(mktemp -d) || exit 1
trap 'kill $button $said 2> /dev/null; rm -rf "$t"' EXIT
button= said= mem=2G smp=4 initrd=
while [ $# -gt 1 ]; do
    case $1 in
    -timeout) limit=$2; shift ;;
    -net) wire=$2; shift ;;
    -initrd) initrd=$2; shift ;;
    -append) words=$2; shift ;;
    -m) mem=$2; shift ;;
    -smp) smp=$2; shift ;;
    -button) after=$2; shift ;;
    -machine) shift ;;
    esac
    shift
done
b=$(cd "$(dirname "$1")" && pwd) esp=$t/esp
net="dgram,id=net,local.type=unix,local.path=$wire,remote.type=unix,remote.path=$wire.peer"
[ "$wire" = tap1 ] && net="tap,id=net,ifname=tap1,script=no,downscript=no"
if cmp -s "$initrd" "$b/initrd.tar"; then
    esp=$b/esp
else # files of its own: they are a part of the loader, which is linked again with them, as BUILD does it
    mkdir -p "$esp/EFI/BOOT" &&
        clang --target=x86_64-unknown-none-elf -DKERNEL_ELF="\"$b/kernel.elf\"" -DINITRD="\"$initrd\"" -c "$here/../boot/blob.S" -o "$t/blob.o" &&
        ld.lld -T "$here/../boot/loader.ld" -o "$t/loader.elf" "$b/boot/head.o" "$t/blob.o" "$b/boot/loader.o" &&
        llvm-objcopy -O binary "$t/loader.elf" "$esp/EFI/BOOT/BOOTX64.EFI" || exit 1
fi
mkfifo "$t/monitor.in" "$t/monitor.out"
cat "$t/monitor.out" > /dev/null & said=$!
{ [ "$after" ] && sleep $((after + 5)) && echo system_powerdown; sleep 1000; } > "$t/monitor.in" & button=$!
python3 "$here/../tools/mfs.py" image "$t/vol.img" 64 > /dev/null || exit 1
SMP=$smp MEM=$mem timeout "${limit:-200}" sh "$here/../tools/qemu.sh" "$esp" "$t" "$t/vol.img" -monitor "pipe:$t/monitor" \
    -fw_cfg name=opt/micros/cmdline,string="$(echo "$words" | sed 's/,/,,/g') " \
    -netdev "$net" \
    -device virtio-net-pci,netdev=net,mac=02:00:6d:65:6d:75,speed=5000,romfile= < /dev/null
status=$?
[ $((status % 2)) = 1 ] && [ $status -lt 124 ] && status=$((status / 2)) # isa-debug-exit's 2 * code + 1
exit $status
