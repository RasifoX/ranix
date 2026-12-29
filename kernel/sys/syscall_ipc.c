/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/rlimit.h>
#include <kernel/kout.h>
/* ── SysV IPC: shared memory + semaphores ─────────────────── */

typedef int32_t key_t;

#define IPC_PRIVATE  0
#define IPC_CREAT    01000
#define IPC_EXCL     02000
#define IPC_RMID     0
#define IPC_SET      1
#define IPC_STAT     2
#define IPC_INFO     3
#define IPC_64       0x100   /* the 64-bit layout; Linux takes and ignores it on 64-bit */

#include <kernel/sysvipc.h>
#include <kernel/time.h>

#define SHM_NS_MAX   8    /* slots any namespace but the first may hold */
#define SEM_MAX      32
#define SEM_NSEMS_MAX 32
#define SEM_NS_MAX   8    /* arrays any namespace but the first may hold */
#define SEMVMX       32767

/* ── SysV Shared Memory ───────────────────────────────────── */

typedef struct {
    key_t    key;
    size_t   size;
    vfs_file_t *file; /* its pages: an unnamed in-memory file, mapped at each shmat */
    int      valid;
    ipc_namespace_t *ipc_ns;  /* owning IPC namespace */
    uid_t    uid;     /* owner; these objects are reachable by any task in the */
    gid_t    gid;     /* namespace that guesses a small id, so they need these */
    int      mode;
    uid_t    cuid;    /* creator: IPC_SET can hand the owner on, not the creator */
    gid_t    cgid;
    size_t   segsz;   /* the size asked for; size is that in whole pages */
    int64_t  atime, dtime, ctime;
    int      cpid, lpid;
    uint32_t seq;     /* the id is seq * IPCMNI + slot: a removed segment's id is not the next one's */
    int      attaching; /* shmat calls past the lookup, their mapping not made yet: a
                          * SHM_DEST segment stays for them (Linux counts shm_nattch
                          * up front, under the segment's lock, for the same reason) */
} shm_seg_t;

/* The segments: shm_cap slots, grown by doubling as segments are made, up to
 * kernel.shmmni (Linux's 4096 by default, root sets 0..IPCMNI). The table was a
 * fixed 32: a desktop's X clients (MIT-SHM, a segment or two each) ran out.
 * A slot is touched only under shm_lock, so growing swaps the array there. */
#define IPCMNI        32768
#define SHM_TABLE_MIN 32

/* SysV ids, one rule for segments, semaphore arrays and message queues, as
 * Linux's ipc_buildid/ipc_checkid: the slot plus a sequence number times
 * IPCMNI, the sequence from a counter per kind at each creation. An id whose
 * sequence is not that of its slot's object names nothing, so the id of a
 * removed object never reaches the next one made in its slot (sem and msg
 * ids were the bare slot: a semop or msgrcv that slept across an IPC_RMID
 * and a new get acted on the new object). */
#define IPC_SEQ_MAX (0x7FFFFFFF / IPCMNI)
static int ipc_buildid(uint32_t seq, int slot) { return (int)(seq * IPCMNI + (uint32_t)slot); }
static int ipc_id_slot(int id) { return id < 0 ? -1 : id % IPCMNI; }
static uint32_t ipc_id_seq(int id) { return (uint32_t)id / IPCMNI; }
static uint32_t ipc_seq_take(uint32_t *ctr) { uint32_t q = *ctr; *ctr = (q + 1) % (IPC_SEQ_MAX + 1); return q; }
static shm_seg_t *shm_segs;
static int shm_cap;
static int shm_ctlmni = 4096;
static int shm_next_id = -1;   /* kernel.shm_next_id: the id the next segment gets (CRIU), then -1 */
#define SHM_DEST     01000   /* IPC_RMID came while attached: it goes with the last */
static uint32_t shm_seq;       /* the next segment's sequence number (Linux ipc_ids.seq) */

/* A segment's id as Linux makes it (ipc_buildid): its slot plus a sequence
 * number times IPCMNI. The id was the bare slot, so a segment removed and a
 * new one made at once had the same id, and a call with the old one acted on
 * the new segment: LTP shm_test's threads each removed "their" segment 0 and
 * one found it gone ("faild to rm id"). The sequence keeps a stale id from
 * naming anything (EINVAL, as Linux's ipc_checkid). */
static int shm_id_of(int slot) { return ipc_buildid(shm_segs[slot].seq, slot); }

/* the slot an id names in the caller's namespace, or -1 (shm_lock held) */
static int shm_slot_of(int id)
{
    int slot = ipc_id_slot(id);
    if (slot < 0 || slot >= shm_cap || !shm_segs[slot].valid || shm_segs[slot].ipc_ns != current_ipc() ||
        shm_segs[slot].seq != ipc_id_seq(id))
        return -1;
    return slot;
}
static spinlock_t shm_lock = SPINLOCK_INIT;

/* Double the table (allocated past the lock); 0 grown or grown by another, -1 not */
static int shm_table_grow(void)
{
    uint64_t f = spin_lock_irq(&shm_lock);
    int cap = shm_cap;
    spin_unlock_irq(&shm_lock, f);
    int ncap = cap ? cap * 2 : SHM_TABLE_MIN;
    if (ncap > IPCMNI) ncap = IPCMNI;
    if (ncap <= cap) return -1;
    shm_seg_t *n = kmalloc((size_t)ncap * sizeof(*n));
    if (!n) return -1;
    memset(n, 0, (size_t)ncap * sizeof(*n));
    f = spin_lock_irq(&shm_lock);
    if (shm_cap != cap) { spin_unlock_irq(&shm_lock, f); kfree(n); return 0; }
    shm_seg_t *old = shm_segs;
    if (cap) memcpy(n, old, (size_t)cap * sizeof(*n));
    shm_segs = n;
    shm_cap  = ncap;
    spin_unlock_irq(&shm_lock, f);
    kfree(old);
    return 0;
}

/* kernel.shmmax and kernel.shmall, Linux's defaults (SHMMAX, SHMALL: ULONG_MAX
 * less 2^24, no limit in practice). A segment was one contiguous buddy block,
 * 32 MB at most: a 4K screen's image (X's MIT-SHM) did not fit. */
static unsigned long shm_ctlmax = ~0UL - (1UL << 24);
static unsigned long shm_ctlall = ~0UL - (1UL << 24);

static int anon_commit_refused(uint64_t len);                                                        /* syscall_mm.c */
static vfs_file_t *shmem_file_new(size_t len);                                                      /* syscall_mm.c */
static long shmem_file_map(process_t *p, uint64_t va, size_t len, int prot, int rdonly, vfs_file_t *f); /* syscall_mm.c */

/* The caller's right to a SysV object. want: 4 read, 2 write. */
/* As Linux's ipcperms: the owner or the creator gets the owner bits, the owner's
 * or the creator's group the group bits; CAP_IPC_OWNER passes. The creator was
 * left out, so a creator that handed the object on (IPC_SET) lost its rights. */
static int ipc_may_c(uid_t uid, gid_t gid, uid_t cuid, gid_t cgid, int mode, int want)
{
    process_t *p = task_current();
    if (capable_task(p, CAP_IPC_OWNER)) return 1;   /* the capability, not uid 0 */
    int shift = (p->euid == uid || p->euid == cuid) ? 6 : (p->egid == gid || p->egid == cgid) ? 3 : 0;
    return ((mode >> shift) & want) == want;
}

static int ipc_may(uid_t uid, gid_t gid, int mode, int want)   /* an object with no separate creator */
{
    return ipc_may_c(uid, gid, uid, gid, mode, want);
}

/* An existing object's get asks for the rw bits in flg's mode: each of them must
 * be granted (Linux ipcperms), else EACCES. */
static int ipc_get_may(uid_t uid, gid_t gid, uid_t cuid, gid_t cgid, int mode, int flg)
{
    return ipc_may_c(uid, gid, cuid, cgid, mode, (flg >> 6 | flg >> 3 | flg) & 6);
}

/* Only the owner, its creator, or root, may remove or reconfigure one. */
static int ipc_owner(uid_t uid, uid_t cuid)
{
    process_t *p = task_current();
    return p->euid == uid || p->euid == cuid || capable_task(p, CAP_SYS_ADMIN);   /* Linux ipcctl_obtain_check */
}

static int64_t ipc_now(void)
{
    int64_t sec, nsec;
    ranix_walltime(&sec, &nsec);
    return sec;
}

static int ipc_pid(void) { return (int)task_current()->tgid; }

static int shm_key_to_id(key_t key)
{
    ipc_namespace_t *cur = current_ipc();
    for (int i = 0; i < shm_cap; i++)
        if (shm_segs[i].valid && shm_segs[i].key == key && shm_segs[i].ipc_ns == cur)
            return i;
    return -1;
}

static long sys_shmget(key_t key, size_t size, int shmflg)
{
again:;
    uint64_t f = spin_lock_irq(&shm_lock);

    if (key != IPC_PRIVATE) {
        int id = shm_key_to_id(key);
        if (id >= 0) {
            if ((shmflg & IPC_CREAT) && (shmflg & IPC_EXCL)) {
                spin_unlock_irq(&shm_lock, f);
                return -EEXIST;
            }
            shm_seg_t *seg = &shm_segs[id];
            int err = size > seg->segsz ? -EINVAL
                    : !ipc_get_may(seg->uid, seg->gid, seg->cuid, seg->cgid, seg->mode, shmflg) ? -EACCES : shm_id_of(id);
            spin_unlock_irq(&shm_lock, f);
            return err;
        }
        if (!(shmflg & IPC_CREAT)) {
            spin_unlock_irq(&shm_lock, f);
            return -ENOENT;
        }
    }

    /* shmmni segments in all, as Linux ipc_addid; past the table, it grows */
    /* from kernel.shm_next_id when set: that id, or the first free one above it (Linux idr_alloc) */
    int slot = -1, used = 0, from = shm_next_id >= 0 ? shm_next_id % IPCMNI : 0;
    for (int i = 0; i < shm_cap; i++) {
        if (shm_segs[i].valid) used++;
        else if (slot < 0 && i >= from) slot = i;
    }
    if (used >= shm_ctlmni) { spin_unlock_irq(&shm_lock, f); return -ENOSPC; }
    if (slot < 0) {
        spin_unlock_irq(&shm_lock, f);
        if (shm_table_grow()) return -ENOSPC;
        goto again;   /* the key may have been taken meanwhile */
    }
    if (current_ipc() != &init_ipc_ns) {
        int held = 0;
        for (int i = 0; i < shm_cap; i++)
            held += shm_segs[i].valid && shm_segs[i].ipc_ns == current_ipc();
        if (held >= SHM_NS_MAX) { spin_unlock_irq(&shm_lock, f); return -ENOSPC; }
    }
    /* SHMMIN is 1; past shmmax EINVAL, past shmall's pages in all ENOSPC (Linux newseg) */
    if (size == 0 || size > shm_ctlmax) { spin_unlock_irq(&shm_lock, f); return -EINVAL; }
    size_t segsz = size;
    if (size > ~(size_t)0 - PAGE_SIZE) { spin_unlock_irq(&shm_lock, f); return -ENOSPC; }
    size = (size + PAGE_SIZE - 1) & ~(size_t)(PAGE_SIZE - 1);
    unsigned long tot = 0;
    for (int i = 0; i < shm_cap; i++)
        if (shm_segs[i].valid && shm_segs[i].ipc_ns == current_ipc()) tot += shm_segs[i].size / PAGE_SIZE;
    if (tot + size / PAGE_SIZE < tot || tot + size / PAGE_SIZE > shm_ctlall) { spin_unlock_irq(&shm_lock, f); return -ENOSPC; }
    /* a segment is accounted as new anonymous memory, as Linux's
     * shmem_acct_size, unless SHM_NORESERVE */
    if (!(shmflg & 010000 /* SHM_NORESERVE */) && anon_commit_refused(size)) { spin_unlock_irq(&shm_lock, f); return -ENOMEM; }
    /* its pages come when touched, charged then (the pagefile does) */
    vfs_file_t *file = shmem_file_new(size);
    if (!file) { spin_unlock_irq(&shm_lock, f); return -ENOMEM; }
    file->inode->sysv_shm = 1;

    shm_segs[slot].uid    = shm_segs[slot].cuid = task_current()->euid;
    shm_segs[slot].gid    = shm_segs[slot].cgid = task_current()->egid;
    shm_segs[slot].mode   = shmflg & 0777;
    shm_segs[slot].segsz  = segsz;
    shm_segs[slot].atime  = shm_segs[slot].dtime = 0;
    shm_segs[slot].ctime  = ipc_now();
    shm_segs[slot].cpid   = ipc_pid();
    shm_segs[slot].lpid   = 0;
    shm_segs[slot].key    = key;
    shm_segs[slot].size   = size;
    shm_segs[slot].file   = file;
    shm_segs[slot].attaching = 0;
    shm_segs[slot].valid  = 1;
    shm_segs[slot].ipc_ns = current_ipc();
    if (shm_next_id >= 0) {
        /* the id asked for (CRIU): its sequence, at its slot or the first free
         * one above it, as Linux ipc_idr_alloc */
        shm_segs[slot].seq = ipc_id_seq(shm_next_id);
    } else {
        shm_segs[slot].seq = ipc_seq_take(&shm_seq);
    }
    shm_next_id = -1;   /* used once, as Linux */
    int id = shm_id_of(slot);
    spin_unlock_irq(&shm_lock, f);
    return id;
}

static long vm_pick_area_locked(process_t *p, size_t len, uint64_t cmask, uint64_t off, uint64_t *vap);   /* syscall_mm.c */

static long mmap_noreplace_check(process_t *p, uint64_t addr, size_t len);   /* syscall_mm.c */
static long map_allowed(process_t *p, uint64_t addr, size_t len, int prot, int flags);

/* shmat maps the segment's file shared: its pages come on first touch and are
 * the segment's, so every attachment, a fork's too, sees the same bytes. As
 * Linux do_shmat: SHM_RDONLY reads only (and mprotect cannot add writing),
 * SHM_EXEC adds PROT_EXEC and asks the execute bit, SHM_RND rounds a given
 * address down to the segment's alignment, which is otherwise EINVAL; a range
 * already mapped is EINVAL without SHM_REMAP (Ranix mapped over it). */
