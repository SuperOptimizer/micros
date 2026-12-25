# micros

A micro operating system for our Vesuvius work: a kernel, drivers and loader written from scratch for the machines we
train on, and for nothing else. No legacy hardware, no general-purpose compromises: x86-64-v3 processors, UEFI, ACPI, PCI
Express, NVMe with a file system on it, the network card of the first machine and that of a virtual one with TCP over them, and (to come) the GPUs
that nwc and mega need.

    microbuild                      # build/esp/EFI/BOOT/BOOTX64.EFI: the loader with the kernel inside, the one file a machine boots
    MCC=../microc/build/stage0/mcc microbuild      # kernel and loader by our own compiler, in build/mcc; goes with everything below
    sh tools/run.sh                 # build it and boot it in QEMU; words after that are the kernel's command line; SMP=8 MEM=6G CPU=...
    NET=user,hostfwd=tcp::8080-:80 sh tools/run.sh ...   # it is on a network that QEMU makes up; and here its port 80 is this machine's 8080
    sh tools/run.sh init=glibc      # ... and run a program from the initrd once it is up
    ROOT=dir sh tools/run.sh init=/init.sh         # ... with the files under dir added to the initrd
    microemu -smp 4 -initrd build/initrd.tar -append "init=glibc exit" build/kernel.elf   # the same in our own emulator
    microbuild test :selftest       # the kernel's self tests inside QEMU, a restart that must find the files again, and a deliberate fault
    microbuild test :crashtest      # the power goes, well over a thousand times, while a volume is written to
    microbuild test :ext4test :crashtest4   # the same for ext4, judged by Linux's e2fsck (needs e2fsprogs)
    microbuild :usb                 # build/micros.img: what goes on a USB stick to start a real machine (see "On a real machine")
    microbuild test :usbtest        # QEMU started from such an image, as a machine would be
    microbuild test :keyboardtest   # a USB keyboard, typed on, pulled out and put in again, behind hubs
    microbuild test :screentest     # the terminals on the screen, typed at, and read from pictures of it
    microbuild test :sixtest        # IPv6 on a wire, with a router and two machines at the other end (as root over a TAP device, too)
    microbuild test :vfiotest       # devices driven by programs: QEMU's teaching device and four others
    microbuild test -j 1            # those four, one after another
    MICROC=../microc MICROBUILD=../microbuild microbuild test //tests:tools   # as root: mcc, microbuild and git at work here, against Linux
    MICROEMU=... microbuild test //tests:linux     # as root: micros in microemu, its TCP against this machine's Linux, on a good line and a bad one
    MICROEMU=... MICROC=../microc microbuild test //tests:git   # as root: git here, clones from and pushes to this machine's Linux
    llvm-addr2line -f -p -e build/kernel.elf ffffffff80003476 ...   # a panic's backtrace as functions and lines
    make net MICROS=$PWD            # in microemu's directory: this kernel on the network, through the first machine's card (which QEMU does not have)
    MICROEMU=... MICROC=../microc microbuild test //tests:virtio   # as root: the last three again in QEMU, through a virtual machine's card

`BUILD` says how it is built, `tests/BUILD` has the tests that need root and other checkouts. Settings are environment variables, as
above. A test's output is in `build/.mb/test/`, and on the terminal if it fails; a pass is never taken from the cache.
[microbuild](https://github.com/SuperOptimizer/microbuild) is one static program: `make MCC=...` in its directory makes it.

Needs microbuild, clang, lld, a C compiler with a static C library (`HOSTCC=`, for the test programs) and, to run it,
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
  over and over, for a machine whose screen is all there is to read it from, `turn=90` turns the text a quarter to the right, for a panel that is mounted a quarter to the left, and `scale=N` sets the size of the
  letters. `heat=N` pretends N degrees more than the sensors say, to see what an RG Cube does when it gets hot (its fan, less work, off at 105), and
  `heat=wave` one more each second up to 100 and back.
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
  while a processor has at most one runnable thread. A processor with nothing to do takes a process's thread that waits its turn
  on another. A thread can be bound to some of them (`sched_setaffinity`). Niceness is the length of a turn. One with a real-time priority (`SCHED_FIFO`, `SCHED_RR`) goes before
  all without, on its processor; `SCHED_DEADLINE` there is not.
- **PCI Express:** every function, from ACPI's MCFG; BARs, capabilities, MSI-X.
- **Devices for programs:** a program can drive a PCI device itself, which is how the GPUs are to be driven. The interface is Linux's
  (VFIO, the kind without an I/O MMU): `/dev/vfio`, the device as an open file, its BARs read and written or mapped (a card's memory also with
  writes combined, as Linux's `resourceN_wc` in the device's directory: which of the two, the first use decides until the device is closed), up to 64 MSI-X
  interrupts or one MSI as eventfds, a reset; `/sys/bus/pci/devices` to find it by and `/proc/self/pagemap` to tell it where memory is. It has to be asked for on the command line, as
  such a program can do anything to the machine: `vfio` for every device the kernel has no driver for, `vfio=1af4:1044,...` to take some from the kernel as well.
  `gpu` (`user/gpu.c`) finds NVIDIA's cards that way and asks them what they are. See "A GPU in a virtual machine".
- **Locks on files:** `flock`, and `fcntl`'s on parts of a file, by process and by open file (`F_OFD_SETLK`), with waiting, `EDEADLK`, and
  what Linux takes away when a file is closed.
- **Keyboards:** on any xHCI controller, directly or behind hubs, put in and pulled out at any time; the layout is the American one. What is
  typed goes to the terminal that is seen: the console, as what comes over the serial port does, or one of those below. The first key ends `pager=`.
- **Terminals on the screen:** `/dev/tty1` to `tty11`, as on Linux (`kernel/tty.c`, `kernel/fbcon.c`), each with what is on it: Alt and F1 to F11 show one, Alt and F12 the console with
  what the kernel says. The first program that writes to one of them turns the screen to it. They understand what Linux's do (`TERM=linux`): sixteen colours, regions that
  scroll, UTF-8, as far as the font has it (ASCII, lines and blocks; other letters without their accents). A program can ask which is seen and choose another (`VT_ACTIVATE`), but not draw on the
  screen itself, load a font or a layout of the keys, or have a say in the turning (`VT_PROCESS`), so no graphical desktop.
- **NVMe:** every namespace of every controller; reads and writes by interrupt, any number of blocks, a large
  request as many commands at once. Each processor has a queue of its own, where the drive has enough. A command
  that is never answered fails after half a minute, a lost interrupt costs a second, and the drives are told before the power goes.
  A drive without memory of its own gets some of ours to keep its map of blocks in (the host memory buffer): what it asks for, up to 128 MiB
  and a 32nd of the machine's memory. It has it until the machine is turned off; `hmb=off` gives none.
- **Power:** off and restart through ACPI's registers (`poweroff` and `restart` on the command line, the `reboot`
  system call), and the power button, which turns the machine off cleanly. I/O memory management units that firmware left on are turned
  off, so that devices reach the memory they are given.
