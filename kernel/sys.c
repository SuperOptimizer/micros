/* Linux's x86-64 system calls, by their numbers: the ones about memory, time, identity and processes here, the ones
   about files in fs.c. A call that is not here is said once on the console and fails with ENOSYS. */
#include "k.h"

/* ---- ranges: those that mmap gave out, and those that a child is not to have ---- */

static bool vma_overlap(const Vma *v, uint64_t start, uint64_t end)
{
    for (; v && v->end > start; v = v->next)
        if (v->start < end) return true;
    return false;
}
/* [start, end), which overlaps none of the list, is in it. False: no memory to note it. */
bool vma_add(Vma **list, uint64_t start, uint64_t end)
{
    Vma **pa = nullptr, **pp = list; /* pa: the link to the range just above the new one; pp: to the one below */
    while (*pp && (*pp)->start > start) pa = pp, pp = &(*pp)->next;
    Vma *below = *pp, *above = pa ? *pa : nullptr;
    bool ja = above && above->start == end, jb = below && below->end == start;
    if (ja && jb) {
        above->start = below->start, above->next = below->next;
        kfree(below);
    } else if (ja)
        above->start = start;
    else if (jb)
        below->end = end;
    else {
        Vma *v = kmalloc(sizeof *v);
        if (!v) return false;
        *v = (Vma){start, end, below};
        *pp = v;
    }
    return true;
}
/* Nothing in [start, end) is in the list any more. False: no memory to cut a range in two, and nothing has changed. */
bool vma_remove(Vma **list, uint64_t start, uint64_t end)
{
    for (Vma **pp = list, *v; (v = *pp) && v->end > start;) {
        if (v->start >= end)
            pp = &v->next;
        else if (v->start < start && v->end > end) {
            Vma *lo = kmalloc(sizeof *lo);
            if (!lo) return false;
            *lo = (Vma){v->start, start, v->next};
            v->start = end, v->next = lo;
            break;
        } else if (v->start < start)
            v->end = start, pp = &v->next;
        else if (v->end > end)
            v->start = end, pp = &v->next;
        else {
            *pp = v->next;
            kfree(v);
        }
    }
    return true;
}
/* The highest free range of len bytes, on a 2 MiB boundary if it is large enough for such pages; or 0. */
static uint64_t vma_gap(Space *s, uint64_t len)
{
    uint64_t align = len >= 2 * MiB ? 2 * MiB : PAGE, hi = MMAP_TOP;
    for (Vma *v = s->vmas;; v = v->next) {
        uint64_t lo = v ? MAX(v->end, MMAP_BASE) : MMAP_BASE;
        if (hi > lo && hi - lo >= len && DOWN(hi - len, align) >= lo) return DOWN(hi - len, align);
        if (!v || v->start <= MMAP_BASE) return 0;
        hi = MIN(hi, v->start);
    }
}

/* A device's memory in a program's: it goes as it came, in one piece. */
static bool devs_in(Space *s, uint64_t start, uint64_t end, bool partly) /* is there any in [start, end)? partly: that goes on outside it */
{
    for (DevMap *m = s->devs; m; m = m->next)
        if (m->start < end && start < m->end && (!partly || m->start < start || m->end > end)) return true;
    return false;
}
static void devs_drop(Space *s, uint64_t start, uint64_t end) /* it is mapped no more */
{
    for (DevMap **pp = &s->devs, *m; (m = *pp);)
        if (m->start < end && start < m->end) *pp = m->next, file_put(m->f), kfree(m);
        else pp = &m->next;
}

/* ---- memory ---- */

static uint64_t prot_flags(uint64_t prot) /* PROT_READ 1, WRITE 2, EXEC 4; none: memory the process cannot touch */
{
    return (prot & 7 ? PTE_U : 0) | (prot & 2 ? PTE_W : 0) | (prot & 4 ? 0 : PTE_NX);
}
/* More than this cannot be: of what is promised, more than the machine has; of what is there at once, more than is free. */
static bool too_much(uint64_t len, bool now) { return len > (now ? pmm_free_bytes() : pmm_total_bytes()) + swap_bytes(now); }
/* Memory where there is nothing: promised, or there at once if others are to have it as well or the process wants all its memory so. */
static int memory(Space *s, uint64_t addr, uint64_t len, uint64_t flags)
{
    if (flags & PTE_COMMON) return uvm_alloc(s->root, addr, len, flags);
    return uvm_promise(s->root, addr, len, flags) || (s->upfront && uvm_populate(s->root, addr, len)) ? -1 : 0;
}
/* A file can be mapped shared: that is the file itself, one in memory (fs.c) or on a disk (share.c). Any can be mapped privately: then the mapping is the file's contents copied, now, into memory of the process's own. What is written to such memory never reaches the file. Memory without a
   file can be shared, with the children that a process makes: it is there from the start, whatever may be done with it at first. */