static long sys_shmat(int shmid, const void *shmaddr, int shmflg)
{
    int rdonly = (shmflg & 010000 /* SHM_RDONLY */) != 0;
    int exec = (shmflg & 0100000 /* SHM_EXEC */) != 0;
    int remap = (shmflg & 040000 /* SHM_REMAP */) != 0;
    process_t *p = task_current();
    /* at cache colour 0, where the file's page 0 is (pmm_colours), as SHMLBA */
    uint64_t cmask = ((uint64_t)(pmm_colours() - 1) << PAGE_SHIFT) | (PAGE_SIZE - 1);
    uint64_t va = (uint64_t)shmaddr;
    if (va & cmask) {
        if (!(shmflg & 020000 /* SHM_RND */)) return -EINVAL;
        va &= ~cmask;
    }
    if (!va && remap) return -EINVAL;   /* no place named to replace what is there */
    uint64_t f = spin_lock_irq(&shm_lock);
    int slot = shm_slot_of(shmid);
    if (slot < 0) {
        spin_unlock_irq(&shm_lock, f);
        return -EINVAL;
    }
    shm_seg_t *seg = &shm_segs[slot];
    if (!ipc_may_c(seg->uid, seg->gid, seg->cuid, seg->cgid, seg->mode, (rdonly ? 4 : 6) | (exec ? 1 : 0))) {
        spin_unlock_irq(&shm_lock, f);
        return -EACCES;
    }
    size_t size = seg->size;
    vfs_file_t *file = seg->file;
    atomic_fetch_add32((volatile uint32_t *)&file->refcount, 1);   /* past the lock: an IPC_RMID may come */
    seg->atime = ipc_now();
    seg->lpid  = ipc_pid();
    seg->attaching++;
    uint32_t seq = seg->seq;
    spin_unlock_irq(&shm_lock, f);

    long r = 0;
    int prot = PROT_READ | (rdonly ? 0 : PROT_WRITE) | (exec ? PROT_EXEC : 0);
    mutex_lock(&p->vm->map_lock);   /* from the pick to the mapping, as mmap */
    if (va && !remap) {   /* something there, or a range that wraps: EINVAL, as Linux */
        r = va + size < va ? -EINVAL : mmap_noreplace_check(p, va, size);
        if (r == -EEXIST) r = -EINVAL;
    }
    if (!r) r = map_allowed(p, va, size, prot, MAP_SHARED | (shmaddr ? MAP_FIXED : 0));
    if (!r && va) {
        vm_unmap_region(p, va, size);
    } else if (!r) {
        /* kernel picks address, where mmap would (holes reused: syscall_mm.c) */
        uint64_t cf = spin_lock_irq(&p->vm->fault_lock);
        r = vm_pick_area_locked(p, size, cmask & ~(uint64_t)(PAGE_SIZE - 1), 0, &va);
        spin_unlock_irq(&p->vm->fault_lock, cf);
    }
    if (!r) r = shmem_file_map(p, va, size, prot, rdonly, file);
    mutex_unlock(&p->vm->map_lock);
    f = spin_lock_irq(&shm_lock);
    int dest = 0;
    if (shm_segs[slot].valid && shm_segs[slot].file == file && shm_segs[slot].seq == seq) {
        shm_segs[slot].attaching--;
        dest = (shm_segs[slot].mode & SHM_DEST) != 0;
    }
    spin_unlock_irq(&shm_lock, f);
    /* a last detach while this attached saw it attaching and left it: if the
     * mapping failed, nothing holds it now */
    if (dest) shm_mapping_gone(file->inode);
    fput(file);
    return r < 0 ? r : (long)va;
}

/* shmdt detaches the attachment starting at shmaddr: as Linux, every mapping of
 * that segment's file from there on whose offset matches its distance from
 * shmaddr, up to the segment's size (an attachment mprotect split stays one).
 * A segment already removed detaches the same: the mapping knows its file. */
static long shmdt_locked(const void *shmaddr)
{
    process_t *p  = task_current();
    uint64_t   va = (uint64_t)shmaddr;
    if (va & (PAGE_SIZE - 1)) return -EINVAL;
    enum { MAXR = 16 };
    uint64_t lo[MAXR], hi[MAXR];
    int n = 0;
    vfs_inode_t *in = NULL;
    uint64_t cf = spin_lock_irq(&p->vm->fault_lock);
    for (vma_t *v = p->vm->vmas; v; v = v->next)
        if (v->vaddr == va && v->pgoff == 0 && v->file && v->file->inode && v->file->inode->sysv_shm) { in = v->file->inode; break; }
    if (in) {
        uint64_t end = va + ((in->size + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1));
        for (vma_t *v = p->vm->vmas; v && n < MAXR; v = v->next)
            if (v->file && v->file->inode == in && v->vaddr >= va && v->vaddr < end && v->pgoff == v->vaddr - va) {
                lo[n] = v->vaddr; hi[n] = v->vaddr + v->size < end ? v->vaddr + v->size : end; n++;
            }
    }
    spin_unlock_irq(&p->vm->fault_lock, cf);
    if (!in) return -EINVAL;
    uint64_t fl = spin_lock_irq(&shm_lock);
    for (int i = 0; i < shm_cap; i++)
        if (shm_segs[i].valid && shm_segs[i].file && shm_segs[i].file->inode == in) {
            shm_segs[i].dtime = ipc_now();
            shm_segs[i].lpid  = ipc_pid();
            break;
        }
    spin_unlock_irq(&shm_lock, fl);
    for (int i = 0; i < n; i++) {
        vm_unmap_region(p, lo[i], hi[i] - lo[i]);
        vm_tables_loosened(p->vm, lo[i], hi[i]);
    }
    return 0;
}

static long sys_shmdt(const void *shmaddr)
{
    vm_space_t *vs = task_current()->vm;
    if (mutex_lock_killable(&vs->map_lock)) return -EINTR;
    long r = shmdt_locked(shmaddr);
    mutex_unlock(&vs->map_lock);
    return r;
}



#define SHM_LOCK     11
#define SHM_UNLOCK   12
#define SHM_STAT     13
#define SHM_INFO     14
#define SHM_STAT_ANY 15
#define SHM_LOCKED   02000


/* Attachments: each one holds the segment's pages, and so does fork's copy of
 * one, while the segment itself holds one reference. */
/* Attachments: the mappings of the segment's file in every address space, as
 * Linux counts a VMA per attachment. Holding no lock (it takes them). */
static uint64_t shm_nattch(vfs_file_t *file)
{
    return file ? (uint64_t)vm_file_vma_count(file->inode, 0, 0) : 0;
}

void shm_mapping_gone(struct vfs_inode *in)
{
    uint64_t f = spin_lock_irq(&shm_lock);
    int slot = -1;
    for (int i = 0; i < shm_cap && slot < 0; i++)
        if (shm_segs[i].valid && (shm_segs[i].mode & SHM_DEST) && shm_segs[i].file->inode == in) slot = i;
    if (slot < 0) { spin_unlock_irq(&shm_lock, f); return; }
    vfs_file_t *file = shm_segs[slot].file;   /* the segment's reference keeps it */
    uint32_t seq = shm_segs[slot].seq;
    atomic_fetch_add32((volatile uint32_t *)&file->refcount, 1);
    spin_unlock_irq(&shm_lock, f);
    if (shm_nattch(file) == 0) {
        f = spin_lock_irq(&shm_lock);
        shm_seg_t *s = &shm_segs[slot];
        if (s->valid && s->file == file && s->seq == seq && !s->attaching) {   /* not taken by a racing call, none attaching */
            s->valid = 0;
            s->file  = NULL;
            file->inode->sysv_shm = 2;   /* removed: no new mapping of it (remap_file_pages) */
            spin_unlock_irq(&shm_lock, f);
            fput(file);   /* the segment's */
        } else {
            spin_unlock_irq(&shm_lock, f);
        }
    }
    fput(file);
}

/* The owner and creator as the caller's user namespace names them (held as
 * kuids), as Linux's kernel_to_ipc64_perm */
static void ipc_fill_perm(ipc_perm_t *pm, key_t key, uid_t uid, gid_t gid, uid_t cuid, gid_t cgid, int mode)
{
    user_namespace_t *ns = current_user_ns();
    pm->key = key;
    pm->uid = from_kuid(ns, uid); pm->gid = from_kgid(ns, gid);
    pm->cuid = from_kuid(ns, cuid); pm->cgid = from_kgid(ns, cgid);
    pm->mode = (uint32_t)mode;
}

/* IPC_SET's new owner, as Linux's ipc_update_perm: ids the caller's user
 * namespace maps, made kuids; -1 or an unmapped one is EINVAL */
static int ipc_owner_in(ipc_perm_t *pm)
{
    if (pm->uid == (uint32_t)-1 || pm->gid == (uint32_t)-1) return -EINVAL;
    return uid_from_user(&pm->uid) || gid_from_user(&pm->gid) ? -EINVAL : 0;
}

static void shm_fill(shmid_ds_t *ds, const shm_seg_t *s, uint64_t nattch)
{
    __builtin_memset(ds, 0, sizeof(*ds));
    ipc_fill_perm(&ds->shm_perm, s->key, s->uid, s->gid, s->cuid, s->cgid, s->mode);
    ds->shm_segsz  = s->segsz;
    ds->shm_atime  = s->atime;
    ds->shm_dtime  = s->dtime;
    ds->shm_ctime  = s->ctime;
    ds->shm_cpid   = s->cpid;
    ds->shm_lpid   = s->lpid;
    ds->shm_nattch = nattch;
}

/* IPC_INFO and SHM_INFO: the limits, or what is in use; either way the answer
 * is the highest index in use */
static long shm_info(int cmd, void *buf)
{
    shminfo_t li;
    shm_info_t si;
    __builtin_memset(&li, 0, sizeof(li));
    __builtin_memset(&si, 0, sizeof(si));
    li.shmmax = shm_ctlmax; li.shmmin = 1; li.shmmni = (unsigned long)shm_ctlmni; li.shmseg = 4096;   /* SHMSEG */
    li.shmall = shm_ctlall;
    int max = 0;
    uint64_t f = spin_lock_irq(&shm_lock);
    for (int i = 0; i < shm_cap; i++) {
        if (!shm_segs[i].valid || shm_segs[i].ipc_ns != current_ipc()) continue;
        max = i;
        si.used_ids++;
        si.shm_tot += shm_segs[i].size / PAGE_SIZE;
        si.shm_rss += pagefile_alloc_bytes(shm_segs[i].file->inode) / PAGE_SIZE;   /* the pages touched */
    }
    spin_unlock_irq(&shm_lock, f);
    int r = cmd == IPC_INFO ? arch_ipc_ds_out(SYSVIPC_SHMINFO, buf, &li) : arch_ipc_ds_out(SYSVIPC_SHM_INFO, buf, &si);
    return r ? -EFAULT : max;
}

static long sys_shmctl(int shmid, int cmd, void *buf)
{
    cmd &= ~IPC_64;
    if (cmd == IPC_INFO || cmd == SHM_INFO) return shm_info(cmd, buf);
    shmid_ds_t ds;
    if (cmd == IPC_SET && arch_ipc_ds_in(SYSVIPC_SHM, &ds, buf) != 0) return -EFAULT;
    if (cmd == IPC_SET && ipc_owner_in(&ds.shm_perm)) return -EINVAL;
    if (shmid < 0) return -EINVAL;
    uint64_t f = spin_lock_irq(&shm_lock);
    /* SHM_STAT names a slot (an index, 0..IPC_INFO's highest, or an id, whose
     * sequence is not looked at: ipcid_to_idx), every other command an id */
    int at = ipc_id_slot(shmid);
    int slot = cmd == SHM_STAT || cmd == SHM_STAT_ANY
             ? (at < shm_cap && shm_segs[at].valid && shm_segs[at].ipc_ns == current_ipc() ? at : -1)
             : shm_slot_of(shmid);
    if (slot < 0) { spin_unlock_irq(&shm_lock, f); return -EINVAL; }
    shm_seg_t *seg = &shm_segs[slot];
    int id = shm_id_of(slot);
    long ret = 0;
    switch (cmd) {
    case IPC_RMID: {
        if (!ipc_owner(seg->uid, seg->cuid)) { ret = -EPERM; break; }
        /* As Linux do_shm_rmid: an attached segment is marked SHM_DEST, its key
         * becomes IPC_PRIVATE (a shmget of the key makes a new one) and its id
         * stays good until the last attachment goes; IPC_RMID of it again is 0.
         * Ranix freed the slot at once: another thread's IPC_RMID of the same
         * segment (LTP shm_test's threads share keys) was EINVAL. Marked first,
         * then counted: a last detach racing this finds the mark or is counted. */
        vfs_inode_t *in = seg->file->inode;
        seg->mode |= SHM_DEST;
        seg->key   = 0;   /* IPC_PRIVATE */
        in->sysv_shm = 3;
        seg->ctime = ipc_now();
        spin_unlock_irq(&shm_lock, f);
        shm_mapping_gone(in);   /* not attached: it goes now. Only compared: a last detach may have been first */
        return 0;
    }
    case IPC_STAT: case SHM_STAT: case SHM_STAT_ANY: {
        if (cmd != SHM_STAT_ANY && !ipc_may_c(seg->uid, seg->gid, seg->cuid, seg->cgid, seg->mode, 4)) { ret = -EACCES; break; }
        shm_seg_t snap = *seg;   /* counted past the lock: the count takes others */
        atomic_fetch_add32((volatile uint32_t *)&snap.file->refcount, 1);
        spin_unlock_irq(&shm_lock, f);
        shm_fill(&ds, &snap, shm_nattch(snap.file));
        fput(snap.file);
        if (arch_ipc_ds_out(SYSVIPC_SHM, buf, &ds) != 0) return -EFAULT;
        return cmd == IPC_STAT ? 0 : id;
    }
    case IPC_SET:
        if (!ipc_owner(seg->uid, seg->cuid)) { ret = -EPERM; break; }
        seg->uid   = ds.shm_perm.uid;
        seg->gid   = ds.shm_perm.gid;
        seg->mode  = (seg->mode & ~0777) | (int)(ds.shm_perm.mode & 0777);
        seg->ctime = ipc_now();
        break;
    case SHM_LOCK: case SHM_UNLOCK:
        /* nothing is ever swapped out: the bit is all there is to keep */
        if (!ipc_owner(seg->uid, seg->cuid)) { ret = -EPERM; break; }
        if (cmd == SHM_LOCK) seg->mode |= SHM_LOCKED; else seg->mode &= ~SHM_LOCKED;
        break;
    default:
        ret = -EINVAL;
    }
    spin_unlock_irq(&shm_lock, f);
    return ret;
}

/* ── SysV Semaphores ──────────────────────────────────────── */

typedef struct {
    int16_t  val;         /* 0..SEMVMX */
    int      pid;         /* the last to change it */
} sem_t;

typedef struct {
    key_t    key;
    int      nsems;
    int      valid;
    ipc_namespace_t *ipc_ns;  /* owning IPC namespace */
    uid_t    uid;
    gid_t    gid;
    int      mode;
    uid_t    cuid;
    gid_t    cgid;
    int64_t  otime, ctime;
    uint32_t seq;         /* bumped per semget: tells a reused slot from ours */
    struct sem_wait *waiting;   /* the semops that could not go yet, oldest first */
    sem_t    sems[SEM_NSEMS_MAX];
} sem_arr_t;

static sem_arr_t sem_arrs[SEM_MAX];
static spinlock_t sem_lock = SPINLOCK_INIT;
static uint32_t sem_seq;   /* the next array's sequence number */

/* the slot an id names in the caller's namespace, or -1 (sem_lock held) */
static int sem_slot_of(int id)
{
    int slot = ipc_id_slot(id);
    if (slot < 0 || slot >= SEM_MAX || !sem_arrs[slot].valid || sem_arrs[slot].ipc_ns != current_ipc() ||
        sem_arrs[slot].seq != ipc_id_seq(id))
        return -1;
    return slot;
}

