# micros, built by microbuild (github.com/SuperOptimizer/microbuild). The kernel and its loader are freestanding C23 with a
# little assembly. clang and lld build them, or with MCC=path/to/mcc our own compiler (then all of it is in build/mcc).
#   microbuild               build/esp/EFI/BOOT/BOOTX64.EFI: the loader with the kernel inside, the one file a machine boots
#   SELF=1 microbuild        with mcc and nothing else: micros on micros (needs sh, tar, cp, grep, readelf besides)
#   microbuild test          the tests that need no more than QEMU: :selftest, :usbtest, :keyboardtest, :screentest, :vfiotest, :crashtest, :crashtestfat, :crashtestexfat; :ext4test, :growtest and :crashtest4, which want e2fsprogs; :squashtest, which wants squashfs-tools and python3's lzo, lz4 and zstandard besides; and tests/BUILD has others
#   microbuild :usb          build/micros.img, to be written to a USB stick whole (dd of=/dev/sdX bs=1M)
#   sh tools/run.sh WORDS    builds it and boots it in QEMU, with WORDS for the kernel's command line
SELF = env("SELF", "")
MCC = env("MCC", "mcc" if SELF else "")
P = "mcc/" if MCC else ""  # what each compiler builds has a place of its own, so that the two never mix

BARE = ["--target=x86_64-unknown-none-elf", "-Wall", "-Wextra", "-Werror"]
OURS = ["--target=x86_64-linux-gnu", "-mno-glibc"]
CC = MCC if MCC else "clang"
TARGET = OURS if MCC else BARE
LD = MCC if MCC else "ld.lld"
OBJCOPY = MCC if MCC else "llvm-objcopy"
LINK = ["$cc", "elf", "ld"] if MCC else ["$cc"]
COPY = ["$cc", "elf", "objcopy"] if MCC else ["$cc"]
COMPILE = ["$cc", "$copts", "-c", "$src", "-o", "$out"]
FREE = ["-std=c23", "-ffreestanding", "-fno-stack-protector", "-O2"]

# The kernel. What assembly includes nobody writes down (-MMD is for C), so all the headers are its inputs.
KFLAGS = TARGET + FREE + ["-march=x86-64-v3", "-mgeneral-regs-only", "-mno-red-zone", "-mcmodel=kernel", "-fno-pic",
                          "-fno-omit-frame-pointer", "-fno-strict-aliasing", "-g", "-Iinclude", "-Ikernel"]
HEADERS = glob(["include/*.h", "kernel/*.h"])
objects(name = "kernel_c", cc = CC, srcs = glob(["kernel/*.c"]), copts = KFLAGS + ["-MMD"], obj_dir = P)
objects(name = "kernel_s", cc = CC, srcs = glob(["kernel/*.S"]), copts = KFLAGS, obj_dir = P, compile_s = COMPILE, inputs = HEADERS)
c_binary(
    name = "kernel",
    out = P + "kernel.elf",
    cc = LD,
    objs = [":kernel_c", ":kernel_s"],
    inputs = ["kernel/kernel.ld"],
    link = LINK + ["-T", "kernel/kernel.ld", "-z", "max-page-size=4096", "--gc-sections", "-o", "$out", "$objs"],
)

