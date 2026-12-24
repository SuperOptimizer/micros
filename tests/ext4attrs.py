#!/usr/bin/env python3
"""ext4attrs.py: attributes with names, for ext4.sh.
  give DIR     files with some, for mke2fs to take
  share IMAGE  two of them have theirs in one block, as Linux does it
  look IMAGE   what tests/glibc/attrs.c left there is what Linux's debugfs reads"""
import os
import struct
import subprocess
import sys


def acl(s):  # as programs have it: (tag, bits, id)...
    return struct.pack("<I", 2) + b"".join(struct.pack("<HHI", *a) for a in s)


def debugfs(image, *what, write=False):
    r = subprocess.run(["debugfs"] + ["-w"] * write + ["-f", "-", image], input="\n".join(what).encode(), capture_output=True, check=True)
    return r.stdout.decode(errors="replace")


NO = 0xFFFFFFFF
RAW = struct.pack("<5I", 0x02000001, 1 << 13, 0, 0, 0)
what, at = sys.argv[1:]
if what == "give":
    os.mkdir(at + "/attrs-given")
    for name in "fgh":
        p = at + "/attrs-given/" + name
        with open(p, "w") as f:
            f.write(name)
        os.chmod(p, 0o644)
        if name != "h":
            os.setxattr(p, "user.given", b"from Linux")
    os.setxattr(at + "/attrs-given/g", "user.long", b"l" * 2000)
    os.setxattr(at + "/attrs-given/f", "security.capability", RAW)
    os.setxattr(at + "/attrs-given/f", "system.posix_acl_access", acl([(1, 6, NO), (2, 6, 1000), (4, 4, NO), (16, 6, NO), (32, 4, NO)]))
elif what == "share":
    block = debugfs(at, "stat /attrs-given/g").split("File ACL: ")[1].split()[0]
    debugfs(at, "sif /attrs-given/h file_acl " + block, write=True)
    if subprocess.run(["e2fsck", "-fy", at], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode != 1:
        sys.exit("ext4attrs.py: e2fsck did not count who shares the block")
elif what == "look":
    want = {
        "/attrs-kept/f": {"user.small": b"s", "user.long": b"k" * 3000, "security.capability": RAW, "system.posix_acl_access": None},
        "/attrs-kept/h": {"user.b": b"2"},
        "/attrs-kept/g": {"system.posix_acl_access": None},
        "/attrs-kept": {"trusted.dir": b"", "system.posix_acl_default": None},
        "/attrs-given/f": {"user.given": b"from Linux", "user.more": b"from here", "security.capability": RAW, "system.posix_acl_access": None},
        "/attrs-given/g": {"user.long": b"l" * 2000},
    }
    bad = 0
    for path, attrs in want.items():
        names = [w.split(" (")[0].strip() for w in debugfs(at, "ea_list " + path).splitlines() if " (" in w and not w.startswith("debugfs")]
        if sorted(names) != sorted(attrs):
            bad, _ = 1, print("ext4attrs.py: %s has %s" % (path, names))
        for name, value in attrs.items():
            out = at + ".value"
            debugfs(at, "ea_get -f %s %s %s" % (out, path, name))
            got = open(out, "rb").read() if os.path.exists(out) else None
            if os.path.exists(out):
                os.unlink(out)
            if value is not None and got != value:
                bad, _ = 1, print("ext4attrs.py: %s of %s is %r" % (name, path, got))
    if "01 00 00 00 01 00 06 00 02 00 07 00 e8 03 00 00 04 00 04 00 08 00 06 00 32 00 00 00 10 00 06 00 20 00 00 00" not in debugfs(at, "stat /attrs-kept/f").replace("\n", " "):
        bad, _ = 1, print("ext4attrs.py: an access list is not as the disk has them")
    sys.exit(bad)
