/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Loading kernel code from a file (module.h, docs/MODULES.md).
 *
 * The file is a relocatable ELF object. It was copied into kernel memory once,
 * and nothing in it is believed: every offset, size, count and index is checked
 * against the copy before it is used. Sizes are compared as "fits in what is
 * left", never by a sum that could wrap. */
#include <kernel/ino.h>
#include <kernel/elf.h>
#include <kernel/errno.h>
#include <kernel/export.h>
#include <kernel/fs/devfs.h>
#include <kernel/kprintf.h>
#include <kernel/ksyms.h>
#include <kernel/lib/kfmt.h>
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/pmm.h>
#include <kernel/mm/vm.h>
#include <kernel/mm/vmap.h>
#include <kernel/proc.h>
#include <kernel/module.h>
#include <kernel/sync.h>
#include <asm/arch.h>
#include <asm/mmu.h>

#define ET_REL        1
#define SHT_PROGBITS  1
#define SHT_SYMTAB    2
#define SHT_STRTAB    3
#define SHT_RELA      4
#define SHT_NOTE      7
#define SHT_NOBITS    8
#define SHT_REL       9
#define SHF_WRITE     0x1
#define SHF_ALLOC     0x2
#define SHF_EXECINSTR 0x4
#define SHF_TLS       0x400
#define SHF_COMPRESSED 0x800
#define SHN_UNDEF     0
#define SHN_LORESERVE 0xff00
#define SHN_ABS       0xfff1
#define STB_WEAK      2

typedef struct {
	uint32_t name, type;
	uint64_t flags, addr, offset, size;
	uint32_t link, info;
	uint64_t align, entsize;
} shdr_t;
typedef struct {
	uint32_t name;
	uint8_t  info, other;
	uint16_t shndx;
	uint64_t value, size;
} sym_t;
typedef struct { uint64_t offset, info; int64_t addend; } rela_t;

enum { TEXT, RODATA, DATA, PARTS };

typedef struct {
	const uint8_t *file;
	size_t         len;
	const shdr_t  *sh;
	unsigned       shnum;
	const char    *names;   size_t names_len;
	const sym_t   *syms;    size_t nsyms;
	const char    *strs;    size_t strs_len;
	unsigned       info;            /* the section with struct module_info */
	uint64_t      *at;              /* where each section went; 0: not loaded */
	uint64_t      *val;             /* each symbol's address */
	uint8_t       *bad;             /* a symbol without one: an error where it is used */
	uint8_t       *base;
	size_t         start[PARTS], bytes[PARTS], total;
	int            stays;           /* it uses what cannot be taken back: EXPORT_STAY */
} image_t;

enum { FREE, COMING, LIVE, GOING };

/* A fixed table: a panic, a stack trace and /proc read it without a lock. */
typedef struct {
	char      name[MODULE_NAME_MAX];
	volatile int state;
	uint64_t born;       /* ino_serial of this load: the number of its /sys/module directory */
	uint64_t  base;
	size_t    text, total;
	int       refs;                 /* open files of its devices: dev_lock */
	void    (*exit)(void);
} module_t;
#define MODULES_MAX 32
static module_t modules[MODULES_MAX];
static module_t *starting;              /* whose init or exit runs, */
static void *starter;                   /* and in which task: under load_lock */
static mutex_t load_lock = MUTEX_INIT;  /* one load or unload at a time, init and exit too */
int modules_disabled;

extern const struct export_entry __start_ranix_export[], __stop_ranix_export[];   /* linker script */

#define REFUSE(err, ...) do { kprintf(KERN_ERR "module: " __VA_ARGS__); return (err); } while (0)

/* ---- reading the file ---- */

static int in_file(const image_t *m, uint64_t off, uint64_t size)
{
	return off <= m->len && size <= m->len - off;
}

/* a string of a table whose last byte is known to be 0 */
static const char *str_at(const char *tab, size_t len, uint32_t off) { return off < len ? tab + off : NULL; }

static int strtab(const image_t *m, uint32_t i, const char **tab, size_t *len)
{
	if (i == 0 || i >= m->shnum) return -1;
	const shdr_t *s = &m->sh[i];
	if (s->type != SHT_STRTAB || !s->size || !in_file(m, s->offset, s->size)) return -1;
	*tab = (const char *)m->file + s->offset;
	*len = s->size;
	return (*tab)[s->size - 1] ? -1 : 0;
}

