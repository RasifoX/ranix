/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * image.c: PE32+ images and section objects. An image is mapped section by
 * section from the file, relocated when its preferred place is taken (PE/COFF
 * specification, "Section Table" and ".reloc").
 */
#include "standin.h"
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>

NTSTATUS section_named(struct object **ob, const OBJECT_ATTRIBUTES *oa, uint32_t access, HANDLE *out);
NTSTATUS section_open(HANDLE *out, uint32_t access, const OBJECT_ATTRIBUTES *oa);

struct pesec { char name[8]; uint32_t vsize, va, rawsize, raw, reloc, lines; uint16_t nreloc, nlines; uint32_t flags; };

static uint32_t rd32(const void *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint16_t rd16(const void *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint64_t rd64(const void *p) { uint64_t v; memcpy(&v, p, 8); return v; }

struct pehead { uint32_t off, opt, nsec, entry, imagesize, headsize, relrva, relsize; uint16_t chars, dllchars, subsystem, subma, submi; uint64_t base, stackres, stackcom; uint32_t clirva; bool foreign; };

static bool pe_head(const uint8_t *h, struct pehead *p)
{
	memset(p, 0, sizeof *p);
	if (h[0] != 'M' || h[1] != 'Z') return false;
	p->off = rd32(h + 0x3c);
	if (p->off > 4096 - 264 || memcmp(h + p->off, "PE\0\0", 4)) return false;
	p->nsec = rd16(h + p->off + 6);
	p->chars = rd16(h + p->off + 22);
	p->opt = p->off + 24;
	uint16_t machine = rd16(h + p->off + 4), magic = rd16(h + p->opt);
	bool pe32 = magic == 0x10b;
	if (machine != (pe32 ? 0x14c : 0x8664) || (!pe32 && magic != 0x20b) || (g_wow && !pe32)) return false;
	p->foreign = pe32 && !g_wow;            /* only il_only() makes that right */
	p->entry = rd32(h + p->opt + 16);
	p->base = pe32 ? rd32(h + p->opt + 28) : rd64(h + p->opt + 24);
	p->subma = rd16(h + p->opt + 48);
	p->submi = rd16(h + p->opt + 50);
	p->imagesize = rd32(h + p->opt + 56);
	p->headsize = rd32(h + p->opt + 60);
	p->subsystem = rd16(h + p->opt + 68);
	p->dllchars = rd16(h + p->opt + 70);
	p->stackres = pe32 ? rd32(h + p->opt + 72) : rd64(h + p->opt + 72);
	p->stackcom = pe32 ? rd32(h + p->opt + 76) : rd64(h + p->opt + 80);
	const uint8_t *dirs = h + p->opt + (pe32 ? 96 : 112);
	if (rd32(dirs - 4) > 5) { p->relrva = rd32(dirs + 40); p->relsize = rd32(dirs + 44); }
	if (rd32(dirs - 4) > 14) p->clirva = rd32(dirs + 14 * 8);
	return true;
}

/* Why the file is no program this can start, in words for its user; NULL: it may be one. Sets g_wow for one of 32 bits */
const char *image_refused(const char *path)
{
	uint8_t h[4096] = { 0 };
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return strerror(errno);
	ssize_t n = pread(fd, h, sizeof h, 0);
	close(fd);
	if (n < 0) return strerror(errno);
	if (n < 2 || h[0] != 'M' || h[1] != 'Z') return "not a Windows program";
	uint32_t off = rd32(h + 0x3c);
	if (off < 0x40 || off > sizeof h - 264) return off < 0x40 ? "a DOS program, not a Windows one" : NULL;
	if (!memcmp(h + off, "NE", 2)) return "16-bit Windows programs are not supported";
	if (memcmp(h + off, "PE\0\0", 4)) return "a DOS program, not a Windows one";
	const uint8_t *opt = h + off + 24;
	uint16_t machine = rd16(h + off + 4), magic = rd16(opt);
	if (off + 24 + 240 > n || (magic != 0x10b && magic != 0x20b)) return "a damaged Windows program";
	/* the 15th data directory is that of .NET; such files are PE32 also where they run as 64-bit ones */
	const uint8_t *dirs = opt + (magic == 0x20b ? 112 : 96);
	if (rd32(dirs - 4) > 14 && rd32(dirs + 14 * 8)) return ".NET programs are not supported yet";
	if (machine == 0xaa64 || machine == 0x1c4) return "Windows programs for ARM are not supported";
	if (machine == 0x14c && magic == 0x10b) g_wow = true;
	else if (machine != 0x8664 || magic != 0x20b) return "a Windows program for another processor";
	if (rd16(h + off + 22) & 0x2000) return "a DLL, not a program";
	return NULL;
}

/*
 * A .NET assembly for any processor has the head of a 32-bit file and no machine code (ECMA-335 II.25): a process of
 * 64 bits maps it too, unless its flags ask for 32 bits (0x2, and not as a mere preference, 0x20000).
 */
static bool il_only(int fd, const uint8_t *h, const struct pehead *p)
{
	uint8_t cli[20];
	const struct pesec *s = (const void *)(h + p->opt + rd16(h + p->off + 20));
	if (!p->clirva || p->imagesize < 72 || p->clirva > p->imagesize - 72) return false;    /* all 72 bytes of its head */
	for (uint32_t i = 0; i < p->nsec && (const uint8_t *)(s + i + 1) <= h + 4096; i++) {
		if (p->clirva < s[i].va || p->clirva - s[i].va >= s[i].rawsize || s[i].rawsize - (p->clirva - s[i].va) < 72) continue;
		if (s[i].vsize && UP((uint64_t)s[i].vsize, PAGE) < (uint64_t)p->clirva - s[i].va + 72) return false;
		if (pread(fd, cli, sizeof cli, (off_t)s[i].raw + p->clirva - s[i].va) != sizeof cli) return false;
		uint32_t f = rd32(cli + 16);
		return (f & 1) && (!(f & 2) || (f & 0x20000));
	}
	return false;
}

static uint32_t sec_prot(uint32_t f)
{
	bool x = f & 0x20000000, w = f & 0x80000000;
	return x ? (w ? PAGE_EXECUTE_READWRITE : PAGE_EXECUTE_READ) : w ? PAGE_READWRITE : PAGE_READONLY;
}

static void relocate(uint8_t *base, const struct pehead *p, uint64_t delta)
{
	uint8_t *r = base + p->relrva, *end = r + p->relsize;
	while (r + 8 <= end) {
		uint32_t va = rd32(r), n = rd32(r + 4);
		if (n < 8 || r + n > end) break;
		for (uint32_t i = 8; i < n; i += 2) {
			uint16_t e = rd16(r + i);
			uint8_t *t = base + va + (e & 0xfff);
			if (va + (e & 0xfff) + 8 > p->imagesize) continue;
			if (e >> 12 == 10) { uint64_t v = rd64(t) + delta; memcpy(t, &v, 8); }
			else if (e >> 12 == 3) { uint32_t v = rd32(t) + (uint32_t)delta; memcpy(t, &v, 4); }
		}
		r += n;
	}
}

NTSTATUS image_map(struct section *s, void **out)
{
	struct pehead p;
	NTSTATUS st = STATUS_SUCCESS;
	if (!pe_head(s->head, &p)) return STATUS_INVALID_IMAGE_FORMAT;
	uint64_t size = UP(p.imagesize, PAGE);
	uint8_t *b = p.base % GRAN ? NULL : vm_place(p.base, size);
	if (!b) {
		if (!p.foreign && ((p.chars & 1) || !p.relsize)) return STATUS_CONFLICTING_ADDRESSES;   /* relocations were stripped */
		b = vm_place(0, size);
		st = STATUS_IMAGE_NOT_AT_BASE;
	}
	if (!b) return STATUS_NO_MEMORY;
	mprotect(b, size, PROT_READ | PROT_WRITE);
	if (pread(s->fd, b, p.headsize > size ? size : p.headsize, 0) < 0) return STATUS_INVALID_IMAGE_FORMAT;
	const struct pesec *sec = (const void *)(s->head + p.opt + rd16(s->head + p.off + 20));
	if ((const uint8_t *)(sec + p.nsec) > s->head + 4096) sec = (const void *)(b + p.opt + rd16(s->head + p.off + 20));
	for (uint32_t i = 0; i < p.nsec; i++) {
		uint64_t n = sec[i].rawsize, v = UP(sec[i].vsize ? sec[i].vsize : n, PAGE);
		if (sec[i].va >= size) continue;
		if (n > v) n = v;
		if (sec[i].va + n > size) n = size - sec[i].va;
		/* file pages directly where the alignments agree, so clean pages stay shared */
		if (n && !(sec[i].raw % PAGE) && !(sec[i].va % PAGE)) {
			uint64_t whole = DOWN(n, PAGE);
			if (whole && mmap(b + sec[i].va, whole, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED, s->fd, sec[i].raw) == MAP_FAILED) return errno_status(errno);
			if (n > whole && pread(s->fd, b + sec[i].va + whole, n - whole, sec[i].raw + whole) < 0) return errno_status(errno);
		} else if (n && pread(s->fd, b + sec[i].va, n, sec[i].raw) < 0) return errno_status(errno);
	}
	if (st && !p.foreign) relocate(b, &p, (uint64_t)b - p.base);
	vm_note(b, size, MEM_IMAGE, PAGE_EXECUTE_WRITECOPY);
	mprotect(b, UP(p.headsize, PAGE), PROT_READ);
	vm_note_range(b, p.headsize, PAGE_READONLY);
	for (uint32_t i = 0; i < p.nsec; i++) {
		uint64_t v = UP(sec[i].vsize ? sec[i].vsize : sec[i].rawsize, PAGE);
		if (!v || sec[i].va >= size) continue;
		if (sec[i].va + v > size) v = size - sec[i].va;
		mprotect(b + sec[i].va, v, win_to_prot(sec_prot(sec[i].flags)));
		vm_note_range(b + sec[i].va, v, sec_prot(sec[i].flags));
	}
	*out = b;
	return st;
}

void *image_export(void *base, const char *name)
{
	uint8_t *b = base;
	uint32_t opt = rd32(b + 0x3c) + 24, rva = rd32(b + opt + (rd16(b + opt) == 0x20b ? 112 : 96));
	if (!rva) return NULL;
	uint32_t n = rd32(b + rva + 24), *funs = (void *)(b + rd32(b + rva + 28)), *nam = (void *)(b + rd32(b + rva + 32));
	uint16_t *ord = (void *)(b + rd32(b + rva + 36));
	for (uint32_t i = 0; i < n; i++) if (!strcmp((char *)b + nam[i], name)) return b + funs[ord[i]];
	return NULL;
}

static struct object *section_from_fd(int fd, bool owns, const char *path, uint64_t size, uint32_t attrs, uint32_t prot, NTSTATUS *st)
{
	struct object *ob = ob_new(OB_SECTION);
	struct stat sb;
	fstat(fd, &sb);
	ob->section = (struct section){ .fd = fd, .size = size, .attrs = attrs, .prot = prot, .image = attrs & SEC_IMAGE, .owns_fd = owns,
		.path = path ? strdup(path) : NULL, .filesize = sb.st_size };
	*st = STATUS_SUCCESS;
	if (attrs & SEC_IMAGE) {
		struct pehead p;
		if (pread(fd, ob->section.head, 4096, 0) < 512 || !pe_head(ob->section.head, &p) || (p.foreign && !il_only(fd, ob->section.head, &p))) *st = STATUS_INVALID_IMAGE_FORMAT;
		else ob->section.size = p.imagesize;
	}
	if (*st) { ob_put(ob); return NULL; }
	return ob;
}

struct object *section_open_image(const char *path, NTSTATUS *st)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) { *st = errno_status(errno); return NULL; }
	return section_from_fd(fd, true, path, 0, SEC_IMAGE, PAGE_EXECUTE_READ, st);
}

