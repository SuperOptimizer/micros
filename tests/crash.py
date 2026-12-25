#!/usr/bin/env python3
"""crash.py BUILD_DIR OVMF_DIR [SEED [STEPS [CUTS [ext4]]]]: the power goes, some hundreds of times.

QEMU writes down every write, flush and trim its NVMe disk is given (blklogwrites) while tests/glibc/crash.c takes a
volume through random steps, each made to last by fsync or sync. Then, at places all along that record, the disk is
put together as it could be had the power gone there: everything up to the last flush, and of what came after it any
part, by sectors. What is trimmed is
filled with noise, as a drive may give back anything from there. Each time the volume must add up (tools/mfs.py, which knows the format and not the kernel's code) and hold
what every finished step left; the step that was under way may be done, or not, or as far as such a step may be. The
last few of those disks are given to the kernel, which must find on them what mfs.py finds, and pass its own tests there.
With `ext4` the volume is one of those, and it is Linux's tools that take the place of mfs.py (ext4.py); with `vfat` or `exfat`
one of those, of some kind, with files on it that lie about as others may have left them (vfat.py, exfat.py)."""
import concurrent.futures
import io
import os
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile

here = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(here, "..", "tools"))
import ext4  # noqa: E402
import mfs  # noqa: E402
import exfat  # noqa: E402
import vfat  # noqa: E402

SEC, MIB = 512, 8  # small, so that room is used again soon


def pattern(off, n, salt, cache={}):
    if not cache:
        cache[0] = bytes((i * 2654435761 & 0xFFFFFFFF) >> 13 & 255 for i in range(1 << 22))  # more than any file is long
    return cache[0][off + salt : off + salt + n]


class Model:  # the tree as it should be: name -> [contents, its attribute], None for a directory; two names of a file have the same list
    def __init__(self):
        self.t = {}

    def copy(self):
        m, seen = Model(), {}
        m.t = {k: v if v is None else seen.setdefault(id(v), list(v)) for k, v in self.t.items()}
        return m

    def step(self, s):
        op, a, *r = s.split()
        t, n = self.t, [int(x) if x.isdigit() else x for x in r]
        if op == "replace":
            t[a] = [pattern(0, n[0], n[1]), b""]
        elif op == "rewrite":
            t[a][0] = pattern(0, n[0], n[1])
        elif op == "append":
            f = t.setdefault(a, [b"", b""])
            f[0] += pattern(len(f[0]), n[0], n[1])
        elif op == "behind":
            f = t.setdefault(a, [b"", b""])
            f[0] += pattern(len(f[0]), n[0] + n[1], n[2])
        elif op == "over":
            f = t[a]
            f[0] = f[0][: n[0]] + pattern(n[0], n[1], n[2]) + f[0][n[0] + n[1] :]
        elif op == "punch":
            f = t[a]
            f[0] = f[0][: n[0]] + bytes(max(0, min(n[1], len(f[0]) - n[0]))) + f[0][n[0] + n[1] :]
        elif op == "cut":
            t[a][0] = t[a][0][: n[0]].ljust(n[0], b"\0")
        elif op in ("unlink", "rmdir"):
            del t[a]
        elif op == "mkdir":
            t[a] = None
        elif op == "rename":
            t[n[0]] = t.pop(a)
        elif op == "link":
            t[n[0]] = t[a]
        elif op == "mark":
            t[a][1] = pattern(0, n[0], n[1])
        elif op == "many":
            for i in range(n[0]):
                t["%s%d" % (a, i)] = [pattern(0, n[1], n[2] + i), b""]
        elif op == "few":
            for i in range(n[0]):
                del t["%s%d" % (a, i)]