# The first files, a tar archive inside the loader: what the kernel's file system starts with. They are tests/root and, in /bin,
# our tools (user/, built like the test programs in C) and the test programs: tests/user with no C library at all, tests/glibc linked statically against the build machine's, so HOSTCC is
# a C compiler that has a static one. These stay clang's and HOSTCC's with MCC= too; only with SELF=1 are they mcc's.
# ROOT=dir: the files under dir as well. Nobody looks what those are, so with it the archive is made anew each time.
HOSTCC = MCC if SELF else env("HOSTCC", "cc")
ROOT = env("ROOT", "")
BARE_LINK = ["-static", "-nostdlib", "-Wl,-e,_start"]
c_binaries(
    name = "bare_programs",
    cc = MCC if SELF else "clang",
    srcs = glob(["tests/user/*.c"]),
    inputs = ["tests/user/u.h"],
    out_dir = P + "programs",
    copts = FREE + ["-march=x86-64-v3", "-fno-pic"] + (OURS + ["-DSELF"] if SELF else BARE + ["-fuse-ld=lld", "-Wl,--build-id=none"]) + BARE_LINK,
)
c_binaries(
    name = "programs",
    cc = HOSTCC,
    srcs = glob(["tests/glibc/*.c"]),
    inputs = ["tests/glibc/lacks.h", "tests/glibc/six.h", "include/vfio.h"],
    out_dir = P + "programs",
    copts = ["-static", "-O2", "-Wall", "-Wextra"],
    linkopts = ["-lm", "-pthread"],
)
c_binaries(
    name = "tools",
    cc = HOSTCC,
    srcs = glob(["user/*.c"]),
    inputs = ["include/mfs.h", "include/vfio.h"],
    out_dir = P + "programs",
    copts = ["-static", "-O2", "-Wall", "-Wextra"],
)
ROOT_COPY = "cp -a %s/. $r/ && " % ROOT if ROOT else ""
gen(
    name = "initrd",
    srcs = [":bare_programs", ":programs", ":tools"] + glob(["tests/root/**"]),
    outs = [P + "initrd.tar"],
    out_dirs = [P + "root"],
    cache = False if ROOT else True,
    cmd = "r=build/%sroot; mkdir -p $r/bin && cp -a tests/root/. $r/ && " % P + ROOT_COPY +
          "for f in $(SRCS); do case $f in build/*) cp $f $r/bin/ || exit 1;; esac; done; " +
          "cd $r && tar --format=ustar --owner=0 --group=0 --mtime=@0 --no-recursion -cf ../initrd.tar $(find . | LC_ALL=C sort)",
)

# The loader, with the kernel and the first files inside: linked like any program (boot/loader.ld), then only its bytes, which begin
# with the headers that firmware wants (boot/head.S).
LFLAGS = TARGET + FREE + ["-mgeneral-regs-only", "-mno-red-zone", "-fpie", "-Iinclude"]
objects(name = "loader_c", cc = CC, srcs = ["boot/loader.c"], copts = LFLAGS + ["-MMD"], obj_dir = P)
objects(
    name = "loader_s",
    cc = CC,
    srcs = ["boot/head.S", "boot/blob.S"],
    copts = LFLAGS + ["-DKERNEL_ELF=\"build/%skernel.elf\"" % P, "-DINITRD=\"build/%sinitrd.tar\"" % P],
    obj_dir = P,
    compile_s = COMPILE,
    inputs = [":kernel", ":initrd"],
)
# Nobody relocates it, so an address in its code or data would be wrong: there may be none.
gen(
    name = "loader_check",
    srcs = [":loader_c"],
    outs = [P + "boot/loader.checked"],
    cmd = "if readelf -r build/%sboot/loader.o | grep 'R_X86_64_[36G]'; then echo 'boot/loader.c: an absolute address'; exit 1; fi; echo none > $(OUT)" % P,
)
c_binary(
    name = "loader",
    out = P + "loader.elf",
    cc = LD,
    objs = [":loader_s", ":loader_c"],
    inputs = ["boot/loader.ld", ":loader_check"],
    link = LINK + ["-T", "boot/loader.ld", "-o", "$out", "$objs"],
)
c_binary(name = "image", out = P + "esp/EFI/BOOT/BOOTX64.EFI", cc = OBJCOPY, deps = [":loader"], link = COPY + ["-O", "binary", "$libs", "$out"])
filegroup(name = "default", srcs = [":image"])

# A machine: the image of a USB stick. Its command line is the file boot/cmdline.txt, or USBCMD="words".
USBCMD = env("USBCMD", "")
gen(
    name = "usb",
    srcs = [":image", "boot/cmdline.txt", "tools/mkusb.py"],
    outs = [P + "micros.img", P + "usbcmd.txt"],
    env = {"USBCMD": USBCMD},
    cmd = "c=build/%susbcmd.txt; if [ \"$USBCMD\" ]; then echo \"$USBCMD\" > $c; else cp boot/cmdline.txt $c; fi && " % P +
          "python3 tools/mkusb.py $(OUT) EFI/BOOT/BOOTX64.EFI=build/%sesp/EFI/BOOT/BOOTX64.EFI CMDLINE.TXT=$c" % P,
)

