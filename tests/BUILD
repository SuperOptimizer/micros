# The tests that want root and other checkouts: micros beside Linux, on one wire or doing the same work.
#   microbuild test //tests:linux    TCP against Linux's, in microemu (root, /dev/net/tun; MICROEMU= the program)
#   microbuild test //tests:tools    mcc, microbuild and git at work, and micros built, here and on Linux (root; MICROC=, MICROBUILD= their sources)
#   microbuild test //tests:git      git by name from and to servers on Linux, git:// and https:// (root; MICROEMU=, MICROC=)
#   microbuild test //tests:virtio   the network tests again, on QEMU's virtio-net (root; MICROEMU=, for its net.sh, and MICROC=, for git)
MCC = env("MCC", "")
B = "build/mcc" if MCC + env("SELF", "") else "build"
MICROEMU = env("MICROEMU", "../microemu/build/microemu")
MICROC = env("MICROC", "../microc")
MICROBUILD = env("MICROBUILD", "../microbuild")
MACHINE = {"OVMF": env("OVMF", "/usr/share/OVMF"), "SMP": env("SMP", "4"), "MEM": env("MEM", "2G"), "CPU": env("CPU", "max"),
           "JIT": env("JIT", ""), "TEST_TIMEOUT": env("TEST_TIMEOUT", "")}

test(name = "linux", cmd = ["sh", "tests/linux.sh", MICROEMU, B], data = ["//:kernel", "//:initrd"], env = MACHINE, cache = False)
test(name = "tools", cmd = ["sh", "tests/tools/run.sh", MICROC, MICROBUILD, B], data = ["//:image"], env = MACHINE, cache = False)
test(name = "git", cmd = ["sh", "tests/git.sh", MICROEMU, MICROC, B], data = ["//:kernel"], env = MACHINE, cache = False)
test(name = "virtio", cmd = ["sh", "tests/virtio.sh", MICROEMU, B, MICROC], data = ["//:image"], env = MACHINE, cache = False)
