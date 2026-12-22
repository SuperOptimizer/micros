# micros. The kernel is freestanding C23 with a little assembly. clang and lld build it, or with MCC=path/to/mcc our own
# compiler, for every target below (in build/mcc then); the loader is clang's either way.
#   make            build/esp/EFI/BOOT/BOOTX64.EFI: the loader with the kernel inside, the one file a machine boots
#   make run        boot it in QEMU (serial on stdio; CMDLINE="..." for the kernel's command line)
#   make test       boot it with `test`: the kernel's self tests, then QEMU exits with their result
#   make crashtest  a disk as the power going at any moment could leave it, again and again (tests/crash.py)
#   make toolstest MICROC=dir MICROBUILD=dir   mcc, microbuild and git at work on micros, against what they do on Linux
#   make gittest MICROEMU=... MICROC=dir       git on micros, a clone from and a push to Linux
#   make where A="ffffffff80001234 ..."   a panic's addresses as functions and lines
CC  := clang
LD  := ld.lld
HOSTCC ?= cc
B   := build
SMP ?= 4
MEM ?= 2G
CPU ?= max
OVMF ?= /usr/share/OVMF
CMDLINE ?=

# The kernel by our own compiler, assembler and linker: MCC= where mcc is. The loader, a Windows executable, stays clang's.
# What it builds has a place of its own, so that the two never mix.
MCC ?=
ifneq ($(MCC),)
B       := build/mcc
KCC     := $(MCC)
KLD     := $(MCC) elf ld
KTARGET := --target=x86_64-linux-gnu -mno-glibc
else
KCC     := $(CC)
KLD     := $(LD)
KTARGET := --target=x86_64-unknown-none-elf -Wall -Wextra -Werror
endif
KCFLAGS := $(KTARGET) -march=x86-64-v3 -mgeneral-regs-only -mno-red-zone -mcmodel=kernel \
           -std=c23 -ffreestanding -fno-pic -fno-stack-protector -fno-omit-frame-pointer -fno-strict-aliasing \
           -O2 -g -MMD -Iinclude -Ikernel
BCFLAGS := --target=x86_64-unknown-windows -std=c23 -ffreestanding -fshort-wchar -fno-stack-protector -mno-red-zone \
           -mgeneral-regs-only -mno-stack-arg-probe -O2 -Wall -Wextra -Werror -MMD -Iinclude

UCFLAGS := --target=x86_64-unknown-none-elf -march=x86-64-v3 -std=c23 -ffreestanding -fno-pic -fno-stack-protector \
           -O2 -Wall -Wextra -Werror