int module_is_file(const void *image, size_t len)
{
	const elf64_hdr_t *h = image;
	return len >= sizeof(*h) && memcmp(h->magic, "\177ELF", 4) == 0 && h->type == ET_REL;
}

static int read_headers(image_t *m)
{
	const elf64_hdr_t *h = (const void *)m->file;
	if (!module_is_file(m->file, m->len) || h->class != ELF_CLASS64 || h->data != ELF_LSB ||
	    h->machine != ARCH_ELF_MACHINE || h->shentsize != sizeof(shdr_t) || h->ehsize != sizeof(*h))
		return -ENOEXEC;
	if (!h->shnum || h->shnum >= SHN_LORESERVE || (h->shoff & 7) ||
	    !in_file(m, h->shoff, (uint64_t)h->shnum * sizeof(shdr_t))) return -ENOEXEC;
	m->sh = (const void *)(m->file + h->shoff);
	m->shnum = h->shnum;
	return strtab(m, h->shstrndx, &m->names, &m->names_len) ? -ENOEXEC : 0;
}

/* The sections one by one: what each is, where it lies in the file, and that there
 * is nothing the loader would have to leave out in silence. */
static int read_sections(image_t *m)
{
	/* found by the kernel's linker script, which a module does not pass through */
	static const char *const not_here[] = { ".bss.percpu", ".__ex_table", ".init_array", ".fini_array", ".ctors", ".dtors" };
	unsigned symtab = 0;
	for (unsigned i = 1; i < m->shnum; i++) {
		const shdr_t *s = &m->sh[i];
		const char *name = str_at(m->names, m->names_len, s->name);
		if (!name) return -ENOEXEC;
		if (s->type != SHT_NOBITS && !in_file(m, s->offset, s->size)) return -ENOEXEC;
		if (s->type == SHT_SYMTAB) {
			if (symtab) return -ENOEXEC;
			symtab = i;
		}
		if (!strcmp(name, MODULE_INFO_SECTION)) {
			if (m->info || s->type != SHT_PROGBITS || s->flags != SHF_ALLOC || s->size != sizeof(struct module_info))
				return -ENOEXEC;
			m->info = i;
		}
		if (!(s->flags & SHF_ALLOC)) continue;
		if ((s->flags & SHF_WRITE) && (s->flags & SHF_EXECINSTR)) return -ENOEXEC;
		if (s->flags & (SHF_TLS | SHF_COMPRESSED)) return -ENOEXEC;
		if (s->type != SHT_PROGBITS && s->type != SHT_NOBITS && s->type != SHT_NOTE) return -ENOEXEC;
		if (s->align & (s->align - 1) || s->align > PAGE_SIZE) return -ENOEXEC;
		for (size_t k = 0; s->size && k < sizeof(not_here) / sizeof(not_here[0]); k++)
			if (!strncmp(name, not_here[k], strlen(not_here[k])))
				REFUSE(-ENOEXEC, "section %s cannot be in a module\n", not_here[k]);
	}
	if (!symtab) return -ENOEXEC;
	const shdr_t *s = &m->sh[symtab];
	if (s->entsize != sizeof(sym_t) || (s->offset & 7) || s->size % sizeof(sym_t) || !s->size) return -ENOEXEC;
	m->syms = (const void *)(m->file + s->offset);
	m->nsyms = s->size / sizeof(sym_t);
	return strtab(m, s->link, &m->strs, &m->strs_len) ? -ENOEXEC : 0;
}