static void give_back(Space *s, uint64_t addr, uint64_t len) /* memory, but not from under a disk that is writing to it (cache.c) */
{
    share_unmap(s, addr, addr + len);
    rw_lock(&s->lent, true);
    uvm_free(s->root, addr, len);
    rw_unlock(&s->lent);
    devs_drop(s, addr, addr + len);
    if (s->shms) shm_drop(s, addr, addr + len);
}
static uint64_t mapped(Space *s, uint64_t va, uint64_t end);
static bool forget(Space *s, uint64_t start, uint64_t end) /* nothing is mapped there any more, say the lists. False: no memory to say that, and all of it still is */
{
    area_remove(s, start, end);
    return share_split(s, start) && share_split(s, end) && vma_remove(&s->unforked, start, end) && vma_remove(&s->undumped, start, end) && vma_remove(&s->wiped, start, end) && vma_remove(&s->locked, start, end) && vma_remove(&s->vmas, start, end);
}
/* file: or null, the reference is taken; at, m: what ipc.c has it noted by */
long file_mmap(Proc *p, uint64_t addr, uint64_t len, uint64_t prot, uint64_t flags, File *file, uint64_t off, void *at, void *m)
{
    enum { SHARED = 1, FIXED = 0x10, ANON = 0x20, LOCKED = 0x2000, NORESERVE = 0x4000, POPULATE = 0x8000, NOREPLACE = 0x100000 };
    Space *s = p->space;
    DevMap *dm = nullptr;
    uint64_t pa = 0;
    long piece = 0;
    bool shares = false;
    len = UP(len, PAGE);
    if (file) {
        if ((file->flags & 3) == 1) return file_put(file), -EACCES; /* what is not to be read */
        if (file->ops->map) {
            piece = (flags & 3) != SHARED || (prot & 4) || !(prot & 3) ? -EINVAL : file->ops->map(file, off, len, prot & 2, &pa);
            if (piece >= 0 && !(dm = kmalloc(sizeof *dm))) piece = -ENOMEM;
            if (piece < 0) return file_put(file), piece;
        } else if ((flags & SHARED) && (prot & 2) && (file->flags & 3) != 2) {
            file_put(file);
            return -EACCES;
        } else if ((flags & SHARED) && (prot & 2) && file_sealed(file)) {
            return file_put(file), -EPERM;
        } else if ((flags & SHARED) && node_shares(file, prot & 2)) {
            shares = true;
        } else if (!file->ops->seek || !file->ops->write || ((flags & SHARED) && (prot & 2))) {
            file_put(file);
            return -ENODEV;
        }
    }
    long r = file ? file_kept(file, (flags & SHARED) && (prot & 2)) : 0;
    if (r) return file_put(file), r;
    uint64_t common = (flags & (ANON | SHARED)) == (ANON | SHARED) ? PTE_COMMON : 0;
    bool mem = !dm && !shares && (file || common || (prot & 7));
    mutex_lock(&s->lock);
    if (mem && !((flags & NORESERVE) && !file && !common) && too_much(len, file || common))
        r = -ENOMEM;
    else if (s->nareas >= MOST_AREAS)
        r = -ENOMEM;
    else if (flags & (FIXED | NOREPLACE)) {
        if (addr < USER_MIN || !urange(addr, len))
            r = -ENOMEM;
        else if (flags & NOREPLACE)
            r = vma_overlap(s->vmas, addr, addr + len) ? -EEXIST : 0;
        else if (devs_in(s, addr, addr + len, true))
            r = -EINVAL;
        else if (!forget(s, addr, addr + len))
            r = -ENOMEM;
        else
            give_back(s, addr, len);
    } else if (addr < MMAP_BASE || addr >= MMAP_TOP || len > MMAP_TOP - addr || vma_overlap(s->vmas, addr, addr + len)) /* no hint we can follow */
        r = (addr = vma_gap(s, len)) ? 0 : -ENOMEM;
    if (!r && !vma_add(&s->vmas, addr, addr + len)) r = -ENOMEM;
    if (!r && dm) {
        *dm = (DevMap){addr, addr + len, file, s->devs}, s->devs = dm, file = nullptr;
        const FileOps *ops = dm->f->ops;
        for (uint64_t done = 0; done < len && !r; done += piece ? (uint64_t)piece : len) {
            if (done) piece = ops->map(dm->f, off + done, len - done, prot & 2, &pa);
            if (piece < 0 || uvm_device(s->root, addr + done, pa, piece ? (uint64_t)piece : len - done, prot_flags(prot) | (ops->combine ? PTE_WC : PTE_UC))) r = -ENOMEM;
        }
        if (r) give_back(s, addr, len), forget(s, addr, addr + len);
    } else
        kfree(dm);
    bool look = shares && (file->flags & 3) != 2;
    if (look) s->looks = true;
    uint64_t kind = prot_flags(prot) | (look ? PTE_LOOK : 0);
    if (!r && shares && (r = share_wants(file) ? share_map(s, file, addr, len, off, kind) : node_map(file, s->root, addr, len, off, kind))) give_back(s, addr, len), forget(s, addr, addr + len);
    enum { SMALL = 256 * KiB };
    Node *lib = !r && mem && file && (!(prot & 2) || len > SMALL) ? node_private(file) : nullptr; /* (most of a library's few variables are written to at once: a copy to begin with is cheaper) */
    if (lib && library_map(lib, s->root, addr, len, off, prot_flags(prot))) mem = false;
    else if (lib) give_back(s, addr, len);
    if (!r && (flags & (LOCKED | POPULATE)) && lib) uvm_populate(s->root, addr, len);
    if (!r && mem) {
        if ((file ? uvm_alloc(s->root, addr, len, prot_flags(prot | 3)) : memory(s, addr, len, prot_flags(prot) | common)) || (file && file_copied(file, addr, len, off) < 0)) {
            give_back(s, addr, len);
            forget(s, addr, addr + len); /* if even that fails, the range stays reserved and empty */
            r = -ENOMEM;
        } else if (file && (prot & 3) != 3)
            uvm_protect(s->root, addr, len, prot_flags(prot));
        if (!r && (flags & (LOCKED | POPULATE))) uvm_populate(s->root, addr, len); /* (as much as there is) */
    }
    if (!r && !dm && ((flags & LOCKED) || s->upfront)) vma_remove(&s->locked, addr, addr + len), vma_add(&s->locked, addr, addr + len);
    if (!r && at) shm_mapped(s, at, m, addr, len);
    if (!r) area_add(s, addr, addr + len, (uint32_t)prot | (!file && (flags & 0x100) ? AREA_GROWS : 0) | (file && (flags & SHARED) && ((file->flags & 3) != 2 || file_sealed(file)) ? AREA_READ : 0), (flags & 3) != 2, file ? file_place(file) : dm ? file_place(dm->f) : (Place){0}, off);
    mutex_unlock(&s->lock);
    if (file) file_put(file);
    return r ? r : (long)addr;
}
static long sys_mmap(Proc *p, uint64_t addr, uint64_t len, uint64_t prot, uint64_t flags, uint64_t fd, uint64_t off)
{
    enum { ANON = 0x20 };
    File *f = nullptr;
    if (off & (PAGE - 1)) return -EINVAL;
    if (!(flags & ANON) && !(f = fd_get(p, fd))) return -EBADF;
    if (f && file_zeroes(f)) { /* the old way to ask for memory */
        const bool may = (f->flags & 3) != 1 && ((flags & 3) != 1 || !(prot & 2) || (f->flags & 3) == 2);
        file_put(f), f = nullptr, flags |= ANON;
        if (!may) return -EACCES;
    }
    const uint64_t kind = flags & 15, known = 0x1ff0970 /* FIXED to HUGETLB, and what is only a hint */ | 15;
    if (!len || !kind || kind > 3 || ((flags & 0x10) && (addr & (PAGE - 1)))) return f ? file_put(f) : (void)0, -EINVAL;
    if (len > USER_END) return f ? file_put(f) : (void)0, -ENOMEM;
    if (f && packet_is(f)) { /* what it shares is memory, and not the socket */
        File *ring = kind & 1 && !off ? packet_ring(f, UP(len, PAGE)) : nullptr;
        file_put(f);
        if (!(f = ring)) return -EINVAL;
    }
    if (f && render_is(f)) {
        File *object = render_memory(f, &off);
        file_put(f);
        if (!(f = object)) return -EINVAL;
    }
    if (f && uring_is(f)) {
        File *ring = kind & 1 ? uring_memory(f, &off, len) : nullptr;
        file_put(f);
        if (!(f = ring)) return -EINVAL;
    }
    if (kind == 3) { /* SHARED_VALIDATE: nothing that is not known */
        if (flags & ~known) return f ? file_put(f) : (void)0, -EOPNOTSUPP;
        flags &= ~2ull;
    }
    addr = DOWN(addr, PAGE);
    swap_ready(flags & 0xa000 || (kind == 1 && flags & ANON) ? len : 0); /* LOCKED, POPULATE; and what is shared is there at once */
    return file_mmap(p, addr, len, prot, flags, f, off, nullptr, nullptr);
}
long mem_unmap(Space *s, uint64_t addr, uint64_t len)
{
    if ((addr & (PAGE - 1)) || !len || !urange(addr, len)) return -EINVAL;
    len = UP(len, PAGE);
    mutex_lock(&s->lock);
    if (devs_in(s, addr, addr + len, true)) return mutex_unlock(&s->lock), -EINVAL;
    bool ok = forget(s, addr, addr + len);
    if (ok) give_back(s, addr, len);
    mutex_unlock(&s->lock);
    library_trim();
    return ok ? 0 : -ENOMEM;
}
static long sys_mprotect(Space *s, uint64_t addr, uint64_t len, uint64_t prot)
{
    if ((addr & (PAGE - 1)) || !urange(addr, len)) return -EINVAL;
    len = UP(len, PAGE);
    long r = 0;
    mutex_lock(&s->lock);
    if (devs_in(s, addr, addr + len, false)) return mutex_unlock(&s->lock), -EINVAL;
    if (mapped(s, addr, addr + len) != addr + len) return mutex_unlock(&s->lock), -ENOMEM;
    if ((prot & 2) && ((s->looks && uvm_looks(s->root, addr, len)) || area_read(s, addr, addr + len))) return mutex_unlock(&s->lock), -EACCES;
    if (prot & 7) /* what mmap reserved without access gets its memory now that it can be touched */
        for (Vma *v = s->vmas; v && v->end > addr && !r; v = v->next) {
            uint64_t a = MAX(v->start, addr), b = MIN(v->end, addr + len);
            if (a < b && memory(s, a, b - a, prot_flags(prot))) r = -ENOMEM;
        }
    if (!r && uvm_protect(s->root, addr, len, prot_flags(prot))) r = -ENOMEM;
    if (!r) area_protect(s, addr, addr + len, (uint32_t)prot);
    mutex_unlock(&s->lock);
    return r;
}
/* mremap: a range of mmap's made longer or shorter, where it is or, if it may, at another address: its pages are mapped there, not
   copied. What is new is zeroes, in the way the last page before it could be used; for a file's copy too, which here does not go on. */