static long sys_semget(key_t key, int nsems, int semflg)
{
    if (nsems < 0 || nsems > SEM_NSEMS_MAX) return -EINVAL;
    uint64_t f = spin_lock_irq(&sem_lock);
    if (key != IPC_PRIVATE) {
        ipc_namespace_t *cur = current_ipc();
        for (int i = 0; i < SEM_MAX; i++) {
            if (sem_arrs[i].valid && sem_arrs[i].key == key && sem_arrs[i].ipc_ns == cur) {
                if ((semflg & IPC_CREAT) && (semflg & IPC_EXCL)) {
                    spin_unlock_irq(&sem_lock, f);
                    return -EEXIST;
                }
                sem_arr_t *a = &sem_arrs[i];
                int err = nsems > a->nsems ? -EINVAL
                        : !ipc_get_may(a->uid, a->gid, a->cuid, a->cgid, a->mode, semflg) ? -EACCES
                        : ipc_buildid(a->seq, i);
                spin_unlock_irq(&sem_lock, f);
                return err;
            }
        }
        if (!(semflg & IPC_CREAT)) { spin_unlock_irq(&sem_lock, f); return -ENOENT; }
    }
    int slot = -1;
    for (int i = 0; i < SEM_MAX; i++) {
        if (!sem_arrs[i].valid) { slot = i; break; }
    }
    if (slot < 0) { spin_unlock_irq(&sem_lock, f); return -ENOSPC; }
    if (nsems == 0) { spin_unlock_irq(&sem_lock, f); return -EINVAL; }
    if (current_ipc() != &init_ipc_ns) {
        int held = 0;
        for (int i = 0; i < SEM_MAX; i++)
            held += sem_arrs[i].valid && sem_arrs[i].ipc_ns == current_ipc();
        if (held >= SEM_NS_MAX) { spin_unlock_irq(&sem_lock, f); return -ENOSPC; }
    }
    uint32_t seq = ipc_seq_take(&sem_seq);
    __builtin_memset(sem_arrs[slot].sems, 0, sizeof(sem_arrs[slot].sems));
    sem_arrs[slot].seq    = seq;
    sem_arrs[slot].key    = key;
    sem_arrs[slot].nsems  = nsems;
    sem_arrs[slot].valid  = 1;
    sem_arrs[slot].ipc_ns = current_ipc();
    sem_arrs[slot].uid    = sem_arrs[slot].cuid = task_current()->euid;
    sem_arrs[slot].gid    = sem_arrs[slot].cgid = task_current()->egid;
    sem_arrs[slot].mode   = semflg & 0777;
    sem_arrs[slot].otime  = 0;
    sem_arrs[slot].ctime  = ipc_now();
    spin_unlock_irq(&sem_lock, f);
    return ipc_buildid(seq, slot);
}

typedef struct { uint16_t sem_num; int16_t sem_op; int16_t sem_flg; } sembuf_t;

#define IPC_NOWAIT 04000
#define SEM_UNDO   0x1000
#define SEMOPM_    SEM_NSEMS_MAX   /* ops per semop (SEMOPM, defined with semctl's below) */
#define SEMAEM     SEMVMX   /* the largest adjustment an undo entry may hold */

/* SEM_UNDO, as Linux: each SEM_UNDO op adds its opposite to the caller's
 * adjustment for that semaphore; when the last task holding the list exits
 * the adjustments are applied (clamped to 0..SEMVMX) and sleepers woken, so a
 * process killed holding a semaphore gives it back. Ranix took the flag and
 * kept nothing (a child's +3 stayed after its exit). SETVAL and SETALL clear
 * the semaphore's adjustments everywhere; an entry whose array went (IPC_RMID,
 * a reused slot: seq) is dropped. Lists and entries change under sem_lock. */
typedef struct sem_undo {
    struct sem_undo *next;
    int      semid;
    uint32_t seq;
    int16_t  adj[SEM_NSEMS_MAX];
} sem_undo_t;

struct sem_undo_list {
    struct sem_undo_list *next, *prev;   /* every list, for SETVAL/SETALL */
    int        refcount;
    sem_undo_t *head;
};

static struct sem_undo_list *sem_lists;

/* SETVAL (semnum >= 0) or SETALL (-1): that array's adjustments go. sem_lock held. */
static void sem_undo_clear_locked(int semid, uint32_t seq, int semnum)
{
    for (struct sem_undo_list *l = sem_lists; l; l = l->next)
        for (sem_undo_t *u = l->head; u; u = u->next)
            if (u->semid == semid && u->seq == seq) {
                if (semnum >= 0) u->adj[semnum] = 0;
                else __builtin_memset(u->adj, 0, sizeof(u->adj));
            }
}

/* A semop as it waits. Whoever makes it possible does it, under sem_lock, and
 * leaves the result here: what the waiter waited for has then happened, whatever
 * comes next. Ranix woke it to look for itself, so a parent that lowered a
 * barrier to 0 and removed it sent its children away with EIDRM (dbench). */
typedef struct sem_wait {
    struct sem_wait *next;
    const sembuf_t  *sops;
    size_t           nsops;
    int              undo;
    process_t       *me;
    int              pid;
    sem_undo_t      *spare;     /* an undo entry it may take */
    int              blocked;   /* the op it waits on, for GETNCNT and GETZCNT */
    long             result;    /* SEM_WAITS until it is done */
    wait_queue_t     wq;
} sem_wait_t;

#define SEM_WAITS 1

static long sem_try(sem_arr_t *arr, sem_wait_t *w);

/* A value of arr changed (sem_lock held): do all that can go now, in the order
 * they came; one that changes a value may let an older one go. */
static void sem_settle(sem_arr_t *arr)
{
    for (sem_wait_t **at = &arr->waiting, *w; (w = *at); ) {
        long r = sem_try(arr, w);
        if (r == SEM_WAITS) { at = &w->next; continue; }
        *at = w->next;
        w->result = r;
        wake_up(&w->wq);   /* it cannot leave before sem_lock is ours no more */
        if (r == 0) at = &arr->waiting;
    }
}

/* The array goes (sem_lock held) */
static void sem_remove(sem_arr_t *arr)
{
    arr->valid = 0;
    for (sem_wait_t *w = arr->waiting, *next; w; w = next) {
        next = w->next;
        w->result = -EIDRM;
        wake_up(&w->wq);
    }
    arr->waiting = NULL;
}

static int sem_waiters(const sem_arr_t *arr, int semnum, int forzero)
{
    int n = 0;
    for (const sem_wait_t *w = arr->waiting; w; w = w->next)
        n += w->sops[w->blocked].sem_num == semnum && (w->sops[w->blocked].sem_op == 0) == forzero;
    return n;
}

/* Make sure p's group has a list (make) and take a hold on it for a new task.
 * A list made now is set on every thread of the group, which shares it. */
struct sem_undo_list *sem_undo_share(process_t *parent, int make)
{
    struct sem_undo_list *nl = (make && !parent->semundo) ? kmalloc(sizeof(*nl)) : NULL;
    if (nl) __builtin_memset(nl, 0, sizeof(*nl));
    uint64_t f = spin_lock_irq(&sem_lock);
    struct sem_undo_list *l = parent->semundo;
    if (!l && nl) {
        l = nl; nl = NULL;
        l->next = sem_lists;
        if (sem_lists) sem_lists->prev = l;
        sem_lists = l;
        l->refcount += proc_group_set_semundo(parent, l);
    }
    if (l) l->refcount++;
    spin_unlock_irq(&sem_lock, f);
    if (nl) kfree(nl);
    return l;
}

/* p lets go of its list; the last hold applies it. */
void sem_undo_put(process_t *p)
{
    uint64_t f = spin_lock_irq(&sem_lock);
    struct sem_undo_list *l = p->semundo;
    p->semundo = NULL;
    if (!l || --l->refcount > 0) { spin_unlock_irq(&sem_lock, f); return; }
    if (l->prev) l->prev->next = l->next; else sem_lists = l->next;
    if (l->next) l->next->prev = l->prev;
    sem_undo_t *u = l->head;
    for (sem_undo_t *e = u; e; e = e->next) {
        sem_arr_t *arr = &sem_arrs[e->semid];
        if (!arr->valid || arr->seq != e->seq) continue;
        int any = 0;
        for (int i = 0; i < arr->nsems; i++) {
            if (!e->adj[i]) continue;
            int v = arr->sems[i].val + e->adj[i];
            arr->sems[i].val = (int16_t)(v < 0 ? 0 : v > SEMVMX ? SEMVMX : v);
            arr->sems[i].pid = (int)p->tgid;
            any = 1;
        }
        if (any) { arr->otime = ipc_now(); sem_settle(arr); }
    }
    spin_unlock_irq(&sem_lock, f);
    while (u) { sem_undo_t *n = u->next; kfree(u); u = n; }
    kfree(l);
}

/* Do w's ops, all or none: 0, SEM_WAITS (w->blocked says on which) or an error.
 * sem_lock held. */
static long sem_try(sem_arr_t *arr, sem_wait_t *w)
{
    const sembuf_t *sops = w->sops;
    /* in order on a copy: two ops on one semaphore see each other */
    int vals[SEM_NSEMS_MAX];
    for (int i = 0; i < arr->nsems; i++) vals[i] = arr->sems[i].val;
    for (size_t i = 0; i < w->nsops; i++) {
        int n = sops[i].sem_num;
        if (n >= arr->nsems) return -EFBIG;
        int v = vals[n] + sops[i].sem_op;
        if (sops[i].sem_op == 0 ? vals[n] != 0 : v < 0) {
            w->blocked = (int)i;
            return sops[i].sem_flg & IPC_NOWAIT ? -EAGAIN : SEM_WAITS;
        }
        if (v > SEMVMX) return -ERANGE;
        vals[n] = v;
    }
    struct sem_undo_list *l = w->undo ? w->me->semundo : NULL;
    if (l) {
        /* the adjustments must fit too (Linux: ERANGE past SEMAEM) */
        int semid = (int)(arr - sem_arrs);
        sem_undo_t *u = l->head;
        while (u && !(u->semid == semid && u->seq == arr->seq)) u = u->next;
        int16_t adj[SEM_NSEMS_MAX];
        if (u) __builtin_memcpy(adj, u->adj, sizeof(adj)); else __builtin_memset(adj, 0, sizeof(adj));
        for (size_t i = 0; i < w->nsops; i++) {
            if (!(sops[i].sem_flg & SEM_UNDO)) continue;
            int a = adj[sops[i].sem_num] - sops[i].sem_op;
            if (a < -SEMAEM - 1 || a > SEMAEM) return -ERANGE;
            adj[sops[i].sem_num] = (int16_t)a;
        }
        if (!u) {
            u = w->spare; w->spare = NULL;
            u->semid = semid; u->seq = arr->seq;
            u->next = l->head;
            l->head = u;
        }
        __builtin_memcpy(u->adj, adj, sizeof(adj));
    }
    for (int i = 0; i < arr->nsems; i++) arr->sems[i].val = (int16_t)vals[i];
    for (size_t i = 0; i < w->nsops; i++) arr->sems[sops[i].sem_num].pid = w->pid;
    arr->otime = ipc_now();
    return 0;
}

/* Wait in arr's line for w to be done, a signal or the deadline (0: none).
 * sem_lock held, and dropped. */
static long sem_wait_done(sem_arr_t *arr, sem_wait_t *w, uint64_t deadline, uint64_t f)
{
    wait_queue_init(&w->wq);
    w->result = SEM_WAITS;
    w->next = NULL;
    sem_wait_t **at = &arr->waiting;
    while (*at) at = &(*at)->next;
    *at = w;
    while (w->result == SEM_WAITS) {
        long r = 0;
        /* semtimedop: past its time it gives up, EAGAIN, as Linux */
        if (deadline) {
            int64_t ms, mn;
            mono_time(&ms, &mn);
            if ((uint64_t)ms * 1000000000ULL + (uint64_t)mn >= deadline) r = -EAGAIN;
        }
        if (!r && task_has_actionable_signal()) r = -EINTR;
        if (r) {
            for (at = &arr->waiting; *at != w; ) at = &(*at)->next;
            *at = w->next;
            w->result = r;
            break;
        }
        if (deadline) sleep_on_locked_until_ns(&w->wq, &sem_lock, f, deadline);
        else sleep_on_locked(&w->wq, &sem_lock, f);
        f = spin_lock_irq(&sem_lock);
    }
    spin_unlock_irq(&sem_lock, f);
    return w->result;
}

static long sem_op_run(int id, sem_wait_t *w, int alter, uint64_t deadline)
{
    uint64_t f = spin_lock_irq(&sem_lock);
    int slot = sem_slot_of(id);
    if (slot < 0) { spin_unlock_irq(&sem_lock, f); return -EINVAL; }
    sem_arr_t *arr = &sem_arrs[slot];
    long r = ipc_may_c(arr->uid, arr->gid, arr->cuid, arr->cgid, arr->mode, alter ? 2 : 4) ? sem_try(arr, w) : -EACCES;
    if (r == SEM_WAITS) return sem_wait_done(arr, w, deadline, f);
    if (r == 0 && alter) sem_settle(arr);
    spin_unlock_irq(&sem_lock, f);
    return r;
}

static long sem_timedop(int semid, const sembuf_t *usops, size_t nsops, uint64_t deadline);

static long sys_semop(int semid, const sembuf_t *usops, size_t nsops)
{
    return sem_timedop(semid, usops, nsops, 0);
}

static long sem_timedop(int semid, const sembuf_t *usops, size_t nsops, uint64_t deadline)
{
    if (semid < 0) return -EINVAL;
    if (nsops == 0) return -EINVAL;
    if (nsops > SEMOPM_) return -E2BIG;   /* more ops than one call takes (Linux; LTP semop02) */

    sembuf_t sops[SEM_NSEMS_MAX];
    if (copy_from_user(sops, usops, nsops * sizeof(sembuf_t)) != 0) return -EFAULT;

    for (size_t i = 0; i < nsops; i++)
        if (sops[i].sem_num >= SEM_NSEMS_MAX) return -EFBIG;

    /* waiting for zero only reads; anything else alters */
    int alter = 0, undo = 0;
    for (size_t i = 0; i < nsops; i++) {
        alter |= sops[i].sem_op != 0;
        undo |= (sops[i].sem_flg & SEM_UNDO) && sops[i].sem_op != 0;
    }
    /* the list and an entry made before sem_lock is taken */
    process_t *me = task_current();
    if (undo && !me->semundo) {
        struct sem_undo_list *held = sem_undo_share(me, 1);
        if (!held) return -ENOMEM;
        uint64_t hf = spin_lock_irq(&sem_lock);
        held->refcount--;   /* only made: me holds it through its own pointer */
        spin_unlock_irq(&sem_lock, hf);
    }
    sem_undo_t *spare = undo ? kmalloc(sizeof(*spare)) : NULL;
    if (undo && !spare) return -ENOMEM;
    if (spare) __builtin_memset(spare, 0, sizeof(*spare));
    sem_wait_t w = { .sops = sops, .nsops = nsops, .undo = undo, .me = me, .pid = ipc_pid(), .spare = spare };
    long r = sem_op_run(semid, &w, alter, deadline);
    if (w.spare) kfree(w.spare);
    return r;
}

#define GETPID   11
#define GETVAL   12
#define GETALL   13
#define GETNCNT  14
#define GETZCNT  15
#define SETVAL   16
#define SETALL   17
#define SEM_STAT 18
#define SEM_INFO 19
#define SEM_STAT_ANY 20
#define SEMOPM   SEM_NSEMS_MAX   /* ops per semop */


typedef struct { int semmap, semmni, semmns, semmnu, semmsl, semopm, semume, semusz, semvmx, semaem; } seminfo_t;

static long sem_info(int cmd, void *buf)
{
    seminfo_t si = { SEM_MAX * SEM_NSEMS_MAX, SEM_MAX, SEM_MAX * SEM_NSEMS_MAX, SEM_MAX * SEM_NSEMS_MAX,
                     SEM_NSEMS_MAX, SEMOPM, SEMOPM, 16, SEMVMX, SEMVMX };
    int max = 0, used = 0, sems = 0;
    uint64_t f = spin_lock_irq(&sem_lock);
    for (int i = 0; i < SEM_MAX; i++) {
        if (!sem_arrs[i].valid || sem_arrs[i].ipc_ns != current_ipc()) continue;
        max = i; used++; sems += sem_arrs[i].nsems;
    }
    spin_unlock_irq(&sem_lock, f);
    if (cmd == SEM_INFO) { si.semusz = used; si.semaem = sems; }   /* in use, as Linux reports */
    return copy_to_user(buf, &si, sizeof(si)) ? -EFAULT : max;
}

