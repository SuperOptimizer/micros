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
    make where A="ffffffff80003476 ..."   # a panic's backtrace as functions and lines

Needs clang, lld, a C compiler with a static C library (`HOSTCC=`, for the test programs) and, to run it,
qemu-system-x86_64 with OVMF (`OVMF=` if it is not in /usr/share/OVMF). On a real
machine: copy `build/esp/EFI` onto a FAT-formatted USB stick or the EFI system partition and boot it from the firmware's
menu. It has not booted on real hardware yet; see "Not yet verified".

## What works
- **Boot:** our own UEFI loader (`boot/`). It loads the kernel's ELF (linked into the loader), builds the page tables,
  turns the firmware's memory map into ours, leaves boot services and enters the kernel. The contract between the two is
  `include/bootinfo.h`; an emulator can build that structure itself and enter the kernel with no firmware at all, and
  microemu does (with `exit` on the command line the kernel leaves the emulator when its init program ends, with that
  program's status).
- **Console:** serial, and text on the firmware's framebuffer (a machine with no serial port shows its boot log). The
  kernel's lines start with the time since boot; a program's output is as the program wrote it.
- **Processors:** all of them (INIT/start-up IPIs, our own real-mode trampoline), each with its own GDT, TSS and
  interrupt stacks; exceptions report registers and a backtrace, then stop every processor.
- **Memory:** a buddy allocator up to 1 GiB blocks (huge pages are ordinary allocations); the kernel's address space with
  4 KiB / 2 MiB / 1 GiB mappings, device memory, guarded stacks and TLB shootdown; a small-object heap.
- **Interrupts and time:** local APIC (x2APIC or xAPIC), I/O APIC, MSI-X; the TSC as the clock; a one-shot timer.
- **Threads:** kernel threads on per-processor run queues, preemptive, with sleep, join and wait queues; no timer tick
  while a processor has at most one runnable thread.
- **PCI Express:** every function, from ACPI's MCFG; BARs, capabilities, MSI-X.
- **NVMe:** reads and writes by interrupt, any number of blocks.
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

`make test` checks all of that on 1 to 8 processors and 512 MiB to 6 GiB in QEMU; the programs in `tests/glibc` give
the same answers on Linux. Beyond the tests, a static busybox is a usable shell here, typed at or from scripts:
pipelines, substitutions, redirections, background jobs, traps, ^C (`ROOT=` puts it in the initrd, `init=/bin/sh`
starts it).

Not there yet: stopping and continuing a process (^Z does nothing), moving a thread to another processor
(`sched_setaffinity` is accepted and ignored), futexes between processes that do not share an address space, epoll,
sockets, `mremap`, `/proc`, a clock that knows the date. Nothing in the file tree is on a disk: it is gone at reboot.
System calls return through `iretq`; the `sysretq` fast path is not written.

## Not yet verified
QEMU here is 8.2 without KVM, whose emulated processor has neither x2APIC nor a TSC-deadline timer. The kernel prefers
both on a real processor; those two paths (`apic.c`) run, and the whole test suite passes, in microemu on Linux's KVM,
but so far only with KVM itself inside an emulated machine (microemu's `make nested`). Nothing has run on real
hardware. The saved vector state has only been exercised up to AVX2 (no AVX-512 in this QEMU). Futex requeue is
written and not tested: the C library the tests are linked against does not use it.

## Layout
    include/bootinfo.h   the boot protocol, shared with loaders and emulators
    boot/                the UEFI loader: efi.h (the part of UEFI it uses), loader.c, blob.S (the kernel inside it)
    kernel/k.h           one header for the kernel; x86.h: all the inline assembly
    kernel/entry.S       kernel entry, interrupt stubs, context switch; tramp.S: where the other processors start
    kernel/*.c           main, cpu, trap, apic, time, smp, sched; pmm, vm, kmalloc; acpi, pci, nvme; uart, fbcon, printk
    kernel/proc.c        processes and their threads: clone, exec, exit and wait; sys.c: system calls, and memory's
    kernel/sig.c         signals and alarms; futex.c: what the C library's locks sleep on
    kernel/fs.c          the file tree, descriptors, pipes and the file system calls; initrd.c: the archive it starts as
    kernel/tty.c         the terminal
    kernel/test.c        the self tests; tests/run.sh runs them; tools/mkdisk.py makes their disk
    tests/user/          programs for the tests with no C library (u.h); tests/glibc/: with the build machine's
    tests/root/          files the initrd has besides the programs (which go in /bin)

## Design
- **One kind of machine.** x86-64-v3 (the loader refuses anything older), UEFI only, x2APIC, invariant TSC, MSI-X, NVMe.
  No BIOS boot, no PIC or PIT beyond silencing them, no ISA devices, no AML interpreter.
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
1. Our own tools running here, mcc and microbuild first, and what they turn out to ask for (epoll, `/proc`, `mremap`).
2. Network: a NIC driver (virtio-net first, then the cards in our machines) and TCP/IP, TLS, HTTP.
3. Storage above blocks: partitions and a file system; per-processor NVMe queues and larger device pages.
4. GPUs: PCI passthrough of BARs, DMA memory and interrupts to the process that runs nvrm.
5. xHCI and a keyboard; ACPI power-off and reset through UEFI runtime services; the real-time clock.
