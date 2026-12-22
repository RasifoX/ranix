/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * ELF core dump. On a core-generating fatal signal the crashing process's
 * register state and memory are written to an ET_CORE file (core_pattern,
 * default "core" in the cwd) before task_exit. The layout is standard enough
 * for a host gdb to open: a PT_NOTE (NT_PRSTATUS registers + NT_PRPSINFO name)
 * followed by one PT_LOAD per VMA. Unmapped pages within a VMA are written as
 * zeros so file offsets stay consistent; the total is capped to bound runaway
 * dumps of huge mappings.
 */
#include <kernel/proc.h>
#include <kernel/vfs.h>
#include <kernel/fscred.h>
#include <kernel/rlimit.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/swap.h>
#include <kernel/mm/vm.h>
#include <kernel/mm/vmalloc.h>
#include <kernel/lib/string.h>
#include <kernel/hal.h>
#include <asm/context.h>
#include <kernel/sleep.h>
#include <kernel/nsproxy.h>

char core_pattern[128] = "core";
int  core_uses_pid = 0;   /* kernel.core_uses_pid: Linux's default */
int  suid_dumpable;   /* fs.suid_dumpable: 0 (Linux's default) */

#define ET_CORE     4
#define PT_LOAD     1
#define PT_NOTE     4
#define NT_PRSTATUS 1
#define NT_PRPSINFO 3
#define PF_X 1
#define PF_W 2
#define PF_R 4

#define CORE_EM      ARCH_ELF_MACHINE
#define ELF_NGREG    ARCH_CORE_NGREG

#define CORE_MAX_BYTES (8u * 1024 * 1024)

/* The core is an ELF of the process's own class and byte order: a 32-bit ABI
 * (mips o32) gets ELFCLASS32 with its longs, its order (big-endian there).
 * Written as ELF64 LSB, gdb could not read a modem's core at all.
 * elf_prstatus and elf_prpsinfo in the ABI's longs (L): pr_cursig at 12, pr_pid
 * after si_* (12), cursig (4) and two sigsets (2L); pr_reg after the four ids
 * and four timevals (8L); then pr_fpvalid. prpsinfo: pr_flag at L, the ids,
 * pr_fname, pr_psargs[80]. L 8: 112/336/136, as before; L 4: 72/256/128. */
#define CORE_L           __SIZEOF_POINTER__
#define PRSTATUS_PID_OFF (16 + 2 * CORE_L)
#define PRSTATUS_REG_OFF (32 + 10 * CORE_L)
#define PRSTATUS_SIZE    ((PRSTATUS_REG_OFF + ELF_NGREG * CORE_L + 4 + CORE_L - 1) / CORE_L * CORE_L)
#define PRPSINFO_PID_OFF (2 * CORE_L + 8)
#define PRPSINFO_FNAME_OFF (2 * CORE_L + 24)
#define PRPSINFO_SIZE    (2 * CORE_L + 120)
#ifndef ARCH_CORE_EFLAGS
#define ARCH_CORE_EFLAGS 0
#endif

#if CORE_L == 4
#define CORE_CLASS 1   /* ELFCLASS32 */
typedef uint32_t core_addr_t;
typedef struct {
	unsigned char e_ident[16];
	uint16_t e_type, e_machine;
	uint32_t e_version, e_entry, e_phoff, e_shoff, e_flags;
	uint16_t e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx;
} Elf_Ehdr;
typedef struct {
	uint32_t p_type, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_flags, p_align;
} Elf_Phdr;
_Static_assert(sizeof(Elf_Ehdr) == 52 && sizeof(Elf_Phdr) == 32, "ELF32 headers");
#else
#define CORE_CLASS 2   /* ELFCLASS64 */
typedef uint64_t core_addr_t;
typedef struct {
	unsigned char e_ident[16];
	uint16_t e_type, e_machine;
	uint32_t e_version;
	uint64_t e_entry, e_phoff, e_shoff;
	uint32_t e_flags;
	uint16_t e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx;
} Elf_Ehdr;
typedef struct {
	uint32_t p_type, p_flags;
	uint64_t p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align;
} Elf_Phdr;
_Static_assert(sizeof(Elf_Ehdr) == 64 && sizeof(Elf_Phdr) == 56, "ELF64 headers");
#endif