static long sys_semctl(int semid, int semnum, int cmd, uint64_t arg)
{
    cmd &= ~IPC_64;
    if (cmd == IPC_INFO || cmd == SEM_INFO) return sem_info(cmd, (void *)arg);
    semid_ds_t ds;
    if (cmd == IPC_SET && arch_ipc_ds_in(SYSVIPC_SEM, &ds, (const void *)arg) != 0) return -EFAULT;
    if (cmd == IPC_SET && ipc_owner_in(&ds.sem_perm)) return -EINVAL;
    if (semid < 0) return -EINVAL;
    uint64_t f = spin_lock_irq(&sem_lock);
    /* SEM_STAT and SEM_STAT_ANY take a slot (an index up to SEM_INFO's
     * answer, or an id: its sequence is not looked at) and give its id back;
     * the rest take an id */
    int stat = cmd == SEM_STAT || cmd == SEM_STAT_ANY, at = ipc_id_slot(semid);
    int slot = stat ? (at < SEM_MAX && sem_arrs[at].valid && sem_arrs[at].ipc_ns == current_ipc() ? at : -1)
                    : sem_slot_of(semid);
    if (slot < 0) { spin_unlock_irq(&sem_lock, f); return -EINVAL; }
    int id = ipc_buildid(sem_arrs[slot].seq, slot);
    semid = slot;
    sem_arr_t *arr = &sem_arrs[semid];
    long ret = 0;
    int need = (cmd == GETVAL || cmd == GETALL || cmd == GETPID || cmd == GETNCNT ||
                cmd == GETZCNT || cmd == IPC_STAT || cmd == SEM_STAT) ? 4
             : (cmd == SETVAL || cmd == SETALL) ? 2 : 0;
    if (need && !ipc_may_c(arr->uid, arr->gid, arr->cuid, arr->cgid, arr->mode, need)) {
        spin_unlock_irq(&sem_lock, f);
        return -EACCES;
    }
    int one = cmd == GETVAL || cmd == SETVAL || cmd == GETPID || cmd == GETNCNT || cmd == GETZCNT;
    if (one && (semnum < 0 || semnum >= arr->nsems)) { spin_unlock_irq(&sem_lock, f); return -EINVAL; }
    switch (cmd) {
    case SETVAL:
        if ((int)arg < 0 || (int)arg > SEMVMX) { ret = -34; break; }   /* ERANGE */
        arr->sems[semnum].val = (int16_t)arg;
        arr->sems[semnum].pid = ipc_pid();
        sem_undo_clear_locked(semid, arr->seq, semnum);   /* a set value owes nothing back */
        arr->ctime = ipc_now();
        sem_settle(arr);
        break;
    case GETVAL:  ret = arr->sems[semnum].val;  break;
    case GETPID:  ret = arr->sems[semnum].pid;  break;
    case GETNCNT: ret = sem_waiters(arr, semnum, 0); break;
    case GETZCNT: ret = sem_waiters(arr, semnum, 1); break;
    case GETALL: {
        int16_t vals[SEM_NSEMS_MAX];
        int nsems = arr->nsems;   /* the slot can be another array's past the lock */
        for (int i = 0; i < nsems; i++) vals[i] = arr->sems[i].val;
        spin_unlock_irq(&sem_lock, f);
        return copy_to_user((void *)arg, vals, (size_t)nsems * sizeof(int16_t)) == 0
               ? 0 : -14;
    }
    case SETALL: {
        uint16_t vals[SEM_NSEMS_MAX];
        int nsems = arr->nsems;
        uint32_t seq = arr->seq;
        spin_unlock_irq(&sem_lock, f);
        if (copy_from_user(vals, (const void *)arg, (size_t)nsems * sizeof(uint16_t)) != 0)
            return -EFAULT;
        for (int i = 0; i < nsems; i++)
            if (vals[i] > SEMVMX) return -ERANGE;
        f = spin_lock_irq(&sem_lock);
        /* removed, or the slot went to another array, while we copied */
        if (!arr->valid || arr->seq != seq) { ret = -43; break; }   /* EIDRM */
        for (int i = 0; i < nsems; i++) arr->sems[i].val = (int16_t)vals[i];
        sem_undo_clear_locked(semid, arr->seq, -1);
        arr->ctime = ipc_now();
        sem_settle(arr);
        break;
    }
    case IPC_STAT: case SEM_STAT: case SEM_STAT_ANY:
        __builtin_memset(&ds, 0, sizeof(ds));
        ipc_fill_perm(&ds.sem_perm, arr->key, arr->uid, arr->gid, arr->cuid, arr->cgid, arr->mode);
        ds.sem_otime = arr->otime;
        ds.sem_ctime = arr->ctime;
        ds.sem_nsems = (uint64_t)arr->nsems;
        spin_unlock_irq(&sem_lock, f);
        if (arch_ipc_ds_out(SYSVIPC_SEM, (void *)arg, &ds) != 0) return -EFAULT;
        return cmd == IPC_STAT ? 0 : id;
    case IPC_SET:
        if (!ipc_owner(arr->uid, arr->cuid)) { ret = -EPERM; break; }
        arr->uid   = ds.sem_perm.uid;
        arr->gid   = ds.sem_perm.gid;
        arr->mode  = (arr->mode & ~0777) | (int)(ds.sem_perm.mode & 0777);
        arr->ctime = ipc_now();
        break;
    case IPC_RMID:
        if (!ipc_owner(arr->uid, arr->cuid)) { ret = -EPERM; break; }
        sem_remove(arr);
        break;
    default:
        ret = -22;
    }
    spin_unlock_irq(&sem_lock, f);
    return ret;
}

/* ── SysV Message Queues ──────────────────────────────────── */

/* As Linux's ipc/msg.c: a message is kmalloc'd at its own size (up to
 * kernel.msgmax, 8192 by default), a queue holds up to its msg_qbytes in bytes
 * and in messages (kernel.msgmnb, 16384, for a new one), and there are up to
 * kernel.msgmni queues (32000), the table growing as they come. Each queue has
 * wait queues for its senders and receivers. Ranix kept 16 queues of 64 slots
 * of 1 KB each (1 MB reserved, a 1 KB message cap) and one waiter of each kind
 * per queue: a second sleeper was forgotten and never woken. A queue is
 * allocated on its own and counted by its sleepers, so neither the table's
 * growth nor IPC_RMID moves or frees it under one (it goes with the last). */
#define MSG_NOERROR  010000
#define MSG_EXCEPT   020000
#define MSG_COPY     040000   /* a copy of the msgtyp-th message, left in place (checkpoint/restore) */
#define MSG_TABLE_MIN 16

typedef struct sysv_msg {
    struct sysv_msg *next;   /* oldest first */
    long     mtype;
    size_t   len;            /* mtext length */
    char     data[];
} sysv_msg_t;

typedef struct {
    key_t      key;
    int        removed;      /* IPC_RMID came: sleepers leave with EIDRM */
    int        refs;         /* senders asleep holding it past the lock */
    long       count;
    sysv_msg_t *head, *tail;
    wait_queue_t snd_wait;
    struct msg_rcv *receivers;   /* asleep, oldest first */
    ipc_namespace_t *ipc_ns;
    uid_t      uid;
    gid_t      gid;
    int        mode;
    uid_t      cuid;
    gid_t      cgid;
    int64_t    stime, rtime, ctime;
    int        lspid, lrpid;
    uint64_t   qbytes, cbytes;   /* the queue's byte limit, bytes in it */
    uint32_t   seq;              /* its id's sequence number (ipc_buildid) */
} msgq_t;

/* A msgrcv as it waits, on the sleeper's stack: the sender puts the message in
 * its hands, under msgq_lock, so an IPC_RMID right after the msgsnd no longer
 * takes it away, nor a msgrcv that came later (Ranix only woke it to look). */
typedef struct msg_rcv {
    struct msg_rcv *next;
    long            msgtyp;
    size_t          msgsz;
    int             msgflg;
    int             pid;
    sysv_msg_t     *m;
    long            err;    /* MSG_WAITS until it has m or an error */
    wait_queue_t    wq;
} msg_rcv_t;

#define MSG_WAITS 1

static msgq_t   **msg_tab;
static int        msg_cap;
static int        msg_ctlmni = 32000;   /* kernel.msgmni (MSGMNI) */
static int        msg_ctlmax = 8192;    /* kernel.msgmax (MSGMAX) */
static int        msg_ctlmnb = 16384;   /* kernel.msgmnb (MSGMNB) */
static int        msg_next_id = -1;     /* kernel.msg_next_id, as shm_next_id */
static spinlock_t msgq_lock = SPINLOCK_INIT;

static uint32_t msg_seq;   /* the next queue's sequence number */

/* the caller's namespace's queue in a slot, msgq_lock held */
static msgq_t *msgq_slot_at(int slot)
{
    if (slot < 0 || slot >= msg_cap || !msg_tab[slot] || msg_tab[slot]->ipc_ns != current_ipc()) return NULL;
    return msg_tab[slot];
}

/* the caller's namespace's queue msqid names, msgq_lock held */
static msgq_t *msgq_at(int msqid)
{
    msgq_t *q = msgq_slot_at(ipc_id_slot(msqid));
    return q && q->seq == ipc_id_seq(msqid) ? q : NULL;
}

static void msgq_free(msgq_t *q)
{
    for (sysv_msg_t *m = q->head, *n; m; m = n) { n = m->next; kfree(m); }
    kfree(q);
}

/* A sleeper is back (msgq_lock held, then dropped): the queue it held is freed
 * if it was removed and this was the last; 1 if it was removed. */
static int msgq_unhold(msgq_t *q, uint64_t f)
{
    int gone = q->removed, last = --q->refs == 0;
    spin_unlock_irq(&msgq_lock, f);
    if (gone && last) msgq_free(q);
    return gone;
}

static int msg_table_grow(void)
{
    uint64_t f = spin_lock_irq(&msgq_lock);
    int cap = msg_cap;
    spin_unlock_irq(&msgq_lock, f);
    int ncap = cap ? cap * 2 : MSG_TABLE_MIN;
    if (ncap > IPCMNI) ncap = IPCMNI;
    if (ncap <= cap) return -1;
    msgq_t **n = kmalloc((size_t)ncap * sizeof(*n));
    if (!n) return -1;
    memset(n, 0, (size_t)ncap * sizeof(*n));
    f = spin_lock_irq(&msgq_lock);
    if (msg_cap != cap) { spin_unlock_irq(&msgq_lock, f); kfree(n); return 0; }
    msgq_t **old = msg_tab;
    if (cap) memcpy(n, old, (size_t)cap * sizeof(*n));
    msg_tab = n;
    msg_cap = ncap;
    spin_unlock_irq(&msgq_lock, f);
    kfree(old);
    return 0;
}

static int msgq_key_to_id(key_t key)
{
    ipc_namespace_t *cur = current_ipc();
    for (int i = 0; i < msg_cap; i++)
        if (msg_tab[i] && msg_tab[i]->key == key && msg_tab[i]->ipc_ns == cur)
            return i;
    return -1;
}

static long sys_msgget(key_t key, int msgflg)
{
    msgq_t *fresh = kmalloc(sizeof(*fresh));   /* past the lock; dropped if not needed */
    if (!fresh) return -ENOMEM;
again:;
    uint64_t f = spin_lock_irq(&msgq_lock);
    if (key != IPC_PRIVATE) {
        int id = msgq_key_to_id(key);
        if (id >= 0) {
            msgq_t *q = msg_tab[id];
            int err = (msgflg & IPC_CREAT) && (msgflg & IPC_EXCL) ? -EEXIST
                    : ipc_get_may(q->uid, q->gid, q->cuid, q->cgid, q->mode, msgflg) ? ipc_buildid(q->seq, id) : -EACCES;
            spin_unlock_irq(&msgq_lock, f);
            kfree(fresh);
            return err;
        }
        if (!(msgflg & IPC_CREAT)) { spin_unlock_irq(&msgq_lock, f); kfree(fresh); return -ENOENT; }
    }
    int slot = -1, inuse = 0, from = msg_next_id >= 0 ? ipc_id_slot(msg_next_id) : 0;
    for (int i = 0; i < msg_cap; i++) {
        if (!msg_tab[i]) { if (slot < 0 && i >= from) slot = i; }
        else if (msg_tab[i]->ipc_ns == current_ipc()) inuse++;
    }
    /* kernel.msgmni, as Linux's: no more queues than it says */
    if (inuse >= msg_ctlmni) { spin_unlock_irq(&msgq_lock, f); kfree(fresh); return -ENOSPC; }
    if (slot < 0) {
        spin_unlock_irq(&msgq_lock, f);
        if (msg_table_grow()) { kfree(fresh); return -ENOSPC; }
        goto again;   /* the key may have been taken meanwhile */
    }
    msgq_t *q = fresh;
    memset(q, 0, sizeof(*q));
    wait_queue_init(&q->snd_wait);
    q->key = key;
    q->ipc_ns = current_ipc();
    q->uid = q->cuid = task_current()->euid; q->gid = q->cgid = task_current()->egid;
    q->mode = msgflg & 0777;
    q->ctime = ipc_now();
    q->qbytes = (uint64_t)msg_ctlmnb;
    q->seq = msg_next_id >= 0 ? ipc_id_seq(msg_next_id) : ipc_seq_take(&msg_seq);
    msg_tab[slot] = q;
    msg_next_id = -1;
    spin_unlock_irq(&msgq_lock, f);
    return ipc_buildid(q->seq, slot);
}

/* does msgrcv(msgtyp, msgflg) take a message of this type */
static int msg_matches(long mtype, long msgtyp, int msgflg)
{
    if (msgtyp == 0) return 1;
    if (msgtyp < 0) return mtype <= -msgtyp;
    return msgflg & MSG_EXCEPT ? mtype != msgtyp : mtype == msgtyp;
}

/* w's wait is over (msgq_lock held: it cannot leave before that is dropped) */
static void msg_rcv_done(msg_rcv_t *w, sysv_msg_t *m, long err)
{
    w->m = m;
    w->err = err;
    wake_up(&w->wq);
}

/* Every receiver asleep leaves with err (msgq_lock held) */
static void msg_receivers_end(msgq_t *q, long err)
{
    for (msg_rcv_t *w = q->receivers, *next; w; w = next) { next = w->next; msg_rcv_done(w, NULL, err); }
    q->receivers = NULL;
}

/* Give m to the first receiver waiting for its like; 0: there is none. One it is
 * too long for leaves with E2BIG and the next is asked, as Linux. msgq_lock held. */
static int msg_hand_over(msgq_t *q, sysv_msg_t *m)
{
    for (msg_rcv_t **at = &q->receivers, *w; (w = *at); ) {
        if (!msg_matches(m->mtype, w->msgtyp, w->msgflg)) { at = &w->next; continue; }
        *at = w->next;
        if (m->len > w->msgsz && !(w->msgflg & MSG_NOERROR)) { msg_rcv_done(w, NULL, -E2BIG); continue; }
        q->rtime = ipc_now();
        q->lrpid = w->pid;
        msg_rcv_done(w, m, 0);
        return 1;
    }
    return 0;
}