static bool vma_covers(const Vma *v, uint64_t start, uint64_t end)
{
    for (; v && v->end > start; v = v->next)
        if (v->start <= start && v->end >= end) return true;
    return false;
}
static long sys_mremap(Space *s, uint64_t addr, uint64_t old, uint64_t len, uint64_t flags, uint64_t to)
{
    enum { MAYMOVE = 1, FIXED = 2 };
    if ((addr & (PAGE - 1)) || !old || !len || len > USER_END || !urange(addr, old) || (flags & ~3ull) || flags == FIXED) return -EINVAL;
    old = UP(old, PAGE), len = UP(len, PAGE);
    if ((flags & FIXED) && ((to & (PAGE - 1)) || to < USER_MIN || !urange(to, len) || (to < addr + old && addr < to + len))) return -EINVAL;
    long r = 0;
    mutex_lock(&s->lock);
    uint64_t keep = MIN(old, len), prot;
    Vma **const kinds[4] = {&s->unforked, &s->wiped, &s->locked, &s->undumped};
    bool is[4], ours, any; /* is: of that kind; that goes with it, and is so for what is new; ours: it is a file's on a disk */
    if (devs_in(s, addr, addr + old, false) || ((flags & FIXED) && devs_in(s, to, to + len, true))) {
        r = -EINVAL;
        goto out;
    }
    ours = share_covers(s, addr, addr + old, &any);
    if (!vma_covers(s->vmas, addr, addr + old) || any != ours) {
        r = -EFAULT;
        goto out;
    }
    for (int i = 0; i < 4; i++) {
        is[i] = vma_overlap(*kinds[i], addr, addr + old);
        if (is[i] && !vma_covers(*kinds[i], addr, addr + old)) { /* (two mappings, for Linux) */
            r = -EFAULT;
            goto out;
        }
    }
    prot = uvm_flags(s->root, addr + old - PAGE);
    if (len > old && prot && !ours && too_much(len - old, prot & PTE_COMMON)) {
        r = -ENOMEM;
        goto out;
    }
    if (!(flags & FIXED) && (len <= old || (addr + len <= MMAP_TOP && !vma_overlap(s->vmas, addr + old, addr + len)))) /* it can stay */
        to = addr;
    else if (!(flags & MAYMOVE))
        r = -ENOMEM;
    else if (!(flags & FIXED))
        r = (to = vma_gap(s, len)) ? 0 : -ENOMEM;
    else if (forget(s, to, to + len))
        give_back(s, to, len);
    else
        r = -ENOMEM;
    if (r) goto out;
    /* the new range first, and what can fail; then what it was */
    if (to != addr ? !vma_add(&s->vmas, to, to + len) : len > old && !vma_add(&s->vmas, addr + old, addr + len)) {
        r = -ENOMEM;
        goto out;
    }
    any = false;
    for (int i = 0; i < 4; i++) any |= is[i] && (to != addr ? !vma_add(kinds[i], to, to + len) : len > old && !vma_add(kinds[i], addr + old, addr + len));
    if (any ||
        (ours ? share_move(s, addr, old, to, len, prot) != 0 : (len > old && prot && memory(s, to + old, len - old, prot)) || (to != addr && uvm_move(s->root, addr, to, keep)))) {
        if (len > old) give_back(s, to + old, len - old);
        forget(s, to != addr ? to : addr + old, to + len);
        r = -ENOMEM;
        goto out;
    }
    area_move(s, addr, old, to, len);
    if (to != addr || len < old) {
        uint64_t from = to != addr ? addr : addr + len;
        if (forget(s, from, addr + old)) give_back(s, from, addr + old - from);
        else if (to == addr) r = -ENOMEM; /* as it was; a range that has moved is left reserved and empty but for what was cut off */
    }
    if (!r) r = (long)to;
out:
    mutex_unlock(&s->lock);
    return r;
}
static long sys_mincore(Space *s, uint64_t addr, uint64_t len, uint64_t uvec) /* which pages are there */
{
    if (addr & (PAGE - 1)) return -EINVAL;
    if (!urange(addr, len)) return -ENOMEM;
    for (uint64_t va = addr, end = UP(addr + len, PAGE); va < end; va += PAGE, uvec++) {
        uint8_t in = uvm_resolve(s->root, va) ? 1 : 0;
        if (!in && !uvm_flags(s->root, va)) {
            mutex_lock(&s->lock);
            bool ours = vma_covers(s->vmas, va, va + PAGE);
            mutex_unlock(&s->lock);
            if (!ours) return -ENOMEM;
        }
        if (copy_out(uvec, &in, 1)) return -EFAULT;
    }
    return 0;
}
/* The end of what is mapped from va on without a hole, not further than `end`: va itself, if nothing is there. */
static uint64_t mapped(Space *s, uint64_t va, uint64_t end)
{
    for (uint64_t was = end; va < end && va != was;) {
        was = va;
        for (const Vma *v = s->vmas; v && v->end > va; v = v->next) /* (some of it may have no pages: PROT_NONE) */
            if (v->start <= va) va = MIN(v->end, end);
        va = uvm_next(s->root, va, end, false);
    }
    return va;
}
/* msync: what is mapped of files on disks goes there, if it is to be waited for; by itself it does soon anyway. What is asked for must be mapped. */
static long sys_msync(Space *s, uint64_t addr, uint64_t len, uint64_t flags)
{
    enum { ASYNC = 1, INVALIDATE = 2, SYNC = 4 };
    if ((addr & (PAGE - 1)) || (flags & ~7ull) || (flags & (ASYNC | SYNC)) == (ASYNC | SYNC)) return -EINVAL;
    if ((flags & INVALIDATE) && vma_overlap(s->locked, addr, addr + len)) return -EBUSY;
    if (!len) return 0;
    if (!urange(addr, len)) return -ENOMEM;
    uint64_t end = UP(addr + len, PAGE);
    mutex_lock(&s->lock);
    long r = mapped(s, addr, end) == end ? 0 : -ENOMEM;
    mutex_unlock(&s->lock);
    for (File *f; !r && (flags & SYNC) && addr < end && (f = share_file(s, &addr, end));) r = file_sync(f), file_put(f);
    return r;
}
/* madvise's DONTFORK and DOFORK: a child does not have the range, as if it had never been mapped, or has it again; WIPEONFORK and KEEPONFORK: it has it, with zeroes in it.
   Holes are an error, said when the rest is done. */