static MSABI NTSTATUS NtCreateSection(HANDLE *out, uint32_t access, OBJECT_ATTRIBUTES *oa, const LARGE_INTEGER *max, uint32_t prot, uint32_t attrs, HANDLE file)
{
	struct object *ob = NULL, *f = NULL;
	NTSTATUS st;
	uint64_t size = max ? max->QuadPart : 0;
	if (file) {
		struct stat sb;
		if ((st = ob_ref(file, OB_FILE, &f))) return st;
		int fd = dup(f->file.fd);
		if (fd < 0 || fstat(fd, &sb)) { ob_put(f); return errno_status(errno); }
		if (!(attrs & SEC_IMAGE)) {
			bool rw = (prot & 0xff) == PAGE_READWRITE || (prot & 0xff) == PAGE_EXECUTE_READWRITE;
			if (!size) size = sb.st_size;
			if (!size) st = STATUS_MAPPED_FILE_SIZE_ZERO;
			else if (size > (uint64_t)sb.st_size && !rw) st = STATUS_SECTION_TOO_BIG;
			else if (size > (uint64_t)sb.st_size && ftruncate(fd, size)) st = errno_status(errno);
		}
		if (!st) ob = section_from_fd(fd, true, f->file.path, size, attrs | SEC_FILE, prot, &st);
		if (st && !ob) close(fd);
		ob_put(f);
	} else {
		if (!size) return STATUS_INVALID_PARAMETER;
		int fd = memfd_create("section", MFD_CLOEXEC);
		if (fd < 0 || ftruncate(fd, UP(size, PAGE))) return STATUS_NO_MEMORY;
		ob = section_from_fd(fd, true, NULL, size, attrs, prot, &st);
	}
	return ob ? section_named(&ob, oa, access, out) : st;
}