static long sys_msgsnd(int msqid, const void *msgp, size_t msgsz, int msgflg)
{
    if (msqid < 0 || (long)msgsz < 0 || msgsz > (size_t)__atomic_load_n(&msg_ctlmax, __ATOMIC_RELAXED)) return -EINVAL;
    long mtype;
    if (copy_from_user(&mtype, msgp, sizeof(long)) != 0) return -EFAULT;
    if (mtype < 1) return -EINVAL;
    sysv_msg_t *m = kmalloc(sizeof(*m) + msgsz);
    if (!m) return -ENOMEM;
    m->next = NULL; m->mtype = mtype; m->len = msgsz;
    if (msgsz && copy_from_user(m->data, (const char *)msgp + sizeof(long), msgsz) != 0) { kfree(m); return -EFAULT; }

    while (1) {
        uint64_t f = spin_lock_irq(&msgq_lock);
        msgq_t *q = msgq_at(msqid);
        if (!q) { spin_unlock_irq(&msgq_lock, f); kfree(m); return -EIDRM; }
        if (!ipc_may_c(q->uid, q->gid, q->cuid, q->cgid, q->mode, 2)) { spin_unlock_irq(&msgq_lock, f); kfree(m); return -EACCES; }
        /* room in bytes and in messages, both counted against msg_qbytes (Linux msg_fits) */
        if (q->cbytes + msgsz <= q->qbytes && (uint64_t)q->count + 1 <= q->qbytes) {
            q->stime = ipc_now();
            q->lspid = ipc_pid();
            if (!msg_hand_over(q, m)) {
                if (q->tail) q->tail->next = m; else q->head = m;
                q->tail = m;
                q->count++;
                q->cbytes += msgsz;
            }
            spin_unlock_irq(&msgq_lock, f);
            return 0;
        }
        if (msgflg & IPC_NOWAIT) { spin_unlock_irq(&msgq_lock, f); kfree(m); return -EAGAIN; }
        q->refs++;
        sleep_on_locked(&q->snd_wait, &msgq_lock, f);
        f = spin_lock_irq(&msgq_lock);
        if (msgq_unhold(q, f)) { kfree(m); return -EIDRM; }
        if (task_has_actionable_signal()) { kfree(m); return -EINTR; }
    }
}

/* the message msgrcv takes (msgq_lock held): msgtyp 0 the oldest, > 0 the
 * oldest of that type (or of any other with MSG_EXCEPT), < 0 the oldest of the
 * lowest type at most -msgtyp; with its predecessor, for unlinking */
static sysv_msg_t *msgq_pick(msgq_t *q, long msgtyp, int msgflg, sysv_msg_t **prevp)
{
    sysv_msg_t *best = NULL, *bprev = NULL, *prev = NULL;
    for (sysv_msg_t *m = q->head; m; prev = m, m = m->next) {
        if (!msg_matches(m->mtype, msgtyp, msgflg)) continue;
        if (msgtyp >= 0) { best = m; bprev = prev; break; }
        if (!best || m->mtype < best->mtype) { best = m; bprev = prev; }
    }
    *prevp = bprev;
    return best;
}

/* MSG_COPY, as Linux's (CRIU reads a queue without emptying it): msgtyp is
 * the message's place in the queue, oldest first; it stays where it is. It
 * never waits: without IPC_NOWAIT, or with MSG_EXCEPT, it is EINVAL (LTP
 * msgrcv03: Ranix waited for ever, and the queue the killed test left made
 * every later message test EEXIST). */
static long msgrcv_copy(int msqid, void *msgp, size_t msgsz, long msgtyp, int msgflg)
{
    if (!(msgflg & IPC_NOWAIT) || (msgflg & MSG_EXCEPT)) return -EINVAL;
    uint64_t f = spin_lock_irq(&msgq_lock);
    msgq_t *q = msgq_at(msqid);
    if (!q) { spin_unlock_irq(&msgq_lock, f); return -EIDRM; }
    if (!ipc_may_c(q->uid, q->gid, q->cuid, q->cgid, q->mode, 4)) { spin_unlock_irq(&msgq_lock, f); return -EACCES; }
    sysv_msg_t *m = q->head;
    for (long i = 0; m && i < msgtyp; i++) m = m->next;
    if (msgtyp < 0 || !m) { spin_unlock_irq(&msgq_lock, f); return -ENOMSG; }
    if (m->len > msgsz && !(msgflg & MSG_NOERROR)) { spin_unlock_irq(&msgq_lock, f); return -E2BIG; }
    size_t copy = m->len > msgsz ? msgsz : m->len;
    sysv_msg_t *c = kmalloc(sizeof(*c) + copy);   /* copied out past the lock */
    if (!c) { spin_unlock_irq(&msgq_lock, f); return -ENOMEM; }
    c->mtype = m->mtype;
    if (copy) memcpy(c->data, m->data, copy);
    spin_unlock_irq(&msgq_lock, f);
    long r = (long)copy;
    if (copy_to_user(msgp, &c->mtype, sizeof(long)) != 0 ||
        (copy && copy_to_user((char *)msgp + sizeof(long), c->data, copy) != 0)) r = -EFAULT;
    kfree(c);
    return r;
}

/* m, taken from the queue, to its receiver: a fault copying it out loses it, as Linux's */
static long msg_copy_out(sysv_msg_t *m, void *msgp, size_t msgsz)
{
    size_t copy = m->len > msgsz ? msgsz : m->len;
    long r = (long)copy;
    if (copy_to_user(msgp, &m->mtype, sizeof(long)) != 0 ||
        (copy && copy_to_user((char *)msgp + sizeof(long), m->data, copy) != 0)) r = -EFAULT;
    kfree(m);
    return r;
}

/* Wait in q's line for a message, the queue's end or a signal. msgq_lock held,
 * and dropped; q is not looked at once w has left its line. */
static void msg_rcv_wait(msgq_t *q, msg_rcv_t *w, uint64_t f)
{
    wait_queue_init(&w->wq);
    msg_rcv_t **at = &q->receivers;
    while (*at) at = &(*at)->next;
    *at = w;
    while (w->err == MSG_WAITS) {
        if (task_has_actionable_signal()) {
            for (at = &q->receivers; *at != w; ) at = &(*at)->next;
            *at = w->next;
            w->err = -EINTR;
            break;
        }
        sleep_on_locked(&w->wq, &msgq_lock, f);
        f = spin_lock_irq(&msgq_lock);
    }
    spin_unlock_irq(&msgq_lock, f);
}

static long sys_msgrcv(int msqid, void *msgp, size_t msgsz, long msgtyp, int msgflg)
{
    if (msqid < 0 || (long)msgsz < 0) return -EINVAL;
    if (msgflg & MSG_COPY) return msgrcv_copy(msqid, msgp, msgsz, msgtyp, msgflg);

    while (1) {
        uint64_t f = spin_lock_irq(&msgq_lock);
        msgq_t *q = msgq_at(msqid);
        if (!q) { spin_unlock_irq(&msgq_lock, f); return -EIDRM; }
        if (!ipc_may_c(q->uid, q->gid, q->cuid, q->cgid, q->mode, 4)) { spin_unlock_irq(&msgq_lock, f); return -EACCES; }
        sysv_msg_t *prev, *m = msgq_pick(q, msgtyp, msgflg, &prev);
        if (m) {
            if (m->len > msgsz && !(msgflg & MSG_NOERROR)) { spin_unlock_irq(&msgq_lock, f); return -E2BIG; }
            if (prev) prev->next = m->next; else q->head = m->next;
            if (q->tail == m) q->tail = prev;
            q->count--;
            q->cbytes -= m->len;
            q->rtime = ipc_now();
            q->lrpid = ipc_pid();
            /* under the lock: past it an IPC_RMID with no sleeper frees q (the
             * order msgq_lock, then the wait queue's, is sleep_on_locked's) */
            wake_up(&q->snd_wait);
            spin_unlock_irq(&msgq_lock, f);
            return msg_copy_out(m, msgp, msgsz);
        }
        if (msgflg & IPC_NOWAIT) { spin_unlock_irq(&msgq_lock, f); return -ENOMSG; }
        msg_rcv_t w = { .msgtyp = msgtyp, .msgsz = msgsz, .msgflg = msgflg, .pid = ipc_pid(), .err = MSG_WAITS };
        msg_rcv_wait(q, &w, f);
        if (w.m) return msg_copy_out(w.m, msgp, msgsz);
        if (w.err != -EAGAIN) return w.err;   /* EAGAIN: IPC_SET, the permissions may be others */
    }
}

#define MSG_STAT     11
#define MSG_INFO     12
#define MSG_STAT_ANY 13


typedef struct { int msgpool, msgmap, msgmax, msgmnb, msgmni, msgssz, msgtql; uint16_t msgseg; } msginfo_t;

/* IPC_INFO: the limits as Linux reports them (MSGPOOL, MSGMAP, MSGTQL from
 * them); MSG_INFO: queues, messages and bytes in use where those were */
static long msg_info(int cmd, void *buf)
{
    msginfo_t mi = { (int)((long)msg_ctlmni * msg_ctlmnb / 1024), msg_ctlmnb, msg_ctlmax, msg_ctlmnb,
                     msg_ctlmni, 16, msg_ctlmnb, 0xffff };
    int max = 0, used = 0;
    long msgs = 0;
    uint64_t bytes = 0;
    uint64_t f = spin_lock_irq(&msgq_lock);
    for (int i = 0; i < msg_cap; i++) {
        if (!msg_tab[i] || msg_tab[i]->ipc_ns != current_ipc()) continue;
        max = i; used++; msgs += msg_tab[i]->count; bytes += msg_tab[i]->cbytes;
    }
    spin_unlock_irq(&msgq_lock, f);
    if (cmd == MSG_INFO) { mi.msgpool = used; mi.msgmap = (int)msgs; mi.msgtql = (int)bytes; }
    return copy_to_user(buf, &mi, sizeof(mi)) ? -EFAULT : max;
}

static long sys_msgctl(int msqid, int cmd, void *buf)
{
    cmd &= ~IPC_64;
    if (cmd == IPC_INFO || cmd == MSG_INFO) return msg_info(cmd, buf);
    msqid_ds_t ds;
    if (cmd == IPC_SET && arch_ipc_ds_in(SYSVIPC_MSG, &ds, buf) != 0) return -EFAULT;
    if (cmd == IPC_SET && ipc_owner_in(&ds.msg_perm)) return -EINVAL;
    if (msqid < 0) return -EINVAL;
    uint64_t f = spin_lock_irq(&msgq_lock);
    /* MSG_STAT and MSG_STAT_ANY take a slot (or an id, whose sequence is not
     * looked at) and give its id back, the rest an id */
    msgq_t *q = cmd == MSG_STAT || cmd == MSG_STAT_ANY ? msgq_slot_at(ipc_id_slot(msqid)) : msgq_at(msqid);
    if (!q) { spin_unlock_irq(&msgq_lock, f); return -EINVAL; }
    int slot = ipc_id_slot(msqid), id = ipc_buildid(q->seq, slot);
    long ret = 0;
    switch (cmd) {
    case IPC_RMID: {
        if (!ipc_owner(q->uid, q->cuid)) { ret = -EPERM; break; }
        msg_tab[slot] = NULL;
        q->removed = 1;
        int held = q->refs;
        msg_receivers_end(q, -EIDRM);
        wake_up(&q->snd_wait);   /* the senders leave with EIDRM; the last frees it */
        spin_unlock_irq(&msgq_lock, f);
        if (!held) msgq_free(q);
        return 0;
    }
    case IPC_STAT: case MSG_STAT: case MSG_STAT_ANY:
        if (cmd != MSG_STAT_ANY && !ipc_may_c(q->uid, q->gid, q->cuid, q->cgid, q->mode, 4)) { ret = -EACCES; break; }
        __builtin_memset(&ds, 0, sizeof(ds));
        ipc_fill_perm(&ds.msg_perm, q->key, q->uid, q->gid, q->cuid, q->cgid, q->mode);
        ds.msg_stime  = q->stime;
        ds.msg_rtime  = q->rtime;
        ds.msg_ctime  = q->ctime;
        ds.msg_cbytes = q->cbytes;
        ds.msg_qnum   = (uint64_t)q->count;
        ds.msg_qbytes = q->qbytes;
        ds.msg_lspid  = q->lspid;
        ds.msg_lrpid  = q->lrpid;
        spin_unlock_irq(&msgq_lock, f);
        if (arch_ipc_ds_out(SYSVIPC_MSG, buf, &ds) != 0) return -EFAULT;
        return cmd == IPC_STAT ? 0 : id;
    case IPC_SET:
        if (!ipc_owner(q->uid, q->cuid)) { ret = -EPERM; break; }
        /* past kernel.msgmnb takes CAP_SYS_RESOURCE, as Linux */
        if (ds.msg_qbytes > (uint64_t)msg_ctlmnb && !capable_task(task_current(), CAP_SYS_RESOURCE)) { ret = -EPERM; break; }
        q->uid    = ds.msg_perm.uid;
        q->gid    = ds.msg_perm.gid;
        q->mode   = (q->mode & ~0777) | (int)(ds.msg_perm.mode & 0777);
        q->qbytes = ds.msg_qbytes;
        q->ctime  = ipc_now();
        msg_receivers_end(q, -EAGAIN);
        wake_up(&q->snd_wait);   /* a larger limit may let a sender in */
        spin_unlock_irq(&msgq_lock, f);
        return 0;
    default:
        ret = -EINVAL;
    }
    spin_unlock_irq(&msgq_lock, f);
    return ret;
}

/* ── procfs views ─────────────────────────────────────────── */

int sysvipc_row(int kind, int idx, sysvipc_row_t *r)
{
    int n = kind == SYSVIPC_SHM ? __atomic_load_n(&shm_cap, __ATOMIC_RELAXED) : kind == SYSVIPC_SEM ? SEM_MAX
          : __atomic_load_n(&msg_cap, __ATOMIC_RELAXED);
    if (idx < 0 || idx >= n) return -1;
    __builtin_memset(r, 0, sizeof(*r));
    r->id = idx;
    uint64_t f;
    int got = 0;
    if (kind == SYSVIPC_SHM) {
        f = spin_lock_irq(&shm_lock);
        shm_seg_t *s = &shm_segs[idx];
        vfs_file_t *file = NULL;
        if ((got = s->valid && s->ipc_ns == current_ipc())) {
            r->id = shm_id_of(idx);   /* the id the calls take, not the slot */
            r->key = s->key; r->mode = (uint32_t)s->mode; r->a = s->segsz;
            r->pid1 = s->cpid; r->pid2 = s->lpid;
            r->uid = s->uid; r->gid = s->gid; r->cuid = s->cuid; r->cgid = s->cgid;
            r->t1 = s->atime; r->t2 = s->dtime; r->t3 = s->ctime;
            file = s->file;
            atomic_fetch_add32((volatile uint32_t *)&file->refcount, 1);
        }
        spin_unlock_irq(&shm_lock, f);
        if (file) { r->b = shm_nattch(file); fput(file); }   /* past the lock: the count takes others */
    } else if (kind == SYSVIPC_SEM) {
        f = spin_lock_irq(&sem_lock);
        sem_arr_t *s = &sem_arrs[idx];
        if ((got = s->valid && s->ipc_ns == current_ipc())) {
            r->id = ipc_buildid(s->seq, idx);
            r->key = s->key; r->mode = (uint32_t)s->mode; r->a = (uint64_t)s->nsems;
            r->uid = s->uid; r->gid = s->gid; r->cuid = s->cuid; r->cgid = s->cgid;
            r->t1 = s->otime; r->t2 = s->ctime;
        }
        spin_unlock_irq(&sem_lock, f);
    } else {
        f = spin_lock_irq(&msgq_lock);
        msgq_t *q = msgq_slot_at(idx);
        if ((got = q != NULL)) {
            r->id = ipc_buildid(q->seq, idx);
            r->key = q->key; r->mode = (uint32_t)q->mode; r->a = q->cbytes; r->b = (uint64_t)q->count;
            r->pid1 = q->lspid; r->pid2 = q->lrpid;
            r->uid = q->uid; r->gid = q->gid; r->cuid = q->cuid; r->cgid = q->cgid;
            r->t1 = q->stime; r->t2 = q->rtime; r->t3 = q->ctime;
        }
        spin_unlock_irq(&msgq_lock, f);
    }
    return got;
}