static int core_signal(int sig)
{
	switch (sig) {
	case SIGQUIT:
	case SIGILL:
	case SIGTRAP:
	case SIGABRT:
	case SIGBUS:
	case SIGFPE:
	case SIGSEGV:
	case SIGXCPU:
	case SIGXFSZ:
	case SIGSYS:
		return 1;
	default:
		return 0;
	}
}

/* pr_reg in the ABI's longs: arch_core_regs fills 64-bit slots */
static void fill_pr_reg(uint8_t *out, arch_context_t *c)
{
	uint64_t r[ELF_NGREG];
	memset(r, 0, sizeof r);
	arch_core_regs(r, c);
	for (int i = 0; i < ELF_NGREG; i++) {
		core_addr_t v = (core_addr_t)r[i];
		memcpy(out + i * CORE_L, &v, CORE_L);
	}
}

/* write exactly len bytes from kbuf to fd; returns 0 on success */
static int core_write(int fd, const void *kbuf, size_t len)
{
	const uint8_t *p = kbuf;
	while (len) {
		ssize_t w = vfs_kwrite_fd(fd, p, len);
		if (w <= 0) return -1;
		p += w; len -= (size_t)w;
	}
	return 0;
}

static size_t core_put_num(char *out, size_t n, size_t size, uint64_t v)
{
	char r[24]; int k = 0;
	do { r[k++] = (char)('0' + v % 10); v /= 10; } while (v);
	while (k && n + 1 < size) out[n++] = r[--k];
	return n;
}

static size_t core_put_str(char *out, size_t n, size_t size, const char *s, int bang)
{
	for (; *s && n + 1 < size; s++) out[n++] = (bang && *s == '/') ? '!' : *s;
	return n;
}

/* core_pattern's specifiers, as Linux format_corename: %p %P the process id in
 * its own and the initial namespace, %i %I the thread's, %u %g the ids, %s the
 * signal, %t the time, %h the host, %e the name, %E the executable's path with
 * / as !, %c the core size limit, %d the dumpable mode, %% a %. Unknown ones
 * are dropped. A pattern without %p ends in .PID when core_uses_pid is set.
 * Ranix wrote the pattern as it stood ("dump-%p"; LTP madvise08). */
static int core_expand(process_t *proc, int sig, char *out, size_t size)
{
	size_t n = 0;
	int had_pid = 0;
	process_t *lead = proc->tgid && proc->tgid != proc->pid ? proc_get(proc->tgid) : NULL;
	process_t *g = lead ? lead : proc;
	for (const char *s = core_pattern; *s && n + 1 < size; s++) {
		if (*s != '%') { out[n++] = *s; continue; }
		switch (*++s) {
		case '\0': s--; break;
		case '%': out[n++] = '%'; break;
		case 'p': had_pid = 1; n = core_put_num(out, n, size, (uint64_t)task_vpid(g)); break;
		case 'P': had_pid = 1; n = core_put_num(out, n, size, (uint64_t)g->pid); break;
		case 'i': n = core_put_num(out, n, size, (uint64_t)task_vpid(proc)); break;
		case 'I': n = core_put_num(out, n, size, (uint64_t)proc->pid); break;
		case 'u': n = core_put_num(out, n, size, (uint64_t)proc->uid); break;
		case 'g': n = core_put_num(out, n, size, (uint64_t)proc->gid); break;
		case 's': n = core_put_num(out, n, size, (uint64_t)sig); break;
		case 'd': n = core_put_num(out, n, size, (uint64_t)task_dumpable(proc)); break;
		case 't': { int64_t sec, ns; clock_real_now(&sec, &ns); n = core_put_num(out, n, size, (uint64_t)(sec > 0 ? sec : 0)); break; }
		case 'h': n = core_put_str(out, n, size, proc->uts_ns ? proc->uts_ns->nodename : "ranix", 1); break;
		case 'e': n = core_put_str(out, n, size, proc->name, 1); break;
		case 'E': n = core_put_str(out, n, size, proc->exe_path, 1); break;
		case 'c': {
			uint64_t c = proc->rlim_set ? proc->rlim_cur[RLIMIT_CORE] : RLIM_INFINITY;
			n = c == RLIM_INFINITY ? core_put_num(out, n, size, (uint64_t)-1) : core_put_num(out, n, size, c);
			break;
		}
		default: break;   /* unknown: dropped, as Linux */
		}
	}
	if (!had_pid && core_uses_pid && n + 1 < size) { out[n++] = '.'; n = core_put_num(out, n, size, (uint64_t)task_vpid(g)); }
	out[n] = '\0';
	if (lead) proc_put(lead);
	return n + 1 < size;
}

