/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/capabilities.h>
#include <kernel/errno.h>
#include <kernel/elf.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/mmu.h>
#include <kernel/lib/string.h>
#include <kernel/kprintf.h>
#include <kernel/mm/heap.h>
#include <kernel/vfs.h>
#include <kernel/cgroup.h>
#include <kernel/proc.h>
#include <kernel/hal.h>
#include <kernel/mm/vm.h>
#include <kernel/mm/pmm.h>

/* Image source: a buffer already in memory, or an open file. Reading through
 * this keeps a large executable out of one contiguous kernel allocation. */
typedef struct {
	const uint8_t *mem;
	int            fd;
	size_t         len;
} elf_src_t;

static int src_read(const elf_src_t *s, uint64_t off, void *dst, size_t n)
{
	if (off > s->len || n > s->len - off) return -1;
	if (s->mem) { memcpy(dst, s->mem + off, n); return 0; }
	if (vfs_seek(s->fd, (off_t)off, 0) != (off_t)off) return -1;
	uint8_t *d = dst;
	while (n) {
		ssize_t r = vfs_kread_fd(s->fd, d, n);
		if (r <= 0) return -1;
		d += r; n -= (size_t)r;
	}
	return 0;
}

/* Is this an executable or shared object for this CPU (its ABI's ELF class and
 * byte order, asm/arch.h)? 0 if so. */
static int elf_check_header(const elf64_hdr_t *hdr)
{
	if (hdr->magic[0] != 0x7f || hdr->magic[1] != 'E' || hdr->magic[2] != 'L' || hdr->magic[3] != 'F')
		return -1;
	if (hdr->class   != ARCH_ELF_CLASS)        return -1;
	if (hdr->data    != ARCH_ELF_DATA)         return -1;
	if (hdr->type != ET_EXEC && hdr->type != ET_DYN) return -1;

	if (hdr->machine != ARCH_ELF_MACHINE) return -1;

	if (hdr->phoff == 0 || hdr->phnum == 0) return -1;
	/* each program header the size of the class's (Linux load_elf_phdrs) */
	if (hdr->phentsize != (hdr->class == ELF_CLASS64 ? 56 : 32)) return -1;
	return 0;
}

	/* Record the interpreter path (if any); the caller loads it separately
	 * and the in-userspace dynamic linker handles relocation. */
static int elf_read_interp(const elf_src_t *src, const elf64_hdr_t *hdr,
                           const elf64_phdr_t *phdrs, elf_info_t *out)
{
	out->interp[0] = '\0';
	for (uint16_t i = 0; i < hdr->phnum; i++) {
		const elf64_phdr_t *ph = &phdrs[i];
		if (ph->type == PT_INTERP && ph->filesz > 0) {
			size_t n = ph->filesz;
			if (n > sizeof(out->interp) - 1) n = sizeof(out->interp) - 1;
			if (src_read(src, ph->offset, out->interp, n) != 0) return -1;
			out->interp[n] = '\0';
		}
	}
	return 0;
}

/* Map zeroed pages over [vstart, vend); a page already mapped (shared with the
 * previous segment) keeps its data and gets the wider permissions. */
static int elf_map_pages(vm_space_t *vm, process_t *cur, uint64_t vstart, uint64_t vend,
                         uint32_t vmflags)
{
	for (uint64_t va = vstart; va < vend; va += PAGE_SIZE) {
		uint64_t pa = arch_vm_get_paddr(vm->root, va);
		if (pa) {
			/* Shared boundary page: keep its data, widen permissions. */
			vm_map(vm, va, pa, vmflags | VM_READ);
			continue;
		}
		if (cgroup_charge_mem(vm, cur ? cur->cgroup : NULL, PAGE_SIZE) != 0) return -ENOMEM;
		void *page_phys = pmm_alloc_colour(PMM_KEY_VA(va));
		if (!page_phys) return -ENOMEM;
		memset((void *)PHYS_TO_VIRT(page_phys), 0, PAGE_SIZE);
		vm_map(vm, va, (uint64_t)page_phys, vmflags);
	}
	return 0;
}

	/* Pass 2: copy file-backed bytes into the now-mapped pages; the rest of the
	 * last one, where the bss begins, stays zero from the page allocation above.
	 * Copy per physical page
	 * so a segment spanning multiple pages — or sharing a page with another —
	 * lands correctly regardless of which vm is currently active. */