static MSABI NTSTATUS NtOpenSection(HANDLE *out, uint32_t access, OBJECT_ATTRIBUTES *oa) { return section_open(out, access, oa); }

static MSABI NTSTATUS NtMapViewOfSection(HANDLE h, HANDLE proc, void **base, uint64_t zero, uint64_t commit, LARGE_INTEGER *off, uint64_t *size, int inherit, uint32_t type, uint32_t prot)
{
	struct object *ob;
	NTSTATUS st = ob_ref(h, OB_SECTION, &ob);
	(void)zero; (void)commit; (void)inherit; (void)type;
	if (st) return st;
	struct section *s = &ob->section;
	if (proc != (HANDLE)-1) { ob_put(ob); return STATUS_NOT_SUPPORTED; }
	if (s->image) {
		st = image_map(s, base);
		if (st >= 0 && size) *size = UP(s->size, PAGE);
		ob_put(ob);
		return st;
	}
	uint64_t o = off ? off->QuadPart : 0, n = size && *size ? *size : UP(s->size, PAGE) - o;
	if (o % GRAN) { ob_put(ob); return (NTSTATUS)0xC0000220; }
	if (o >= UP(s->size, PAGE) || o + n > UP(s->size, PAGE)) { ob_put(ob); return (NTSTATUS)0xC000001F; }
	n = UP(n, PAGE);
	void *p = vm_place((uint64_t)*base, n);
	if (!p) { ob_put(ob); return *base ? STATUS_CONFLICTING_ADDRESSES : STATUS_NO_MEMORY; }
	bool cow = (prot & 0xff) == PAGE_WRITECOPY || (prot & 0xff) == PAGE_EXECUTE_WRITECOPY;
	if (mmap(p, n, win_to_prot(prot), (cow ? MAP_PRIVATE : MAP_SHARED) | MAP_FIXED, s->fd, o) == MAP_FAILED) {
		st = errno == EACCES ? STATUS_SECTION_PROTECTION : errno_status(errno);
		munmap(p, n);
	} else {
		vm_note(p, n, MEM_MAPPED, prot);
		*base = p;
		if (size) *size = n;
	}
	ob_put(ob);
	return st;
}