/* kernel.shmmax and kernel.shmall: any value, as Linux's unbounded
 * proc_doulongvec_minmax; a new segment is held to them */
int sysvipc_set_shm(const char *name, uint64_t v)
{
    if (!strcmp(name, "shmmax")) shm_ctlmax = (unsigned long)v;
    else if (!strcmp(name, "shmall")) shm_ctlall = (unsigned long)v;
    else if (!strcmp(name, "shmmni")) {   /* 0..IPCMNI, as Linux; segments past a lowered one stay */
        if (v > IPCMNI) return -EINVAL;
        shm_ctlmni = (int)v;
    }
    else return -EINVAL;
    return 0;
}

/* kernel.shm_next_id and msg_next_id (kind SYSVIPC_SHM or SYSVIPC_MSG): -1,
 * or the id the next object made gets (the first free one above it if taken),
 * after which it is -1 again, as Linux's (CRIU restores ids this way). A value
 * past IPCMNI is EINVAL here (Linux takes up to INT_MAX). */
int sysvipc_next_id(int kind)
{
    return kind == SYSVIPC_SHM ? __atomic_load_n(&shm_next_id, __ATOMIC_RELAXED)
                               : __atomic_load_n(&msg_next_id, __ATOMIC_RELAXED);
}

int sysvipc_set_next_id(int kind, long v)
{
    if (v < -1 || v >= IPCMNI) return -EINVAL;
    if (kind == SYSVIPC_SHM) { uint64_t f = spin_lock_irq(&shm_lock); shm_next_id = (int)v; spin_unlock_irq(&shm_lock, f); }
    else { uint64_t f = spin_lock_irq(&msgq_lock); msg_next_id = (int)v; spin_unlock_irq(&msgq_lock, f); }
    return 0;
}

/* kernel.msgmni (0..IPCMNI), msgmax and msgmnb (0..INT_MAX), as Linux's
 * ranges: new queues and messages are held to them, a queue keeps its qbytes */
int sysvipc_set_msg(const char *name, uint64_t v)
{
    if (!strcmp(name, "msgmni")) { if (v > IPCMNI) return -EINVAL; msg_ctlmni = (int)v; }
    else if (!strcmp(name, "msgmax")) { if (v > 0x7fffffff) return -EINVAL; __atomic_store_n(&msg_ctlmax, (int)v, __ATOMIC_RELAXED); }
    else if (!strcmp(name, "msgmnb")) { if (v > 0x7fffffff) return -EINVAL; msg_ctlmnb = (int)v; }
    else return -EINVAL;
    return 0;
}

uint64_t sysvipc_limit(const char *name)
{
    if (!strcmp(name, "shmmax")) return shm_ctlmax;
    if (!strcmp(name, "shmmni")) return (uint64_t)shm_ctlmni;
    if (!strcmp(name, "shmall")) return shm_ctlall;
    if (!strcmp(name, "msgmax")) return (uint64_t)msg_ctlmax;
    if (!strcmp(name, "msgmnb")) return (uint64_t)msg_ctlmnb;
    if (!strcmp(name, "msgmni")) return (uint64_t)msg_ctlmni;
    if (!strcmp(name, "semmsl")) return SEM_NSEMS_MAX;
    if (!strcmp(name, "semmns")) return SEM_MAX * SEM_NSEMS_MAX;
    if (!strcmp(name, "semopm")) return SEMOPM;
    if (!strcmp(name, "semmni")) return SEM_MAX;
    return 0;
}

/* ── POSIX Message Queues ─────────────────────────────────── */

#define MQ_MAX      CONFIG_MQ_MAX
#define MQ_PRIO_MAX_   32768
#define MQ_HARD_MSG    65536
#define MQ_HARD_SIZE   (16 * 1024 * 1024)
#define SI_MESGQ_      (-3)
#define NOTIFY_COOKIE_ 32

/* POSIX message queues, as Linux's ipc/mqueue.c: each queue has its own
 * maxmsg and msgsize (from mq_open's attr), messages come out highest
 * priority first and in order within one, send and receive take an absolute
 * CLOCK_REALTIME timeout, mq_notify registers one process to hear of a
 * message arriving in an empty queue (a signal, nothing, or for SIGEV_THREAD
 * a cookie on the caller's netlink socket, as glibc and musl expect), and
 * mq_unlink removes the name at once while the queue lives on for the
 * descriptors still open. The earlier table kept 32 messages of 512 bytes per
 * queue, ignored priority, timeouts and attr, had no mq_notify, and left an
 * unlinked name findable (LTP mq_notify01-03, mq_open01, mq_timedsend01,
 * mq_timedreceive01, mq_unlink01). */
typedef struct mq_msg {
    struct mq_msg *next;
    size_t   len;
    uint32_t prio;
    char     data[];
} mq_msg_t;

typedef struct {
    char      name[256];
    int       valid;            /* named: mq_open finds it */
    int       used;             /* the slot holds a queue (named or still open) */
    long      maxmsg, msgsize, curmsgs;
    mq_msg_t *msgs;             /* highest priority first, FIFO within one */
    wait_queue_t rd_wait, wr_wait;
    int       rd_waiting;       /* receivers asleep: a message goes to them, no notification */
    int       refs;             /* mq_opens whose file, or another on its inode, is still open */
    ipc_namespace_t *ipc_ns;
    uid_t     uid;
    gid_t     gid;
    int       mode;
    uid_t     charge_uid;       /* the creator's real uid, charged charge_bytes against RLIMIT_MSGQUEUE */
    uint64_t  charge_bytes;
    /* mq_notify */
    pid_t     notify_owner;     /* tgid; 0: none */
    int       notify_how, notify_sig;
    uint64_t  notify_value;
    uid_t     notify_uid;
    socket_t *notify_sock;      /* SIGEV_THREAD: the caller's netlink socket */
    uint8_t   notify_cookie[NOTIFY_COOKIE_];
} mq_t;

static mq_t mq_table[MQ_MAX];
static spinlock_t mq_lock = SPINLOCK_INIT;

/* /proc/sys/fs/mqueue, Linux's defaults and ranges (ipc/mq_sysctl.c) */
static int mq_queues_max = 256, mq_msg_max = 10, mq_msgsize_max = 8192, mq_msg_default = 10, mq_msgsize_default = 8192;
const mq_sysctl_t mq_sysctl[5] = {
    { "queues_max",      &mq_queues_max,      0,   1024 },
    { "msg_max",         &mq_msg_max,         1,   MQ_HARD_MSG },
    { "msgsize_max",     &mq_msgsize_max,     128, MQ_HARD_SIZE },
    { "msg_default",     &mq_msg_default,     1,   MQ_HARD_MSG },
    { "msgsize_default", &mq_msgsize_default, 128, MQ_HARD_SIZE },
};

typedef struct { long mq_flags, mq_maxmsg, mq_msgsize, mq_curmsgs, reserved[4]; } mq_attr_t;   /* the reserved ones read as 0 */
typedef struct { int64_t sec, nsec; } mq_ts_t;

static vfs_fops_t mq_fops;

/* under mq_lock: a queue nobody names or holds gives its messages back */
static void mq_release_locked(mq_t *mq, mq_msg_t **freeq)
{
    if (mq->valid || mq->refs > 0) return;
    mq_msg_t *m = mq->msgs;
    while (m && m->next) m = m->next;
    if (m) { m->next = *freeq; *freeq = mq->msgs; }
    mq->msgs = NULL;
    mq->curmsgs = 0;
    mq->used = 0;
}

static void mq_free_list(mq_msg_t *m)
{
    while (m) { mq_msg_t *n = m->next; kfree(m); m = n; }
}

/* under mq_lock: take the registration off, handing back what must be told
 * outside the lock (SIGEV_THREAD's socket and cookie) */
static socket_t *mq_notify_take_locked(mq_t *mq, uint8_t *cookie)
{
    socket_t *s = mq->notify_how == 2 /* SIGEV_THREAD */ ? mq->notify_sock : NULL;
    if (s) memcpy(cookie, mq->notify_cookie, NOTIFY_COOKIE_);
    mq->notify_owner = 0;
    mq->notify_sock = NULL;
    return s;
}

/* outside mq_lock: tell a SIGEV_THREAD registration, the last cookie byte
 * saying why (1 woken up, 2 removed), and drop the socket */
static void mq_notify_post(socket_t *s, uint8_t *cookie, uint8_t why)
{
    if (!s) return;
    cookie[NOTIFY_COOKIE_ - 1] = why;
    netlink_post(s, cookie, NOTIFY_COOKIE_);
    sock_put(s);
}

static int mq_file(int fd, vfs_file_t **out)
{
    vfs_file_t *f = fget(task_current()->fds, fd);
    if (!f || !f->inode || f->inode->fops != &mq_fops) { if (f) fput(f); return -EBADF; }
    *out = f;
    return 0;
}

/* the timeout, an absolute CLOCK_REALTIME time, as a monotonic deadline in ns
 * (0: none); checked whether or not it is needed, as Linux */
static int mq_deadline(const mq_ts_t *ts, uint64_t *deadline)
{
    *deadline = 0;
    if (!ts) return 0;
    if (ts->sec < 0 || ts->nsec < 0 || ts->nsec >= 1000000000LL) return -EINVAL;
    int64_t rs, rn, ms, mn;
    real_time(&rs, &rn);
    mono_time(&ms, &mn);
    int64_t left = (ts->sec - rs) * 1000000000LL + (ts->nsec - rn);
    uint64_t now = (uint64_t)ms * 1000000000ULL + (uint64_t)mn;
    *deadline = left > 0 ? now + (uint64_t)left : 1;   /* 1: already past */
    return 0;
}

static int mq_ts_in(const void *uts, int ts32, mq_ts_t *k, const mq_ts_t **out)
{
    *out = NULL;
    if (!uts) return 0;
    if (ts32) {
        int32_t t[2];
        if (copy_from_user(t, uts, sizeof t) != 0) return -EFAULT;
        k->sec = t[0]; k->nsec = t[1];
    } else if (copy_from_user(k, uts, sizeof *k) != 0) {
        return -EFAULT;
    }
    *out = k;
    return 0;
}

/* semtimedop: semop with a relative timeout (a timespec of 64-bit fields on
 * every ABI here: mips o32 has it as semtimedop_time64). It was not wired at
 * all, so glibc's semop, made on it, failed with ENOSYS; the ipc() form took
 * it and dropped the timeout. A bad timeout is EINVAL before anything else. */
static long sys_semtimedop(int semid, const sembuf_t *usops, size_t nsops, const void *uts, int ts32)
{
    mq_ts_t k;
    const mq_ts_t *ts;
    long r = mq_ts_in(uts, ts32, &k, &ts);
    if (r) return r;
    uint64_t deadline = 0;
    if (ts) {
        if (ts->sec < 0 || ts->nsec < 0 || ts->nsec >= 1000000000LL) return -EINVAL;
        int64_t ms, mn;
        mono_time(&ms, &mn);
        deadline = (uint64_t)ms * 1000000000ULL + (uint64_t)mn + (uint64_t)ts->sec * 1000000000ULL + (uint64_t)ts->nsec;
        if (!deadline) deadline = 1;
    }
    return sem_timedop(semid, usops, nsops, deadline);
}

/* sleep on q under mq_lock until woken, the deadline, or a signal:
 * 0, -ETIMEDOUT or -EINTR; mq_lock is held again on return */
static int mq_wait(wait_queue_t *q, uint64_t *f, uint64_t deadline)
{
    int64_t ms, mn;
    mono_time(&ms, &mn);
    uint64_t now = (uint64_t)ms * 1000000000ULL + (uint64_t)mn;
    if (deadline && now >= deadline) return -ETIMEDOUT;
    if (task_has_actionable_signal()) return -EINTR;
    if (deadline) sleep_on_locked_until_ns(q, &mq_lock, *f, deadline);
    else          sleep_on_locked(q, &mq_lock, *f);
    *f = spin_lock_irq(&mq_lock);
    return 0;
}

/* under mq_lock: the message goes in by priority; a notification is due when
 * the queue was empty and nobody waits to receive */
static void mq_insert_locked(mq_t *mq, mq_msg_t *m)
{
    mq_msg_t **pp = &mq->msgs;
    while (*pp && (*pp)->prio >= m->prio) pp = &(*pp)->next;
    m->next = *pp;
    *pp = m;
    mq->curmsgs++;
}

static void mq_fire(mq_t *mq, uint64_t *f)
{
    if (!mq->notify_owner || mq->curmsgs != 1 || mq->rd_waiting) return;
    int how = mq->notify_how, sig = mq->notify_sig;
    pid_t owner = mq->notify_owner;
    uint64_t value = mq->notify_value;
    uint8_t cookie[NOTIFY_COOKIE_];
    socket_t *s = mq_notify_take_locked(mq, cookie);
    spin_unlock_irq(&mq_lock, *f);
    if (how == 0 /* SIGEV_SIGNAL */) {
        process_t *p = proc_get(owner);
        process_t *me = task_current();
        if (p && p->tgid == owner)
            task_signal_info(p, sig, SI_MESGQ_, (pid_t)me->tgid, from_kuid(current_user_ns(), me->uid), value, 0);
        proc_put(p);
    }
    mq_notify_post(s, cookie, 1);
    *f = spin_lock_irq(&mq_lock);
}

static long mq_send_k(int fd, const char *umsg, size_t len, uint32_t prio, const mq_ts_t *ts)
{
    if (prio >= MQ_PRIO_MAX_) return -EINVAL;
    uint64_t deadline;
    long r = mq_deadline(ts, &deadline);
    if (r) return r;
    vfs_file_t *file;
    if ((r = mq_file(fd, &file))) return r;
    mq_t *mq = (mq_t *)file->inode->priv;
    if ((file->flags & 3) == O_RDONLY) { fput(file); return -EBADF; }
    if (len > (size_t)mq->msgsize) { fput(file); return -EMSGSIZE; }
    mq_msg_t *m = kmalloc(sizeof(*m) + (len ? len : 1));
    if (!m) { fput(file); return -ENOMEM; }
    /* the caller's memory: a syscall argument, not a file operation buffer */
    if (len && copy_from_user(m->data, umsg, len) != 0) { kfree(m); fput(file); return -EFAULT; }
    m->len = len;
    m->prio = prio;
    uint64_t f = spin_lock_irq(&mq_lock);
    while (mq->curmsgs >= mq->maxmsg) {
        if (file->flags & O_NONBLOCK) { r = -EAGAIN; break; }
        if ((r = mq_wait(&mq->wr_wait, &f, deadline))) break;
    }
    if (!r) {
        mq_insert_locked(mq, m);
        m = NULL;
        wake_up(&mq->rd_wait);
        mq_fire(mq, &f);
    }
    spin_unlock_irq(&mq_lock, f);
    kfree(m);
    if (!r) poll_notify();
    fput(file);
    return r;
}