static int elf_copy_segments(vm_space_t *vm, const elf_src_t *src, const elf64_hdr_t *hdr,
                             const elf64_phdr_t *phdrs, uint64_t load_bias, const uint64_t *lazy)
{
	for (uint16_t i = 0; i < hdr->phnum; i++) {
		const elf64_phdr_t *ph = &phdrs[i];
		if (ph->type != PT_LOAD || ph->filesz == 0) continue;

		uint64_t vbase = load_bias + ph->vaddr;
		for (uint64_t off = 0; off < ph->filesz; ) {
			uint64_t va       = vbase + off;
			if (va >= lazy[2 * i] && va < lazy[2 * i + 1]) {   /* read at the fault */
				off = lazy[2 * i + 1] - vbase;
				continue;
			}
			uint64_t page_off = va & (PAGE_SIZE - 1);
			uint64_t n        = PAGE_SIZE - page_off;
			if (n > ph->filesz - off) n = ph->filesz - off;
			/* only ever into user pages: the tables above user space are the
			 * kernel's, shared by every address space */
			if (!access_ok((void *)va, n)) return -1;
			uint64_t pa       = arch_vm_get_paddr(vm->root, va);
			if (!pa) return -1;
			if (src_read(src, ph->offset + off,
			             (uint8_t *)PHYS_TO_VIRT(pa) + page_off, n) != 0)
				return -1;
			off += n;
		}
	}
	return 0;
}

/* Freshly written instructions made visible to every CPU's instruction cache:
 * the pages are recycled from the allocator and may hold another program's code
 * in some core's cache (asm/arch.h; a no-op where the caches are coherent).
 * Only the pages the file's bytes reach: a bss, however large, has none yet. */
static void elf_sync_icache(vm_space_t *vm, const elf64_hdr_t *hdr, const elf64_phdr_t *phdrs, uint64_t load_bias)
{
	for (uint16_t i = 0; i < hdr->phnum; i++) {
		if (phdrs[i].type != PT_LOAD) continue;
		uint64_t at = load_bias + phdrs[i].vaddr, end = at + phdrs[i].filesz;
		for (uint64_t va = at & ~(uint64_t)(PAGE_SIZE - 1); va < end; va += PAGE_SIZE) {
			uint64_t pa = arch_vm_get_paddr(vm->root, va);
			if (pa) arch_sync_icache_page(pa, va);
		}
	}
}

	/* Compute virtual address of program header table */
static uint64_t elf_phdr_va(const elf64_hdr_t *hdr, const elf64_phdr_t *phdrs, uint64_t load_bias)
{
	uint64_t phdr_va = 0;
	for (uint16_t i = 0; i < hdr->phnum; i++) {
		const elf64_phdr_t *ph = &phdrs[i];
		if (ph->type != PT_LOAD) continue;
		if (hdr->phoff >= ph->offset && hdr->phoff < ph->offset + ph->filesz) {
			phdr_va = load_bias + ph->vaddr + (hdr->phoff - ph->offset);
			break;
		}
	}
	return phdr_va;
}

/* ELF32 (a 32-bit ABI) read into the ELF64 form the loader works on: the same
 * fields, widened */
typedef struct {
	uint8_t  ident[16];
	uint16_t type, machine;
	uint32_t version, entry, phoff, shoff, flags;
	uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
} __attribute__((packed)) elf32_hdr_t;

typedef struct {
	uint32_t type, offset, vaddr, paddr, filesz, memsz, flags, align;
} __attribute__((packed)) elf32_phdr_t;

static int elf_read_hdr(const elf_src_t *src, elf64_hdr_t *h)
{
	if (src_read(src, 0, h, 16) != 0) return -1;
	if (h->class == ELF_CLASS64) return src_read(src, 0, h, sizeof(*h));
	elf32_hdr_t e;
	if (src_read(src, 0, &e, sizeof(e)) != 0) return -1;
	h->type = e.type; h->machine = e.machine; h->version2 = e.version;
	h->entry = e.entry; h->phoff = e.phoff; h->shoff = e.shoff; h->flags = e.flags;
	h->ehsize = e.ehsize; h->phentsize = e.phentsize; h->phnum = e.phnum;
	h->shentsize = e.shentsize; h->shnum = e.shnum; h->shstrndx = e.shstrndx;
	return 0;
}