static long set_forked(Space *s, Vma **kind, uint64_t addr, uint64_t end, bool on)
{
    long r = 0;
    mutex_lock(&s->lock);
    if (!on && kind == &s->unforked && devs_in(s, addr, end, false)) r = -EINVAL; /* (never a child's) */
    if (on && kind == &s->wiped) { /* only what is the process's own */
        bool any;
        share_covers(s, addr, end, &any);
        if (any || devs_in(s, addr, end, false)) r = -EINVAL;
        for (uint64_t va = addr; !r && (va = uvm_next(s->root, va, end, true)) < end;) {
            UvmRun u = uvm_run(s->root, va);
            if (u.flags & (PTE_COMMON | PTE_FILE)) r = -EINVAL;
            va = u.end;
        }
    }
    while (addr < end && (!r || r == -ENOMEM)) {
        uint64_t to = mapped(s, addr, end);
        if (to > addr) {
            if (!vma_remove(kind, addr, to) || (on && !vma_add(kind, addr, to))) r = -EAGAIN;
            addr = to;
            continue;
        }
        r = -ENOMEM, to = uvm_next(s->root, addr, end, true);
        for (const Vma *v = s->vmas; v; v = v->next)
            if (v->start > addr && v->start < to) to = v->start;
        addr = to;
    }
    mutex_unlock(&s->lock);
    return r;
}
/* mlock: nothing is ever taken from a process, so what is there stays. All that is left to do is to have it there, and to say which. */
static uint64_t in_list(const Vma *v)
{
    uint64_t n = 0;
    for (; v; v = v->next) n += v->end - v->start;
    return n;
}
uint64_t space_locked(Space *s)
{
    mutex_lock(&s->lock);
    uint64_t n = in_list(s->locked);
    mutex_unlock(&s->lock);
    return n;
}
static long sys_mlock(Space *s, uint64_t addr, uint64_t len, bool on, bool now)
{
    const uint64_t most = can(CAP_IPC_LOCK) ? ~0ull : this_thread()->proc->lim[8][0];
    uint64_t end = UP(addr + len, PAGE);
    addr = DOWN(addr, PAGE);
    if (on && !most) return -EPERM;
    if (!urange(addr, end - addr)) return addr > end ? -EINVAL : -ENOMEM;
    if (addr == end) return 0;
    mutex_lock(&s->lock);
    long r = mapped(s, addr, end) != end ? -ENOMEM : !vma_remove(&s->locked, addr, end) ? -EAGAIN : 0;
    if (!r && on) {
        if (in_list(s->locked) + (end - addr) > most) r = -ENOMEM;
        else if (!vma_add(&s->locked, addr, end) || (now && uvm_populate(s->root, addr, end - addr))) r = -EAGAIN;
        for (uint64_t va = addr; !r && now && va < end && s->shares; va += PAGE) /* a file's pages, too */
            if ((uvm_flags(s->root, va) & PTE_FILE) && !uvm_resolve(s->root, va)) share_touch(s, va, false);
    }
    mutex_unlock(&s->lock);
    return r;
}
static long lock_range(Space *s, uint64_t addr, uint64_t len) /* madvise's POPULATE */
{
    uint64_t end = UP(addr + len, PAGE);
    addr = DOWN(addr, PAGE);
    if (!urange(addr, end - addr)) return -ENOMEM;
    mutex_lock(&s->lock);
    long r = mapped(s, addr, end) == end && !uvm_populate(s->root, addr, end - addr) ? 0 : -ENOMEM;
    mutex_unlock(&s->lock);
    return r;
}
static long sys_mlockall(Space *s, uint64_t how)
{
    enum { CURRENT = 1, FUTURE = 2, ONFAULT = 4 };
    if (!(how & (CURRENT | FUTURE)) || (how & ~7ull)) return -EINVAL;
    const uint64_t most = can(CAP_IPC_LOCK) ? ~0ull : this_thread()->proc->lim[8][0];
    uint64_t all = 0;
    if (!most) return -EPERM;
    mutex_lock(&s->lock);
    for (uint64_t va = 0, to; (va = uvm_next(s->root, va, USER_END, true)) < USER_END; va = to) all += (to = uvm_run(s->root, va).end) - va;
    if ((how & CURRENT) && all > most) return mutex_unlock(&s->lock), -ENOMEM;
    s->upfront = (how & FUTURE) && !(how & ONFAULT);
    long r = (how & CURRENT) && !(how & ONFAULT) && uvm_populate(s->root, 0, USER_END) ? -ENOMEM : 0;
    if (how & CURRENT)
        for (uint64_t va = 0, to; !r && (va = uvm_next(s->root, va, USER_END, true)) < USER_END; va = to) {
            to = uvm_run(s->root, va).end;
            if (!vma_remove(&s->locked, va, to) || !vma_add(&s->locked, va, to)) r = -ENOMEM;
        }
    mutex_unlock(&s->lock);
    return r;
}
bool stack_grow(Space *s, uint64_t va) /* (a page fault) there is nothing at va: does it belong to a mapping that grows down? */
{
    uint32_t prot;
    mutex_lock(&s->lock);
    const uint64_t to = DOWN(va, PAGE), from = area_below(s, va, this_thread()->proc->lim[3][0], &prot);
    const bool r = from && !vma_overlap(s->vmas, to, from) && vma_add(&s->vmas, to, from) && !uvm_promise(s->root, to, from - to, prot_flags(prot & 7));
    if (r) area_add(s, to, from, prot, false, (Place){0}, 0);
    mutex_unlock(&s->lock);
    return r;
}
static long madvise(Space *s, uint64_t addr, uint64_t len, uint64_t how);
long mem_advise(Space *s, uint64_t addr, uint64_t len, uint64_t how) { return madvise(s, addr, len, how); }
static long madvise(Space *s, uint64_t addr, uint64_t len, uint64_t how)
{
    enum { DONTNEED = 4, DONTFORK = 10, DOFORK = 11, WIPEONFORK = 18, KEEPONFORK = 19, POPULATE_READ = 22, POPULATE_WRITE = 23 };
    if ((addr & (PAGE - 1)) || !urange(addr, len)) return -EINVAL;
    len = UP(len, PAGE);
    if (how == DONTFORK || how == DOFORK) return set_forked(s, &s->unforked, addr, addr + len, how == DONTFORK);
    if (how == 16 || how == 17) return set_forked(s, &s->undumped, addr, addr + len, how == 16); /* DONTDUMP, DODUMP */
    Place f;
    if (how == WIPEONFORK && area_file(s, addr, &f, &(uint64_t){0}, &(uint64_t){0})) return place_put(f), -EINVAL; /* (only what is a program's own) */
    if (how == WIPEONFORK || how == KEEPONFORK) return set_forked(s, &s->wiped, addr, addr + len, how == WIPEONFORK);
    if (how == POPULATE_READ || how == POPULATE_WRITE) return lock_range(s, addr, len);
    if (how > 25 || (how > 4 && how < 8) || how == 12 || how == 13 /* MERGEABLE and not: nothing looks for equal pages here */) return -EINVAL;
    if (len) {
        mutex_lock(&s->lock);
        const bool all = mapped(s, addr, addr + len) == addr + len, held = vma_overlap(s->locked, addr, addr + len), shared = area_shared(s, addr, addr + len);
        mutex_unlock(&s->lock);
        if (!all) return -ENOMEM;
        if ((how == DONTNEED && held) || (how == 8 /* FREE: done as DONTNEED, or not at all */ && shared) || (how == 9 /* REMOVE */ && !shared)) return -EINVAL;
    }
    for (uint64_t at = addr, off, end; how == 9 && at < addr + len; at = end) { /* REMOVE: what is there in the file goes */
        if (!area_file(s, at, &f, &off, &end)) return -EINVAL;
        end = MIN(end, addr + len);
        long r = node_punch(nullptr, f.n, off, off + (end - at));
        place_put(f);
        if (r) return r;
    }
    if (how == 21 /* PAGEOUT */) swap_push(s, addr, addr + len);
    if (how == DONTNEED) { /* zeroes from now on (and a program's code again); but no disk is writing to what is given back */
        mutex_lock(&s->lock);
        rw_lock(&s->lent, true);
        int r = uvm_forget(s->root, addr, len);
        rw_unlock(&s->lent);
        mutex_unlock(&s->lock);
        if (r) return -ENOMEM;
    }
    return 0;
}
static long sys_brk(Space *s, uint64_t addr)
{
    mutex_lock(&s->lock);
    uint64_t old = UP(s->brk, PAGE), new = UP(addr, PAGE);
    if (addr < s->brk0 || addr > MMAP_BASE)
        addr = s->brk;
    else if (new > old && (too_much(new - old, false) || memory(s, old, new - old, PTE_U | PTE_W | PTE_NX)))
        give_back(s, old, new - old), addr = s->brk;
    else if (new < old)
        vma_remove(&s->unforked, new, old), vma_remove(&s->undumped, new, old), vma_remove(&s->wiped, new, old), vma_remove(&s->locked, new, old) /* (its end, so nothing is cut in two) */, give_back(s, new, old - new);
    s->brk = addr;
    mutex_unlock(&s->lock);
    return (long)addr;
}

/* ---- the rest ---- */