# The tests, in QEMU. What they find may depend on when things happen, so a pass is not remembered: each runs when it is asked for.
MACHINE = {"OVMF": env("OVMF", "/usr/share/OVMF"), "SMP": env("SMP", "4"), "MEM": env("MEM", "2G"), "CPU": env("CPU", "max"),
           "TEST_TIMEOUT": env("TEST_TIMEOUT", "300"), "TEST_CMDLINE": env("TEST_CMDLINE", "")}
B = "build/mcc" if MCC else "build"
HELP = ["kernel/fbcon.c"] + glob(["tests/*", "tests/root/**", "tools/*"], exclude = ["tests/BUILD"])
# the kernel's self tests, a restart that has to find the files again, a deliberate fault
test(name = "selftest", cmd = ["sh", "tests/run.sh", B + "/esp", B], data = [":image"] + HELP, env = MACHINE, cache = False)
# a start from such a stick, as a machine would, beside a disk of somebody else's
test(name = "usbtest", cmd = ["sh", "tests/usb.sh", B], data = [":image"] + HELP, env = MACHINE, cache = False)
# a USB keyboard, directly and behind hubs, on three kinds of controller
test(name = "keyboardtest", cmd = ["python3", "tests/keyboard.py", B], data = [":image"] + HELP, env = MACHINE, cache = False)
# the terminals on the screen: typed at, and read from pictures of it
test(name = "screentest", cmd = ["python3", "tests/screens.py", B], data = [":image"] + HELP, env = MACHINE, cache = False)
# IPv6 on a wire, with a router and two machines made of frames at the other end
test(name = "sixtest", cmd = ["python3", "tests/six.py", B], data = [":image"] + HELP, env = MACHINE, cache = False)
# devices for programs: QEMU's teaching device and others, driven by tests/glibc/vfio.c
test(name = "vfiotest", cmd = ["sh", "tests/vfio.sh", B], data = [":image"] + HELP, env = MACHINE, cache = False)
# the power goes, hundreds of times, while a volume is written to
test(
    name = "crashtest",
    cmd = ["python3", "tests/crash.py", B, env("OVMF", "/usr/share/OVMF"), env("SEED", ""), env("STEPS", "400"), env("CUTS", "500")],
    data = [":image"] + HELP,
    env = MACHINE,
    cache = False,
)
# ext4 as Linux's own tools make it, and what they say to it afterwards; and the power cuts with one
test(name = "ext4test", cmd = ["sh", "tests/ext4.sh", B + "/esp", B], data = [":image"] + HELP + glob(["kernel/*"]), env = MACHINE, cache = False)
# squashfs as Linux packs it (wants squashfs-tools, e2fsprogs), and damaged
test(name = "squashtest", cmd = ["sh", "tests/squash.sh", B + "/esp", B, "build/" + "programs/tests/glibc/packed"], data = [":image"] + HELP + glob(["kernel/unpack.*"]), env = MACHINE, cache = False)
test(
    name = "crashtestfat",
    cmd = ["python3", "tests/crash.py", B, env("OVMF", "/usr/share/OVMF"), env("SEED", ""), env("STEPS", "300"), env("CUTS", "250"), "vfat"],
    data = [":image"] + HELP,
    env = MACHINE,
    cache = False,
)
test(
    name = "crashtestexfat",
    cmd = ["python3", "tests/crash.py", B, env("OVMF", "/usr/share/OVMF"), env("SEED", ""), env("STEPS", "300"), env("CUTS", "250"), "exfat"],
    data = [":image"] + HELP,
    env = MACHINE,
    cache = False,
)
# an ext4 that gets larger, and the power goes meanwhile
test(name = "growtest", cmd = ["python3", "tests/grow.py", B, env("OVMF", "/usr/share/OVMF"), env("SEED", ""), env("CUTS", "60")], data = [":image"] + HELP, env = MACHINE, cache = False)
test(
    name = "crashtest4",
    cmd = ["python3", "tests/crash.py", B, env("OVMF", "/usr/share/OVMF"), env("SEED", ""), env("STEPS", "400"), env("CUTS", "250"), "ext4"],
    data = [":image"] + HELP,
    env = MACHINE,
    cache = False,
)
