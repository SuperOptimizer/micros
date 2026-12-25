# The T820's GPU, a Mali-G57: how we get to it

Written before the driver, from Linux's and Mesa's sources, the device tree, and the patches that made Linux drive this very chip, and corrected where
the hardware said otherwise. How far we are is said at the end.

## What it is, and who does what

- Product 0x9091 ("Natt"), Valhall, version 9: the last generation whose jobs are started by registers. No firmware runs on it, and no vendor file is needed.
- Mesa drives it with its Gallium driver `panfrost`: OpenGL and OpenGL ES 3.1. Its table of models has it (9.0.1), and it speaks `panfrost_drm.h`, version 1.1 or
  later. That is known to work on this chip: rgslide-linux does it. Vulkan (`panvk`) calls itself not well tested on version 9 and is not a goal.
- We write the kernel's half ourselves, with that interface. `panfrost_drm.h` is under the MIT licence; Linux's driver is under the GPL and is read for what the
  registers are and in what order they want to be written, not copied. Mesa stays as it is, and it is where shaders are compiled and nearly all the rest is done.

## Before its registers answer

A register of a block without power or clock does not answer, and the processor that asked gets a bus error, which ends us. In Linux's order (unisoc_gpu.c):

1. The rail DCDC_GPU, from the power chip: a bit there (0x201c, 3) keeps it off. The device tree has the same number for the SoC's power controller (0x64910000), where it is something
   else, about memories: under Linux that stays 0 while the GPU works. We never write it.
2. The voltages for each speed: four numbers in 0x64940000 + 0x4ec and 0x4f0. Linux writes 0.65, 0.70, 0.75 and 0.80 V.
3. The GPU's PLL is let go (0x64910000 + 0xa20), then "force shutdown" of its domain (+ 0x2c4, bit 25), then its reset; its clocks; a gate in 0x23000000.
4. The domain says that it is up: 0x64910000 + 0x500, bits 16 to 20 are 0. Only from then on may 0x23140000 be touched.
5. The speed: an index in 0x23014000 + 0x794, into 26, 76.8, 153.6, 384, 512, 680 and 850 MHz. What each means is in + 0x154 and on: the clock, and from bit 6 which of the four voltages.
   When the power comes the Cube has 1, at the first voltage. We go to 3 (+ 0x9ac bit 0 first, as Linux does), the most that this voltage does for.

**1 and 2 are about voltages**: the owner of the Cube has agreed to the rail and to these four numbers, and the code refuses all others.

There is no I/O MMU in between: the GPU has its own, and reaches all memory. It does not see the processors' caches (`system-coherency` 31).
Its three interrupts are one line, 146 of the shared ones: each of the three groups of registers says whether it was meant.

## To the first job

1. Read the product and what is present: cores, L2, tiler, address spaces, job slots. Stop if it is not 0x9091.
2. Reset by command, wait for "reset completed" (else the hard one); the few settings that this model wants.
3. L2 on, then shader cores, then tiler; each says when it is ready.
4. An address space: tables, attributes, "update"; locks and flushes around every change.
5. A job that does nothing but write a value, in slot 1: it proves tables, caches, job and interrupt at once.
6. Failures: a page fault says where; what hangs is stopped, then the GPU is reset, and its owner gets an error. A program must not be able to hang the machine, nor to see
   another's memory: every file has its own address space, and objects are zeroed.

## What Mesa asks of the kernel

- `/dev/dri/renderD128`, character device 226:128, and in /sys what libdrm looks for: `/sys/dev/char/226:128` with `device`, `subsystem` (platform), `uevent`.
- Of all DRM drivers: VERSION, GET_CAP, GEM_CLOSE, PRIME both ways, and sync objects: create, destroy, wait, reset, signal, to and from files.
- Its own: GET_PARAM, CREATE_BO, MMAP_BO, GET_BO_OFFSET, SUBMIT, WAIT_BO, MADVISE; SET_LABEL_BO if we say 1.4. Counters (PERFCNT) can say that there are none.
- mmap of an object, past the caches; poll on what PRIME gives out.
- Everything around it is there or nearly: threads, futexes, shared libraries, memfd. Whether Mesa's libraries load on AArch64 here is to be tried early, with its software renderer: that
  needs no GPU at all, and is the cheapest thing to find out.

## To the screen

A second node, `/dev/dri/card0`, for our DPU: dumb buffers, one CRTC, one plane, one connector with one mode, page flips at the DPU's "taken" event. The panel is mounted a quarter to the
left. Without an I/O MMU in use the DPU wants a buffer in one piece, so those for the screen come from a different place than the rest. The console gives way while somebody holds the card.

## Order

| Step | Where it can be tried |
|---|---|
| Tables, address spaces, objects (mali.c) | here, done: `test: gpu ok` |
| `/dev/dri/renderD128`: objects, mmap, sync objects, PRIME (render.c) | QEMU, done, with `gpu=dry`: `render: ok` (tests/glibc/render.c) |
| Mesa's libraries load, software renderer | QEMU |
| Power, clocks, product number, reset, cores, address space, the first job (gpu.c) | the Cube, done: `gpu=try` |
| Faults, memory that comes when it is asked for, jobs that never end, a reset, off and on again | the Cube, done: `gpu=try` |
| SUBMIT and WAIT_BO, of a program | the Cube, done, with `gpu=on`: `render: ok` |
| Mesa draws into memory, compared with the software renderer | the Cube |
| `card0`; something moves on the screen | the Cube |
| Speeds; off when there is nothing to do | the Cube. Up to 384 MHz the first voltage does; above, the owner's word again |