def invent(rnd, steps, m, never=()):
    m, out, serial, sets = m.copy(), [], 0, []
    while len(out) < steps:
        files = [k for k, v in m.t.items() if v is not None and k[0] not in "mb"]
        raw = [k for k in m.t if k[0] == "b"]
        dirs = [k for k, v in m.t.items() if v is None]
        serial += 1
        new = rnd.choice([d + "/" for d in dirs] + [""] * 3) + "f%d" % serial
        size = rnd.choice([rnd.randrange(1, 300), rnd.randrange(1, 40000), rnd.randrange(1, 900000)])
        salt, op = rnd.randrange(1 << 18), rnd.randrange(26)
        total = sum(len(v[0]) for v in m.t.values() if v)
        a = rnd.choice(files) if files else None
        if total > 5 << 20 or len(files) > 60:
            op = 6
        if a is None or op < 2:
            s = "replace %s %d %d" % (new, size, salt)
        elif op == 2:
            s = "replace %s %d %d" % (a, size, salt)
        elif op > 23:  # a hole, mostly of whole blocks
            b = rnd.choice(raw) if raw and op == 25 else a
            at = rnd.randrange(len(m.t[b][0]) + 1) & (-4096 if rnd.random() < 0.7 else -1)
            s = "punch %s %d %d" % (b, at, rnd.choice([4096 * rnd.randrange(1, 40), rnd.randrange(1, 100000)]))
        elif op > 21:  # an attribute, or none any more; now and then one that needs a block of its own
            s = "mark %s %d %d" % (a, rnd.choice([0, rnd.randrange(1, 40), rnd.randrange(1, 3500)]), salt)
        elif op > 17:  # nothing but whole blocks, past the cache
            b = rnd.choice(raw) if len(raw) > 2 else "b%d" % serial
            have = len(m.t.get(b, [b""])[0]) // 4096
            if have > 100:
                s = "unlink %s" % b if op == 21 else "over %s %d %d %d" % (b, 4096 * rnd.randrange(60), 4096 * rnd.randrange(1, 40), salt)
            elif have and op < 21:
                at = rnd.randrange(have)
                s = "over %s %d %d %d" % (b, 4096 * at, 4096 * rnd.randrange(1, have - at + 1), salt)
            else:
                s = "append %s %d %d" % (b, 4096 * rnd.randrange(1, 60), salt)
        elif op == 17:
            s = "behind %s %d %d %d" % (a, 4096 * rnd.randrange(1, 9) - len(m.t[a][0]) % 4096, 4096 * rnd.randrange(1, 20), salt)
        elif op > 13:
            s = "rewrite %s %d %d" % (a, size if op == 14 else min(max(len(m.t[a][0]), 1), 1 << 20), salt)
        elif op < 5:
            s = "append %s %d %d" % (a if len(m.t[a][0]) < 1 << 20 else new, size, salt)
        elif op == 5 and len(m.t[a][0]) > 1:
            at = rnd.randrange(len(m.t[a][0]) - 1) & (-4096 if rnd.random() < 0.7 else -1)  # mostly as a write past the cache has to be
            s = "over %s %d %d %d" % (a, at, rnd.randrange(1, min(len(m.t[a][0]) - at, 100000) + 1), salt)
        elif op == 6:
            s = "unlink %s" % a
        elif op == 7:
            s = "cut %s %d" % (a, rnd.randrange(len(m.t[a][0]) + 9000))
        elif op == 8 and len(dirs) < 5:
            s = "mkdir d%d" % serial
        elif op == 9 and [d for d in dirs if not any(k.startswith(d + "/") for k in m.t)]:
            s = "rmdir %s" % [d for d in dirs if not any(k.startswith(d + "/") for k in m.t)][0]
        elif op == 10:
            s = "rename %s %s" % (a, new)
        elif op == 11:
            s = "link %s %s" % (a, new)
        elif op == 12 and len(sets) < 3:
            sets.append((serial, rnd.randrange(2, 60)))
            s = "many m%d- %d %d %d" % (*sets[-1], rnd.randrange(1, 9000), salt)
        elif op == 13 and sets:
            s = "few m%d- %d" % sets.pop(0)
        else:
            continue
        if s.split()[0] in never:
            continue
        m.step(s)
        out.append(s)
    return out


def mixed(now, old, new):  # every sector as before or as after
    return len(now) == max(len(old), len(new)) and all(
        now[i : i + SEC] in (old[i : i + SEC], new[i : i + SEC]) for i in range(0, len(now), SEC))