static int elf_read_phdrs(const elf_src_t *src, const elf64_hdr_t *h, elf64_phdr_t *ph)
{
	if (h->class == ELF_CLASS64)
		return src_read(src, h->phoff, ph, (size_t)h->phnum * sizeof(*ph));
	for (uint16_t i = 0; i < h->phnum; i++) {
		elf32_phdr_t p;
		if (src_read(src, h->phoff + (uint64_t)i * sizeof(p), &p, sizeof(p)) != 0) return -1;
		ph[i] = (elf64_phdr_t){ .type = p.type, .flags = p.flags, .offset = p.offset,
		                        .vaddr = p.vaddr, .paddr = p.paddr, .filesz = p.filesz,
		                        .memsz = p.memsz, .align = p.align };
	}
	return 0;
}

/* Each segment's pages as a file VMA, as Linux maps an image: every page its
 * file bytes reach that no other segment shares. [lazy[2i], lazy[2i+1]) of it is
 * read only when touched (fault_file: the file's page, copied on write); the
 * page where the bytes end and the bss begins is read in now, for its tail to
 * be zeros, and so is one shared with a neighbour, which has no file VMA.
 * Empty for an image in memory, or one whose file someone else has open and
 * might write (vfs_deny_write). */
static int elf_lazy_spans(vm_space_t *vm, vfs_file_t *lf, const elf64_hdr_t *hdr,
                          const elf64_phdr_t *phdrs, uint64_t load_bias, uint64_t *lazy)
{
	const uint64_t pm = PAGE_SIZE - 1;
	for (uint16_t i = 0; i < hdr->phnum; i++) {
		const elf64_phdr_t *ph = &phdrs[i];
		lazy[2 * i] = lazy[2 * i + 1] = 0;
		if (!lf || ph->type != PT_LOAD || ph->filesz == 0) continue;
		uint64_t vbase = load_bias + ph->vaddr;
		if ((vbase - ph->offset) & pm) continue;   /* file and memory pages do not line up */
		uint64_t ls = vbase & ~pm, le = (vbase + ph->filesz + pm) & ~pm;
		for (uint16_t j = 0; j < hdr->phnum && ls < le; j++) {
			const elf64_phdr_t *pj = &phdrs[j];
			if (j == i || pj->type != PT_LOAD || pj->memsz == 0) continue;
			uint64_t js = (load_bias + pj->vaddr) & ~pm;
			uint64_t je = (load_bias + pj->vaddr + pj->memsz + pm) & ~pm;
			if (je <= ls || js >= le) continue;
			if (js <= ls) ls = je; else le = js;
		}
		if (ls >= le || !access_ok((void *)ls, le - ls)) continue;
		uint32_t vf = VMA_USER | VMA_READ;
		if (ph->flags & ELF_PF_W) vf |= VMA_WRITE;
		if (ph->flags & ELF_PF_X) vf |= VMA_EXEC;
		if (vma_add_file_space(vm, ls, le - ls, vf, lf, ph->offset + ls - vbase) != 0) return -1;
		uint64_t whole = (vbase + ph->filesz) & ~pm;
		if (ph->memsz > ph->filesz && le > whole) le = whole;
		if (ls >= le) continue;
		lazy[2 * i] = ls;
		lazy[2 * i + 1] = le;
	}
	return 0;
}

/* Each loaded segment as VMAs with its own permissions, and its present pages
 * with the same: code r-x, read-only data r--, data rw-. A page two segments
 * share is the later one's, as Linux gives it (each PT_LOAD is its own mmap,
 * the later replacing the shared page), so it is never writable and
 * executable at once. The lazy file spans are VMAs already; the rest of the
 * segment (the eager pages, the bss) becomes anonymous VMAs. Holes between
 * segments stay unmapped. Exec used to cover the whole image with one rwx VMA:
 * a program could write its own code, and fault rwx memory into the holes. */