/* 1 if a core file was written: the wait status then carries WCOREDUMP */
/* Where the core goes: core_pattern expanded, under the task's cwd when it is
 * relative. 0 if it does not fit. */
static int core_path(process_t *proc, int sig, char *path, size_t size)
{
	char name[256];
	if (!core_expand(proc, sig, name, sizeof name)) return 0;
	if (name[0] == '/') {
		size_t n = strlen(name);
		if (n >= size) return 0;
		memcpy(path, name, n + 1);
		return 1;
	}
	fs_path_t *held = fs_cwd_get(proc->fs);
	const char *cwd = held->s;
	size_t n = 0;
	for (const char *s = cwd; *s && n + 1 < size; s++) path[n++] = *s;
	fs_path_put(held);
	if (n == 0 || path[n - 1] != '/') path[n++] = '/';
	for (const char *s = name; *s && n + 1 < size; s++) path[n++] = *s;
	path[n] = '\0';
	return 1;
}

/* A core file of the dying task's own, as Linux's do_coredump opens it: the
 * old name is removed first (as the task's fsuid, so a sticky directory keeps
 * another user's file), then a new file is made with O_EXCL and O_NOFOLLOW,
 * so a symlink or a file someone else left under the name is never written
 * through. What was opened must be a regular file of the task's fsuid with
 * one link and mode 0600; anything else gets no core. */
static int core_open_own(const char *path)
{
	process_t *me = task_current();
	vfs_unlink(path);   /* a missing name is fine; any other refusal makes O_EXCL fail */
	int fd = vfs_open(path, O_CREAT | O_WRONLY | O_EXCL | O_NOFOLLOW, 0600);
	if (fd < 0) return fd;
	vfs_file_t *f = fget(me->fds, fd);
	vfs_stat_t vs;
	int ok = f && f->inode && vfs_inode_getattr(f->inode, &vs) == 0 &&
	         S_ISREG(vs.mode) && vs.uid == task_fsuid(me) &&
	         vfs_stat_nlink(&vs) == 1 && (vs.mode & 0677) == 0600;
	if (f) fput(f);
	if (!ok) { vfs_close(fd); return -1; }
	return fd;
}

/* The NOTE section: NT_PRSTATUS (signal, pid, registers) then NT_PRPSINFO
 * (name, pid), each under the name "CORE". Nonzero on a write error. */
#define CORE_NOTE_HDR 20   /* namesz, descsz, type, "CORE\0" in 8 */

