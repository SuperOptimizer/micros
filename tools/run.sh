#!/bin/sh
# run.sh [WORDS]: builds micros and boots it in QEMU, with WORDS for the kernel's command line. MCC=, ROOT= as for microbuild, SMP=, MEM=,
# CPU= as for qemu.sh. VOL= a volume for it to have; without, build/vol.img, /disk there, where what is put stays.
cd "$(dirname "$0")/.." && microbuild || exit 1
b=build
[ -z "$MCC$SELF" ] || b=build/mcc
vol=${VOL:-$b/vol.img}
[ -f "$vol" ] || python3 tools/mfs.py image "$vol" 1024 || exit 1
exec sh tools/qemu.sh "$b/esp" "$b" "$vol" -fw_cfg name=opt/micros/cmdline,string="$* "