static long mq_receive_k(int fd, char *umsg, size_t len, uint32_t *uprio, const mq_ts_t *ts)
{
    uint64_t deadline;
    long r = mq_deadline(ts, &deadline);
    if (r) return r;
    vfs_file_t *file;
    if ((r = mq_file(fd, &file))) return r;
    mq_t *mq = (mq_t *)file->inode->priv;
    if ((file->flags & 3) == O_WRONLY) { fput(file); return -EBADF; }
    if (len < (size_t)mq->msgsize) { fput(file); return -EMSGSIZE; }
    if (!access_ok(umsg, (size_t)mq->msgsize)) { fput(file); return -EFAULT; }   /* before a message is taken; none is longer */
    mq_msg_t *m = NULL;
    uint64_t f = spin_lock_irq(&mq_lock);
    while (!mq->msgs) {
        if (file->flags & O_NONBLOCK) { r = -EAGAIN; break; }
        mq->rd_waiting++;
        r = mq_wait(&mq->rd_wait, &f, deadline);
        mq->rd_waiting--;
        if (r) break;
    }
    if (!r) {
        m = mq->msgs;
        mq->msgs = m->next;
        mq->curmsgs--;
        wake_up(&mq->wr_wait);
    }
    spin_unlock_irq(&mq_lock, f);
    if (m) {
        r = (long)m->len;
        if (copy_to_user(umsg, m->data, m->len) != 0 ||
            (uprio && copy_to_user(uprio, &m->prio, sizeof(*uprio)) != 0))
            r = -EFAULT;
        kfree(m);
        poll_notify();
    }
    fput(file);
    return r;
}

/* read(2) on a queue's descriptor, as Linux's mqueue file: its status line */
static ssize_t mqfd_read(vfs_file_t *file, void *buf, size_t len)
{
    mq_t *mq = (mq_t *)file->inode->priv;
    char line[96];
    kout_t o;
    kout_init(&o, line, sizeof line);
    uint64_t f = spin_lock_irq(&mq_lock);
    int64_t v[4] = { 0, mq->notify_owner ? mq->notify_how : 0,
                     mq->notify_owner && mq->notify_how == 0 ? mq->notify_sig : 0, mq->notify_owner };
    for (mq_msg_t *m = mq->msgs; m; m = m->next) v[0] += (int64_t)m->len;
    spin_unlock_irq(&mq_lock, f);
    static const char *const key[4] = { "QSIZE:", "NOTIFY:", "SIGNO:", "NOTIFY_PID:" };
    static const int width[4] = { 10, 5, 5, 6 };
    for (int i = 0; i < 4; i++) {   /* "%-10ld %-5d %-5d %-6d", as Linux */
        kout_s(&o, key[i]);
        size_t at = o.len;
        kout_i(&o, v[i]);
        while (o.len - at < (size_t)width[i]) kout_c(&o, ' ');
        kout_c(&o, i < 3 ? ' ' : '\n');
    }
    int n = (int)o.len;
    if (file->pos >= n) return 0;
    size_t c = (size_t)(n - file->pos) < len ? (size_t)(n - file->pos) : len;
    if (fop_copy_to(buf, line + file->pos, c) != 0) return -EFAULT;
    file->pos += (off_t)c;
    return (ssize_t)c;
}

static int mqfd_poll(vfs_file_t *file)
{
    mq_t *mq = (mq_t *)file->inode->priv;
    int r = 0;
    uint64_t f = spin_lock_irq(&mq_lock);
    if (mq->curmsgs > 0)          r |= POLLIN;
    if (mq->curmsgs < mq->maxmsg) r |= POLLOUT;
    spin_unlock_irq(&mq_lock, f);
    return r;
}

/* the last close of a description: the owner's registration goes with it */
static int mqfd_close(vfs_file_t *file)
{
    mq_t *mq = (mq_t *)file->inode->priv;
    uint8_t cookie[NOTIFY_COOKIE_];
    socket_t *s = NULL;
    uint64_t f = spin_lock_irq(&mq_lock);
    if (mq->notify_owner && mq->notify_owner == task_current()->tgid)
        s = mq_notify_take_locked(mq, cookie);
    spin_unlock_irq(&mq_lock, f);
    mq_notify_post(s, cookie, 2);
    return 0;
}

static vfs_fops_t mq_fops = {
    .read  = mqfd_read,
    .poll  = mqfd_poll,
    .close = mqfd_close,
};

static void mq_drop_ref(mq_t *mq)
{
    mq_msg_t *freeq = NULL;
    uint64_t f = spin_lock_irq(&mq_lock);
    mq->refs--;
    mq_release_locked(mq, &freeq);
    spin_unlock_irq(&mq_lock, f);
    mq_free_list(freeq);
}

/* The inode mq_open made holds the queue, not the file: another file may be on it
 * (/proc/self/fd/N opened again, or as a place with O_PATH), which must not come
 * out at whatever queue has the slot by then. */
static void mqfd_release(vfs_inode_t *in) { mq_drop_ref(in->priv); }
static vfs_iops_t mqfd_iops = { .release = mqfd_release };

/* mq_open's attr, as Linux: both sizes positive, within msg_max/msgsize_max
 * unless CAP_SYS_RESOURCE, and the hard limits always. 0 or -EINVAL. */
static int mq_attr_ok(const mq_attr_t *a)
{
    if (a->mq_maxmsg <= 0 || a->mq_msgsize <= 0) return -EINVAL;
    int cap = capable_task(task_current(), CAP_SYS_RESOURCE);
    if (a->mq_maxmsg > (cap ? MQ_HARD_MSG : mq_msg_max)) return -EINVAL;
    if (a->mq_msgsize > (cap ? MQ_HARD_SIZE : mq_msgsize_max)) return -EINVAL;
    return 0;
}

/* a name as the kernel sees it (the C library took the leading '/'):
 * 0, -ENAMETOOLONG, -EACCES for an empty one or with a '/' in it */
static int mq_name_in(const char *uname, char *kname)
{
    char tmp[257];
    long n = strncpy_from_user(tmp, uname, sizeof tmp);
    if (n < 0) return -EFAULT;
    if (n >= 256) return -ENAMETOOLONG;
    /* as Linux measured (6.8): an empty name is ENOENT (only glibc says
     * EINVAL, before the call); a '/' anywhere, "." and ".." are EACCES (the
     * mqueue root's own entries; Ranix made queues by those two names) */
    if (!n) return -ENOENT;
    for (long i = 0; i < n; i++) if (tmp[i] == '/') return -EACCES;
    if (!strcmp(tmp, ".") || !strcmp(tmp, "..")) return -EACCES;
    memcpy(kname, tmp, (size_t)n + 1);
    return 0;
}

static mq_t *mq_lookup_locked(ipc_namespace_t *ns, const char *name)
{
    for (int i = 0; i < MQ_MAX; i++)
        if (mq_table[i].valid && mq_table[i].ipc_ns == ns && strcmp(mq_table[i].name, name) == 0)
            return &mq_table[i];
    return NULL;
}

/* a queue this open made and could not hand out goes again, as on Linux, where
 * the descriptor comes first: a queue left behind by an EMFILE open made the
 * next user's open of that name EACCES (LTP mq_open01 NO_SPACE) */
static void mq_open_undo(mq_t *mq, int created)
{
    if (created) {
        uint64_t f = spin_lock_irq(&mq_lock);
        mq->valid = 0;
        spin_unlock_irq(&mq_lock, f);
    }
    mq_drop_ref(mq);
}

static long mq_open_fd(mq_t *mq, int oflag, int created)
{
    vfs_inode_t *in = kmalloc(sizeof(*in));
    vfs_file_t *vf = in ? kmalloc(sizeof(*vf)) : NULL;
    if (!vf) { kfree(in); mq_open_undo(mq, created); return -ENOMEM; }
    memset(in, 0, sizeof(*in));
    in->fops = &mq_fops;
    in->iops = &mqfd_iops;
    in->priv = mq;          /* a slot of mq_table, no block of its own */
    in->priv_static = 1;
    in->refcount = 1;
    in->mode = S_IFREG | (mode_t)mq->mode;
    in->uid = mq->uid;      /* who may open /proc/self/fd/N of it, and what fstat says */
    in->gid = mq->gid;
    memset(vf, 0, sizeof(*vf));
    vf->flags = oflag & (O_NONBLOCK | 3);
    int fd = fd_alloc_own(vf, in, oflag & O_CLOEXEC);
    if (fd < 0) { kfree(vf); kfree(in); mq_open_undo(mq, created); }
    return fd;
}

/* What a queue costs its creator's RLIMIT_MSGQUEUE, as Linux mqueue_get_inode:
 * its messages' bytes, plus a message header and a priority tree node per
 * message (48 bytes each on 64-bit, 24 on 32-bit: six longs), the nodes no more
 * than MQ_PRIO_MAX. The default limit, 819200, holds 9 queues of 10 x 8192. */
static uint64_t mq_cost(long maxmsg, long msgsize)
{
    uint64_t per = 6 * sizeof(long);
    uint64_t nodes = (uint64_t)maxmsg < 32768 ? (uint64_t)maxmsg : 32768;   /* MQ_PRIO_MAX */
    return (uint64_t)maxmsg * per + nodes * per + (uint64_t)maxmsg * (uint64_t)msgsize;
}

/* the bytes the user's living queues hold (unlinked ones count until the last close, as Linux) */
static uint64_t mq_charged_locked(uid_t uid)
{
    uint64_t t = 0;
    for (int i = 0; i < MQ_MAX; i++) if (mq_table[i].used && mq_table[i].charge_uid == uid) t += mq_table[i].charge_bytes;
    return t;
}

static long sys_mq_open(const char *uname, int oflag, mode_t mode, mq_attr_t *uattr)
{
    char kname[256];
    int r = mq_name_in(uname, kname);
    if (r) return r;
    mq_attr_t a = { 0, mq_msg_default < mq_msg_max ? mq_msg_default : mq_msg_max,
                    mq_msgsize_default < mq_msgsize_max ? mq_msgsize_default : mq_msgsize_max, 0 };
    if ((oflag & O_CREAT) && uattr) {
        if (copy_from_user(&a, uattr, sizeof a) != 0) return -EFAULT;
        if ((r = mq_attr_ok(&a))) return r;
    }
    ipc_namespace_t *cur = current_ipc();
    int created = 0;
    uint64_t lim, lmax;
    rlimit_get(task_current(), RLIMIT_MSGQUEUE, &lim, &lmax);
    uint64_t cost = mq_cost(a.mq_maxmsg, a.mq_msgsize);
    uid_t ruid = task_current()->uid;
    uint64_t f = spin_lock_irq(&mq_lock);
    mq_t *mq = mq_lookup_locked(cur, kname);
    if (mq) {
        int acc = oflag & 3;
        if ((oflag & O_CREAT) && (oflag & O_EXCL)) r = -EEXIST;
        else if (acc == 3) r = -EINVAL;
        else if (!ipc_may(mq->uid, mq->gid, mq->mode, acc == O_RDONLY ? 4 : acc == O_WRONLY ? 2 : 6)) r = -EACCES;
    } else if (!(oflag & O_CREAT)) {
        r = -ENOENT;
    } else {
        /* queues_max counts the namespace's queues, CAP_SYS_RESOURCE aside */
        int n = 0;
        for (int i = 0; i < MQ_MAX; i++) if (mq_table[i].used && mq_table[i].ipc_ns == cur) n++;
        for (int i = 0; i < MQ_MAX && !mq; i++)
            if (!mq_table[i].used) mq = &mq_table[i];
        if (!mq || (n >= mq_queues_max && !capable_task(task_current(), CAP_SYS_RESOURCE))) { mq = NULL; r = -ENOSPC; }
        /* then the user's bytes, root's too, as Linux (EMFILE) */
        else if (lim != RLIM_INFINITY && mq_charged_locked(ruid) + cost > lim) { mq = NULL; r = -EMFILE; }
        else {
            memset(mq, 0, sizeof(*mq));
            wait_queue_init(&mq->rd_wait);
            wait_queue_init(&mq->wr_wait);
            strcpy(mq->name, kname);
            mq->valid = mq->used = 1;
            mq->ipc_ns = cur;
            mq->uid = task_current()->euid;
            mq->gid = task_current()->egid;
            mq->mode = (int)(mode & 0777 & ~fs_umask_of(task_current()));
            mq->maxmsg = a.mq_maxmsg;
            mq->msgsize = a.mq_msgsize;
            mq->charge_uid = ruid;
            mq->charge_bytes = cost;
            created = 1;
        }
    }
    if (!r) mq->refs++;
    spin_unlock_irq(&mq_lock, f);
    return r ? r : mq_open_fd(mq, oflag, created);
}

static long sys_mq_unlink(const char *uname)
{
    char kname[256];
    int r = mq_name_in(uname, kname);
    if (r) return r;
    mq_msg_t *freeq = NULL;
    uint64_t f = spin_lock_irq(&mq_lock);
    mq_t *mq = mq_lookup_locked(current_ipc(), kname);
    if (!mq) r = -ENOENT;
    else if (!ipc_owner(mq->uid, mq->uid)) r = -EACCES;
    else {
        mq->valid = 0;               /* the name is gone now; the queue, at the last close */
        mq_release_locked(mq, &freeq);
    }
    spin_unlock_irq(&mq_lock, f);
    mq_free_list(freeq);
    return r;
}

static long sys_mq_timedsend(int mqdes, const char *umsg, size_t len, uint32_t prio, const void *uts)
{
    mq_ts_t k; const mq_ts_t *ts;
    long r = mq_ts_in(uts, 0, &k, &ts);
    return r ? r : mq_send_k(mqdes, umsg, len, prio, ts);
}

static long sys_mq_timedreceive(int mqdes, char *umsg, size_t len, uint32_t *uprio, const void *uts)
{
    mq_ts_t k; const mq_ts_t *ts;
    long r = mq_ts_in(uts, 0, &k, &ts);
    return r ? r : mq_receive_k(mqdes, umsg, len, uprio, ts);
}

/* 32-bit time forms (mips o32 4273/4274) */
static __attribute__((unused)) long sys_mq_timedsend32(int mqdes, const char *umsg, size_t len, uint32_t prio, const void *uts)
{
    mq_ts_t k; const mq_ts_t *ts;
    long r = mq_ts_in(uts, 1, &k, &ts);
    return r ? r : mq_send_k(mqdes, umsg, len, prio, ts);
}

static __attribute__((unused)) long sys_mq_timedreceive32(int mqdes, char *umsg, size_t len, uint32_t *uprio, const void *uts)
{
    mq_ts_t k; const mq_ts_t *ts;
    long r = mq_ts_in(uts, 1, &k, &ts);
    return r ? r : mq_receive_k(mqdes, umsg, len, uprio, ts);
}

/* mq_notify, as Linux: the sigevent is checked first (EINVAL), then the
 * descriptor (EBADF); one registration per queue (EBUSY); NULL takes the
 * caller's own off. SIGEV_THREAD names a netlink socket in sigev_signo and
 * a 32-byte cookie at sigev_value. */