KSRC := $(sort $(wildcard kernel/*.c kernel/*.S))
KOBJ := $(patsubst kernel/%,$(B)/kernel/%.o,$(KSRC))
EFI  := $(B)/esp/EFI/BOOT/BOOTX64.EFI

all: $(EFI)

$(B)/kernel/%.c.o: kernel/%.c
	@mkdir -p $(@D)
	$(KCC) $(KCFLAGS) -c $< -o $@
$(B)/kernel/%.S.o: kernel/%.S
	@mkdir -p $(@D)
	$(KCC) $(KCFLAGS) -c $< -o $@
$(B)/kernel.elf: $(KOBJ) kernel/kernel.ld
	$(KLD) -T kernel/kernel.ld -z max-page-size=4096 --gc-sections -o $@ $(KOBJ)

$(B)/boot/loader.o: boot/loader.c
	@mkdir -p $(@D)
	$(CC) $(BCFLAGS) -c $< -o $@
$(B)/boot/blob.o: boot/blob.S $(B)/kernel.elf $(B)/initrd.tar
	@mkdir -p $(@D)
	$(CC) $(BCFLAGS) -DKERNEL_ELF='"$(B)/kernel.elf"' -DINITRD='"$(B)/initrd.tar"' -c $< -o $@
$(EFI): $(B)/boot/loader.o $(B)/boot/blob.o
	@mkdir -p $(@D)
	lld-link -subsystem:efi_application -entry:efi_main -nodefaultlib -out:$@ $^

# The first files, a tar archive inside the loader: what the kernel's file system starts with. For now they are the
# test programs in /bin: tests/user with no C library at all, tests/glibc linked statically against the build machine's
# (so `make` needs a C compiler with a static libc). Anything in ROOT (a directory) goes in as well.
ROOT ?=
UPROGS := $(patsubst tests/user/%.c,$(B)/root/bin/%,$(sort $(wildcard tests/user/*.c))) \
          $(patsubst tests/glibc/%.c,$(B)/root/bin/%,$(sort $(wildcard tests/glibc/*.c)))
$(B)/obj/%.o: tests/user/%.c tests/user/u.h
	@mkdir -p $(@D)
	$(CC) $(UCFLAGS) -c $< -o $@
$(B)/root/bin/%: $(B)/obj/%.o
	@mkdir -p $(@D)
	$(LD) -static -e _start -o $@ $<
$(B)/root/bin/%: tests/glibc/%.c
	@mkdir -p $(@D)
	$(HOSTCC) -static -O2 -Wall -Wextra -o $@ $< -lm -pthread
$(B)/initrd.tar: $(UPROGS) tests/root $(wildcard tests/root/* tests/root/*/*) $(ROOT)
	cp -a --remove-destination tests/root/. $(if $(ROOT),$(ROOT)/.) $(B)/root/
	tar --format=ustar --owner=0 --group=0 -C $(B)/root -cf $@ .
.SECONDARY:

# QEMU: a q35 machine with UEFI firmware, the ESP as a directory, an NVMe disk.
$(B)/vars.fd:
	@mkdir -p $(@D)
	cp $(OVMF)/OVMF_VARS_4M.fd $@
$(B)/disk.img: tools/mkdisk.py
	@mkdir -p $(@D)
	python3 tools/mkdisk.py $@
$(B)/vol.img: # a volume of its own, /disk, for `make run`: what is put there stays
	@mkdir -p $(@D)
	python3 tools/mfs.py image $@ 1024
$(B)/testvol.img: tests/root tools/mfs.py FORCE # and one for the tests, /test, new each time
	@mkdir -p $(@D)
	python3 tools/mfs.py image $@ 160 --label test
	python3 tools/mfs.py put $@ tests/root/etc /
VOL = $(B)/vol.img
QEMU = qemu-system-x86_64 -machine q35 -cpu $(CPU) -smp $(SMP) -m $(MEM) -net none -no-reboot \
       -drive if=pflash,format=raw,readonly=on,file=$(OVMF)/OVMF_CODE_4M.fd -drive if=pflash,format=raw,file=$(B)/vars.fd \
       -drive format=raw,file=fat:rw:$(B)/esp \
       -drive file=$(B)/disk.img,format=raw,if=none,id=nvm0 -device nvme,serial=micros0,drive=nvm0 \
       -drive file=$(VOL),format=raw,if=none,id=nvm1 -device nvme,serial=micros1,drive=nvm1 \
       -device isa-debug-exit,iobase=0xf4,iosize=4 -serial stdio
run: $(EFI) $(B)/vars.fd $(B)/disk.img $(B)/vol.img
	$(QEMU) -display none -fw_cfg name=opt/micros/cmdline,string="$(CMDLINE) "
test: VOL = $(B)/testvol.img
test: $(EFI) $(B)/vars.fd $(B)/disk.img $(B)/testvol.img
	sh tests/run.sh '$(QEMU)' $(B) $(VOL)

# The power goes, hundreds of times, while a volume is written to: SEED= STEPS= CUTS=
crashtest: $(EFI)
	python3 tests/crash.py $(B) $(OVMF) "$(SEED)" $(or $(STEPS),400) $(or $(CUTS),500)

# A machine. `make usb` makes build/micros.img: write it to a USB stick whole (dd of=/dev/sdX bs=1M, or any image
# writer) and start the machine from the stick, with Secure Boot off. Its command line is the file boot/cmdline.txt,
# or USBCMD="words". `make usbtest` starts QEMU from such an image (build/usbtest.img, whose command line is
# `test poweroff`) as a machine would be: a stick on a USB controller, nothing said from outside, and a disk that is
# not the test disk, which the tests must leave as it was.
USBCMD ?=
$(B)/usbcmd.txt: boot/cmdline.txt FORCE
	@mkdir -p $(@D)
	$(if $(USBCMD),echo "$(USBCMD)" > $@,cp boot/cmdline.txt $@)
$(B)/micros.img: $(EFI) $(B)/usbcmd.txt tools/mkusb.py
	python3 tools/mkusb.py $@ EFI/BOOT/BOOTX64.EFI=$(EFI) CMDLINE.TXT=$(B)/usbcmd.txt
usb: $(B)/micros.img
	@echo "$<: $$(($$(stat -c %s $<) >> 20)) MiB, to be written to a USB stick whole"
$(B)/usbtest.img: $(EFI) tools/mkusb.py
	echo "test poweroff" > $(B)/usbtest.txt
	python3 tools/mkusb.py $@ EFI/BOOT/BOOTX64.EFI=$(EFI) CMDLINE.TXT=$(B)/usbtest.txt
usbtest: $(B)/usbtest.img
	sh tests/usb.sh $(B) $(OVMF)
FORCE:

# TCP against Linux's: micros in microemu, its cable a TAP device of this machine (root; MICROEMU= where that is).
MICROEMU ?= microemu
linuxtest: $(B)/kernel.elf $(B)/initrd.tar
	sh tests/linux.sh $(MICROEMU) $(B)

# Our own tools on micros: a volume `usr` with microc's static root file system, another with the sources of mcc and
# microbuild, which they build there; what comes out has to be what comes out on Linux (tests/tools/run.sh; as root).
MICROC ?= ../microc
MICROBUILD ?= ../microbuild
toolstest: $(EFI)
	sh tests/tools/run.sh $(MICROC) $(MICROBUILD) $(B) $(OVMF)

# git here against a git daemon on Linux, over the network (root; MICROEMU=, MICROC=).
gittest: $(B)/kernel.elf
	sh tests/git.sh $(MICROEMU) $(MICROC) $(B)

where: $(B)/kernel.elf
	llvm-addr2line -f -p -e $< $(A)
clean:
	rm -rf $(B)
.PHONY: all run test crashtest usb usbtest linuxtest toolstest gittest where clean FORCE
-include $(KOBJ:.o=.d) $(B)/boot/loader.d