def excused(s, name, now, old, new):  # what a step under way may have made of one of its files
    op = s.split()[0]
    if now in (old, new):
        return True
    if op == "replace" and name == "tmp" or op == "many":
        return now == b"" or op == "replace"  # there, and its contents not yet
    if op == "rewrite":
        return now is not None and new.startswith(now)  # (the whole blocks go first when they go past the cache)
    if op in ("append", "behind"):
        return now is not None and new.startswith(now) and now.startswith(old or b"")
    return op in ("over", "punch") and now is not None and mixed(now, old, new)


def compare(v, before, after, s):  # None, or what is wrong
    tree, marks = {}, {}
    for p, f in v.tree():
        marks[p[1:]] = f.attrs.get(b"user.mark", b"")
        tree[p[1:]] = "dir" if f.isdir() else v.data(p)
    for k in ("steps", "mark"):
        if len(tree.pop(k, b"")) == 0:
            return "%s is gone" % k
    for k, now in marks.items():
        might = [m.t[k][1] for m in (before, after) if m.t.get(k)]
        if might and now not in might:
            return "%s has an attribute of %d bytes that nobody gave it" % (k, len(now))
    flat = [{k: "dir" if c is None else c[0] for k, c in m.t.items()} for m in (before, after)]
    for k in set(tree) | set(flat[0]) | set(flat[1]):
        now, old, new = tree.get(k), flat[0].get(k), flat[1].get(k)
        if now == old == new:
            continue
        if old is None and new is None and s and k[0] == "x" and any(n in s.split() and flat[0].get(n) == now for n in ("%s%d" % (c, 10000 + int(k[1:])) for c in "fb")):
            continue  # (a FAT: what it had for a long name went, and the short one, in the next sector, not yet: vfat.py calls f10014 x14 as well)
        if old == new and not (k == "tmp" and s and s.startswith("replace")):
            return "%s is not as finished steps left it: %s, not %s" % (k, *("absent" if x is None else "%d bytes" % len(x) for x in (now, old)))
        if not s or not excused(s, k, now, old, new):
            return "%s is as '%s' cannot leave it" % (k, s)
    return None


NOISE = random.Random(7).randbytes(MIB << 20)