static int core_write_notes(int fd, process_t *proc, int sig, arch_context_t *tf)
{
	uint8_t nb[CORE_NOTE_HDR + (PRSTATUS_SIZE > PRPSINFO_SIZE ? PRSTATUS_SIZE : PRPSINFO_SIZE)];
	/* PRSTATUS */
	memset(nb, 0, sizeof(nb));
	*(uint32_t *)(nb + 0) = 5;              /* namesz "CORE\0" */
	*(uint32_t *)(nb + 4) = PRSTATUS_SIZE;  /* descsz */
	*(uint32_t *)(nb + 8) = NT_PRSTATUS;
	memcpy(nb + 12, "CORE", 4);             /* name, 8-byte slot (padded) */
	uint8_t *desc = nb + CORE_NOTE_HDR;
	*(int16_t *)(desc + 12) = (int16_t)sig; /* pr_cursig */
	*(int32_t *)(desc + PRSTATUS_PID_OFF) = (int32_t)proc->pid; /* pr_pid */
	fill_pr_reg(desc + PRSTATUS_REG_OFF, tf);
	if (core_write(fd, nb, CORE_NOTE_HDR + PRSTATUS_SIZE)) return 1;

	/* PRPSINFO */
	memset(nb, 0, sizeof(nb));
	*(uint32_t *)(nb + 0) = 5;
	*(uint32_t *)(nb + 4) = PRPSINFO_SIZE;
	*(uint32_t *)(nb + 8) = NT_PRPSINFO;
	memcpy(nb + 12, "CORE", 4);
	desc = nb + CORE_NOTE_HDR;
	int nl = 0; while (proc->name[nl] && nl < 15) { desc[PRPSINFO_FNAME_OFF + nl] = proc->name[nl]; nl++; }
	*(int32_t *)(desc + PRPSINFO_PID_OFF) = (int32_t)proc->pid; /* pr_pid */
	if (core_write(fd, nb, CORE_NOTE_HDR + PRPSINFO_SIZE)) return 1;
	return 0;
}

/* A VMA as the core sees it: copied out of the list under fault_lock, as
 * Linux's dump_vma_snapshot, so the three walks (count, headers, bodies) agree
 * and none follows a VMA a sibling thread's munmap has freed meanwhile. */
typedef struct {
	uint64_t vaddr, size, pgoff, dump;
	uint32_t flags;
	uint8_t  file, memfd;
} core_vma_t;

/* How much of a VMA the core holds, as Linux vma_dump_size: none for
 * MADV_DONTDUMP; else by the task's coredump_filter bits: 0 anonymous private,
 * 1 anonymous shared, 2 file private, 3 file shared, 4 an ELF file's first page,
 * 5/6 hugetlb private/shared. A written private file mapping (Ranix cannot see
 * its copied pages apart) counts as anonymous private, as Linux's anon_vma test
 * makes it. The vDSO always goes in, for a debugger to unwind through it (Linux
 * always_dump_vma). The PT_LOAD stays, with a smaller p_filesz. */
static uint64_t core_vma_size(process_t *proc, const core_vma_t *v)
{
	unsigned flt = proc_coredump_filter(proc);
	if (v->size == 0 || (v->flags & VMA_DONTDUMP)) return 0;
	if (v->flags & VMA_VDSO) return v->size;
	int shared = (v->flags & VMA_SHARED) != 0;
	if (v->flags & (VMA_HUGE | VMA_HUGE_1G)) return (flt & (shared ? 0x40 : 0x20)) ? v->size : 0;
	if (v->flags & VMA_ANON) return (flt & (shared ? 0x02 : 0x01)) ? v->size : 0;
	/* shared anonymous memory and a memfd: a shmem file without links, which
	 * Linux files as anonymous shared (vma_dump_size) */
	if (v->memfd) return (flt & (shared ? 0x02 : 0x01)) ? v->size : 0;
	if (shared) return (flt & 0x08) ? v->size : 0;
	if ((v->flags & VMA_WRITE) && (flt & 0x01)) return v->size;
	if (flt & 0x04) return v->size;
	if ((flt & 0x10) && v->pgoff == 0 && (v->flags & VMA_READ)) {   /* an ELF's header page */
		uint8_t m[4];
		if (vm_access_remote(proc->vm, v->vaddr, m, 4, 0) == 4 &&
		    m[0] == 0x7f && m[1] == 'E' && m[2] == 'L' && m[3] == 'F')
			return v->size < 4096 ? v->size : 4096;
	}
	return 0;
}