static long put_time(uint64_t ts, uint64_t ns, uint64_t unit) { return copy_out(ts, (uint64_t[2]){ns / 1000000000, ns % 1000000000 / unit}, 16); }
static bool wall(uint64_t clock) { return clock == 0 || clock == 5 || clock == 8 || clock == 11; } /* the clocks that know the date; the others count from boot */
/* A call that waits for so long has been interrupted, and nothing came of it: made again, it waits only for the rest. */
uint64_t call_due(uint64_t until)
{
    Thread *t = this_thread();
    uint64_t due = t->due;
    t->due = 0;
    return due ? due : until;
}
static long sys_sleep(uint64_t req, uint64_t rem, bool absolute, uint64_t base)
{
    uint64_t t[2];
    if (copy_in(t, req, 16)) return -EFAULT;
    if (t[1] >= 1000000000 || t[0] >> 33) return -EINVAL;
    uint64_t ns = t[0] * 1000000000 + t[1], now = now_ns(), until = absolute ? ((int64_t)(ns - base) > 0 ? ns - base : 0) : call_due(now + ns);
    if (until <= now || thread_sleep_until(until, ATT_SIG | ATT_KILL) == TIMEDOUT) return 0;
    now = now_ns(); /* a signal: how long was left is told, and the call is not made again if a handler ran */
    if (!absolute) this_thread()->due = until;
    if (rem && !absolute && put_time(rem, until > now ? until - now : 0, 1)) return -EFAULT;
    return -EINTR;
}
static long sys_getrandom(uint64_t buf, uint64_t n, uint64_t flags)
{
    if ((flags & ~7ull) || (flags & 6) == 6) return -EINVAL;
    n = MIN(n, 0x7ffff000ul);
    for (uint64_t done = 0; done < n; done += 8) {
        uint64_t v = rand64();
        if (copy_out(buf + done, &v, MIN(n - done, 8))) return -EFAULT;
    }
    return (long)n;
}
static long sys_uname(uint64_t buf)
{
    char names[6][65] = {"Linux" /* whose system calls these are */, "", "6.6.0-micros", "micros", ELF_NAME, ""};
    uts_name(false, names[1]), uts_name(true, names[5]);
    if ((this_thread()->proc->persona & 0xff) == 8) strlcpy(names[4], "i686", 65); /* LINUX32: only the name is another */
    return copy_out(buf, names, sizeof names);
}
static long sys_setname(bool domain, uint64_t from, uint64_t n)
{
    char s[64];
    if (n > sizeof s) return -EINVAL;
    return copy_in(s, from, n) ? -EFAULT : uts_set(domain, s, n);
}
static long sys_settime(uint64_t at, uint64_t unit) /* the time of day, in seconds and `unit`s to a second */
{
    uint64_t t[2];
    if (copy_in(t, at, 16)) return -EFAULT;
    if (t[0] >> 33 || t[1] >= unit) return -EINVAL;
    if (!can(CAP_SYS_TIME)) return -EPERM;
    uint64_t now = now_ns(), to = t[0] * 1000000000 + t[1] * (1000000000 / unit);
    if (to < now) return -EINVAL;
    wall_set(to - now);
    clock_was_set();
    return 0;
}
/* clock_adjtime, adjtimex: how well the clock is known to go, as whoever sets it by others says, and what it is off by. That is put right at once, not
   little by little; and it always goes at the pace of the processor's counter. */