- **Processes:** user mode, an address space each, and Linux's x86-64 system calls by their numbers, so a static Linux
  executable runs unchanged: the test programs are linked against glibc (start-up code, thread-local storage, stdio,
  malloc from the heap and from mmap, floating point). What a program only reads or runs is in memory once for all
  processes that run it, and for the next: starting mcc (7 MB) from a shell takes 3 ms in QEMU without KVM, where
  copying it took 38. `mremap` moves pages, not what is in them. What `madvise` says a child is not to have (`MADV_DONTFORK`), fork leaves out. Memory
  mapped shared (`MAP_SHARED | MAP_ANONYMOUS`) is the same for a process and the children it makes, and locks and semaphores in it work between them. fork, vfork and `posix_spawn`; execve with arguments, an
  environment and `#!` scripts; exit, wait and orphans; process groups and sessions as numbers. A program that breaks
  the rules (16 ways are tested) is killed with the signal Linux would send, and nothing else notices.
- **Threads in a process:** clone as pthreads uses it, each new thread on the next processor round; futexes (wait,
  wake, requeue, with times), so the C library's mutexes, condition variables, barriers, semaphores and joins work; a
  change to shared memory's mapping reaches every processor that has the address space loaded before the call
  returns; exit, exec and a fatal signal take all of a process's threads.
- **Debuggers** (`ptrace`, `kernel/trace.c`): what `gdb` and `strace` do works, for programs with threads and children too: stops at signals, system calls (which may be changed or
  left out), new children and programs, single steps, breakpoints, the processor's debug registers for watchpoints, all registers, memory (`/proc/PID/mem`, `process_vm_readv`).
- **Signals:** handlers called on the program's stack or one of its own, with Linux's frame layout (registers, vector
  state, siginfo) and return through `rt_sigreturn`; masks, pending and waiting (`sigsuspend`, `sigtimedwait`); kill to
  a process, a group or one thread; SIGCHLD, SIGPIPE, faults a handler can catch; calls cut short with `EINTR` or made
  again (`SA_RESTART`), with what is left of their time; `alarm` and all interval timers, also by processor time used; real-time signals wait in line; `SIGIO` (`kernel/sigio.c`).
  A program that a signal ends leaves a core file, where `ulimit -c` allows it (`kernel/core.c`; `core_pattern` as on Linux, but for one that names a program).
- **Files on disks:** volumes in our own format (`include/mfs.h`), found on any partition (of a GPT or of an older table), or disk without
  partitions, by their own mark, and put at `/LABEL`; no other partition is touched, and finding one writes nothing
  (`mount=off` leaves them alone too). They hold what the tree in memory does, and every call works on them alike.
  After a power cut a volume is as it was at some moment, never in between: nothing to repair, no check to run. What
  `fsync`, `fdatasync`, `sync` or `syncfs` returned from is there; the rest follows within some five seconds, and
  before the kernel turns the machine off. What has been read or waits to be written is kept in up to an eighth of
  memory (`cache=MiB`). What a program will want next of a file it goes through is read ahead
  of it, up to 4 MiB, for any number of readers of one file at once. A program that opens a file with `O_DIRECT`
  has what it reads put into its own memory by the drive, and what it writes taken from there, past the cache and with no copy, where place and
  memory are aligned to 4 KiB (the rest goes through the cache). The two ways can be mixed: neither ever reads what is out of
  date. Any number of threads write over parts of one file at once like that; what makes a file longer goes one at a time. `O_SYNC` and
  `O_DSYNC`: a write returns when it is there to stay. A disk that fails to write is not written to again, and programs get `EIO`.
  An SSD is told what is free (TRIM): some ten seconds after a file is gone, in the background, and before the kernel turns the
  machine off. `trim=SECONDS` is another time, `trim=off` never; `fstrim`'s call (`FITRIM`) tells it of everything that is free, as after
  many starts, or on a volume made on Linux. `tools/mfs.py` makes volumes
  on Linux, checks them and copies files in and out.
- **ext4** (`kernel/ext4.c`), read and written, for disks that Linux made or is to have back: `mount -t ext4`, `root=LABEL=name` or `root=UUID=...`, or with `mount=all`
  every one that is found, at `/LABEL`; without being asked the kernel touches none. All that is said above of volumes holds for them. Changes go through ext4's own journal, so after a
  power cut Linux can take the disk over, or micros can after Linux; unmounting and `poweroff` leave it clean. Known: blocks of 4 KiB, extents, checksums or not,
  64 bit, `flex_bg`, `meta_bg`, `orphan_file`; files with the old indirect blocks. A disk with something else (`bigalloc`, `inline_data`, encryption, quotas, `casefold`,
  fast commits), and one without extents (ext2, ext3), is left alone, and the kernel says why. An indexed directory loses its index when it changes (`e2fsck -D` makes
  one); attributes of files with names are kept, but not shown.
  It gets larger while it is mounted (`resize2fs`, `lvextend -r`), as far as `mkfs.ext4` left room for: a thousand times what it was, as a rule.
- **FAT** (`kernel/fat.c`), 12, 16 and 32, with long names: `mount -t vfat`, as for `/boot/efi`, which Ubuntu mounts at every start, and for USB sticks; never without being asked. `uid=`, `gid=`, `umask=`, `fmask=`,
  `dmask=` and `quiet` are as on Linux, names are UTF-8, and "a" is "A". `fsync` and `sync` can be relied on, and after a power cut the most that is left wrong is clusters that are nobody's, or a file that was being renamed with
  both its names. Not here: names of more than 255 bytes.
- **exFAT**, by the same means: `mount -t exfat`, as the larger sticks and cameras' cards have it, with files of more than 4 GiB. What belongs to one name is kept in one sector where that is possible, so that a power cut leaves all of it or nothing. Of a file that was given room and never written to the end, the rest is written as zeroes when the volume is mounted. Clusters of more than 1 MiB are not known.
- **Volumes from within:** every disk and partition is a file in `/dev` (`/dev/nvme0n1p4`; `/proc/partitions` lists them), read and
  written as on Linux, any bytes at any place. `mount` and `umount` are Linux's calls: a volume goes to `/LABEL`, or in place of
  any directory, and `/proc/mounts` says which are where. One that somebody has a file of open, or is in, stays (`EBUSY`); when it
  goes, all of it is on the disk. What is mounted nobody can write to by its device, nor mount what somebody has open to write. `vol` does
  all of it (`user/vol.c`):

      vol                                 # every disk and partition, and what is on it
      vol table nvme0n1                   # a partition table with nothing in it, for a new disk
      vol add nvme0n1 200G                # a partition of so much, or of `all`: where there is room, under the first number that is free
      vol remove nvme0n1p4                # it gives its place back
      vol make nvme0n1p4 work             # an empty volume; if there is something already it refuses (as do table and remove), and --force is how to insist
      vol mount nvme0n1p4                 # at /work
      vol unmount /work

  A disk that fails while a volume on it is unmounted: that says so (`EIO`), and the volume is still there to be read; asked again it goes as it is.
  No partition is moved or altered by adding or removing another, whoever made it; a power cut leaves the table from before or the one after. While a volume
  on a disk is mounted, or somebody has a partition of it open, its table stays as it is. A program that writes a table itself tells the kernel as on
  Linux (`BLKRRPART`).