/* The task's VMAs (those of nonzero size), each with what of it goes in the
 * core: its dump size while the core stays within CORE_MAX_BYTES, else none.
 * Every VMA keeps its PT_LOAD (as Linux lists them all); one that would pass
 * the bound is left out whole and the ones after it still go in. It stopped at
 * the first VMA past the bound: in address order a large low mapping then left
 * out everything above it, the test's own pages too. NULL with no memory. */
static core_vma_t *core_snapshot(process_t *proc, int *count)
{
	vm_space_t *vs = proc->vm;
	core_vma_t *snap = NULL;
	int n = 0;
	for (int tries = 0; tries < 4 && !snap; tries++) {
		uint64_t lf = spin_lock_irq(&vs->fault_lock);
		uint32_t want = vs->map_count;
		spin_unlock_irq(&vs->fault_lock, lf);
		core_vma_t *s = vmalloc(((size_t)want + 1) * sizeof *s);
		if (!s) return NULL;
		lf = spin_lock_irq(&vs->fault_lock);
		n = 0;
		int fits = 1;
		for (vma_t *v = vs->vmas; v; v = v->next) {
			if (v->size == 0) continue;
			if ((uint32_t)n > want) { fits = 0; break; }
			core_vma_t *c = &s[n++];
			c->vaddr = v->vaddr; c->size = v->size; c->pgoff = v->pgoff;
			c->flags = v->flags; c->file = v->file != NULL;
			c->memfd = v->file && v->file->inode && v->file->inode->memfd;
			c->dump = 0;
		}
		spin_unlock_irq(&vs->fault_lock, lf);
		if (fits) snap = s;
		else vfree(s);   /* it grew meanwhile: again */
	}
	if (!snap) return NULL;
	uint64_t acc = 0;
	for (int i = 0; i < n; i++) {
		uint64_t ds = core_vma_size(proc, &snap[i]);
		if (acc + ds > CORE_MAX_BYTES) ds = 0;
		acc += ds;
		snap[i].dump = ds;
	}
	*count = n;
	return snap;
}

/* One PT_LOAD body per VMA, page by page: zeros where nothing is mapped. The
 * pages are read through the kernel's view of the space into a buffer of its
 * own (as Linux's get_dump_page), never by user address: a sibling thread can
 * unmap a page while the write before it sleeps. */
static void core_write_memory(int fd, process_t *proc, const core_vma_t *snap, int n)
{
	uint8_t *buf = kmalloc_buf(4096);
	if (!buf) return;
	for (int i = 0; i < n; i++) {
		uint64_t ds = snap[i].dump;
		for (uint64_t a = 0; a < ds; a += 4096) {
			size_t chunk = (ds - a) < 4096 ? (size_t)(ds - a) : 4096;
			size_t got = vm_access_remote(proc->vm, snap[i].vaddr + a, buf, chunk, 0);
			if (got < chunk) memset(buf + got, 0, chunk - got);
			if (core_write(fd, buf, chunk)) { kfree(buf); return; }
		}
	}
	kfree(buf);
}