static long sys_mq_notify(int mqdes, const void *usev)
{
    struct { union { int i; void *p; } value; int sig, notify, tid; } ev;
    uint8_t cookie[NOTIFY_COOKIE_] = { 0 };
    socket_t *ns = NULL;
    if (usev) {
        if (copy_from_user(&ev, usev, sizeof ev) != 0) return -EFAULT;
        if (ev.notify != 0 && ev.notify != 1 && ev.notify != 2) return -EINVAL;   /* SIGNAL, NONE, THREAD */
        if (ev.notify == 0 && (ev.sig < 0 || ev.sig > NSIG)) return -EINVAL;
        if (ev.notify == 2) {
            if (copy_from_user(cookie, ev.value.p, NOTIFY_COOKIE_) != 0) return -EFAULT;
            FDGET(nf, ev.sig);
            ns = file_sock(nf.file);
            if (!ns || ns->domain != AF_NETLINK) return -EBADF;
            sock_hold(ns);
        }
    }
    vfs_file_t *file;
    long r = mq_file(mqdes, &file);
    if (r) { if (ns) sock_put(ns); return r; }
    mq_t *mq = (mq_t *)file->inode->priv;
    process_t *me = task_current();
    uint8_t old[NOTIFY_COOKIE_];
    socket_t *gone = NULL;
    uint64_t f = spin_lock_irq(&mq_lock);
    if (!usev) {
        if (mq->notify_owner == me->tgid) gone = mq_notify_take_locked(mq, old);
    } else if (mq->notify_owner) {
        r = -EBUSY;
    } else {
        mq->notify_owner = me->tgid;
        mq->notify_how = ev.notify;
        mq->notify_sig = ev.sig;
        mq->notify_value = (uint64_t)(uintptr_t)ev.value.p;
        mq->notify_sock = ns;
        memcpy(mq->notify_cookie, cookie, NOTIFY_COOKIE_);
        ns = NULL;
    }
    spin_unlock_irq(&mq_lock, f);
    if (ns) sock_put(ns);
    mq_notify_post(gone, old, 2);
    fput(file);
    return r;
}

static long sys_mq_getsetattr(int mqdes, const mq_attr_t *newattr, mq_attr_t *oldattr)
{
    mq_attr_t na;
    if (newattr && copy_from_user(&na, newattr, sizeof(na)) != 0) return -EFAULT;
    vfs_file_t *f;
    long r = mq_file(mqdes, &f);
    if (r) return r;
    mq_t *mq = (mq_t *)f->inode->priv;
    uint64_t lf = spin_lock_irq(&mq_lock);
    mq_attr_t a = { .mq_flags = f->flags & O_NONBLOCK, .mq_maxmsg = mq->maxmsg,
                    .mq_msgsize = mq->msgsize, .mq_curmsgs = mq->curmsgs };
    spin_unlock_irq(&mq_lock, lf);
    if (newattr) {
        if (na.mq_flags & O_NONBLOCK) f->flags |= O_NONBLOCK;
        else                          f->flags &= ~O_NONBLOCK;
    }
    if (oldattr && copy_to_user(oldattr, &a, sizeof(a)) != 0) r = -EFAULT;
    fput(f);
    return r;
}

/* an IPC namespace's end: its queues lose their names */
static void mq_ns_drop(ipc_namespace_t *ns)
{
    mq_msg_t *freeq = NULL;
    uint64_t f = spin_lock_irq(&mq_lock);
    for (int i = 0; i < MQ_MAX; i++)
        if (mq_table[i].used && mq_table[i].ipc_ns == ns) {
            mq_table[i].valid = 0;
            mq_release_locked(&mq_table[i], &freeq);
        }
    spin_unlock_irq(&mq_lock, f);
    mq_free_list(freeq);
}

/* ── IPC namespace lifecycle ──────────────────────────────────
 * A new IPC namespace starts empty; its objects live in the shared tables
 * tagged by owner, and are reclaimed when the namespace's last reference
 * drops. */

ipc_namespace_t init_ipc_ns = { .refcount = 1, .inum = 0xEFFFFFFFUL };   /* PROC_IPC_INIT_INO */
static spinlock_t ipc_ns_lock = SPINLOCK_INIT;

ipc_namespace_t *current_ipc(void)
{
    process_t *p = task_current();
    return (p && p->ipc_ns) ? p->ipc_ns : &init_ipc_ns;
}

ipc_namespace_t *ipc_ns_get(ipc_namespace_t *ns)
{
    if (!ns) ns = &init_ipc_ns;
    if (ns != &init_ipc_ns) {
        uint64_t f = spin_lock_irq(&ipc_ns_lock);
        ns->refcount++;
        spin_unlock_irq(&ipc_ns_lock, f);
    }
    return ns;
}

ipc_namespace_t *ipc_ns_clone(ipc_namespace_t *old)
{
    (void)old;
    ipc_namespace_t *ns = kmalloc(sizeof(*ns));
    if (!ns) return NULL;
    ns->refcount = 1;
    ns->inum     = ns_inum_alloc();
    return ns;
}

static void ipc_ns_destroy(ipc_namespace_t *ns)
{
    /* one at a time, each file released past the lock (the table may be large) */
    uint64_t f;
    for (;;) {
        vfs_file_t *gone = NULL;
        f = spin_lock_irq(&shm_lock);
        for (int i = 0; i < shm_cap && !gone; i++) {
            if (shm_segs[i].valid && shm_segs[i].ipc_ns == ns) {
                gone = shm_segs[i].file;
                gone->inode->sysv_shm = 2;   /* removed, attached or not */
                shm_segs[i].file  = NULL;
                shm_segs[i].valid = 0;
            }
        }
        spin_unlock_irq(&shm_lock, f);
        if (!gone) break;
        fput(gone);
    }

    f = spin_lock_irq(&sem_lock);
    for (int i = 0; i < SEM_MAX; i++)
        if (sem_arrs[i].valid && sem_arrs[i].ipc_ns == ns) sem_remove(&sem_arrs[i]);
    spin_unlock_irq(&sem_lock, f);

    mq_ns_drop(ns);

    /* each queue as IPC_RMID takes it: its sleepers leave, the last frees it */
    for (;;) {
        msgq_t *q = NULL;
        f = spin_lock_irq(&msgq_lock);
        for (int i = 0; i < msg_cap && !q; i++)
            if (msg_tab[i] && msg_tab[i]->ipc_ns == ns) { q = msg_tab[i]; msg_tab[i] = NULL; q->removed = 1; }
        int held = q ? q->refs : 0;
        if (q) { msg_receivers_end(q, -EIDRM); wake_up(&q->snd_wait); }
        spin_unlock_irq(&msgq_lock, f);
        if (!q) break;
        if (!held) msgq_free(q);
    }

    kfree(ns);
}

void ipc_ns_put(ipc_namespace_t *ns)
{
    if (!ns || ns == &init_ipc_ns) return;
    uint64_t f = spin_lock_irq(&ipc_ns_lock);
    int last = (--ns->refcount == 0);
    spin_unlock_irq(&ipc_ns_lock, f);
    if (last) ipc_ns_destroy(ns);
}

/* ipc(2), the one call SysV IPC goes through on ABIs that never had the
 * separate ones (mips o32 as musl uses it; i386 and arm32 have it too):
 * call's low half picks semop..shmctl, its high half a version. Linux's
 * ksys_ipc. */
#define IPC_SEMOP       1
#define IPC_SEMGET      2
#define IPC_SEMCTL      3
#define IPC_SEMTIMEDOP  4
#define IPC_MSGSND     11
#define IPC_MSGRCV     12
#define IPC_MSGGET     13
#define IPC_MSGCTL     14
#define IPC_SHMAT      21
#define IPC_SHMDT      22
#define IPC_SHMGET     23
#define IPC_SHMCTL     24

static __attribute__((unused)) long sys_ipc(unsigned int call, long first, unsigned long second,
                    unsigned long third, void *ptr, long fifth)
{
    unsigned version = call >> 16;
    switch (call & 0xffff) {
    case IPC_SEMOP:      return sys_semop((int)first, (const sembuf_t *)ptr, (size_t)second);
    /* the old ABI's timespec: 32-bit fields */
    case IPC_SEMTIMEDOP: return sys_semtimedop((int)first, (const sembuf_t *)ptr, (size_t)second, (const void *)fifth, 1);
    case IPC_SEMGET:     return sys_semget((key_t)first, (int)second, (int)third);
    case IPC_SEMCTL: {   /* the union semun arrives by address */
        unsigned long arg = 0;
        if (ptr && copy_from_user(&arg, ptr, sizeof(arg)) != 0) return -EFAULT;
        return sys_semctl((int)first, (int)second, (int)third, (uint64_t)arg);
    }
    case IPC_MSGSND:     return sys_msgsnd((int)first, ptr, (size_t)second, (int)third);
    case IPC_MSGRCV:
        if (version == 0) {   /* the old form: { msgp, msgtyp } at ptr */
            struct { void *msgp; long msgtyp; } k;
            if (!ptr || copy_from_user(&k, ptr, sizeof(k)) != 0) return -EFAULT;
            return sys_msgrcv((int)first, k.msgp, (size_t)second, k.msgtyp, (int)third);
        }
        return sys_msgrcv((int)first, ptr, (size_t)second, fifth, (int)third);
    case IPC_MSGGET:     return sys_msgget((key_t)first, (int)second);
    case IPC_MSGCTL:     return sys_msgctl((int)first, (int)second, ptr);
    case IPC_SHMAT: {    /* the address comes back through third */
        if (version == 1) return -EINVAL;   /* iBCS2's form */
        long r = sys_shmat((int)first, ptr, (int)second);
        if (r < 0 && r > -4096) return r;
        unsigned long at = (unsigned long)r;
        return copy_to_user((void *)third, &at, sizeof(at)) ? -EFAULT : 0;
    }
    case IPC_SHMDT:      return sys_shmdt(ptr);
    case IPC_SHMGET:     return sys_shmget((key_t)first, (size_t)second, (int)third);
    case IPC_SHMCTL:     return sys_shmctl((int)first, (int)second, ptr);
    default:             return -ENOSYS;
    }
}


/* ── mqueue: the file system the queues are named in, as Linux's ────────────
 * Mounted at /dev/mqueue (systemd does it at boot and checks the mount took).
 * Its root lists the caller's IPC namespace's named queues; reading one gives
 * Linux's line "QSIZE:%-10lu NOTIFY:%-5d SIGNO:%-5d NOTIFY_PID:%-6d", and
 * removing one is mq_unlink. "mqueue" mounts used to succeed with nothing
 * mounted, and systemd failed dev-mqueue.mount on the missing table entry. */
static vfs_iops_t mqfs_dir_iops;
static vfs_fops_t mqfs_dir_fops = { 0 };
static vfs_fops_t mqfs_file_fops;
static uint64_t   mqfs_ino_next = 0x7a000;

static int mqfs_pad(char *o, const char *key, long v, int width)
{
    int n = 0;
    while (*key) o[n++] = *key++;
    char t[24]; int k = 0, neg = v < 0;
    unsigned long u = neg ? (unsigned long)-v : (unsigned long)v;
    do { t[k++] = (char)('0' + u % 10); u /= 10; } while (u);
    int len = k + neg;
    if (neg) o[n++] = '-';
    while (k) o[n++] = t[--k];
    while (len++ < width) o[n++] = ' ';
    return n;
}

static vfs_inode_t *mqfs_inode(int dir, mq_t *mq)
{
    vfs_inode_t *in = kmalloc(sizeof(*in));
    if (!in) return NULL;
    memset(in, 0, sizeof(*in));
    in->ino      = __atomic_add_fetch(&mqfs_ino_next, 1, __ATOMIC_RELAXED);
    in->refcount = 1;
    if (dir) {
        in->mode = S_IFDIR | 01777;
        in->nlink = 2;
        in->iops = &mqfs_dir_iops;
        in->fops = &mqfs_dir_fops;
        in->no_cache = 1;   /* the queues come and go with mq_open and mq_unlink */
    } else {
        in->mode = S_IFREG | (mode_t)(mq->mode & 0777);
        in->nlink = 1;
        in->uid = mq->uid;
        in->gid = mq->gid;
        in->size = 80;
        in->fops = &mqfs_file_fops;
        in->priv = mq;          /* a slot of mq_table: the inode borrows it */
        in->priv_static = 1;
    }
    return in;
}

static vfs_inode_t *mqfs_lookup(vfs_inode_t *dir, const char *name)
{
    (void)dir;
    uint64_t f = spin_lock_irq(&mq_lock);
    mq_t *mq = mq_lookup_locked(current_ipc(), name);
    spin_unlock_irq(&mq_lock, f);
    return mq ? mqfs_inode(0, mq) : NULL;
}

static int mqfs_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
    (void)dir;
    ipc_namespace_t *ns = current_ipc();
    uint64_t f = spin_lock_irq(&mq_lock);
    for (uint32_t i = idx; i < MQ_MAX; i++) {
        mq_t *q = &mq_table[i];
        if (!q->valid || q->ipc_ns != ns) continue;
        size_t l = strlen(q->name);
        memcpy(out->name, q->name, l + 1);
        out->ino = 0x7a000 + i;
        out->mode = S_IFREG | (mode_t)(q->mode & 0777);
        out->next_off = i + 1;
        spin_unlock_irq(&mq_lock, f);
        return 0;
    }
    spin_unlock_irq(&mq_lock, f);
    return -1;
}

static int mqfs_unlink(vfs_inode_t *dir, const char *name)
{
    (void)dir;
    mq_msg_t *freeq = NULL;
    int r = 0;
    uint64_t f = spin_lock_irq(&mq_lock);
    mq_t *mq = mq_lookup_locked(current_ipc(), name);
    if (!mq) r = -ENOENT;
    else if (!ipc_owner(mq->uid, mq->uid)) r = -EACCES;
    else { mq->valid = 0; mq_release_locked(mq, &freeq); }
    spin_unlock_irq(&mq_lock, f);
    mq_free_list(freeq);
    return r;
}

static ssize_t mqfs_file_read(vfs_file_t *fl, void *buf, size_t len)
{
    mq_t *mq = fl->inode ? fl->inode->priv : NULL;
    if (!mq) return -EIO;
    char tmp[96];
    uint64_t f = spin_lock_irq(&mq_lock);
    if (!mq->valid) { spin_unlock_irq(&mq_lock, f); return -ENOENT; }   /* unlinked since the lookup */
    long qsize = 0;
    for (mq_msg_t *m = mq->msgs; m; m = m->next) qsize += (long)m->len;
    int how = mq->notify_owner ? mq->notify_how : 0;
    int sig = mq->notify_owner && mq->notify_how == 0 ? mq->notify_sig : 0;
    long owner = mq->notify_owner;
    spin_unlock_irq(&mq_lock, f);
    int n = mqfs_pad(tmp, "QSIZE:", qsize, 10);
    tmp[n++] = ' '; n += mqfs_pad(tmp + n, "NOTIFY:", how, 5);
    tmp[n++] = ' '; n += mqfs_pad(tmp + n, "SIGNO:", sig, 5);
    tmp[n++] = ' '; n += mqfs_pad(tmp + n, "NOTIFY_PID:", owner, 6);
    tmp[n++] = '\n';
    if (fl->pos >= (off_t)n) return 0;
    size_t avail = (size_t)n - (size_t)fl->pos;
    if (len > avail) len = avail;
    if (fop_copy_to(buf, tmp + fl->pos, len) != 0) return -EFAULT;
    fl->pos += (off_t)len;
    return (ssize_t)len;
}

static vfs_iops_t mqfs_dir_iops  = { .lookup = mqfs_lookup, .readdir = mqfs_readdir, .unlink = mqfs_unlink };
static vfs_fops_t mqfs_file_fops = { .read = mqfs_file_read };

static int mqfs_mount(vfs_mount_t *mnt, void *data)
{
    (void)data;
    vfs_inode_t *root = mqfs_inode(1, NULL);
    if (!root) return -1;
    vfs_dentry_t *rd = vfs_dentry_create(NULL, "/", root);
    if (!rd) { kfree(root); return -1; }
    mnt->root = rd;
    return vfs_simple_sb(mnt, NULL);
}

void mqueue_fs_register(void)
{
    vfs_register_fs("mqueue", mqfs_mount);
}
