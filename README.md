# micros

A micro operating system for our Vesuvius work: a kernel, drivers and loader written from scratch for the machines we
train on, and for nothing else. No legacy hardware, no general-purpose compromises: x86-64-v3 processors, UEFI, ACPI, PCI
Express, NVMe, and (to come) the network, the file system and the GPUs that nwc and mega need.

    make            # build/esp/EFI/BOOT/BOOTX64.EFI: the loader with the kernel inside, the one file a machine boots
    make run        # boot it in QEMU; CMDLINE="memmap" etc. for the kernel's command line; SMP=8 MEM=6G CPU=...
    make run CMDLINE="init=glibc"         # ... and run a program from the initrd once it is up
    microemu -smp 4 -initrd build/initrd.tar -append "init=glibc exit" build/kernel.elf   # the same in our own emulator
    make test       # the kernel's self tests inside QEMU, and a deliberate fault: PASS or FAIL
    make where A="ffffffff80003476 ..."   # a panic's backtrace as functions and lines

Needs clang, lld, a C compiler with a static C library (`HOSTCC=`, for one of the test programs) and, to run it,
qemu-system-x86_64 with OVMF (`OVMF=` if it is not in /usr/share/OVMF). On a real
machine: copy `build/esp/EFI` onto a FAT-formatted USB stick or the EFI system partition and boot it from the firmware's
menu. It has not booted on real hardware yet; see "Not yet verified".

## What works
- **Boot:** our own UEFI loader (`boot/`). It loads the kernel's ELF (linked into the loader), builds the page tables,
  turns the firmware's memory map into ours, leaves boot services and enters the kernel. The contract between the two is
  `include/bootinfo.h`; an emulator can build that structure itself and enter the kernel with no firmware at all, and
  microemu does (with `exit` on the command line the kernel leaves the emulator when its init program ends, with that
  program's status).
- **Console:** serial, and text on the firmware's framebuffer (a machine with no serial port shows its boot log).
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
  executable runs unchanged: the test suite runs one linked against glibc (start-up code, thread-local storage, stdio,
  malloc from the heap and from mmap, floating point). So far that is memory (mmap, munmap, mprotect, brk, madvise),
  time, random numbers, the console as standard output, and exit; a program that breaks the rules (16 ways are tested)
  is killed with the signal Linux would send, and nothing else notices. Programs come from the initrd, a tar archive
  inside the loader.

`make test` checks all of that on 1 to 8 processors and 512 MiB to 6 GiB in QEMU.

Not there yet, so most real programs do not run yet: files, more than one thread in a process, fork and exec, pipes,
signal handlers, a terminal. System calls return through `iretq`; the `sysretq` fast path is not written.

## Not yet verified
QEMU here is 8.2 without KVM, whose emulated processor has neither x2APIC nor a TSC-deadline timer. The kernel prefers
both on a real processor; those two paths (`apic.c`) run, and the whole test suite passes, in microemu on Linux's KVM,
but so far only with KVM itself inside an emulated machine (microemu's `make nested`). Nothing has run on real
hardware. The saved vector state has only been exercised up to AVX2 (no AVX-512 in this QEMU).

## Layout
    include/bootinfo.h   the boot protocol, shared with loaders and emulators
    boot/                the UEFI loader: efi.h (the part of UEFI it uses), loader.c, blob.S (the kernel inside it)
    kernel/k.h           one header for the kernel; x86.h: all the inline assembly
    kernel/entry.S       kernel entry, interrupt stubs, context switch; tramp.S: where the other processors start
    kernel/*.c           main, cpu, trap, apic, time, smp, sched; pmm, vm, kmalloc; acpi, pci, nvme; uart, fbcon, printk
    kernel/proc.c        processes and system calls; initrd.c: the files they are loaded from
    kernel/test.c        the self tests; tests/run.sh runs them; tools/mkdisk.py makes their disk
    tests/user/          programs for the tests with no C library (u.h); tests/glibc/: one with the build machine's

## Design
- **One kind of machine.** x86-64-v3 (the loader refuses anything older), UEFI only, x2APIC, invariant TSC, MSI-X, NVMe.
  No BIOS boot, no PIC or PIT beyond silencing them, no ISA devices, no AML interpreter.
- **Huge pages first.** All of physical memory is mapped once with 1 GiB pages; the page allocator hands out 2 MiB and
  1 GiB blocks as readily as 4 KiB ones. A volume or a tensor is contiguous memory with a known physical address, which
  is also exactly what a device wants for DMA.
- **Memory up front.** What a process maps is there when mmap or brk returns, zeroed, in 2 MiB pages wherever the
  request allows: a training loop takes no page faults and few TLB misses. Reserving addresses without access
  (`PROT_NONE`) costs nothing; the stack alone grows on demand. The price: a program that maps far more than it touches
  and counts on never paying for it gets `ENOMEM` here.
- **Linux's system calls.** Our tools are static Linux executables already; the same files should run on both.
- **Pinned threads, no tick.** A thread lives on one processor. A processor running one thread takes no timer interrupts.
- **Devices by MSI-X, queues per processor** (NVMe has one queue pair so far).
- **Plain C23.** Everything a compiler has to be special for is in `x86.h`, two `.S` files and the loader, so that mcc
  can take over from clang, and microbuild from the Makefile.

## Next
1. Files and the rest of a process's life: a file-descriptor table, an in-memory file system filled from the initrd,
   pipes, a terminal on the serial port; fork, exec and wait; threads and futexes; signal handlers. Then a shell, mcc
   and microbuild can run here.
2. Network: a NIC driver (virtio-net first, then the cards in our machines) and TCP/IP, TLS, HTTP.
3. Storage above blocks: partitions and a file system; per-processor NVMe queues and larger device pages.
4. GPUs: PCI passthrough of BARs, DMA memory and interrupts to the process that runs nvrm.
5. xHCI and a keyboard; ACPI power-off and reset through UEFI runtime services; the real-time clock.