static MSABI NTSTATUS NtUnmapViewOfSection(HANDLE proc, void *base)
{
	(void)proc;
	vm_forget(base);
	return STATUS_SUCCESS;
}

static MSABI NTSTATUS NtQuerySection(HANDLE h, int cls, void *buf, uint64_t len, uint64_t *ret)
{
	struct object *ob;
	NTSTATUS st = ob_ref(h, OB_SECTION, &ob);
	if (st) return st;
	struct section *s = &ob->section;
	if (cls == 0) {
		struct { void *base; uint32_t attrs; int64_t size; } *b = buf;
		if (len < sizeof *b) st = STATUS_INFO_LENGTH_MISMATCH;
		else { b->base = NULL; b->attrs = s->attrs; b->size = s->size; if (ret) *ret = sizeof *b; }
	} else if (cls == 1 && s->image) {
		struct pehead p;
		uint8_t *b = buf;
		pe_head(s->head, &p);
		if (len < 0x40) st = STATUS_INFO_LENGTH_MISMATCH;
		else {
			memset(b, 0, 0x40);
			uint64_t e = p.base + p.entry;
			uint32_t sub = p.subsystem, file = s->filesize;
			memcpy(b, &e, 8); memcpy(b + 0x10, &p.stackres, 8); memcpy(b + 0x18, &p.stackcom, 8); memcpy(b + 0x20, &sub, 4);
			memcpy(b + 0x24, &p.submi, 2); memcpy(b + 0x26, &p.subma, 2); memcpy(b + 0x2c, &p.chars, 2); memcpy(b + 0x2e, &p.dllchars, 2);
			b[0x30] = 0x64; b[0x31] = 0x86; b[0x32] = 1; memcpy(b + 0x38, &file, 4);
			if (ret) *ret = 0x40;
		}
	} else st = STATUS_INVALID_INFO_CLASS;
	ob_put(ob);
	return st;
}

const struct call image_calls[] = {
#define C(n, f) { n, #f, f }
	C(0x050, NtCreateSection), C(0x051, NtOpenSection), C(0x052, NtMapViewOfSection), C(0x053, NtUnmapViewOfSection), C(0x054, NtQuerySection),
	{ 0, NULL, NULL }
};