static void elf_register_segments(vm_space_t *vm, const elf64_hdr_t *hdr,
                                  const elf64_phdr_t *phdrs, uint64_t load_bias)
{
	const uint64_t pm = PAGE_SIZE - 1;
	for (uint16_t i = 0; i < hdr->phnum; i++) {
		const elf64_phdr_t *ph = &phdrs[i];
		if (ph->type != PT_LOAD || ph->memsz == 0) continue;
		uint64_t vbase = load_bias + ph->vaddr;
		uint64_t s = vbase & ~pm, e = (vbase + ph->memsz + pm) & ~pm;
		for (uint16_t j = 0; j < hdr->phnum; j++) {   /* the next segment's first page is its own */
			const elf64_phdr_t *pj = &phdrs[j];
			if (j == i || pj->type != PT_LOAD || pj->memsz == 0) continue;
			uint64_t jb = load_bias + pj->vaddr, js = jb & ~pm;
			if (jb > vbase && js < e) e = js > s ? js : s;
		}
		if (e <= s) continue;
		uint32_t vmf = VM_USER | VM_READ, vaf = VMA_USER | VMA_ANON | VMA_READ;
		if (ph->flags & ELF_PF_W) { vmf |= VM_WRITE; vaf |= VMA_WRITE; }
		if (ph->flags & ELF_PF_X) { vmf |= VM_EXEC;  vaf |= VMA_EXEC; }
		/* pages only where the file's bytes reach: the bss past them has none yet */
		uint64_t fend = (vbase + ph->filesz + pm) & ~pm;
		for (uint64_t va = s; va < e && va < fend; va += PAGE_SIZE) {
			uint64_t pa = arch_vm_get_paddr(vm->root, va);
			if (pa) vm_map(vm, va, pa, vmf);   /* pass 1 gave a shared page the union */
		}
		vma_add_gaps_space(vm, s, e, vaf);
	}
}

/* The file behind src when its image may be read lazily, held; else NULL */
static vfs_file_t *elf_lazy_file(const elf_src_t *src)
{
	if (src->mem) return NULL;
	vfs_file_t *f = fget(task_current()->fds, src->fd);
	if (!f) return NULL;
	if (!f->inode || !S_ISREG(f->inode->mode) || !f->inode->fops || !f->inode->fops->read ||
	    !vfs_deny_write(f)) {
		fput(f);
		return NULL;
	}
	return f;
}