static int read_info(const image_t *m, struct module_info *info)
{
	if (!m->info) return -ENOEXEC;           /* a Linux .ko, or any other object */
	memcpy(info, m->file + m->sh[m->info].offset, sizeof(*info));
	if (memcmp(info->magic, MODULE_MAGIC, sizeof(info->magic)) != 0) return -ENOEXEC;
	if (info->name[sizeof(info->name) - 1] || info->licence[sizeof(info->licence) - 1] || !info->name[0]) return -ENOEXEC;
	for (const char *c = info->name; *c; c++)
		if (!((*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '_')) return -ENOEXEC;
	for (const char *c = info->licence; *c; c++)
		if (*c < ' ' || *c > '~') return -ENOEXEC;
	if (memcmp(info->build, ranix_build_id, sizeof(info->build)) != 0)
		REFUSE(-ENOEXEC, "%s was built for another kernel: build it again with this one's kit (docs/MODULES.md)\n", info->name);
	return 0;
}

/* ---- placing it ---- */

static int part_of(const shdr_t *s)
{
	return s->flags & SHF_EXECINSTR ? TEXT : s->flags & SHF_WRITE ? DATA : RODATA;
}

/* at[] holds offsets until the memory is there. Each part begins a page. */
static int lay_out(image_t *m)
{
	for (int p = 0; p < PARTS; p++) {
		m->start[p] = m->total;
		size_t end = 0;
		for (unsigned i = 1; i < m->shnum; i++) {
			const shdr_t *s = &m->sh[i];
			if (!(s->flags & SHF_ALLOC) || part_of(s) != p) continue;
			uint64_t a = s->align ? s->align : 1;
			end = (end + a - 1) & ~(a - 1);           /* end stays below the bound, a below a page */
			if (end > MODULE_MEM_BYTES_MAX || s->size > MODULE_MEM_BYTES_MAX - end) return -ENOEXEC;
			m->at[i] = m->start[p] + end;
			end += s->size;
		}
		m->bytes[p] = end;
		m->total += (end + PAGE_SIZE - 1) & ~(size_t)(PAGE_SIZE - 1);
		if (m->total > MODULE_MEM_BYTES_MAX) return -ENOEXEC;
	}
	return m->bytes[TEXT] ? 0 : -ENOEXEC;
}

static void copy_in(image_t *m)
{
	for (unsigned i = 1; i < m->shnum; i++) {
		const shdr_t *s = &m->sh[i];
		if (!(s->flags & SHF_ALLOC)) continue;
		m->at[i] += (uint64_t)m->base;
		if (s->type != SHT_NOBITS) memcpy((void *)m->at[i], m->file + s->offset, s->size);   /* the rest is zero already */
	}
}

static const struct export_entry *export_find(const char *name)
{
	for (const struct export_entry *e = __start_ranix_export; e < __stop_ranix_export; e++)
		if (!strcmp(e->name, name)) return e;
	return NULL;
}

static int read_symbols(image_t *m)
{
	int missing = 0;
	for (size_t i = 1; i < m->nsyms; i++) {
		const sym_t *s = &m->syms[i];
		if (!(i & 1023)) cond_resched();         /* the file may name millions */
		if (s->shndx == SHN_UNDEF) {
			const char *name = str_at(m->strs, m->strs_len, s->name);
			if (!name) return -ENOEXEC;
			const struct export_entry *e = *name ? export_find(name) : NULL;
			if (e) {
				m->val[i] = (uint64_t)e->addr;
				m->stays |= e->stay;
			}
			else if (s->info >> 4 != STB_WEAK) {
				char shown[80];
				size_t n = 0;
				while (n < sizeof(shown) - 1 && name[n]) { shown[n] = name[n] < ' ' || name[n] > '~' ? '?' : name[n]; n++; }
				shown[n] = 0;
				if (missing++ < 10) kprintf(KERN_ERR "module: %s is not exported\n", shown);
				m->bad[i] = 1;
			}
		} else if (s->shndx == SHN_ABS) {
			m->val[i] = s->value;
		} else if (s->shndx < m->shnum && m->at[s->shndx] && s->value <= m->sh[s->shndx].size) {
			m->val[i] = m->at[s->shndx] + s->value;
		} else if (s->shndx < m->shnum && !m->at[s->shndx]) {
			m->bad[i] = 1;                       /* of a section that stays behind: debug information */
		} else {
			return -ENOEXEC;
		}
	}
	return missing ? -ENOENT : 0;
}

/* every entry of one SHT_RELA section */
static int relocate(image_t *m, const shdr_t *r)
{
	const shdr_t *t = &m->sh[r->info];
	if (r->entsize != sizeof(rela_t) || (r->offset & 7) || r->size % sizeof(rela_t) || t->type == SHT_NOBITS) return -ENOEXEC;
	const rela_t *e = (const void *)(m->file + r->offset);
	for (size_t n = r->size / sizeof(rela_t); n; n--, e++) {
		uint32_t type = (uint32_t)e->info;
		if (!(n & 4095)) cond_resched();
		uint64_t sym = e->info >> 32;
		int width = arch_module_reloc_width(type);
		if (width < 0) REFUSE(-ENOEXEC, "relocation type %u is not known\n", type);
		if (!width) continue;
		if (e->offset > t->size || (uint64_t)width > t->size - e->offset) return -ENOEXEC;
		if (sym >= m->nsyms || m->bad[sym]) return -ENOEXEC;
		if (arch_module_relocate(m->at[r->info] + e->offset, type, m->val[sym] + (uint64_t)e->addend))
			REFUSE(-ENOEXEC, "a relocation of type %u does not reach\n", type);
	}
	return 0;
}

static int relocate_all(image_t *m)
{
	for (unsigned i = 1; i < m->shnum; i++) {
		const shdr_t *r = &m->sh[i];
		if (r->type != SHT_RELA && r->type != SHT_REL) continue;
		if (!r->info || r->info >= m->shnum) return -ENOEXEC;
		if (!m->at[r->info]) continue;
		if (r->type == SHT_REL) return -ENOEXEC;
		int e = relocate(m, r);
		if (e) return e;
	}
	return 0;
}

static int in_text(const image_t *m, uint64_t a)
{
	uint64_t t = (uint64_t)m->base + m->start[TEXT];
	return a >= t && a - t < m->bytes[TEXT];
}

/* never writable and executable at once; the flush in vmap_protect reaches every
 * CPU, so none runs what it may have read here before */
static int protect(const image_t *m)
{
	static const uint32_t flags[PARTS] = { VM_READ | VM_EXEC, VM_READ, VM_READ | VM_WRITE };
	for (int p = TEXT; p <= RODATA; p++)
		if (m->bytes[p] && vmap_protect(m->base + m->start[p], m->bytes[p], flags[p])) return -ENOMEM;
	return 0;
}

/* from the file to memory ready to run; *info has the real init and exit then */
static int build(image_t *m, struct module_info *info)
{
	int r = read_headers(m);
	if (!r) r = read_sections(m);
	if (!r) r = read_info(m, info);
	if (r) return r;
	m->at  = vmap_alloc(m->shnum * sizeof(*m->at));
	m->val = vmap_alloc(m->nsyms * sizeof(*m->val));
	m->bad = vmap_alloc(m->nsyms);
	if (!m->at || !m->val || !m->bad) return -ENOMEM;
	if ((r = lay_out(m))) return r;
	if (!(m->base = vmap_alloc_code(m->total))) return -ENOMEM;
	copy_in(m);
	if ((r = read_symbols(m)) || (r = relocate_all(m))) return r;
	/* only the two addresses: the names were checked before the relocations */
	const struct module_info *placed = (const void *)m->at[m->info];
	info->init = placed->init;
	info->exit = placed->exit;
	if (!in_text(m, (uint64_t)info->init) || (info->exit && !in_text(m, (uint64_t)info->exit))) return -ENOEXEC;
	if (m->stays) info->exit = NULL;
	return protect(m);
}

/* ---- the modules ---- */

static module_t *module_find(const char *name)
{
	for (int i = 0; i < MODULES_MAX; i++)
		if (modules[i].state != FREE && !strcmp(modules[i].name, name)) return &modules[i];
	return NULL;
}

/* a device node and the open files on it */
typedef struct {
	module_t  *mod;                 /* NULL: free */
	int        gone, opens;
	dev_t      rdev;
	char       name[32];
	vfs_fops_t ops;                 /* the module's, but open and close go through here */
	int      (*open)(vfs_inode_t *in, vfs_file_t *file, int flags);
	int      (*close)(vfs_file_t *file);
} mdev_t;
#define DEVS_MAX  32
#define DEV_MAJOR 240                   /* the first of those left for local use (devices.txt) */
static mdev_t devs[DEVS_MAX];
static spinlock_t dev_lock = SPINLOCK_INIT;     /* devs, and refs of a module */

static void devs_drop(const module_t *m);

/* its memory is the caller's to free */
static void module_forget(module_t *mod)
{
	devs_drop(mod);
	__atomic_store_n(&mod->state, FREE, __ATOMIC_RELEASE);
}

/* load_lock is held */
static long start(const image_t *m, const struct module_info *info, const char *args)
{
	module_t *mod = NULL;
	for (int i = 0; i < MODULES_MAX && !mod; i++) if (modules[i].state == FREE) mod = &modules[i];
	if (!mod) return -ENOMEM;
	memcpy(mod->name, info->name, sizeof(mod->name));
	mod->base = (uint64_t)m->base;
	mod->text = m->bytes[TEXT];
	mod->total = m->total;
	mod->exit = info->exit;
	mod->refs = 0;
	mod->born = ino_serial();
	__atomic_store_n(&mod->state, COMING, __ATOMIC_RELEASE);
	starting = mod;
	starter = task_current();
	int r = info->init(args);
	starting = NULL;
	if (r) {
		kprintf(KERN_ERR "module: %s did not start: %d\n", mod->name, r);
		module_forget(mod);
		return r < 0 ? r : -EINVAL;
	}
	__atomic_store_n(&mod->state, LIVE, __ATOMIC_RELEASE);
	kprintf(KERN_INFO "module: %s (%s), %lu KB\n", mod->name, info->licence, (unsigned long)(m->total >> 10));
	return 0;
}

long module_load_image(const void *image, size_t len, const char *args)
{
	image_t m = { .file = image, .len = len };
	struct module_info info;
	long r = build(&m, &info);
	if (!r) r = mutex_lock_killable(&load_lock);
	if (!r) {
		/* asked again: the switch may have been thrown while this one waited */
		r = modules_disabled ? -EPERM : module_find(info.name) || module_name_builtin(info.name) ? -EEXIST : start(&m, &info, args);
		mutex_unlock(&load_lock);
	}
	vmap_free(m.at);
	vmap_free(m.val);
	vmap_free(m.bad);
	if (r) vmap_free(m.base);
	return r;
}

long module_unload(const char *name, unsigned flags)
{
	(void)flags;                             /* O_TRUNC, "by force", is not taken */
	long r = mutex_lock_killable(&load_lock);
	if (r) return r;
	module_t *mod = module_find(name);
	if (modules_disabled)  r = -EPERM;
	else if (!mod)         r = -ENOENT;
	else if (!mod->exit)   r = -EBUSY;
	else {
		uint64_t f = spin_lock_irq(&dev_lock);
		if (mod->refs) r = -EAGAIN;
		else mod->state = GOING;             /* no device of it opens from here on */
		spin_unlock_irq(&dev_lock, f);
	}
	if (!r) {
		void *base = (void *)mod->base;
		starting = mod;
		starter = task_current();
		mod->exit();
		starting = NULL;
		module_forget(mod);
		vmap_free(base);
	}
	mutex_unlock(&load_lock);
	return r;
}

/* ---- devices of modules ---- */

static mdev_t *dev_find(dev_t rdev)
{
	for (int i = 0; i < DEVS_MAX; i++)
		if (devs[i].mod && !devs[i].gone && devs[i].rdev == rdev) return &devs[i];
	return NULL;
}

/* dev_lock held: a device that is gone and that nobody has open is no more */
static void dev_settle(mdev_t *d)
{
	if (d->gone && !d->opens) d->mod = NULL;
}

static void dev_put(mdev_t *d)
{
	uint64_t f = spin_lock_irq(&dev_lock);
	d->mod->refs--;
	d->opens--;
	dev_settle(d);
	spin_unlock_irq(&dev_lock, f);
}

static int name_is(void *arg, const char *name, mode_t mode, dev_t rdev)
{
	(void)mode; (void)rdev;
	return !strcmp(arg, name);
}

/* A node can outlive its device (a held path, a copy made by mknod), so the device
 * is looked up by its number, and the module held, before any code of it runs. */
static int mdev_open(vfs_inode_t *in, vfs_file_t *file, int flags)
{
	uint64_t f = spin_lock_irq(&dev_lock);
	mdev_t *d = dev_find(in->rdev);
	int up = d && in->fops == &d->ops && d->mod->state == LIVE;
	if (up) { d->opens++; d->mod->refs++; }
	spin_unlock_irq(&dev_lock, f);
	if (!up) return -ENODEV;
	int r = d->open ? d->open(in, file, flags) : 0;
	if (r) dev_put(d);
	return r;
}

static int mdev_close(vfs_file_t *file)
{
	/* the open file kept its device in place, gone or not */
	mdev_t *d = (mdev_t *)((char *)file->inode->fops - __builtin_offsetof(mdev_t, ops));
	int r = d->close ? d->close(file) : 0;
	dev_put(d);
	return r;
}

/* the caller is the init or exit that runs now, not a thread of another module */
static int mine(void) { return starting && starter == task_current(); }

int module_dev_add(const char *name, mode_t mode, dev_t rdev, const vfs_fops_t *ops)
{
	size_t l = strlen(name);
	if (!mine() || starting->state != COMING) return -EINVAL;
	if (!l || l >= sizeof(devs[0].name)) return -EINVAL;
	if (devfs_each(name_is, (void *)name)) return -EEXIST;
	uint64_t f = spin_lock_irq(&dev_lock);
	mdev_t *d = NULL;
	for (int i = 0; i < DEVS_MAX && !d; i++) if (!devs[i].mod) d = &devs[i];
	if (d) {
		d->mod = starting;
		d->gone = 1;                         /* not to be found yet */
		d->opens = 1;                        /* nor taken by another */
	}
	spin_unlock_irq(&dev_lock, f);
	if (!d) return -ENOMEM;
	memcpy(d->name, name, l + 1);
	d->rdev = rdev ? rdev : (dev_t)(DEV_MAJOR << 8 | (d - devs));
	d->open = ops->open;
	d->close = ops->close;
	/* made beside its place: an old node of the slot may be opened this moment, and
	 * must find mdev_open there, never the module's own */
	vfs_fops_t own = *ops;
	own.open = mdev_open;
	own.close = mdev_close;
	/* called without an open file, so nothing would keep their code in place */
	own.path_hold = NULL;
	own.path_release = NULL;
	own.punch_hole = NULL;
	own.fallocate = NULL;
	own.seek_data = NULL;
	own.alloc_bytes = NULL;
	d->ops = own;
	f = spin_lock_irq(&dev_lock);
	d->opens = 0;
	d->gone = 0;
	spin_unlock_irq(&dev_lock, f);
	devfs_add(d->name, S_IFCHR | (mode & 0777), 0, d->rdev, &d->ops);
	devfs_node_can_go(d->name);
	return 0;
}
EXPORT(module_dev_add);

static void dev_leave(mdev_t *d)
{
	devfs_del(d->name, d->rdev);
	uint64_t f = spin_lock_irq(&dev_lock);
	d->gone = 1;
	dev_settle(d);
	spin_unlock_irq(&dev_lock, f);
}

void module_dev_del(const char *name)
{
	if (!mine()) return;
	for (int i = 0; i < DEVS_MAX; i++)
		if (devs[i].mod && devs[i].mod == starting && !devs[i].gone && !strcmp(devs[i].name, name)) dev_leave(&devs[i]);
}
EXPORT(module_dev_del);

static void devs_drop(const module_t *m)
{
	for (int i = 0; i < DEVS_MAX; i++)
		if (devs[i].mod == m && !devs[i].gone) dev_leave(&devs[i]);
}

/* ---- what is loaded: /proc/modules, /sys/module, a panic ---- */

int module_view(int i, module_view_t *v)
{
	static const char *const states[] = { "", "coming", "live", "going" };
	if (i < 0 || i >= MODULES_MAX) return -1;
	const module_t *m = &modules[i];
	int s = __atomic_load_n(&m->state, __ATOMIC_ACQUIRE);
	if (s == FREE) return 0;
	memcpy(v->name, m->name, sizeof(v->name));
	v->size = m->total;
	v->born = m->born;
	v->refs = m->refs;
	v->permanent = !m->exit;
	v->state = states[s];
	return 1;
}

int modules_report(char *buf, size_t sz)
{
	module_view_t v;
	size_t n = 0;
	for (int i = 0, r; (r = module_view(i, &v)) >= 0; i++) {
		if (!r) continue;
		char line[128];
		int l = ksnprintf(line, sizeof(line), "%s %lu %d %s %s 0x0000000000000000\n", v.name, (unsigned long)v.size, v.refs,
		                  v.permanent ? "[permanent]," : "-", v.state[0] == 'l' ? "Live" : v.state[0] == 'c' ? "Loading" : "Unloading");
		if (l <= 0 || (size_t)l >= sizeof(line) || (size_t)l > sz - n) break;
		memcpy(buf + n, line, (size_t)l);
		n += (size_t)l;
	}
	return (int)n;
}

const char *module_of_addr(uint64_t addr, uint64_t *off)
{
	for (int i = 0; i < MODULES_MAX; i++) {
		const module_t *m = &modules[i];
		if (m->state == FREE || addr < m->base || addr - m->base >= m->total) continue;
		if (off) *off = addr - m->base;
		return m->name;
	}
	return NULL;
}