def record(path):  # [(kind, sector, data)] of dm-log-writes' format, and which of them are trims
    out, trims = [], []
    with open(path, "rb") as f:
        b = f.read(SEC)
        magic, version, n, size = struct.unpack_from("<QQQI", b)
        assert magic == 0x6A736677736872 and version == 1
        f.seek(size)
        for _ in range(n):
            b = f.read(size)
            sector, count, flags, _ = struct.unpack_from("<QQQQ", b)
            if flags & 4:  # a trim: these blocks may hold anything from now on (a length is given, and no data)
                out.append((flags & 1, sector * size, NOISE[: count * size]))
                trims.append(len(out) - 1)
                f.seek(-(-f.tell() // size) * size)
            else:
                out.append((flags & 1, sector * size, f.read(count * size) if count else b""))
    return out, trims


class Disk:  # a file, as far as mfs.Volume cares: a disk and some other sectors in front of it
    def __init__(self, base, over):
        self.base, self.over, self.at = base, over, 0

    def seek(self, at):
        self.at = at

    def read(self, n):
        b = bytearray(self.base[self.at : self.at + n])
        first = self.at // SEC
        if self.over:
            for s in range(first, first + n // SEC):
                if s in self.over:
                    b[s * SEC - self.at : (s + 1) * SEC - self.at] = self.over[s]
        self.at += n
        return bytes(b)


def qemu(b, ovmf, disk, cmdline, log, timeout=300):
    with tempfile.NamedTemporaryFile(dir=b) as pflash:
        shutil.copyfile(ovmf + "/OVMF_VARS_4M.fd", pflash.name)
        r = subprocess.run(["qemu-system-x86_64", "-machine", "q35", "-cpu", "max", "-smp", os.environ.get("SMP", "4"), "-m", "1G", "-net", "none", "-no-reboot",
                            "-drive", "if=pflash,format=raw,readonly=on,file=%s/OVMF_CODE_4M.fd" % ovmf, "-drive", "if=pflash,format=raw,file=" + pflash.name,
                            "-drive", "format=raw,file=fat:rw:%s/esp" % b, *disk, "-device", "nvme,serial=micros1,drive=vol",
                            "-device", "isa-debug-exit,iobase=0xf4,iosize=4", "-serial", "stdio", "-display", "none",
                            "-fw_cfg", "name=opt/micros/cmdline,string=" + cmdline + " "], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout)
    out = re.sub(rb"\x1b\[[0-9;=?]*[A-Za-z]|\r", b"", r.stdout).decode(errors="replace")
    with open(log, "w") as f:
        f.write(out)
    return r.returncode, out


KINDS = {"mfs": mfs, "ext4": ext4, "vfat": vfat, "exfat": exfat}
FATS = (vfat, exfat)


def judge(fs, disk, before, after, step):  # None or what is wrong, and which log it has
    kind = KINDS[fs]
    try:
        v = kind.Volume(disk)
        v.check()
        return compare(v, before, after, step), v.gen
    except kind.Bad as e:
        return "the volume does not add up: %s" % e, 0


def main(b, ovmf, seed=None, steps=300, cuts=400, fs="mfs"):
    global MIB, NOISE
    kind = KINDS[fs]
    if kind is ext4:
        MIB, NOISE = 24, NOISE * 3
    seed = int(seed) if seed else random.randrange(1 << 32)
    rnd, steps, cuts = random.Random(seed), int(steps), int(cuts)
    name = "%s/crash" % b + ("" if kind is mfs else "-" + fs)
    img, log = name + ".img", name + ".writes"
    print("crash: %s, seed %d" % (fs, seed))
    first = Model()
    if kind in FATS:
        form = kind.shape(rnd)
        print("crash: %s, clusters of %d bytes" % ("exFAT" if kind is exfat else "FAT%d" % form[0], form[1]))
        for i in range(25):
            first.t["%s%d" % (rnd.choice("fffb"), 10000 + i)] = [pattern(0, rnd.choice([rnd.randrange(300), rnd.randrange(20000), 4096 * rnd.randrange(40)]), i), b""]
        for k in [k for k in first.t if k[0] == "b"]:
            first.t[k][0] = first.t[k][0][: len(first.t[k][0]) & -4096]
    script = invent(rnd, steps, first, ("link", "mark", "punch") if kind in FATS else ())
    with tempfile.TemporaryDirectory(dir=b) as t:
        with open(t + "/steps", "w") as f:
            f.write("\n".join(script) + "\n")
        with open(t + "/mark", "wb") as f:
            f.write(b"\1" * 4096)
        if kind in FATS:
            kind.make(img, rnd, form, {**{k: v[0] for k, v in first.t.items()}, "steps": ("\n".join(script) + "\n").encode(), "mark": b"\1" * 4096})
        elif kind is ext4:
            if os.path.exists(img):
                os.unlink(img)
            ext4.mkfs(img, MIB << 20, "test", t)
        else:
            with open(img, "wb+") as f:
                f.truncate(MIB << 20)
                mfs.mkfs(f, 0, MIB << 20, "test")
            mfs.main(["put", img, t + "/steps", t + "/mark", "/"])
    with open(img, "rb") as f:
        base = bytearray(f.read())
    open(log, "wb").close()
    status, out = qemu(b, ovmf, ["-drive", "if=none,id=vol,driver=blklogwrites,file.driver=raw,file.file.driver=file,file.file.filename=%s," % img +
                                 "log.driver=raw,log.file.driver=file,log.file.filename=%s,log-sector-size=512,discard=unmap" % log], "init=crash exit mount=all trim=0:20", name + ".log")
    if "crash: %d steps done" % steps not in out:
        sys.exit("FAIL: the steps were not done (qemu status %d; the log: %s.log)" % (status, name))
    writes, trims = record(log)
    if kind in FATS and kind.fsck(img):
        sys.exit("FAIL: fsck has something to say of %s, which was unmounted: %s" % (img, kind.fsck(img)))
    if len(trims) < steps // 4:
        sys.exit("FAIL: only %d trims, in %d steps" % (len(trims), steps))
    models = [first]
    for s in script:
        m = models[-1].copy()
        m.step(s)
        models.append(m)

    places = set(rnd.sample(range(1, len(writes) + 1), min(cuts, len(writes))))
    for i, (_, where, data) in enumerate(writes):  # and wherever one log takes another's place
        if data and where < 2 * mfs.BLOCK and kind not in FATS:
            places |= set(range(i, min(i + 5, len(writes) + 1)))
    places = sorted(places)
    pending, at, done, checked, kept, supers, asked = [], 0, 0, 0, [], set(), []
    pool = concurrent.futures.ProcessPoolExecutor(min(os.cpu_count() or 1, 4))

    def answers(most):  # what has been asked for is looked at, but for so many
        while len(asked) > most:
            answer, disk, cut, done, step = asked.pop(0)
            bad, gen = answer.result()
            if bad:
                with open(name + ".bad", "wb") as f:
                    f.write(disk())
                sys.exit("FAIL: cut after write %d of %d, %d steps done, then '%s': %s (the disk: %s.bad)" % (cut, len(writes), done, step, bad, name))
            supers.add(gen)
    for cut in places:
        while at < cut:
            flush, where, data = writes[at]
            if data[:16] == b"MARK OF A STEP: ":
                done, = struct.unpack_from("<I", data, 16)
            if data:
                pending.append((where, data))
            if flush:
                for w, d in pending:
                    base[w : w + len(d)] = d
                pending = []
            at += 1
        for share in (0, 1, rnd.random(), rnd.random()) if pending else (0,):
            over = {}
            for w, d in pending:
                whole = rnd.random() < 0.5 or (kind is ext4 and w == 0)  # each write as a whole, or each of its sectors. (ext4's first block is written in place, by Linux too: it has to be whole)
                yes = rnd.random() < share
                for i in range(0, len(d), SEC):
                    if yes if whole else rnd.random() < share:
                        over[(w + i) // SEC] = d[i : i + SEC]
            disk = Disk(base, over)
            step = script[done] if done < steps else None
            image = disk.read(len(base))
            asked.append((pool.submit(judge, fs, io.BytesIO(image), models[done], models[min(done + 1, steps)], step), lambda image=image: image, cut, done, step))
            answers(8)
            checked += 1
            if (kind not in FATS and len(kept) < 3 and cut >= places[(len(kept) + 1) * len(places) // 4] and share not in (0, 1)):
                kept.append(image)
    answers(0)
    print("crash: %d steps, %d writes, %d trims; %d disks as a power cut could leave them, with %d different logs: all of them right" % (steps, len(writes) - len(trims), len(trims), checked, len(supers)))
    for i, disk in enumerate(kept):
        v = kind.Volume(io.BytesIO(disk))
        with open(img, "wb") as f:
            f.write(disk)
        status, out = qemu(b, ovmf, ["-drive", "if=none,id=vol,format=raw,file=" + img], "test=disk mount=all", name + "-%d.log" % i)
        if kind is mfs:
            dirs = sum(f.isdir() for f in v.files.values()) - 1
            want = "volume /test: %d files, %d directories" % (len(v.files) - 1 - dirs, dirs)
        else:
            want = "ext4 /test: "
        if want not in out or not re.search("tests: all passed", out):
            sys.exit("FAIL: the kernel on such a disk: %s, or a test failed (the log: %s-%d.log)" % (want, name, i))
        with open(img, "rb") as f:
            again = kind.Volume(f)
            again.check()
            if {p: x.isdir() or v.data(p) for p, x in v.tree()} != {p: x.isdir() or again.data(p) for p, x in again.tree()}:
                sys.exit("FAIL: the kernel, having tested on such a disk, left other files than there were")
    print("crash: the kernel starts from %d of them" % len(kept))
    print("PASS")


if __name__ == "__main__":
    main(*sys.argv[1:])