static long sys_adjtime(uint64_t at)
{
    enum { OFFSET = 1, MAXERROR = 4, ESTERROR = 8, STATUS = 16, TIMECONST = 32, SETOFFSET = 0x100, NANO = 0x2000, UNSYNC = 0x40, SAYS_NANO = 0x2000, SETTABLE = 0xff, ERROR = 5 };
    static long max_error = 16000000, est_error = 16000000, slow = 2;
    static int status = UNSYNC;
    struct {
        uint32_t modes, pad;
        long offset, freq, maxerror, esterror;
        int status, pad2;
        long constant, precision, tolerance, sec, part, tick, ppsfreq, jitter;
        int shift, pad3;
        long stabil, jitcnt, calcnt, errcnt, stbcnt;
        int tai, pad4[11];
    } x;
    static_assert(sizeof x == 208);
    if (copy_in(&x, at, sizeof x)) return -EFAULT;
    const bool old = (x.modes & 0x8000); /* adjtime(3)'s: the offset alone, or (0xa001) to be told it */
    if (old && !(x.modes & 1)) return -EINVAL;
    if (old) x.modes = x.modes & 0x2000 ? 0 : OFFSET;
    if ((x.modes & 0x4000) && (x.tick < 9000 || x.tick > 11000)) return -EINVAL;
    if (x.modes && !can(CAP_SYS_TIME)) return -EPERM;
    long unit = x.modes & NANO || (!(x.modes & SETOFFSET) && status & SAYS_NANO) ? 1 : 1000, by = 0;
    if (x.modes & SETOFFSET) {
        if (x.part < 0 || x.part >= 1000000000 / unit || x.sec >> 32 > 0 || x.sec >> 32 < -1) return -EINVAL;
        by = x.sec * 1000000000 + x.part * unit;
    } else if (x.modes & OFFSET) by = MIN(MAX(x.offset, -500000000 / unit), 500000000 / unit) * unit;
    if (by) {
        if ((long)wall_base + by < 0) return -EINVAL;
        wall_set(wall_base + (uint64_t)by);
        clock_was_set();
    }
    if (x.modes & STATUS) status = (status & ~SETTABLE) | (x.status & SETTABLE);
    if (x.modes & NANO) status |= SAYS_NANO;
    if (x.modes & 0x1000) status &= ~SAYS_NANO; /* MICRO */
    if (x.modes & MAXERROR) max_error = x.maxerror;
    if (x.modes & ESTERROR) est_error = x.esterror;
    if (x.modes & TIMECONST) slow = x.constant;
    uint64_t t = wall_base + now_ns();
    x = (typeof(x)){.modes = x.modes, .maxerror = max_error, .esterror = est_error, .status = status, .constant = slow, .precision = 1, .tolerance = 32768000, .sec = (long)(t / 1000000000),
                    .part = (long)(t % 1000000000) / (status & SAYS_NANO ? 1 : 1000), .tick = 10000};
    return copy_out(at, &x, sizeof x) ? -EFAULT : status & UNSYNC ? ERROR : 0;
}
static long sys_arch_prctl(uint64_t code, uint64_t arg)
{
    uint64_t v;
    switch (code) {
    case 0x1001: /* the process's gs base waits in the other register while we use ours */
    case 0x1002:
        if (arg >= USER_END) return -EPERM;
        wrmsr(code == 0x1002 ? MSR_FS_BASE : MSR_KERNEL_GS_BASE, arg);
        return 0;
    case 0x1003:
    case 0x1004:
        v = rdmsr(code == 0x1003 ? MSR_FS_BASE : MSR_KERNEL_GS_BASE);
        return copy_out(arg, &v, 8);
    case 0x1011: return 1; /* cpuid may be used, and that cannot be changed */
    case 0x1012: return -ENODEV;
    }
    return -EINVAL;
}
static long sys_rlimit(Proc *p, uint64_t what, uint64_t new, uint64_t old)
{
    uint64_t v[2], was[2], f;
    if (what > 15) return -EINVAL;
    if (new && copy_in(v, new, 16)) return -EFAULT;
    if (new && v[0] > v[1]) return -EINVAL;
    if (new && what == 7 && v[1] > FD_MAX) return -EPERM;
    bool more = can(CAP_SYS_RESOURCE);
    f = spin_lock(&p->sig);
    memcpy(was, p->lim[what], 16);
    more |= !new || v[1] <= was[1];
    if (new && more) memcpy(p->lim[what], v, 16);
    spin_unlock(&p->sig, f);
    if (new && more && !what) cpu_limit(p);
    return !more ? -EPERM : old ? copy_out(old, was, 16) : 0;
}
static long sys_sysinfo(uint64_t buf)
{
    struct {
        uint64_t uptime, loads[3], totalram, freeram, sharedram, bufferram, totalswap, freeswap;
        uint16_t procs, pad;
        uint64_t totalhigh, freehigh;
        uint32_t unit;
    } s = {.uptime = (now_ns() + (uint64_t)clock_ahead(7)) / 1000000000, .totalram = pmm_total_bytes(), .freeram = pmm_free_bytes(), .procs = (uint16_t)MIN(proc_pids(this_thread()->proc->pids, nullptr, 0), 65535),   .unit = 1, .totalswap = swap_bytes(false), .freeswap = swap_bytes(true)};
    for (int i = 0; i < 3; i++) s.loads[i] = (uint64_t)load_avg[i] << 5; /* (16 bits after the point) */
    return copy_out(buf, &s, sizeof s);
}
/* sched_setparam, _getparam, _setscheduler, _getscheduler: 142 to 145. FIFO and RR: whoever has a higher one goes first. The others are names. */
static long sys_turns(Proc *p, uint64_t nr, int tid, uint64_t a, uint64_t b)
{
    const uint64_t at = nr == 144 ? b : nr == 145 ? 0 : a;
    const int how = nr == 144 ? (int)a & ~0x40000000 : 0;
    int prio = 0;
    if (tid < 0 || (nr != 145 && !at)) return -EINVAL;
    if ((nr == 142 || nr == 144) && copy_in(&prio, at, 4)) return -EFAULT;
    long r = proc_nice(p, 0, tid, nullptr);
    if (r < 0) return r;
    if (nr == 143 || nr == 145) return r = proc_rank(tid, nr == 145, -1, 0, false), nr == 145 || r < 0 ? r : copy_out(at, &(int){(int)r}, 4);
    if (how != 0 && how != 1 && how != 2 && how != 3 && how != 5) return -EINVAL;
    return proc_rank(tid, false, nr == 142 ? -2 : how, prio, nr == 144 && (a & 0x40000000));
}
/* membarrier: every thread that runs now has done, in order, what it was to do before this */
static void barrier_here(void *) { atomic_thread_fence(memory_order_seq_cst); }
static long sys_membarrier(uint64_t what, uint64_t flags)
{
    enum { ALL_OF = 0x7f };
    Proc *p = this_thread()->proc;
    if (flags) return -EINVAL;
    if (!what) return ALL_OF;
    if ((what & (what - 1)) || (what & ~(uint64_t)ALL_OF)) return -EINVAL;
    if (what & (4 | 16 | 64)) return p->barriers |= (uint8_t)(what >> 1), 0; /* REGISTER_ and the command before it */
    if ((what & (8 | 32)) && !(p->barriers & what)) return -EPERM;
    if (what & (1 | 2 | 8 | 32)) barrier_here(nullptr), smp_call(barrier_here, nullptr), barrier_here(nullptr); /* (coming in and out of the interrupt puts their code in order, too) */
    return 0;
}
/* kcmp: whether two processes have something in common: 0, or which of the two comes first (1, 2) in an order that says nothing else */
static long sys_kcmp(int one, int two, int what, uint64_t a, uint64_t b)
{
    enum { FILE_, VM, FILES, FS, SIGHAND, IO, SYSVSEM, KINDS };
    const int pid[2] = {one, two};
    const void *v[2] = {nullptr, nullptr};
    if (what < 0 || what > KINDS) return -EINVAL;
    if (what == KINDS) return -EOPNOTSUPP;
    for (int i = 0; i < 2; i++) {
        Proc *q;
        File *file = nullptr;
        uint64_t f = spin_lock(&procs);
        Thread *t = thread_of(pid[i], &q);
        long r = !t ? -ESRCH : !cred_sees(q) ? -EPERM : 0;
        if (!r) {
            if (what == FILE_ && !(file = fd_get(q, (uint32_t)(i ? b : a)))) r = -EBADF;
            v[i] = what == FILE_ ? file : what == VM ? (const void *)q->space : what == FILES ? (const void *)q->files : what == IO ? (const void *)t : (const void *)q; /* (cwd, root and handlers are the process's here) */
        }
        spin_unlock(&procs, f);
        if (file) file_put(file);
        if (r) return r;
    }
    return v[0] == v[1] ? 0 : v[0] < v[1] ? 1 : 2;
}
static long sys_robust(int tid, uint64_t uhead, uint64_t ulen)
{
    uint64_t v = this_thread()->robust, n = 24;
    if (tid) {
        Proc *q;
        uint64_t f = spin_lock(&procs);
        Thread *t = thread_of(tid, &q);
        long r = !t ? -ESRCH : !cred_sees(q) ? -EPERM : 0;
        if (t) v = t->robust;
        spin_unlock(&procs, f);
        if (r) return r;
    }
    return copy_out(ulen, &n, 8) || copy_out(uhead, &v, 8) ? -EFAULT : 0;
}
static long sys_ioprio(Proc *p, int which, int who, int set)
{
    const int kind = set >> 13, data = set & 0x1fff;
    if (which < 1 || which > 3) return -EINVAL;
    if (set >= 0 && (kind > 3 || ((kind == 1 || kind == 2) && (data & 7) != data && data > 7) || (!kind && data))) return -EINVAL;
    if (set >= 0 && kind == 1 && !can(CAP_SYS_ADMIN) && !can(CAP_SYS_NICE)) return -EPERM;
    if (which != 1) return proc_nice(p, which - 1, who, nullptr) < 0 ? -ESRCH : 0;
    long r = -ESRCH;
    uint64_t f = spin_lock(&procs);
    Proc *q;
    Thread *t = who ? thread_of(who, &q) : this_thread();
    if (t && set >= 0) t->ioprio = (uint16_t)set, r = 0;
    else if (t) r = t->ioprio;
    spin_unlock(&procs, f);
    return r;
}
static long sys_schedattr(Proc *p, bool set, int tid, uint64_t uattr, uint64_t a, uint64_t b) /* set: a: flags; get: a: size, b: flags */
{
    struct {
        uint32_t size, policy;
        uint64_t flags;
        int32_t nice;
        uint32_t prio;
        uint64_t times[3];
    } v = {.size = 48};
    if (!uattr || tid < 0 || (set ? a : b)) return -EINVAL;
    if (set) {
        if (copy_in(&v.size, uattr, 4)) return -EFAULT;
        if (!v.size) v.size = 48;
        if (v.size < 48) return copy_out(uattr, &(uint32_t){48}, 4) ? -EFAULT : -E2BIG;
        if (copy_in(&v, uattr, sizeof v)) return -EFAULT;
        if (v.policy > 6 || v.policy == 4) return -EINVAL;
        if (v.policy == 6) return -EPERM; /* DEADLINE: that is not here */
        if (v.flags & ~0x7full) return -EINVAL;
        long r = proc_nice(p, 0, tid, nullptr);
        if (r < 0) return r;
        r = proc_rank(tid, false, (int)v.policy, (int)v.prio, v.flags & 1);
        return r || v.policy == 1 || v.policy == 2 ? r : proc_nice(p, 0, tid, &(int){v.nice});
    }
    if (a < 48 || a > PAGE) return -EINVAL;
    long r = proc_nice(p, 0, tid, nullptr);
    if (r < 0) return r;
    v.nice = (int32_t)(20 - r), v.policy = (uint32_t)proc_rank(tid, true, -1, 0, false) & 0xff, v.prio = (uint32_t)proc_rank(tid, false, -1, 0, false);
    if (v.prio) v.nice = 0;
    if (proc_rank(tid, true, -1, 0, false) & 0x40000000) v.flags = 1;
    return copy_out(uattr, &v, sizeof v);
}
static long sys_affinity(int tid, uint64_t len, uint64_t umask, bool set)
{
    uint64_t mask[MAX_CPUS / 64] = {0}, all = UP((uint64_t)ncpu, 64) / 8;
    if (set && copy_in(mask, umask, MIN(len, sizeof mask))) return -EFAULT;
    if (!set && ((len & 7) || len < all)) return -EINVAL;
    long r = proc_affinity(tid, set, mask);
    return r || set ? r : copy_out(umask, mask, all) ? -EFAULT : (long)all;
}

