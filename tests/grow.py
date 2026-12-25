#!/usr/bin/env python3
"""grow.py BUILD_DIR OVMF_DIR [SEED [CUTS]]: an ext4 gets larger while it is written to (tests/glibc/larger.c), and the power goes meanwhile: as crash.py
does it, but for a volume of many groups of blocks. e2fsck has to find nothing but the journal to see to, and what was finished before has to be there."""
import concurrent.futures
import os
import random
import re
import shutil
import subprocess
import sys

import crash
import ext4

DISK = 900 << 20


def judge(name, img, writes, cut, seed):  # None, or what is wrong
    rnd, f = random.Random(seed), "%s-%d.img" % (name, cut)
    try:
        subprocess.run(["cp", "--sparse=always", img, f], check=True)
        last = max([i for i in range(cut) if writes[i][0]] + [-1])  # as far as that the disk has been told to make it last
        with open(f, "rb+") as d:
            for i, (_, where, data) in enumerate(writes[:cut]):
                step = len(data) or 1 if i <= last or not where else crash.SEC  # (the first block is written in place, by Linux too: it has to be whole)
                for at in range(0, len(data), step):
                    if i <= last or rnd.random() < 0.5:
                        d.seek(where + at), d.write(data[at : at + step])
        status, out = ext4.run("e2fsck", "-p", f)
        if status:
            return "e2fsck -p: %d: %s" % (status, out)
        status, out = ext4.run("e2fsck", "-fn", f)
        if status:
            return "e2fsck: %d: %s" % (status, out)
        names = ext4.run("debugfs", "-R", "ls -p /", f)[1]
        sizes = [int(n) for n in re.findall(r"/size-(\d+)/", names)]
        blocks = int(re.search(r"Block count:\s+(\d+)", ext4.run("dumpe2fs", "-h", f)[1]).group(1))
        if sizes and blocks < max(sizes) * 256:
            return "it had %d MiB once, and has %d blocks" % (max(sizes), blocks)
        for n in range(3 * len(sizes)):
            b = subprocess.run(["debugfs", "-R", "cat /f%d" % n, f], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, env=dict(os.environ, PATH=os.environ["PATH"] + ":/usr/sbin:/sbin")).stdout
            if n % 3 and b != bytes([97 + n % 26]) * 300000:
                return "file f%d is not what it was" % n
        return None
    finally:
        os.unlink(f)


def main(b, ovmf, seed=None, cuts=60):
    seed = int(seed) if seed else random.randrange(1 << 32)
    rnd, name = random.Random(seed), "%s/grow" % b
    print("grow: seed %d" % seed)
    for options in (["-O", "metadata_csum,64bit"], ["-O", "^metadata_csum,^uninit_bg,^64bit"]):
        img, log = name + ".img", name + ".writes"
        for f in (img, log):
            if os.path.exists(f):
                os.unlink(f)
        os.makedirs(name + ".d", exist_ok=True)
        with open(img, "wb") as f:
            f.truncate(DISK)
        ext4.mkfs(img, 120 << 20, "test", name + ".d", *options)
        base = name + "-base.img"
        subprocess.run(["cp", "--sparse=always", img, base], check=True)
        open(log, "wb").close()
        status, out = crash.qemu(b, ovmf, ["-drive", "if=none,id=vol,driver=blklogwrites,file.driver=raw,file.file.driver=file,file.file.filename=%s," % img +
                                           "log.driver=raw,log.file.driver=file,log.file.filename=%s,log-sector-size=512" % log], "init=larger exit mount=all trim=off", name + ".log")
        if "larger: done" not in out or "panic" in out:
            sys.exit("FAIL: it did not get larger (qemu status %d; the log: %s.log)" % (status, name))
        writes, _ = crash.record(log)
        if judge(name, img, [], 0, 0):
            sys.exit("FAIL: %s, at the end: %s" % (img, judge(name, img, [], 0, 0)))
        places = sorted(rnd.sample(range(1, len(writes)), min(int(cuts), len(writes) - 1)))
        with concurrent.futures.ThreadPoolExecutor(4) as pool:
            for cut, bad in zip(places, pool.map(lambda c: judge(name, base, writes, c, seed + c), places)):
                if bad:
                    sys.exit("FAIL: the power went after %d of %d writes (%s): %s" % (cut, len(writes), " ".join(options), bad))
        print("%s: %d writes, %d cuts: ok" % (" ".join(options), len(writes), len(places)))
        for f in (img, log, base):
            os.unlink(f)
    shutil.rmtree(name + ".d", ignore_errors=True)
    print("PASS")


if __name__ == "__main__":
    main(*sys.argv[1:])
