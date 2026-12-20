# micros

A micro operating system for our Vesuvius work: a kernel, drivers and loader written from scratch for the machines we
train on, and for nothing else. No legacy hardware, no general-purpose compromises: x86-64-v3 processors, UEFI, ACPI, PCI
Express, NVMe, and (to come) the network, the file system and the GPUs that nwc and mega need.

    make            # build/esp/EFI/BOOT/BOOTX64.EFI: the loader with the kernel inside, the one file a machine boots
    make run        # boot it in QEMU; CMDLINE="memmap" etc. for the kernel's command line; SMP=8 MEM=6G CPU=...
    make run CMDLINE="init=glibc"         # ... and run a program from the initrd once it is up
    make run CMDLINE="init=/init.sh" ROOT=dir   # ... with the files under dir added to the initrd
    microemu -smp 4 -initrd build/initrd.tar -append "init=glibc exit" build/kernel.elf   # the same in our own emulator
    make test       # the kernel's self tests inside QEMU, and a deliberate fault: PASS or FAIL
    make usb        # build/micros.img: what goes on a USB stick to start a real machine (see "On a real machine")
    make usbtest    # QEMU started from such an image, as a machine would be
    make where A="ffffffff80003476 ..."   # a panic's backtrace as functions and lines

Needs clang, lld, a C compiler with a static C library (`HOSTCC=`, for the test programs) and, to run it,
qemu-system-x86_64 with OVMF (`OVMF=` if it is not in /usr/share/OVMF). It has not booted on real hardware yet; "On a
real machine" is how to try, and what it will and will not do to the machine.

## What works
- **Boot:** our own UEFI loader (`boot/`). It loads the kernel's ELF (linked into the loader), builds the page tables,
  turns the firmware's memory map into ours, leaves boot services and enters the kernel. The contract between the two is
  `include/bootinfo.h`; an emulator can build that structure itself and enter the kernel with no firmware at all, and
  microemu does (with `exit` on the command line the kernel leaves the emulator when its init program ends, with that
  program's status). The command line is the file `cmdline.txt` of the volume the loader was started from
  (`boot/cmdline.txt` lists the words), then what the firmware or the emulator passes.
- **Console:** serial (115200 8N1 at the PC's first port), and text on the firmware's framebuffer (a machine with no
  serial port shows its boot log). The kernel's lines start with the time since boot; a program's output is as the
  program wrote it. Everything is kept in a log; `pager=SECONDS` shows the whole of it on the screen a page at a time,
  over and over, for a machine whose screen is all there is to read it from, and `scale=N` sets the size of the
  letters.
- **The machine, said:** boot ends with a screenful on what this machine is: its maker's name for it, the processor
  and what it has, memory, and the PCI devices by kind with the numbers a driver is chosen by.
- **Processors:** all of them (INIT/start-up IPIs, our own real-mode trampoline), each with its own GDT, TSS and
  interrupt stacks; exceptions report registers and a backtrace, then stop every processor.
- **Memory:** a buddy allocator up to 1 GiB blocks (huge pages are ordinary allocations); the kernel's address space with
  4 KiB / 2 MiB / 1 GiB mappings, device memory, guarded stacks and TLB shootdown; a small-object heap.
- **Interrupts and time:** local APIC (x2APIC or xAPIC, as firmware left a real machine), I/O APIC, MSI-X; the TSC as
  the clock, its rate from CPUID or measured against the HPET, the ACPI timer or the PIT (`clock=` picks one); a
  one-shot timer. A machine check is reported like any other fault.
- **Threads:** kernel threads on per-processor run queues, preemptive, with sleep, join and wait queues; no timer tick
  while a processor has at most one runnable thread.
- **PCI Express:** every function, from ACPI's MCFG; BARs, capabilities, MSI-X.
- **NVMe:** every namespace of every controller; reads and writes by interrupt, any number of blocks. A command that
  is never answered fails after half a minute, a lost interrupt costs a second, and the drives are told before the
  power goes.
- **Power:** off and restart through ACPI's registers (`poweroff` and `restart` on the command line, the `reboot`
  system call), and the power button, which turns the machine off cleanly. I/O memory management units that firmware left on are turned
  off, so that devices reach the memory they are given.
- **Processes:** user mode, an address space each, and Linux's x86-64 system calls by their numbers, so a static Linux
  executable runs unchanged: the test programs are linked against glibc (start-up code, thread-local storage, stdio,
  malloc from the heap and from mmap, floating point). fork, vfork and `posix_spawn`; execve with arguments, an
  environment and `#!` scripts; exit, wait and orphans; process groups and sessions as numbers. A program that breaks
  the rules (16 ways are tested) is killed with the signal Linux would send, and nothing else notices.
- **Threads in a process:** clone as pthreads uses it, each new thread on the next processor round; futexes (wait,
  wake, requeue, with times), so the C library's mutexes, condition variables, barriers, semaphores and joins work; a
  change to shared memory's mapping reaches every processor that has the address space loaded before the call
  returns; exit, exec and a fatal signal take all of a process's threads.
- **Signals:** handlers called on the program's stack or one of its own, with Linux's frame layout (registers, vector
  state, siginfo) and return through `rt_sigreturn`; masks, pending and waiting (`sigsuspend`, `sigtimedwait`); kill to
  a process, a group or one thread; SIGCHLD, SIGPIPE, faults a handler can catch; calls cut short with `EINTR` or made
  again (`SA_RESTART`); `alarm` and the real-time interval timer.
- **Files:** a tree in memory, filled from the initrd (a tar archive inside the loader, read in place until a file is
  written): directories, symbolic and hard links, rename, truncate, stat, the `*at` calls; descriptors with dup, fcntl
  and close-on-exec; pipes; `/dev/null`, `zero`, `random`, `tty`; poll and select. Mapping a file gives a private copy
  of it.
- **Terminal:** the serial port, input by interrupt, with the line discipline programs expect through termios: a line
  at a time with editing and echo, or key by key; ^C and ^\ signal the foreground process group.

`make test` checks all of that on 1 to 32 processors and 512 MiB to 6 GiB in QEMU; the programs in `tests/glibc` give
the same answers on Linux. The disk tests read every disk and write only to one that holds `tools/mkdisk.py`'s
pattern in the very blocks to be written: `make usbtest` runs them beside a disk of noise and checks that not a bit
of it changed. Beyond the tests, a static busybox is a usable shell here, typed at or from scripts:
pipelines, substitutions, redirections, background jobs, traps, ^C (`ROOT=` puts it in the initrd, `init=/bin/sh`
starts it).

Not there yet: stopping and continuing a process (^Z does nothing), moving a thread to another processor
(`sched_setaffinity` is accepted and ignored), futexes between processes that do not share an address space, epoll,
sockets, `mremap`, `/proc`, a clock that knows the date, a keyboard. Nothing in the file tree is on a disk: it is gone
at reboot.
System calls return through `iretq`; the `sysretq` fast path is not written.

## On a real machine
    make usb                                                # build/micros.img, 64 MiB
    dd if=build/micros.img of=/dev/sdX bs=1M conv=fsync     # onto the whole stick (not a partition): all on it goes

Then start the machine from the stick through the firmware's boot menu, with Secure Boot off (the loader is not
signed). The stick holds two files: `EFI/BOOT/BOOTX64.EFI`, which is all of micros, and `cmdline.txt`, the command
line, which can be edited on the stick. As shipped it says `test`.