int coredump(process_t *proc, int sig, arch_context_t *tf)
{
	if (!proc || !core_signal(sig) || core_pattern[0] == '\0') return 0;
	/* "|program": Linux pipes the core to a helper; Ranix runs none, and a
	 * file named after the command line is no core either */
	if (core_pattern[0] == '|') return 0;
	/* Linux writes no ELF core under a page of RLIMIT_CORE */
	if (proc->rlim_set && proc->rlim_cur[RLIMIT_CORE] < 4096 /* a page */) return 0;
	/* A task that is not dumpable (it changed its ids: it may hold what its old
	 * identity read) leaves no core. Dumpable 2 (suid_dumpable 2) dumps as root,
	 * only to an absolute core_pattern, a new file of root's that no link can
	 * redirect (Linux do_coredump's suid-safe dump). */
	int dumpable = task_dumpable(proc);
	if (dumpable == 0) return 0;
	int as_root = dumpable == 2;
	if (as_root && core_pattern[0] != '/') return 0;

	char path[256];
	proc->walk_to_exit = 1;
	if (!core_path(proc, sig, path, sizeof(path))) return 0;

	int nv = 0;
	core_vma_t *snap = core_snapshot(proc, &nv);
	if (!snap) return 0;

	int fd;
	if (as_root) {   /* Linux: only the fsuid becomes root's, for the open */
		process_t *me = task_current();   /* the dying task itself: vfs_open's ids */
		uint8_t was_set = me->fs_uid_set;
		uid_t was = me->fsuid;
		me->fs_uid_set = 1; me->fsuid = 0;
		fd = vfs_open(path, O_CREAT | O_WRONLY | O_EXCL | O_NOFOLLOW, 0600);
		me->fs_uid_set = was_set; me->fsuid = was;
	} else {
		fd = core_open_own(path);
	}
	if (fd < 0) { vfree(snap); return 0; }

	int phnum = 1 + nv;  /* PT_NOTE + PT_LOADs */
	uint64_t phoff = sizeof(Elf_Ehdr);
	/* each note: namesz, descsz, type (12), the name "CORE\0" padded to 8, the
	 * desc (sizes already 4-aligned): 20 + desc, as core_write_notes writes. It
	 * was counted as 16 + desc: the PT_NOTE came out 8 bytes short and every
	 * PT_LOAD pointed 8 bytes before its memory, so gdb read each address
	 * from the wrong place. */
	uint64_t notesz = (CORE_NOTE_HDR + PRSTATUS_SIZE) + (CORE_NOTE_HDR + PRPSINFO_SIZE);
	uint64_t data_off = phoff + (uint64_t)phnum * sizeof(Elf_Phdr);
	uint64_t note_off = data_off;
	uint64_t load_off = note_off + notesz;

	Elf_Ehdr eh; memset(&eh, 0, sizeof(eh));
	eh.e_ident[0]=0x7f; eh.e_ident[1]='E'; eh.e_ident[2]='L'; eh.e_ident[3]='F';
	eh.e_ident[4]=CORE_CLASS;
	eh.e_ident[5]=__BYTE_ORDER__ == __ORDER_BIG_ENDIAN__ ? 2 : 1;   /* MSB : LSB */
	eh.e_ident[6]=1;
	eh.e_type=ET_CORE; eh.e_machine=CORE_EM; eh.e_version=1; eh.e_flags=ARCH_CORE_EFLAGS;
	eh.e_phoff=phoff; eh.e_ehsize=sizeof(Elf_Ehdr);
	eh.e_phentsize=sizeof(Elf_Phdr); eh.e_phnum=(uint16_t)phnum;
	if (core_write(fd, &eh, sizeof(eh))) goto done;

	/* PT_NOTE phdr */
	Elf_Phdr ph; memset(&ph, 0, sizeof(ph));
	ph.p_type=PT_NOTE; ph.p_offset=note_off; ph.p_filesz=notesz; ph.p_align=4;
	if (core_write(fd, &ph, sizeof(ph))) goto done;

	/* PT_LOAD phdrs */
	uint64_t off = load_off;
	for (int i = 0; i < nv; i++) {
		const core_vma_t *v = &snap[i];
		uint64_t ds = v->dump;
		memset(&ph, 0, sizeof(ph));
		ph.p_type=PT_LOAD; ph.p_offset=off; ph.p_vaddr=v->vaddr; ph.p_paddr=v->vaddr;
		ph.p_filesz=ds; ph.p_memsz=v->size; ph.p_align=0x1000;
		ph.p_flags=PF_R | ((v->flags & 0x2) ? PF_W : 0) | ((v->flags & 0x4) ? PF_X : 0);
		if (core_write(fd, &ph, sizeof(ph))) goto done;
		off += ds;
	}

	if (core_write_notes(fd, proc, sig, tf)) goto done;

	core_write_memory(fd, proc, snap, nv);

done:
	vfs_close(fd);
	vfree(snap);
	return 1;
}