static uint64_t cpu_ns(Thread *t, Proc *p, bool one) /* CLOCK_THREAD_CPUTIME_ID, or the whole process's */
{
    uint64_t v[4] = {0};
    if (one) thread_times(t, v);
    else proc_times(p, v);
    return v[0] + v[1];
}
static long sys_rusage(Thread *t, Proc *p, int who, uint64_t to)
{
    uint64_t v[4] = {0};
    if (who == 1) thread_times(t, v);
    else if (!who || who == -1) proc_times(p, v);
    else return -EINVAL;
    if (who != -1) p->peak[0] = MAX(p->peak[0], space_there(p->space));
    return put_rusage(to, who == -1 ? v + 2 : v, p->peak[who == -1]);
}
static long sys_times(Proc *p, uint64_t to)
{
    uint64_t v[4];
    proc_times(p, v);
    for (int i = 0; i < 4; i++) v[i] /= 10000000; /* in hundredths of a second */
    return to && copy_out(to, v, sizeof v) ? -EFAULT : (long)(now_ns() / 10000000);
}

/* The way into the kernel and the way out are where a thread's time changes hands. An interrupt's or a fault's stays with
   whoever it came upon. */
static void side(Thread *t, bool kernel)
{
    uint64_t f = irq_save();
    thread_charge(t, now_ns());
    t->in_kernel = kernel;
    irq_restore(f);
}
static long sys_clock(uint64_t at, int clock) /* pthread_getcpuclockid's and clock_getcpuclockid's */
{
    uint64_t ns;
    const long r = proc_clock(clock, &ns);
    return r || !at ? r : put_time(at, ns, 1);
}
static long call(Frame *f);
void syscall(Frame *f)
{
    Thread *t = this_thread();
    long nr = (long)f->rax;
    side(t, true);
    irq_on();
    if (nr != t->due_nr) t->due = 0;
    t->due_nr = nr;
    if (!t->traced || trace_enter(f, &nr)) nr = call(f);
    if (t->traced) trace_leave(&nr);
    /* A signal to take, the process's end to join in, or a call that a signal cut short: seen to on the way out, with
       nothing of the kernel's held. */
    if (atomic_load(&t->attention) || (nr >= 0 && cut_short(f))) sig_deliver(f, nr);
    side(t, false);
}
/* Of a call from a namespace with numbers of its own: those of processes and groups as the kernel has them. */
static void numbers_in(uint64_t nr, uint64_t a[6])
{
    enum { NOBODY = 0x7fffffff };
    int n = (int)a[0], m = (int)a[1];
    #define SET(i, v) (void)(m = (v), a[i] = (uint64_t)(int64_t)(m == -1 ? NOBODY : m))
    switch (nr) {
    case 61: case 62: /* wait4, kill */
        if (n > 0) SET(0, pid_real(n));
        else if (n < -1) n = group_real(-n), a[0] = (uint64_t)(int64_t)(n == -1 ? -NOBODY : -n);
        break;
    case 247: /* waitid */
        if (n == 1) SET(1, pid_real(m));
        else if (n == 2 && m) SET(1, group_real(m));
        break;
    case 109: /* setpgid */
        SET(0, pid_real(n));
        if ((n = (int)a[1]) > 0) SET(1, pid_real(n) == -1 ? group_real(n) : pid_real(n));
        break;
    case 140: case 141:
        if (!n || n == 1) SET(1, n ? group_real(m) : pid_real(m));
        break;
    case 251: case 252: /* ioprio_set, _get */
        if (n == 1 || n == 2) SET(1, n == 2 ? group_real(m) : pid_real(m));
        break;
    case 101: /* ptrace */
        if (n) SET(1, pid_real(m));
        break;
    case 234: case 297: case 312: /* tgkill, rt_tgsigqueueinfo, kcmp: both */
        SET(1, pid_real(m));
        [[fallthrough]];
    case 121: case 124: case 129: case 142: case 143: case 144: case 145: case 148: case 200: case 203: case 204: case 274: case 314: case 315: case 302: case 310: case 311: case 434: SET(0, pid_real(n));
    }
    #undef SET
}
static long call(Frame *f) /* the call it was, or -1 if it is not one to be made again */
{
    static atomic_ulong warned[8];
    Thread *t = this_thread();
    Proc *p = t->proc;
    Space *s = p->space;
    long r;
    if (t->rules && rules_stop(f, &r)) {
        f->rax = (uint64_t)r;
        return -1;
    }
    uint64_t nr = f->rax, arg[6] = {f->rdi, f->rsi, f->rdx, f->r10, f->r8, f->r9}; /* (as whoever traces it has left them) */
#ifdef __aarch64__
    arm_call(nr, arg);
#endif
    if (p->pids->level) numbers_in(nr, arg);
    const uint64_t a = arg[0], b = arg[1], c = arg[2], d = arg[3], zero[18] = {0};
    switch (nr) {
    case 9: r = sys_mmap(p, a, b, c, d, arg[4], arg[5]); break;
    case 10: r = sys_mprotect(s, a, b, c); break;
    case 11: r = mem_unmap(s, a, b); break;
    case 12: r = sys_brk(s, a); break;
    case 13: case 14: case 34: case 36: case 37: case 38: case 62: case 127: case 128: case 129: case 297: case 130: case 131: case 200: case 222: case 223: case 224: case 225: case 226: case 234: case 282: case 283: case 286: case 287: case 289:
        r = sig_syscall(t, f, nr, arg);                                        /* signals and alarms */
        break;
    case 15:                                                                   /* rt_sigreturn: every register is the frame's, rax too */
        sig_syscall(t, f, nr, arg);
        return -1;
    case 24: thread_yield(), r = 0; break;                                     /* sched_yield */
    case 169:                                                                  /* reboot: off, or again */
        r = (uint32_t)a != 0xfee1dead ? -EINVAL : !can(CAP_SYS_BOOT) ? -EPERM : 0;
        if (!r && ((uint32_t)c == 0x4321fedc || (uint32_t)c == 0xcdef0123)) poweroff(); /* (to halt is as good) */
        else if (!r && (uint32_t)c == 0x01234567) reboot();
        else if (!r && (uint32_t)c && (uint32_t)c != 0x89abcdef) r = -EINVAL; /* what Ctrl-Alt-Del does: nothing here, either way */
        break;
    case 25: r = sys_mremap(s, a, b, c, d, arg[4]); break;
    case 26: r = sys_msync(s, a, b, c); break;
    case 27: r = sys_mincore(s, a, b, c); break;
    case 28: r = madvise(s, a, b, c); break;
    case 149: r = sys_mlock(s, a, b, true, true); break;                       /* mlock */
    case 325: r = c > 1 ? -EINVAL : sys_mlock(s, a, b, true, !c); break;       /* mlock2 (1: as it is touched) */
    case 150: r = sys_mlock(s, a, b, false, false); break;                     /* munlock */
    case 151: r = sys_mlockall(s, a); break;
    case 152: mutex_lock(&s->lock), s->upfront = false, vma_remove(&s->locked, 0, USER_END), mutex_unlock(&s->lock), r = 0; break; /* munlockall */
    case 35: r = sys_sleep(a, b, false, 0); break;                                /* nanosleep */
    case 39: r = p->nr[p->pids->level]; break;                                                /* getpid */
    case 140: r = proc_nice(p, (int)a, (int)b, nullptr); break;                /* getpriority */
    case 141: r = proc_nice(p, (int)a, (int)b, &(int){(int)c}); break;         /* setpriority */
    case 186: r = t->nr[p->pids->level]; break;                                               /* gettid */
    case 56: r = proc_clone(f, &(Clone){.flags = a & 0xffffff00, .stack = b, .ptid = c, .pidfd = c, .ctid = d, .tls = arg[4], .signal = a & 0xff}); break;                     /* clone */
    case 57: r = proc_clone(f, &(Clone){.signal = 17}); break;                          /* fork */
    case 58: r = proc_clone(f, &(Clone){.flags = 0x4100, .signal = 17}); break;                     /* vfork */
    case 59: r = proc_exec(f, -100, a, b, c, 0); break;                                 /* execve */
    case 60: thread_die((int)(a & 0xff) << 8);                                 /* exit: this thread */
    case 231: proc_exit((int)(a & 0xff) << 8);                                 /* exit_group: all of them */
    case 61: r = proc_wait4(p, (int)a, b, (uint32_t)c, d); break;                        /* wait4 */
    case 63: r = sys_uname(a); break;
    case 96: r = (a && put_time(a, wall_ns(), 1000)) || (b && copy_out(b, zero, 8)) ? -EFAULT : 0; break; /* gettimeofday */
    case 97: r = sys_rlimit(p, a, 0, b); break;                                /* getrlimit */
    case 98: r = sys_rusage(t, p, (int)a, b); break;                           /* getrusage */
    case 99: r = sys_sysinfo(a); break;
    case 100: r = sys_times(p, a); break;                                      /* times */
    case 102: case 104: case 105: case 106: case 107: case 108: case 113: case 114: case 115: case 116: case 117: case 118: case 119: case 120: case 122: case 123: case 125: case 126:
        r = cred_syscall(p, nr, arg);                                          /* users, groups and capabilities */
        break;
    case 248: case 249: case 250: r = keys_syscall(nr, arg); break; /* add_key, request_key, keyctl */
    case 109: r = (int)a < 0 || (int)b < 0 ? -EINVAL : proc_pgid(p, (int)a, (int)b); break;                         /* setpgid */
    case 110: r = proc_ppid(p); break;                                         /* getppid */
    case 111: r = p->gr[p->pids->level]; break;                                              /* getpgrp */
    case 112: r = proc_setsid(p); break;                          /* setsid */
    case 121: r = group_said((int)proc_pgid(p, (int)a, -1)); break;                             /* getpgid */
    case 124: r = group_said((int)proc_getsid(p, (int)a)); break;                                              /* getsid */
    case 135: /* personality: Linux's, and what is asked beside that is kept */
        r = p->persona;
        if ((uint32_t)a != 0xffffffff) p->persona = (uint32_t)a;
        break;
    case 148: r = (int)a < 0 ? -EINVAL : (r = proc_rank((int)a, true, -1, 0, false)) < 0 ? r : put_time(b, r == 1 ? 0 : 10000000, 1); break; /* sched_rr_get_interval */
    case 142: case 143: case 144: case 145: r = sys_turns(p, nr, (int)a, b, c); break;
    case 146: case 147: r = a == 1 || a == 2 ? (nr == 146 ? 99 : 1) : a <= 6 && a != 4 ? 0 : -EINVAL; break; /* sched_get_priority_max, _min */
    case 103: r = sys_syslog((int)a, b, (int)c); break;
    case 157: r = proc_prctl(p, a, b, c, d, arg[4]); break;
    case 153: r = can(26) ? tty_hangup(p) : -EPERM; break;                     /* vhangup */
    case 170: case 171: r = sys_setname(nr == 171, a, b); break; /* sethostname, setdomainname */
    case 247: r = proc_waitid(p, (int)a, (int)b, c, (uint32_t)d, arg[4]); break;         /* waitid */
    case 251: r = sys_ioprio(p, (int)a, (int)b, (int)c); break;                /* ioprio_set, ioprio_get: only kept */
    case 252: r = sys_ioprio(p, (int)a, (int)b, -1); break;
    case 272: r = sys_unshare(p, a); break;
    case 435: r = sys_clone3(f, a, b); break;
    case 308: r = sys_setns(p, a, b); break;
    case 324: r = sys_membarrier((uint32_t)a, (uint32_t)b); break;
    case 424:                                                                  /* pidfd_send_signal */
        r = -EBADF;
        for (File *x = fd_get(p, a); x; file_put(x), x = nullptr) r = d ? -EINVAL : pidfd_or_dir(x) <= 0 ? -EBADF : c ? sig_queue(p, pidfd_or_dir(x), 0, (int)b, c, true) : proc_kill(p, pidfd_or_dir(x), 0, (int)b);
        break;
    case 158: r = sys_arch_prctl(a, b); break;
    case 160: r = sys_rlimit(p, a, b, 0); break;                                /* setrlimit */
    case 201:                                                                  /* time */
        r = (long)(wall_ns() / 1000000000);
        if (a && copy_out(a, &r, 8)) r = -EFAULT;
        break;
    case 101: r = sys_ptrace(p, a, (int)b, c, d); break;
    case 310: case 311: r = sys_process_vm((int)a, b, c, d, arg[4], arg[5], nr == 311); break;
    case 202: r = futex(t, a, b, c, d, arg[4], arg[5]); break;
    case 203: r = sys_affinity((int)a, b, c, true); break;                     /* sched_setaffinity */
    case 204: r = sys_affinity((int)a, b, c, false); break;                    /* sched_getaffinity */
    case 218: t->tid_addr = a, r = t->nr[p->pids->level]; break;                              /* set_tid_address */
    case 164: r = a ? sys_settime(a, 1000000) : 0; break; /* settimeofday (the time zone is the programs' own affair) */
    case 159: r = sys_adjtime(a); break;
    case 305: r = a ? -EINVAL : sys_adjtime(b); break; /* clock_adjtime */
    case 227: r = a ? -EINVAL : sys_settime(b, 1000000000); break; /* clock_settime */
    case 228: r = (int)a < 0 ? sys_clock(b, (int)a) : a > 11 ? -EINVAL : put_time(b, wall(a) ? wall_ns() : a == 2 || a == 3 ? cpu_ns(t, p, a == 3) : now_ns() + (uint64_t)clock_ahead(a), 1); break; /* clock_gettime */
    case 229: r = (int)a < 0 ? sys_clock(0, (int)a) ? -EINVAL : b ? put_time(b, 1, 1) : 0 : a > 11 ? -EINVAL : b ? put_time(b, 1, 1) : 0; break;         /* clock_getres */
    case 230: r = a > 11 ? -EINVAL : a == 2 || a == 3 ? -EOPNOTSUPP : sys_sleep(c, d, b & 1, wall(a) ? wall_base : (uint64_t)clock_ahead(a)); break;            /* clock_nanosleep */
    case 322: r = proc_exec(f, (int)a, b, c, d, arg[4]); break;                /* execveat */
    case 273: r = b != 24 ? -EINVAL : (t->robust = a, 0); break;               /* set_robust_list */
    case 274: r = sys_robust((int)a, b, c); break;
    case 314: case 315: r = sys_schedattr(p, nr == 314, (int)a, b, c, d); break;
    case 302: r = a && a != (uint64_t)p->pid ? -ESRCH : sys_rlimit(p, b, c, d); break; /* prlimit64 */
    case 309:                                                                  /* getcpu: where this thread runs, and stays */
        r = (a && copy_out(a, &this_cpu()->id, 4)) || (b && copy_out(b, zero, 4)) ? -EFAULT : 0;
        break;
    case 317: r = rules_set(a, b, c); break;                                   /* seccomp */
    case 318: r = sys_getrandom(a, b, c); break;
    case 434: r = pidfd_open(p, a, b); break;
    case 312: r = sys_kcmp((int)a, (int)b, (int)c, d, arg[4]); break;
    case 425: case 426: case 427: r = uring_syscall(p, nr, arg); break;
    case 206: case 207: case 208: case 209: case 210: case 333: r = aio_syscall(p, nr, arg); break;
    default:
        if (fs_syscall(p, nr, arg, &r) || sock_syscall(p, nr, arg, &r) || epoll_syscall(p, nr, arg, &r) || ipc_syscall(p, nr, arg, &r)) break;
        /* said once a call: what a program wanted that is not here. Not for the two every program tries and none needs. */
        if (nr != 334 /* rseq */ && nr != 250 /* keyctl */ &&
            !(atomic_fetch_or(&warned[nr >> 6 & 7], 1ul << (nr & 63)) >> (nr & 63) & 1))
            kprintf("proc %d (%s): system call %lu is not here\n", p->pid, p->name, nr);
        r = -ENOSYS;
    }
    if (r == -EINTR && (nr == 7 || nr == 35 || nr == 202 || nr == 230)) r = -EREST; /* poll, sleeps and futexes; select, pause and their like: a stop does not end them */
    if (r == -EINTR && (nr == 23 || nr == 34 || nr == 130 || nr == 270 || nr == 271)) r = -ENOHAND;
#ifdef __aarch64__
    r = arm_said(nr, arg, r);
#endif
    f->rax = (uint64_t)r;
    return (long)nr;
}