What happens: the loader says `micros loader`, the kernel takes the screen (and the serial port, if the board has
one) and brings up every processor, lists every PCI device, attaches the NVMe drives, runs its self tests, and ends
with the lines under `---- this machine ----`. A photograph of that screen is the report; with
`pager=20` on the command line the screen then goes through the whole log, a page every 20 seconds. If something
goes wrong the last lines say what: a `panic` comes with registers and a backtrace (`make where A="..."` turns the
addresses into source lines, with the same build). A short press of the power button turns the machine off; holding
it down does so regardless.

What it does to the machine: nothing that lasts. It writes to no disk (the tests only read one that is not their
own image), sets no firmware variable and leaves the firmware's settings alone; it does reset each NVMe controller,
as any system does when it starts. With the stick out, the machine starts what it started before.

What it cannot do there yet: there is no keyboard driver, no network and no file system on a disk, so on a machine
without a serial port it can show, and that is all. Those are "Next".

## Not yet verified
Nothing has run on real hardware: no real firmware has started the loader, and every device the kernel has driven
was an emulator's. What stands in for a machine so far: QEMU started from the USB image by its UEFI firmware, and
microemu's desk machine (`microemu -machine desk`, `make desk` there), which is the first machine we mean to use as
far as its own tables and device lists describe it: the processor's name for itself with no x2APIC, no TSC-deadline
timer and no hypervisor to ask, 32 processors under that machine's APIC ids, two I/O APICs, its HPET and ACPI
registers at their addresses, its PCI tree of 69 functions behind two levels of switches, its three NVMe drives. On
it the kernel stays in xAPIC mode, measures its clock against the HPET, asks firmware for ACPI mode, passes its
tests on all 32 processors, leaves the two drives that are not its test disk as they were, and turns the machine off
by the value it read out of the DSDT; the power button and the restart work. That is the shape of the machine, not
the machine: the same tables with real firmware and real silicon behind them are still to come.