static int elf_load_src(vm_space_t *vm, const elf_src_t *src,
                        uint64_t load_bias_hint, elf_info_t *out)
{
	elf64_hdr_t hdr_buf;
	if (elf_read_hdr(src, &hdr_buf) != 0) return -ENOEXEC;
	const elf64_hdr_t *hdr = &hdr_buf;

	if (elf_check_header(hdr) != 0) return -ENOEXEC;

	process_t *cur = task_current();
	int err = -ENOEXEC;
	size_t ph_bytes = (size_t)hdr->phnum * sizeof(elf64_phdr_t);
	elf64_phdr_t *phdrs = kmalloc(ph_bytes + (size_t)hdr->phnum * 2 * sizeof(uint64_t));
	if (!phdrs) return -ENOMEM;
	uint64_t *lazy = (uint64_t *)(phdrs + hdr->phnum);
	vfs_file_t *lf = NULL;
	if (elf_read_phdrs(src, hdr, phdrs) != 0) goto fail;

	if (elf_read_interp(src, hdr, phdrs, out) != 0) goto fail;


	uint64_t load_end   = 0;
	uint64_t load_start = ~0UL;
	uint64_t load_bias  = 0;

	/* ET_DYN: place at the caller's hint, or a default so it doesn't land at 0 */
	if (hdr->type == ET_DYN) {
		/* An ET_DYN with no interpreter may itself be a loader run directly
		 * (`ld.so prog`). It must not sit where the ET_EXEC it maps goes, or
		 * mapping that program replaces the loader's own running code. Wine's
		 * preloader reserves up to 0x68000000 with MAP_FIXED, so stay above it. */
		uint64_t dflt = out->interp[0] ? 0x400000UL : ARCH_ELF_LOADER_BASE;
		load_bias = load_bias_hint ? load_bias_hint : dflt;
	}

	/* Pass 1: validate, and map every page in the loadable span exactly once,
	 * with the union of permissions of all segments that touch it. Adjacent
	 * segments (e.g. R-X text and RW data) commonly share a boundary page; a
	 * page must not be re-allocated per segment or the earlier segment's bytes
	 * in that page would be lost and the old page leaked. The lazy spans are
	 * left out: their pages come at the fault. */
	/* Every PT_LOAD, before anything is mapped, as Linux load_elf_binary: no
	 * more file than memory, memory inside user space, segments of memsz 0
	 * included. W+X under the caller's MDWE (PR_SET_MDWE, kept across exec)
	 * is refused, as Linux refuses that mapping, and so is a segment below
	 * vm.mmap_min_addr without CAP_SYS_RAWIO. */
	for (uint16_t i = 0; i < hdr->phnum; i++) {
		const elf64_phdr_t *ph = &phdrs[i];
		if (ph->type != PT_LOAD) continue;
		uint64_t vb = load_bias + ph->vaddr;
		if (ph->filesz > ph->memsz || ph->memsz > ARCH_USER_VA_END || vb < ph->vaddr ||
		    vb > ARCH_USER_VA_END - ph->memsz)
			goto fail;
		if (cur && cur->mdwe && (ph->flags & ELF_PF_W) && (ph->flags & ELF_PF_X)) { err = -EACCES; goto fail; }
		if (cur && ph->memsz && vb < MMAP_MIN_ADDR && !capable_task(cur, CAP_SYS_RAWIO)) { err = -EPERM; goto fail; }
	}
	lf = elf_lazy_file(src);
	if (elf_lazy_spans(vm, lf, hdr, phdrs, load_bias, lazy) != 0) goto fail;
	for (uint16_t i = 0; i < hdr->phnum; i++) {
		const elf64_phdr_t *ph = &phdrs[i];
		if (ph->type != PT_LOAD || ph->memsz == 0) continue;
		if (ph->offset > src->len || ph->filesz > src->len - ph->offset) goto fail;

		uint64_t vbase  = load_bias + ph->vaddr;
		uint64_t vstart = vbase & ~(uint64_t)(PAGE_SIZE - 1);
		uint64_t vend   = (vbase + ph->memsz + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
		/* A crafted header must not name the kernel half: page tables above the
		 * user slot are shared by every address space. */
		if (ph->vaddr > vbase || vend <= vstart || !access_ok((void *)vstart, vend - vstart))
			goto fail;
		if (vend > load_end) load_end = vend;
		if (vstart < load_start) load_start = vstart;

		uint32_t vmflags = VM_USER | VM_READ;
		if (ph->flags & ELF_PF_W) vmflags |= VM_WRITE;
		if (ph->flags & ELF_PF_X) vmflags |= VM_EXEC;

		/* the pages the file's bytes reach; the bss past them is anonymous
		 * memory like any other, each page zeros at its first touch */
		uint64_t ls = lazy[2 * i], le = lazy[2 * i + 1];
		uint64_t fend = ph->filesz ? (vbase + ph->filesz + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1) : vstart;
		int e = ls < le ? elf_map_pages(vm, cur, vstart, ls, vmflags)
		                : elf_map_pages(vm, cur, vstart, fend, vmflags);
		if (!e && ls < le) e = elf_map_pages(vm, cur, le, fend, vmflags);
		if (e) { err = e; goto fail; }
	}

	if (elf_copy_segments(vm, src, hdr, phdrs, load_bias, lazy) != 0) goto fail;
	elf_register_segments(vm, hdr, phdrs, load_bias);

	elf_sync_icache(vm, hdr, phdrs, load_bias);

	uint64_t phdr_va = elf_phdr_va(hdr, phdrs, load_bias);

	if (!access_ok((void *)(load_bias + hdr->entry), 1)) goto fail;
	out->entry     = load_bias + hdr->entry;
	out->load_end  = load_end;
	out->load_bias = load_bias;
	out->load_start = load_start & ~(uint64_t)(PAGE_SIZE - 1);
	out->phdr_va   = phdr_va;
	out->phnum     = hdr->phnum;
	out->phentsize = hdr->phentsize ? hdr->phentsize : (hdr->class == ELF_CLASS64 ? sizeof(elf64_phdr_t) : sizeof(elf32_phdr_t));
	fput(lf);   /* its VMAs hold it now */
	kfree(phdrs);
	return 0;

fail:
	fput(lf);
	kfree(phdrs);
	return err;
}

int elf_load(vm_space_t *vm, const void *data, size_t len,
             uint64_t load_bias_hint, elf_info_t *out)
{
	elf_src_t src = { .mem = data, .fd = -1, .len = len };
	return elf_load_src(vm, &src, load_bias_hint, out);
}

int elf_load_fd(vm_space_t *vm, int fd, size_t len,
                uint64_t load_bias_hint, elf_info_t *out)
{
	elf_src_t src = { .mem = NULL, .fd = fd, .len = len };
	return elf_load_src(vm, &src, load_bias_hint, out);
}
