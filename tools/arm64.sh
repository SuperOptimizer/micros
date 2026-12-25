#!/bin/sh
# arm64.sh [DIR]: the kernel for AArch64, into DIR (build/arm64): Image, which is what boot loaders for Linux start, and kernel.elf.
# FILES=an archive (tar) to have inside, as the first files where the boot loader brings none. clang and lld. The x86-64 build (BUILD) knows nothing of it, and it takes from there the sources that are not about a PC.
set -e
cd "$(dirname "$0")/.."
o=${1:-build/arm64}
mkdir -p "$o/obj"
F="--target=aarch64-unknown-none-elf -Wall -Wextra -Werror -Wno-sign-compare -std=c23 -ffreestanding -fno-stack-protector -O2 -march=armv8.2-a -mgeneral-regs-only -mcmodel=small
   -fno-pic -fno-omit-frame-pointer -fno-strict-aliasing -fsigned-char -mno-outline-atomics -g -Iinclude -Ikernel"
pids=
for s in kernel/*.c kernel/arm64/*.c kernel/arm64/*.S; do
    case $s in kernel/cpu.c | kernel/apic.c | kernel/acpi.c | kernel/iommu.c | kernel/power.c | kernel/fwcfg.c | kernel/uart.c) continue ;; esac
    n=$o/obj/$(echo "$s" | tr / _ | sed 's/\.[cS]$//').o
    case $s in */files.S) [ -z "$FILES" ] || set -- "-DFILES=\"$FILES\"" ;; *) set -- ;; esac
    clang $F "$@" -c "$s" -o "$n" &
    pids="$pids $!" objs="$objs $n"
done
for p in $pids; do wait "$p" || bad=1; done
[ -z "$bad" ] || exit 1
ld.lld -T kernel/arm64/kernel.ld -z max-page-size=4096 --gc-sections -o "$o/kernel.elf" $objs
llvm-objcopy -O binary "$o/kernel.elf" "$o/Image"