QEMU here is 8.2 without KVM, whose emulated processor has neither x2APIC nor a TSC-deadline timer. Those two paths
(`apic.c`) run, and the whole test suite passes, on microemu's small machine, under its own processor emulator and
with KVM inside an emulated machine (microemu's `make nested`). The saved vector state has only been exercised up to
AVX2 (no emulator here has AVX-512, and the first machine does). Not run at all, for want of anything that behaves
that way: a controller that loses an interrupt or never answers, an I/O MMU that firmware left on, a firmware that
moved the TSC, a machine check. Of the ways to restart only the first, the register ACPI names, has run. Futex
requeue is written and not tested: the C library the tests are linked against does not use it.

## Layout
    include/bootinfo.h   the boot protocol, shared with loaders and emulators
    boot/                the UEFI loader: efi.h (the part of UEFI it uses), loader.c, blob.S (the kernel inside it);
                         cmdline.txt, the command line a USB stick starts with
    kernel/k.h           one header for the kernel; x86.h: all the inline assembly
    kernel/entry.S       kernel entry, interrupt stubs, context switch; tramp.S: where the other processors start
    kernel/*.c           main, cpu, trap, apic, time, smp, sched; pmm, vm, kmalloc; acpi, pci, nvme; uart, fbcon, printk;
                         power (off, restart, the button), iommu, report (what the machine is; the pager)
    kernel/proc.c        processes and their threads: clone, exec, exit and wait; sys.c: system calls, and memory's
    kernel/sig.c         signals and alarms; futex.c: what the C library's locks sleep on
    kernel/fs.c          the file tree, descriptors, pipes and the file system calls; initrd.c: the archive it starts as
    kernel/tty.c         the terminal
    kernel/test.c        the self tests; tests/run.sh runs them; tools/mkdisk.py makes their disk
    tools/mkusb.py       the USB stick's image: a GPT, a FAT32 partition, the two files; tests/usb.sh starts QEMU from it
    tests/user/          programs for the tests with no C library (u.h); tests/glibc/: with the build machine's
    tests/root/          files the initrd has besides the programs (which go in /bin)

## Design
- **One kind of machine.** x86-64-v3 (the loader refuses anything older), UEFI only, a local APIC in the mode firmware
  chose, invariant TSC, MSI-X, NVMe. No BIOS boot, no PIC beyond silencing it, no ISA devices, no AML interpreter
  (the one value power-off needs from ACPI's byte code is found by its name).
- **Huge pages first.** All of physical memory is mapped once with 1 GiB pages; the page allocator hands out 2 MiB and
  1 GiB blocks as readily as 4 KiB ones. A volume or a tensor is contiguous memory with a known physical address, which
  is also exactly what a device wants for DMA.
- **Memory up front.** What a process maps is there when mmap or brk returns, zeroed, in 2 MiB pages wherever the
  request allows: a training loop takes no page faults and few TLB misses. Reserving addresses without access
  (`PROT_NONE`) costs nothing; the stack alone grows on demand. The price: a program that maps far more than it touches
  and counts on never paying for it gets `ENOMEM` here, and fork copies all of the parent's memory there and then. A
  big process starts others with vfork or `posix_spawn`, which copy nothing.
- **Linux's system calls.** Our tools are static Linux executables already; the same files should run on both.
- **Pinned threads, no tick.** A thread lives on one processor: a process's threads are dealt round the processors as
  they are made, and stay. A processor running one thread takes no timer interrupts.
- **Devices by MSI-X, queues per processor** (NVMe has one queue pair so far).
- **Plain C23.** Everything a compiler has to be special for is in `x86.h`, two `.S` files and the loader, so that mcc
  can take over from clang, and microbuild from the Makefile.

## Next
The first machine is an AMD Zen 5 desktop: 32 threads, three NVMe drives, a Realtek RTL8126 for the network, NVIDIA
GPUs, xHCI controllers with no keyboard on them, a serial header. So, in order:
1. A first start there from the USB stick, and whatever its report and its failures say.
2. Network: an RTL8126 driver (with a model of the card in microemu to write it against: QEMU has none), then
   ARP, IP, UDP and a console over them, since that machine has no keyboard; then TCP, TLS, HTTP.
3. Storage above blocks: partitions and a file system; per-processor NVMe queues, a host memory buffer for drives
   without memory of their own.
4. Our own tools running here, mcc and microbuild first, and what they turn out to ask for (epoll, `/proc`, `mremap`).
5. GPUs: PCI passthrough of BARs, DMA memory and interrupts to the process that runs nvrm.
6. xHCI and a keyboard; the real-time clock; the power button by interrupt.