- **Mounts as on Linux:** beside volumes, `tmpfs` (which holds no more than its `size=`), `proc`, `sysfs`, `devtmpfs`, `devpts` and `cgroup2`; a directory in a second place
  (`MS_BIND`, with what is mounted below it or not), one moved, read-only or without devices, programs or setuid; what is mounted at one place showing up at others
  (shared, slave, private), `umount` of what is still in use (`MNT_DETACH`), `pivot_root`; also in steps, by open files (`fsopen`, `fsmount`, `open_tree`, `move_mount`, `mount_setattr`; `kernel/mountfd.c`). A process may have mounts of its own (`unshare`, `clone` and `setns` with
  `CLONE_NEWNS`). `root=nvme0n1p2`, or `root=LABEL=name`, on the command line makes a volume `/`, and `init=` says which program on it is first.
- **For a service manager:** control groups (`cgroup2`: what belongs together, whether any of it still runs, ending all of it; and how much it may have, of memory, of threads, of a
  processor's time: `memory.max`, `pids.max`, `cpu.max` and what goes with them. `cpu.weight` is the length of its threads' turns, not a share for all of them together; what files on disks have in the cache is on nobody's account), `inotify`, netlink (events of devices, among programs as well; the cards, addresses and routes, to be asked for, set and heard about; which sockets there are), what the kernel has said
  (`/dev/kmsg`, `/proc/kmsg`, `syslog`), timers that say when the clock is set.
- **Files in memory:** a tree filled from the initrd (a tar archive inside the loader, read in place until a file is
  written): directories, symbolic and hard links, rename, truncate, stat, the `*at` calls; descriptors with dup, fcntl
  and close-on-exec; pipes, with `splice`, `tee` and `vmsplice` (`kernel/pipe.c`; what goes through them is copied); files without a name until they get one (`O_TMPFILE`), holes and where they are (`fallocate`, `SEEK_HOLE`), leases (`kernel/lease.c`), files by handle on volumes; `/dev/null`, `zero`, `random`, `tty`; poll, select and epoll (level, edge, one-shot, one inside another), eventfd. Mapping a file gives a private copy
  of it, or with `MAP_SHARED` its own pages, to write to as well; `memfd_create` makes a file without a name, which can be sealed. A file on a volume that is mapped shared (`kernel/share.c`) is the disk cache's own
  pages: whoever reads, writes or maps it sees the same at once, and what is written through a mapping goes to the disk like everything else, after some seconds or at `msync` or `fsync`.
- **squashfs** (`kernel/squash.c`), as snaps and live systems are packed: zlib, xz, LZO, LZ4 and Zstandard (`kernel/unpack.c`), attributes too. `microbuild test :squashtest` has Linux pack a tree in each way, and mounts it, and 200 damaged ones.
- **Keyrings** (`kernel/keys.c`): `add_key`, `request_key` and `keyctl`, of a thread, a process, a session and a user, as `pam_keyinit`, Kerberos and container runtimes use them. `request_key` only finds what is there; nobody is started to get it.
- **FUSE** (`kernel/fuse.c`): file systems whose server is a program: sshfs, ntfs-3g, bindfs and fuse-overlayfs as Ubuntu has them, for users as well (`fusermount3`). A walk through the tree never waits for the server with the tree locked: it stops, asks, and begins again. Contents go straight to and from the server; what is mapped or run is fetched first, all of it. Mapping such a file shared, to write to it, is not there. `served` is a server and its user in one, and passes on Linux too.
- **Disks made of other disks, or of files.** LVM's volumes (`kernel/dm.c`: Linux's "device mapper", of which there are `linear`, `striped`, `crypt`, `zero` and `error`): Ubuntu's `lvm2` makes, resizes, renames and removes them. Those that are
  there when the machine starts the kernel finds by itself, so that `/` may be on one, as Ubuntu Server's installer has it: `root=/dev/mapper/ubuntu--vg-ubuntu--lv`, or by its label. Not: mirrors, snapshots, thin
  volumes. Enciphered disks (LUKS 1 and 2, `kernel/crypt.c`) as `cryptsetup` makes them unless told otherwise, AES in XTS mode, by the processor's own instructions, on AArch64 too; not for `/`, as nobody asks for the pass phrase at the start. And files as disks (`/dev/loop*`, `kernel/loop.c`), for `losetup` and `mount -o loop`, with their partitions; what goes there does not go through the cache twice.
- **Cards whose other end is a program** (`/dev/net/tun`, `kernel/tun.c`), as programs for private networks have them: `tun` and `tap`, `ip tuntap`. Whole packets with their checksums only: nothing is left to the other end to cut up.
- **Swap** (`kernel/swap.c`): `swapon` and `swapoff`, on a partition or a file on a volume, with priorities. When memory gets short, what a process has for itself and has not used for a while goes there; not what it shares, nor
  what is in `tmpfs`. `madvise(MADV_PAGEOUT)` sends it at once. When there is no more of either, the process that has most ends, as `oom_score_adj` has it, and the kernel's log says so.
- **What `chattr` and `lsattr` are about:** files that nobody may change (`+i`) or only add to (`+a`), without access times (`+A`) or not to be dumped (`+d`), on ext4 and on our own volumes.
- **`io_uring`** (`kernel/uring.c`): files, sockets, times, requests that hang together, giving up. Not: buffers that the ring chooses, `splice`, several answers to one `accept` or `recv`. It is there for programs
  that ask for it: with one request at a time a plain call is as fast, and for many on a fast disk threads with plain calls are faster still.
- **Sockets within the machine** (`AF_UNIX`, `kernel/local.c`): streams, packets (`SOCK_SEQPACKET`) and datagrams, by a name in the tree or in none (Linux's "abstract" ones), or as a `socketpair`;
  open files that go along with what is written (`SCM_RIGHTS`), who is at the other end (`SO_PEERCRED`) or sent it (`SO_PASSCRED`), timeouts. And a process as an open file, to wait for its end with `poll` (`pidfd_open`).
- **`/proc`, as much as our tools ask for:** `cpuinfo` (with the features under Linux's names, which is how
  `-march=native` finds them), `meminfo`, `self/exe`, `maps` and `smaps` (`kernel/areas.c`). Processes and threads know the processor time they took, their
  own and the kernel's for them: `time`, `times`, `getrusage`, `wait4`, the CPU clocks. The clock is read without a system call (the vDSO, `kernel/vdso_image.S`).
- **`/sys`, as udev and those who ask it need it** (`kernel/sysdev.c`): PCI devices, disks and partitions, network cards, terminals, processors, each with its `uevent`, by where it
  hangs and by its kind; whoever listens hears of what comes, goes or gets another name.
- **Terminal:** the serial port (`/dev/console`, and `/dev/ttyS0`), input by interrupt, with the line discipline programs expect through termios: a line
  at a time with editing and echo, or key by key; ^C and ^\ signal the foreground process group.
- **Network:** drivers for the Realtek RTL8126 (5 Gb/s) and for `virtio-net`, the card of a virtual machine (QEMU, KVM; the form of
  version 1 and later, over PCI), and over either Ethernet, ARP, IPv4, IPv6, ICMP echo both ways, UDP
  and TCP; the loopback address, which needs no card. An address from the command line (`ip=192.0.2.5/24
  gw=192.0.2.1`) or, with none given, by DHCP, renewed at half its time. **Names** are looked up by programs, as on Linux: whom to
  ask is in `/etc/resolv.conf`, which leads to `/proc/net/pnp`, and that says what DHCP named or the command line
  (`dns=192.0.2.1,192.0.2.2`), unless the initrd brings a file of its own. With a volume as `/` (`root=`) the network is left to the programs on it, unless
  `ip=` is given (`ip=dhcp` for DHCP by the kernel), too. **Set up by programs,** as on Linux: addresses (some for a time only), routes with metrics, cards' names, up and
  down, by netlink or `ioctl`, several cards at once (`kernel/ifaces.c`); packets as they come and go with a BPF filter (`AF_PACKET`), raw IP and echo sockets
  (`kernel/packet.c`); `/proc/net` and `sock_diag`, for `ss` and `ip`. A datagram may have all of its 65507 bytes: what is too long for the way
  goes in pieces and is put together again (`kernel/pieces.c`; 4 MiB at most wait for the rest). Sockets' options that do something: timeouts, the size of the buffers (up to 1 MiB), `SO_KEEPALIVE`
  with its three times, `SO_LINGER` with none, `UDP_CORK`, TTL and kind of service, both also told with a datagram, as are its card, address and time. UDP-Lite. `tcpdump` listens by memory it shares with the kernel (`PACKET_RX_RING`). Groups of IPv4's are joined by socket, and switches and routers told (IGMP, version 3, and 2 or 1 if asked so;
  `kernel/igmp.c`); from chosen senders only, that is not there. **IPv6** (`kernel/ndp.c`): a card in use has a link-local address, asks for a router, and makes itself an address of each network that the router
  names (SLAAC; from the card's number, with no temporary ones), with routes, the MTU and, for `/proc/net/pnp`, whom to ask for names; an address is tried for a second before
  it is used, and not used if another machine has it. Groups are joined and switches told (MLDv2); a router that says "too big" is believed, for IPv4 as well. `/proc/sys/net/ipv6` has
  Linux's settings, of which `disable_ipv6`, `accept_ra` and a few others do something, and systemd-networkd sees to all of it itself. Redirects are not followed.
  **The console over the network**
  (`netcon=ADDRESS`): everything the console says goes to that machine by UDP, from the first line of the boot, and
  what it sends back is typed at the terminal; a panic's report is pushed out before the machine stops, and the last
  lines before the power goes. `ping=ADDRESS` sends four echo requests and logs what came of them. A card whose
  interrupt goes missing is noticed within a tenth of a second and looked at by the clock from then on.
  **Offload:** a virtual machine's card, where the host can (QEMU over a TAP device can), does TCP's checksums and cuts up to 64 KiB at a time
  into segments, and hands us as much in one piece; `offload=off` does without. The RTL8126 is asked to only with `offload=on`.
- **Sockets:** Linux's calls for datagrams and streams over IPv4 and IPv6 (one socket for both, unless `IPV6_V6ONLY` says otherwise): socket, bind, listen, accept, connect (waiting or not),
  send and receive in their several forms, shutdown, the names of both ends, poll, and read, write, dup and close as
  for any file. TCP keeps what comes ahead of its turn and says so (selective acknowledgement), sends again just what
  is lost, several holes in one round trip where the other side does the same, and after a silence by the clock, which
  follows the round trip; it keeps to the other side's window and a congestion window, scales windows, asks at a
  window that stays shut for as long as somebody answers, and closes in both orders. Each connection has its own lock and no
  data is copied to or from a program under it; what a card brings in one interrupt is acknowledged once and wakes its reader once;
  a segment is copied once on its way out, and the card told once for all that go together; an acknowledgement waits up to
  40 ms for an answer to go with, unless that turns out to hold the other side up. Without: timestamps, Nagle's algorithm, urgent
  data, keep-alive of our own (another side's is answered); socket options are accepted and ignored.

The clock knows the date, from the machine's real-time clock at boot (taken to be in UTC).

`microbuild test :selftest` checks all of that on 1 to 32 processors and 512 MiB to 6 GiB in QEMU; the programs in `tests/glibc` give
the same answers on Linux. The disk tests read every disk and write only to one that holds `tools/mkdisk.py`'s
pattern in the very blocks to be written; the file system's write only to a volume labelled `test`, and a disk or partition with one labelled `again` is
made anew many times over, that disk's partitions with it. `microbuild test :usbtest` runs them beside a disk of noise and checks that not a bit
of it changed. Beyond the tests, a static busybox is a usable shell here, typed at or from scripts:
pipelines, substitutions, redirections, background jobs, traps, ^C (`ROOT=` puts it in the initrd, `init=/bin/sh`
starts it).

### Our own tools
mcc (compiler, assembler, linker), microbuild, and the shell and Unix tools of microc's `mbox` run here, unchanged: the
static executables microc makes for Linux. Its root file system is laid out for `/usr`, so it goes on a volume of that
name; `/bin/sh` is a link there, and programs start with `PATH=/bin:/usr/bin`:

    (cd ../microc && STATIC=1 sh rootfs/mkhostfs.sh)        # build/hostfs/rootfs, 13 MB
    tools/mfs.py image usr.img 128 --label usr
    tools/mfs.py put usr.img ../microc/build/hostfs/rootfs/usr/* /
    VOL=usr.img sh tools/run.sh init=/bin/sh

What is built belongs on another volume: microbuild takes everything in the compiler's directory for part of the
compiler, so a workspace or a cache under `/usr` would make it build everything again each time. `microbuild test //tests:tools` does it that
way. On micros and on Linux, from the same files, mcc builds itself and its C library, microbuild builds itself,
finds nothing to do, takes everything from its cache, rebuilds what a change needs, and runs its own tests; every exit
code, message and hash must be the same on both. They are, on one processor and on four, down to the bytes of mcc,
`libc.a`, `libc.so` and microbuild.

git (2.56, built by mcc: microc's `rootfs/mkgit.sh`, then `mkhostfs.sh` puts it in the root file system) works too, unchanged.
`microbuild test //tests:tools` has it add, commit, merge with a conflict, rebase, stash, collect garbage, clone, push, blame, bisect
and archive, with the date standing still: every commit's name is the one that Linux gives it. `microbuild test //tests:git` clones from
Linux and pushes back to it, by name, over `git://` and over `https://` (libcurl with BearSSL), on a good line and a bad one, and looks that a
certificate for another name or by an unknown authority is refused, by git and by `curl`. For `https` that build wants microc's `rootfs/mkulibs.sh`
and `mkcurl.sh` before `mkgit.sh`, and the authorities one trusts have to be in `/etc/ssl/certs/ca-certificates.crt`: microc's
file system has them, `ROOT=` puts them in the initrd. TLS is 1.2, BearSSL's newest: a server that speaks only 1.3 is out of reach. `ssh` wants an ssh client. Without git in that file system the test leaves it out, and
five of microbuild's tests fail on both systems for want of it.

**Ubuntu's programs** run as they are: the kernel starts a program's dynamic linker, and that maps the libraries. With the `/usr` of
Ubuntu 24.04's base system on a volume and links to it in `/`, its bash, coreutils, perl, tar, find, dpkg and apt do much of what they do on Linux. `ps`, `top`,
`free` and process substitution work. So do users and groups:
`useradd`, `su`, `dpkg -i` and `apt install` from a local archive say what they say on Linux. A process has user and group ids, capabilities and
securebits; files have owners, on volumes too (`tools/mfs.py put --owners` keeps those of the files it puts there); programs with the setuid bit run as
their owner. Files have attributes with names (`setfattr`; `kernel/attr.c`), on our volumes, on ext4 as Linux has them there, and in memory; so also access lists (`setfacl`,
with what a directory gives to new files) and programs with capabilities of their own (`setcap`). All of a file's have to fit into 4 KiB on ext4, as on Linux. A process can give up system calls for good, by a filter of its own
(`seccomp`; `kernel/seccomp.c`), and all it starts has given them up too. Programs share memory, semaphores and messages by a number, as System V has it,
and queues of messages by a name (`mq_open`, and the file system `mqueue`; `kernel/ipc.c`). Processes can have the machine for themselves in part (`unshare`, `clone`, `clone3`, `setns`; `kernel/nses.c`):
numbers of their own, from 1 on, with a `/proc` that shows no others; mounts; names of the machine; control groups; what is shared by a number (IPC); networks; and users, of which one who is nobody elsewhere can be root. So
`unshare`, `nsenter`, `lsns`, `ip netns` and `bwrap` do on it what they do on Linux, and systemd's services get the users, names and networks of their own that they ask for. Two networks can be joined by a pair of
cards made of nothing (`ip link add type veth`; `dummy` is there, too; `kernel/veth.c`), or be given a real card. What is missing for containers as Docker makes them: bridges between more than two, packets passed on from
one network to another and their addresses changed on the way (NAT), and file systems laid over each other (overlayfs). `/sys/class/net` and `/proc/sys/net/ipv6/conf` have the cards that were there at the start. A thread
alone can have all of these to itself, but mounts and users only the whole process, if it has one thread.

**Ubuntu itself starts, too:** with a whole Ubuntu 24.04 on a volume, and `root=LABEL=ubuntu init=/sbin/init` on the command line, its own systemd takes over: journald, udevd, resolved, logind, D-Bus,
rsyslog and cron run, no unit fails, and one can log in on the screen, where Alt and F2 have a second login, and on the serial console. udev finds the disks (`/dev/disk/by-id`) and names the card (`enp0s4`), systemd-networkd gets it an address by DHCP and tells
resolved whom to ask for names, and `ssh` gets in. From Ubuntu's archive come and work, among others, gcc, cmake, gdb, strace, git, Go, Node, Python (nearly all of
its own tests of what it asks of a kernel pass), PostgreSQL, nginx, Redis and SQLite. In QEMU without KVM that takes 4 to 5 s, and `systemctl poweroff` stops all of it in order. The volume can be
one of ours (`tools/mfs.py`) or an ext4.

`bench` (`tests/glibc/bench.c`, in the initrd) says what the kernel's everyday work costs, and runs on Linux as well. Under the same QEMU without KVM, against
Linux 6.8, mapping and touching memory, `mprotect`, threads, files, exec and loopback TCP take a tenth to a half of its time, a wake across a pipe
three quarters, and a plain system call a fifth more. An emulator's times are not a processor's.

**micros builds micros.** `SELF=1 microbuild`, there, makes the whole image that a machine starts from in 3.6 s, in QEMU without
KVM and on four processors: the kernel, the first files with their test programs, and the loader, all by mcc with the `sh` and
`tar` of that root file system. `microbuild test //tests:tools` has it do so, wants the bytes that the same tools make on Linux, then starts a
machine from the result and puts it through all of `:selftest`. (Not quite as on Linux with clang: mcc's assembler has no AVX, so
one test there looks at the lower halves of the vector registers only; and `tests/glibc/lacks.h` stands in for what mcc's C library has not.)

On Linux `MCC=../microc/build/stage0/mcc microbuild` uses mcc for the kernel and the loader, and passes every test here that clang's
do. The code is about a third larger than clang's; how fast it is has not been measured. No linker for Windows executables is needed,
though firmware wants one of those: the loader is linked like any other program, and its first bytes are the headers, by hand (`boot/head.S`).

Not there yet: changing the partitions of a disk that has a volume mounted; ext4 with blocks of less than 4 KiB (which `mkfs.ext4` makes on a volume of less than 512 MiB, unless told `-b 4096`);
`SCHED_DEADLINE`; Landlock; FUSE. What is not under a volume's name is gone at reboot.

## On a real machine
    microbuild :usb                                         # build/micros.img, 64 MiB
    dd if=build/micros.img of=/dev/sdX bs=1M conv=fsync     # onto the whole stick (not a partition): all on it goes

Then start the machine from the stick through the firmware's boot menu, with Secure Boot off (the loader is not
signed). The stick holds two files: `EFI/BOOT/BOOTX64.EFI`, which is all of micros, and `cmdline.txt`, the command
line, which can be edited on the stick. As shipped it says `test`.

What happens: the loader says `micros loader`, the kernel takes the screen (and the serial port, if the board has
one) and brings up every processor, lists every PCI device, attaches the NVMe drives, runs its self tests, and ends
with the lines under `---- this machine ----`. A photograph of that screen is the report; with
`pager=20` on the command line the screen then goes through the whole log, a page every 20 seconds. If something
goes wrong the last lines say what: a `panic` comes with registers and a backtrace (`llvm-addr2line`, as above, turns the
addresses into source lines, with the same build). A short press of the power button turns the machine off; holding
it down does so regardless.

What it does to the machine: nothing that lasts. It writes to no disk that has not been given to it (see below; the
tests only read one that is not their own image), unless a program there is told to: root, who writes to `/dev/nvme0n1`,
writes to the disk. It sets no firmware variable and leaves the firmware's settings alone; it does reset each NVMe controller,
as any system does when it starts. With the stick out, the machine starts what it started before.

For files that stay, give it a partition, there (`vol add` and `vol make`, above) or from Linux, on that machine or with the drive in another. All that is on
that partition goes; if something is there already the first line refuses, and `--force` is how to insist:

    tools/mfs.py mkfs /dev/nvme0n1p4 --label work           # micros will have it as /work
    tools/mfs.py put /dev/nvme0n1p4 models data.bin /       # files and directories into it; also: ls, get, check

With a cable in the machine's 5 Gb/s port it can also be talked to. Add `netcon=ADDRESS` to `cmdline.txt`, the address
of another machine on the same network (and `ip=`/`gw=` if that network has no DHCP), and on that machine:

    nc -u -p 6666 MACHINE 6665      # MACHINE: the address micros got; it is on the screen, in the line that starts net0:
    nc -u -l -p 6666                # or, to read only, before knowing it (some nc: nc -u -l 6666)

The first shows the console from the first line of the boot and types what is typed there into micros's terminal
(`init=/bin/sh` and a busybox in the initrd make that a shell); `ping MACHINE` from anywhere is answered. This is the
part that has only ever run against an emulated card: see below for what to expect of it.

With a USB keyboard and `init=/bin/sh` (a busybox in the initrd) the machine is its own terminal. The driver takes every xHCI controller unless the
command line leaves it to programs (`vfio=VENDOR:DEVICE`).

## A GPU in a virtual machine
The first card that micros meets will be one that a Linux host passes to a virtual machine. The host has to have its I/O MMU on
and the card, with every other function in its IOMMU group (its sound device, for one), bound to `vfio-pci` and used by nothing. Then, on the host:

    qemu-system-x86_64 -enable-kvm -machine q35 -cpu host -smp 8 -m 16G -no-reboot -net none -vga none -display none -serial stdio \
        -drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd -drive if=pflash,format=raw,file=vars.fd \
        -drive format=raw,file=fat:rw:build/esp -device isa-debug-exit,iobase=0xf4,iosize=4 \
        -device pcie-root-port,id=gpu,chassis=1 -device vfio-pci,host=0000:03:00.0,bus=gpu,rombar=0 \
        -fw_cfg name=opt/ovmf/X-PciMmio64Mb,string=65536 -fw_cfg name=opt/micros/cmdline,string="vfio init=gpu exit "

`vars.fd` is a copy of OVMF_VARS_4M.fd; `03:00.0` is the card's address on the host. The line with `X-PciMmio64Mb` makes room for a BAR of
many GiB, without which the firmware may leave the card out. `gpu` says how large the card's BARs are, whether it can be reset, and which chip it is; QEMU ends with
status 1 if a card answered. The host's I/O MMU lets the card reach the virtual machine's memory and nothing else, so nothing that a program in there tells it can harm the host's memory.

The rest is a program's. nvrm (github.com/SuperOptimizer/nvrm) starts the card's own processor (GSP) itself where there is no NVIDIA driver, and hands out
its memory and channels, so CUDA programs that microc builds need nothing more of micros than the card and the firmware's files: `NVRM_FW` is the directory they are in, on
a volume for example (`sh scripts/firmware.sh fw` in nvrm gets them, `tools/mfs.py put` copies them there). One process has the card then, or several through
nvrm's server (`nvgsp serve`): it sends the card's files to those that may use it, which is the one way for a program that does not have the device to map its memory (`kernel/vfio.c`). In a virtual
machine such a program has run here with nvrm's made-up card in it, and with one that runs any kernel (microcuda's `tests/gsp/card.c`: on the
processor, by the PTX) all of microcuda's CUDA tests and three of nwc's, a training among them; no real card has been started this way yet.

What there is not: an I/O MMU of our own (`iommu.c` turns it off), so on a machine without a host around it, a device that a program has reaches all
memory; legacy interrupts (INTx); I/O port BARs.
A mapping is unmapped whole or not at all, a child does not get it, and only the process that opened a device can use it, and map it those that it has sent the file to (Linux lets its children, too).

## Not yet verified
No program here has driven a real device, nor one that a host passed through: only QEMU's `edu`, `virtio-rng-pci`, `ivshmem` and `pci-testdev`; that combined writes are faster, no emulator can show. `gpu` has met no GPU, and the command line
above has not been tried with one. Nothing has run on real hardware: no real firmware has started the loader, and every device the kernel has driven
was an emulator's. What stands in for a machine so far: QEMU started from the USB image by its UEFI firmware, and
microemu's desk machine (`microemu -machine desk`, `make desk` there), which is the first machine we mean to use as
far as its own tables and device lists describe it: the processor's name for itself with no x2APIC, no TSC-deadline
timer and no hypervisor to ask, 32 processors under that machine's APIC ids, two I/O APICs, its HPET and ACPI
registers at their addresses, its PCI tree of 69 functions behind two levels of switches, its three NVMe drives. On
it the kernel stays in xAPIC mode, measures its clock against the HPET, asks firmware for ACPI mode, passes its
tests on all 32 processors, leaves the two drives that are not its test disk as they were, and turns the machine off
by the value it read out of the DSDT; the power button and the restart work. That is the shape of the machine, not
the machine: the same tables with real firmware and real silicon behind them are still to come. Its drives are of the kind without memory
of their own, and there each has some of ours; no real drive has had any yet, and what that gains in speed is not known.

The keyboard driver has met QEMU's controllers, hub and keyboard only. That hub is a slow one (USB 1.1): a slow keyboard behind a fast hub, which is what
most hubs and docks are, needs the hub to translate, and that is written and has not run. Nor have: firmware that holds on to the controller, an
endpoint that stops with an error, a controller with 64-byte contexts or that wants memory for itself (scratchpads), or one that fails, after
which there is no keyboard until the next start.

The network card of the first machine is the least certain part. (A virtual machine's is described in the open, and QEMU's own has been driven,
by itself and against this machine's Linux: `microbuild test //tests:virtio`. Not KVM's in the host's kernel, nor any hoster's; and one that
carries less than 1500 bytes a datagram is told of in the log and no more.) Realtek publishes no description of the RTL8126; the driver does what
the drivers written for the card (Linux's r8169, read for what the registers are and in what order the card wants
them, not copied) show it to need, and it has only run against microemu's model of the card, which was written from
the same knowledge: the two agree with each other, and neither has met the card. The model keeps the many settings
the card is given at start and checks none of them. Left out on purpose: the PHY's firmware patches and tuning that
Linux loads (the card links without them, perhaps not at its best speed on every cable), power saving on the link,
more than one queue. Checksums and segments can be left to the card with `offload=on`: how to ask it is known from Linux's driver,
which does so on this card, and microemu's model answers as that driver expects (`make net` there), which is as much as is known. If the driver does not know the card's revision it says so
and leaves it alone. Not run at all: a card with no MSI-X (it would be polled), a link going down and up, a lease
refused at renewal, a second card. TCP has met three other ends: itself, over loopback (`microbuild test :selftest`: three megabytes
checked byte by byte, a thousand small exchanges, a reader that waits, the refusals, many threads that make, share and drop connections at once; then again with one segment in
forty lost and one in forty overtaking the rest); the test script's few lines of TCP across the emulated card, which
do no selective acknowledgement; and Linux's, across the same card (`microbuild test //tests:linux`: megabytes both ways at once,
windows shut from either side, twenty connections at once, on a good line and with one frame in fifty lost and one
delayed each way). It has not met a real network, with its distances and its queues, nor any other system's. What it
can do for speed has been measured only in QEMU without KVM, where all is slow, against the Linux underneath: 480 to 640 MB/s out and
280 to 400 in where the card does checksums and segments, 175 to 200 and 130 to 160 where it does not, 10700 questions and answers a second one after the other, 190 MB/s over loopback (80, 6300 and 60 when all of TCP had one lock
and every segment was copied three times out and acknowledged by itself).
`make net` in microemu is what has run: an address from the command line and by
DHCP with two renewals, ARP and echo both ways, a machine beyond the gateway, the terminal typed at over the
console, a panic's report arriving, frames that must be ignored being ignored, a program's stream and datagram to
the other machine, and (but for that last) the same with the card's interrupts taken away.

The file system has met emulated disks only. What a power cut can do to it is tried by `microbuild test :crashtest`: QEMU writes
down every write, flush and trim while a program takes a small volume through hundreds of steps, and at places all along that
record the disk is put together as it could have been left, with any part of what was not yet flushed, and noise wherever it was trimmed; `tools/mfs.py`,
which shares no code with the kernel, must find there exactly what the finished steps left. (A kernel with any one of
its flushes taken out, or that gives freed blocks out too early, or trims them before the change that frees them is on the disk
or while they are being given out again, fails it.) That believes a drive that says it has flushed, and that
a drive's sectors are old or new. `:crashtestfat` does the same to a FAT, of another kind each time, whose files lie about as others may have left them, and `:crashtestexfat` to an exFAT; `:crashtest4` to an ext4, where `e2fsck` has to recover the journal and find
nothing else (its first block is taken to be written whole, as Linux takes it). Of trims only QEMU's drive and microemu's have seen any (a volume's image is then as small as what is in it), so whether
they make a real one any faster, or for a moment slower, is not known. Damage to a volume's log is noticed by checksum, and the volume is then left alone, except that a
bad block at the log's very end cannot be told from a power cut; one of the two super blocks can be lost. Files' data has
no checksum. How fast it is has not been measured where it would mean something: only in QEMU without KVM, on a disk made to take
2 ms for every request, where reading ahead and many commands at once made one reader six times as fast (45 to 282 MiB/s) and one
writer too (41 to 271); `O_DIRECT` was 1.2 to 1.7 times as fast again as reading through the cache.
Writing with it came to 572 MiB/s where the cache made 157, and to 242 for 195 with those 2 ms; eight threads that write 4 KiB here and there had some 2200 done a
second then, where one after the other would be 500 at best.
The cache has 64 locks: with one, four processors running `speed` found it taken 15 times in 100, now 4 in 1000. That is no faster
in QEMU, where the rest of a read takes so much longer; what it is worth on 32 threads only the machine can tell. `speed /VOLUME` (`tests/glibc/speed.c`, in the initrd) measures it on any machine. Nor has it run with more than 160 MiB,
or many thousands of files: all names and extents are in memory, and read at boot.

QEMU here is 8.2 without KVM, whose emulated processor has neither x2APIC nor a TSC-deadline timer. Those two paths
(`apic.c`) run, and the whole test suite passes, on microemu's small machine, under its own processor emulator and
with KVM inside an emulated machine (microemu's `make nested`). The saved vector state has only been exercised up to
AVX2 (no emulator here has AVX-512, and the first machine does). Not run at all, for want of anything that behaves
that way: a controller that loses an interrupt or never answers, an I/O MMU that firmware left on, a firmware that
moved the TSC, a machine check. Of the ways to restart only the first, the register ACPI names, has run. Futex
requeue is written and not tested: the C library the tests are linked against does not use it.

## Layout
    BUILD, tests/BUILD   how it is built and tested; tools/run.sh: build and boot; tools/qemu.sh: the machine in QEMU
    include/bootinfo.h   the boot protocol, shared with loaders and emulators; mfs.h: the disk format
    boot/                the UEFI loader: efi.h (the part of UEFI it uses), loader.c, blob.S (the kernel inside it); head.S and loader.ld,
                         which make it an executable that firmware takes;
                         cmdline.txt, the command line a USB stick starts with
    kernel/k.h           one header for the kernel; x86.h: all the inline assembly
    kernel/entry.S       kernel entry, interrupt stubs, context switch; tramp.S: where the other processors start
    kernel/*.c           main, cpu, trap, apic, time, smp, sched; pmm, vm, kmalloc; acpi, pci, nvme; uart, fbcon, printk;
                         power (off, restart, the button), iommu, vfio (devices for programs), report (what the machine is; the pager)
    kernel/net.c         Ethernet, ARP, IP, ICMP, UDP, DHCP and the console over UDP; ndp.c: IPv6's neighbours, routers and ICMP; pieces.c: what comes in pieces; igmp.c: IPv4's groups; rtl8126.c, virtio.c: the cards
    kernel/ifaces.c      networks: cards, addresses, routes; veth.c: cards made of nothing; packet.c: packets for programs; netstat.c: /proc/net; sysdev.c: devices in /sys
    kernel/tcp.c         TCP; sock.c: sockets, as Linux's calls see it and UDP
    kernel/local.c       sockets within the machine; netlink.c: those to the kernel
    kernel/proc.c        processes and their threads: clone, exec, exit and wait; image.c: executables, and what of them is shared; library.c: files that
                         programs map, and the same;
                         sys.c: system calls, and memory's; areas.c: what a process has mapped where; procfs.c: what is in /proc
    kernel/vdso.c        the page beside every program that tells it the time; vdso_image.S: what is in it
    kernel/cred.c        users, groups and capabilities: who may do what; attr.c: attributes with names, access lists, the capabilities of programs
    kernel/ipc.c         System V's shared memory, semaphores and messages, POSIX's queues
    kernel/nses.c        namespaces: users and what they are called in each, the machine's names, the time since boot, and how one gets into another
    kernel/seccomp.c     which system calls a thread may still make; bpf.c: the programs that say so, and which packets a socket gets
    kernel/trace.c       ptrace: one process looks after another's threads
    kernel/core.c        core files; lease.c: leases; mountfd.c: mounting by open files
    kernel/sig.c         signals and alarms; sigio.c: those that say that a file is ready; futex.c: what the C library's locks sleep on
    kernel/fs.c          the file tree, descriptors and the file system calls; pipe.c: pipes; initrd.c: the archive it starts as;
                         mount.c: what is mounted where, and for whom; inotify.c: who hears of what happens to files; kmsg.c: what the kernel has said
    kernel/cgroup.c      control groups; tests/glibc/service.c: these, as a service manager uses them; mounts.c: mounts
    kernel/mfs.c         volumes: the log, free blocks, mounting; ext4.c: Linux's, by the same means; fat.c: FAT and exFAT; vol.h: what the two share; cache.c: files' contents on them; share.c: these, mapped by programs; swap.c: swap; fuse.c: file systems served by programs; squash.c, unpack.c: squashfs; part.c: disks and partitions, also as files in /dev; dm.c, crypt.c, loop.c: disks made of others, enciphered, and of files
    user/gpu.c           which GPU is there; include/vfio.h: how a program opens a device; tests/glibc/vfio.c, tests/vfio.sh: devices to try that on
    user/vol.c           volumes from within, for people; tests/glibc/mount.c: what they are put through
    kernel/locks.c       locks on files
    kernel/xhci.c        the USB controller; usb.c: hubs and keyboards; tests/keyboard.py types on one; tests/screens.py, screen.py, tests/glibc/screen.c: what is on the screen
    kernel/uring.c       io_uring; aio.c: libaio's calls, each done at once
    kernel/epoll.c       epoll and eventfd; tty.c: the terminal
    kernel/test.c        the self tests; tests/run.sh runs them; tools/mkdisk.py makes their disk
    tools/mfs.py         volumes from Linux; tests/crash.py: the power cuts (tests/glibc/crash.c is what is interrupted); tests/ext4.sh, ext4.py, ext4attrs.py: ext4, by Linux's tools; vfat.py, exfat.py: FAT and exFAT, by readers of our own (and `fsck.fat`, `fsck.exfat`, where there are any)
    tests/linux.sh       TCP against Linux's: linux.py the Linux end, tests/glibc/peer.c the program here
    tests/tools/         mcc, microbuild and git on micros and on Linux: run.sh, and work.sh, what they are to do
    tests/git.sh         git on micros and its servers on Linux: names.py has DHCP, DNS and git over HTTPS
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
- **Memory when it is touched.** mmap and brk promise zeroed memory: one entry in the page tables for each 2 MiB or 1 GiB of it, however much is asked for. The
  first touch, by the program or by a system call for it, gets 16 KiB, and as much again as there is beside it already, up to 2 MiB pages: who goes
  through memory from one end to the other soon takes a page fault only every 2 MiB, and who needs a little here and there pays for little. Keeping a promise
  interrupts no other processor. `MADV_DONTNEED` gives memory back and promises it anew. Who wants memory at once, for a training loop without page faults,
  says so: `MAP_POPULATE`, `MADV_POPULATE_WRITE`, `mlock`, or `mlockall(MCL_FUTURE)` for all that is to come. What is shared with other processes or comes from a file is
  still there at once. More may be promised than there is: only one request for more than the whole machine has gets `ENOMEM` (not with `MAP_NORESERVE`), and a
  process that touches memory when none is left is killed.
- **fork copies nothing.** Parent and child have the same pages, large ones as well, until one of them writes: that one gets a copy, of more pages at a
  time the more it writes in a row (up to 256 KiB), or the page itself if nobody else has it any more. A copy is not written to before every processor has
  dropped the old page, so threads see each other's writes in order. A disk that is writing straight into the process's memory finishes first.
  Memory whose place a device knows (`vfio_phys`) has to be `MADV_DONTFORK`, as on Linux.
- **A library is in memory once.** What programs map of a file for themselves (`MAP_PRIVATE`: a dynamic linker's libraries) is read the first time, and from then
  on every process gets the same pages and copies those it writes to, as after a fork. A mapping of up to 256 KiB to write to is a copy from the start: most of a library's
  variables are written to at once. When the file changes, the next to map it gets what is in it then. Libraries that nobody uses stay, up to a 32nd of the memory for all.
- **A volume is a log.** All a volume holds besides the files' data is one log of small changes, each with a checksum:
  read once at boot, in memory from then on, so that opening a file or finding a block never waits for the disk. Data
  goes to the disk before the records that name it, and freed blocks are used again only once that is on record. When the log
  has grown to some times what it needs, a new one is written beside it. Blocks get their place when they are
  written out, not before: a file of gigabytes, written in pieces, lies in few long runs, which is what reading it at the
  drive's speed takes.
- **Linux's system calls.** Our tools are static Linux executables already; the same files should run on both.
- **Threads stay put, no tick.** A process's threads are dealt round the processors as they are made, and each stays where
  it is while that processor has time for it. Only a processor with nothing to do takes a waiting one from another: nothing is
  evened out among processors that are all busy, so there three threads may share one while two share the next. A
  processor running one thread takes no timer interrupts.
- **Devices by MSI-X, queues per processor.** A thread mostly stays where it is, so what it asks a drive for
  is asked, answered and noticed on one processor.
- **Plain C23.** Everything a compiler has to be special for is in `x86.h`, two `.S` files and the loader. clang and
  mcc both build the kernel, and microbuild is all that runs them: there is no Makefile.

## Next
The first machine is an AMD Zen 5 desktop: 32 threads, three NVMe drives, a Realtek RTL8126 for the network, NVIDIA
GPUs, xHCI controllers, a serial header. So, in order:
1. A first start there from the USB stick, and whatever its report and its failures say.
2. Network, the rest of it: the card on the real machine, and whether it does checksums and segments well enough to be
   asked to always; TCP at speed, what is left of it (a queue per processor, no copy at all on the way out); TLS 1.3 for our tools.
3. Storage at speed on the real drives: measured there, and what that shows.
4. GPUs: `gpu` in a virtual machine with a card; then what stands in for NVIDIA's kernel driver, for nvrm to speak to; and for micros on the machine itself, AMD's I/O MMU,
   so that a card reaches the memory of its program only.
5. The keyboard there; the power button by interrupt.
