/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Kernel code from a file (CONFIG_MODULE_LOAD, docs/MODULES.md): a module loads once,
 * answers through its device, stays while that is open and leaves; two loaders at
 * once make one module; a module that does not start leaves nothing; files that are
 * broken anywhere are refused and the kernel goes on; so is a Linux module, one for
 * another kernel, and any caller without CAP_SYS_MODULE; and after
 * kernel.modules_disabled nothing is loaded or taken away.
 * "OK" where there is no module to load or no loader. LAST in a run: it ends with
 * modules_disabled set. */
#define _GNU_SOURCE
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int bad;
#define BAD(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); bad = 1; } while (0)
#define T(cond, ...) do { if (!(cond)) BAD(__VA_ARGS__); } while (0)

static unsigned char *mod;
static size_t len;

static int load(const void *p, size_t n, const char *args) { return syscall(SYS_init_module, p, n, args) ? errno : 0; }
static int drop(const char *name) { return syscall(SYS_delete_module, name, O_NONBLOCK) ? errno : 0; }

static unsigned char *whole(const char *path, size_t *n)
{
	struct stat st;
	int fd = open(path, O_RDONLY);
	if (fd < 0 || fstat(fd, &st)) return NULL;
	unsigned char *p = malloc((size_t)st.st_size + 1);
	*n = 0;
	for (ssize_t r; *n < (size_t)st.st_size && (r = read(fd, p + *n, (size_t)st.st_size - *n)) > 0; ) *n += (size_t)r;
	close(fd);
	return p;
}

static int file_has(const char *path, const char *text)
{
	char b[4096];
	int fd = open(path, O_RDONLY);
	if (fd < 0) return 0;
	ssize_t n = read(fd, b, sizeof b - 1);
	close(fd);
	b[n > 0 ? n : 0] = 0;
	return strstr(b, text) != NULL;
}

/* a changed copy must not load; what it is refused with is one of these */
static int refused(const void *p, size_t n)
{
	int e = load(p, n, "");
	if (!e) drop("rxtest");
	return e == ENOEXEC || e == ENOENT || e == ENOMEM;
}

static Elf64_Shdr *section(unsigned char *m, unsigned type, const char *name)
{
	Elf64_Ehdr *h = (void *)m;
	Elf64_Shdr *s = (void *)(m + h->e_shoff);
	const char *names = (char *)m + s[h->e_shstrndx].sh_offset;
	for (int i = 1; i < h->e_shnum; i++)
		if (s[i].sh_type == type && (!name || !strcmp(names + s[i].sh_name, name))) return &s[i];
	printf("FAIL no section %u %s\n", type, name ? name : "");
	exit(1);
}

static void broken_files(void)
{
	unsigned char *m = malloc(len);
	Elf64_Ehdr *h = (void *)m;
	int n = 0;
#define TRY(what, ...) do { memcpy(m, mod, len); __VA_ARGS__; n++; T(refused(m, len), "%s: loaded, or %s", what, strerror(errno)); } while (0)
	static const uint64_t odd[] = { 1, 7, 8, 0x7fffffff, 0xffffffff, 1UL << 32, 1UL << 62, ~0UL >> 1, ~0UL - 63, ~0UL - 7, ~0UL };
#define ODD (sizeof odd / sizeof odd[0])
	/* the file's header */
	TRY("32-bit", h->e_ident[EI_CLASS] = ELFCLASS32);
	TRY("big-endian", h->e_ident[EI_DATA] = ELFDATA2MSB);
	TRY("another machine", h->e_machine = EM_AARCH64);
	TRY("an executable", h->e_type = ET_EXEC);
	TRY("a small section header", h->e_shentsize = 32);
	TRY("no sections", h->e_shnum = 0);
	TRY("too many sections", h->e_shnum = 0xfeff);
	TRY("reserved section count", h->e_shnum = 0xffff);
	TRY("no section names", h->e_shstrndx = 0);
	TRY("section names past the end", h->e_shstrndx = h->e_shnum);
	for (size_t i = 0; i < ODD; i++) TRY("section headers elsewhere", h->e_shoff = odd[i]);
	/* every section's own numbers */
	h = (void *)mod;
	int sections = h->e_shnum;
	h = (void *)m;
#define SEC(i) (((Elf64_Shdr *)(m + h->e_shoff))[i])
	for (int k = 1; k < sections; k++) {
		memcpy(m, mod, len);
		int type = (int)SEC(k).sh_type, alloc = (SEC(k).sh_flags & SHF_ALLOC) != 0, sized = SEC(k).sh_size != 0;
		for (size_t i = 3; i < ODD; i++) {
			if (type != SHT_NOBITS) TRY("a section outside the file", SEC(k).sh_offset = odd[i]);
			TRY("a section too large", SEC(k).sh_size = odd[i] & ~7UL);
		}
		TRY("a section's name outside the names", SEC(k).sh_name = 0x7fffffff);
		if (alloc) {
			TRY("alignment that is none", SEC(k).sh_addralign = 3);
			TRY("alignment above a page", SEC(k).sh_addralign = 1UL << 40);
			TRY("thread-local", SEC(k).sh_flags |= SHF_TLS);
			TRY("compressed", SEC(k).sh_flags |= SHF_COMPRESSED);
			TRY("writable code", SEC(k).sh_flags |= SHF_WRITE | SHF_EXECINSTR);
		}
		if (type == SHT_RELA && sized) {
			TRY("relocations of another size", SEC(k).sh_entsize = 16);
			TRY("relocations for no section", SEC(k).sh_info = (Elf64_Word)sections);
			TRY("relocations for section 0xffffffff", SEC(k).sh_info = 0xffffffff);
			TRY("relocations without addends", SEC(k).sh_type = SHT_REL);
			TRY("half a relocation", SEC(k).sh_size -= 8);
			Elf64_Rela *r;
#define RELA (r = (void *)(m + SEC(k).sh_offset))
			for (size_t i = 3; i < ODD; i++) TRY("a relocation outside its section", RELA; r->r_offset = odd[i]);
			TRY("a relocation half outside", RELA; r->r_offset = SEC(SEC(k).sh_info).sh_size - 1);
			TRY("symbol 0xffffffff", RELA; r->r_info = ELF64_R_INFO(0xffffffffUL, R_X86_64_64));
			TRY("the symbol after the last", RELA; r->r_info = ELF64_R_INFO(SEC(SEC(k).sh_link).sh_size / 24, R_X86_64_64));
			TRY("a relocation type there is not", RELA; r->r_info = ELF64_R_INFO(1UL, 250));
			TRY("a value too far", RELA; r->r_info = ELF64_R_INFO(ELF64_R_SYM(r->r_info), R_X86_64_PC32); r->r_addend = 1L << 40);
		}
	}
	/* symbols */
	Elf64_Sym *s;
#define SYMS (s = (void *)(m + section(m, SHT_SYMTAB, NULL)->sh_offset))
#define NSYMS (section(m, SHT_SYMTAB, NULL)->sh_size / sizeof(Elf64_Sym))
	memcpy(m, mod, len);
	SYMS;
	size_t undef = 0, defined = 0;
	for (size_t i = 1; i < NSYMS; i++) {
		if (s[i].st_shndx == SHN_UNDEF && !undef) undef = i;
		if (s[i].st_shndx && s[i].st_shndx < 0xff00 && !defined) defined = i;
	}
	T(undef && defined, "symbols to break");
	TRY("a symbol in no section", SYMS; s[defined].st_shndx = 0xfe00);
	TRY("a common symbol", SYMS; s[defined].st_shndx = SHN_COMMON);
	TRY("a symbol past its section", SYMS; s[defined].st_value = ~0UL);
	TRY("a symbol's name outside the strings", SYMS; s[undef].st_name = 0xfffffff0);
	TRY("a symbol the kernel does not give", SYMS; s[undef].st_name++);
	TRY("strings without an end", Elf64_Shdr *y = section(m, SHT_SYMTAB, NULL); m[SEC(y->sh_link).sh_offset + SEC(y->sh_link).sh_size - 1] = 'x');
	TRY("symbols without strings", section(m, SHT_SYMTAB, NULL)->sh_link = 0xffffffff);
	TRY("symbols of another size", section(m, SHT_SYMTAB, NULL)->sh_entsize = 16);
	TRY("two symbol tables", section(m, SHT_STRTAB, NULL)->sh_type = SHT_SYMTAB);
	/* Ranix's own section: magic 8, build 64, name 32, licence 32, init, exit */
#define INFO (m + section(m, SHT_PROGBITS, ".ranix_module")->sh_offset)
	TRY("no magic", INFO[0] ^= 1);
	TRY("another kernel's", INFO[8] ^= 1);
	TRY("another kernel's, last digit", INFO[71] ^= 1);
	TRY("no name", INFO[72] = 0);
	TRY("a name with a slash", INFO[73] = '/');
	TRY("a name without an end", memset(INFO + 72, 'a', 32));
	TRY("a licence without an end", memset(INFO + 104, 'a', 32));
	TRY("a short section of its own", section(m, SHT_PROGBITS, ".ranix_module")->sh_size -= 8);
	/* its init outside the code */
	Elf64_Shdr *ri = section(mod, SHT_RELA, ".rela.ranix_module");
	TRY("init not in the code", ((Elf64_Rela *)(m + ri->sh_offset))[0].r_addend = 1L << 30);
	/* cut short: at every header's edge and between */
	Elf64_Shdr *sh = (void *)(mod + ((Elf64_Ehdr *)mod)->e_shoff);
	for (int k = 0; k < sections; k++)
		for (int d = -1; d <= 1; d++) {
			size_t at[] = { ((Elf64_Ehdr *)mod)->e_shoff + (size_t)k * 64, sh[k].sh_offset, sh[k].sh_offset + (sh[k].sh_type == SHT_NOBITS ? 0 : sh[k].sh_size) };
			for (int j = 0; j < 3; j++)
				if (at[j] + (size_t)d < len) { n++; T(refused(mod, at[j] + (size_t)d), "cut at %zu: %s", at[j] + (size_t)d, strerror(errno)); }
		}
	for (size_t c = 0; c < len; c += c < 256 ? 7 : 613) { n++; T(refused(mod, c), "cut at %zu: %s", c, strerror(errno)); }
	/* the same through a file */
	int fd = memfd_create("m", 0);
	T(write(fd, mod, len / 2) == (ssize_t)(len / 2), "memfd");
	T(syscall(SYS_finit_module, fd, "", 0) == -1 && errno == ENOEXEC, "half a file: %s", strerror(errno));
	close(fd);
	fprintf(stderr, "%d broken files\n", n);
	free(m);
}

static pthread_barrier_t gate;
static void *racer(void *res)
{
	pthread_barrier_wait(&gate);
	*(int *)res = load(mod, len, "");
	return NULL;
}

static volatile int opening = 1;
static void *opener(void *res)          /* an open file holds the module, or finds no device */
{
	char b[64];
	while (opening) {
		int fd = open("/dev/rxtest", O_RDONLY);
		if (fd < 0) continue;
		ssize_t n = read(fd, b, sizeof b);
		if (n != 21 || memcmp(b, "rxtest 42 0 three []\n", 21)) *(int *)res = 1;
		else ++*(int *)((char *)res + sizeof(int));
		close(fd);
	}
	return NULL;
}

static long free_kb(void)
{
	char b[4096], *p;
	int fd = open("/proc/meminfo", O_RDONLY);
	ssize_t n = read(fd, b, sizeof b - 1);
	close(fd);
	b[n > 0 ? n : 0] = 0;
	return (p = strstr(b, "MemFree:")) ? atol(p + 8) : 0;
}

static int as_nobody(void)
{
	if (setgid(65534) || setuid(65534)) return 2;
	return load(mod, len, "") == EPERM && drop("rxtest") == EPERM ? 0 : 1;
}
static int in_user_ns(void)      /* every capability there, none here */
{
	if (unshare(CLONE_NEWUSER)) return 0;
	return load(mod, len, "") == EPERM && drop("rxtest") == EPERM ? 0 : 1;
}
static int child(int (*fn)(void))
{
	int st = 0;
	pid_t p = fork();
	if (!p) _exit(fn());
	waitpid(p, &st, 0);
	return st;
}

int main(void)
{
	char line[256];
	size_t n;
	mod = whole("/bin/rxtest.ko", &len);
	if (!mod) { fprintf(stderr, "no /bin/rxtest.ko: skipped\n"); puts("OK"); return 0; }
	if (access("/proc/sys/kernel/modules_disabled", F_OK)) { fprintf(stderr, "no module loader: skipped\n"); puts("OK"); return 0; }

	int e = load(mod, len, "a=1 b");
	if (e) { BAD("load: %s", strerror(e)); return 1; }
	T(load(mod, len, "") == EEXIST, "a second time: %s", strerror(errno));
	int fd = open("/dev/rxtest", O_RDONLY);
	ssize_t r = fd < 0 ? -1 : read(fd, line, sizeof line - 1);
	line[r > 0 ? r : 0] = 0;
	T(!strcmp(line, "rxtest 42 0 three [a=1 b]\n"), "/dev/rxtest: %s %s", line, r < 0 ? strerror(errno) : "");
	T(file_has("/proc/modules", "rxtest ") && file_has("/proc/modules", " 1 - Live 0x0000000000000000"), "/proc/modules");
	T(file_has("/sys/module/rxtest/initstate", "live\n") && file_has("/sys/module/rxtest/refcnt", "1\n"), "/sys/module/rxtest");
	T(drop("rxtest") == EAGAIN, "taken away while open: %s", strerror(errno));
	int held = open("/dev/rxtest", O_PATH);
	close(fd);
	T(!child(as_nobody), "without the capability");
	T(!child(in_user_ns), "in a user namespace of its own");
	T(!drop("rxtest"), "drop: %s", strerror(errno));
	T(drop("rxtest") == ENOENT && access("/dev/rxtest", F_OK) && access("/sys/module/rxtest", F_OK) &&
	  !file_has("/proc/modules", "rxtest"), "something of it is left");
	/* its node, still held: no code of the module may run through it */
	snprintf(line, sizeof line, "/proc/self/fd/%d", held);
	fd = open(line, O_RDONLY);
	T(fd < 0, "the device of a module that left was opened");
	close(held);

	T(load(mod, len, "fail") == ENODEV, "a module that does not start: %s", strerror(errno));
	T(access("/dev/rxtest", F_OK) && access("/sys/module/rxtest", F_OK), "a module that did not start left something");
	T(load(mod, len, NULL) == EFAULT, "unreadable options: %s", strerror(errno));
	char *longer = calloc(1, 5000);
	memset(longer, 'x', 4999);
	T(load(mod, len, longer) == EINVAL, "options without end: %s", strerror(errno));

	broken_files();                         /* and once more, for what the first round kept */
	long before = free_kb();
	broken_files();
	T(free_kb() > before - 1024, "broken files cost %ld KB", before - free_kb());

	unsigned char *lx = whole("/bin/linux.ko", &n);
	if (lx) T(load(lx, n, "") == ENOEXEC, "a Linux module: %s", strerror(errno));
	else fprintf(stderr, "no /bin/linux.ko\n");

	/* two loaders at once, then a loader against one that takes away */
	for (int i = 0; i < 200 && !bad; i++) {
		pthread_t t;
		int a = 0, b;
		pthread_barrier_init(&gate, NULL, 2);
		pthread_create(&t, NULL, racer, &a);
		pthread_barrier_wait(&gate);
		b = i & 1 ? load(mod, len, "") : drop("rxtest");
		pthread_join(t, NULL);
		if (i & 1) T((!a && b == EEXIST) || (!b && a == EEXIST), "two loaders: %d %d", a, b);
		else       T(!a && (!b || b == ENOENT), "a loader and an unloader: %d %d", a, b);
		drop("rxtest");
		pthread_barrier_destroy(&gate);
	}
	/* opened and read all the time while it comes and goes */
	pthread_t t;
	int seen[2] = { 0, 0 }, took = 0;
	pthread_create(&t, NULL, opener, seen);
	time_t end = time(NULL) + 4;
	for (int i = 0; time(NULL) < end && !bad; i++) {
		T(!load(mod, len, ""), "load beside an opener: %s", strerror(errno));
		if (i % 4 == 0) sched_yield();
		while ((e = drop("rxtest")) == EAGAIN) { took++; sched_yield(); }
		T(!e, "drop beside an opener: %s", strerror(e));
	}
	opening = 0;
	pthread_join(t, NULL);
	T(!seen[0], "a read beside loads and drops");
	fprintf(stderr, "%d reads while it came and went, %d times in use\n", seen[1], took);
	T(!load(mod, len, ""), "load after all that: %s", strerror(errno));
	T(file_has("/dev/rxtest", "rxtest 42 0 three []\n"), "/dev/rxtest after all that");

	unsigned char *stay = whole("/bin/rxstay.ko", &n);
	if (stay) {
		T(!load(stay, n, ""), "rxstay: %s", strerror(errno));
		T(drop("rxstay") == EBUSY, "one that began a thread: %s", strerror(errno));
		T(file_has("/proc/modules", "rxstay ") && file_has("/proc/modules", "[permanent],"), "/proc/modules of rxstay");
		T(file_has("/dev/rxstay", "rxstay 42"), "/dev/rxstay");
	}

	fd = open("/proc/sys/kernel/modules_disabled", O_RDWR);
	T(fd >= 0 && write(fd, "0\n", 2) == -1 && errno == EINVAL, "0 in modules_disabled");
	T(write(fd, "1\n", 2) == 2, "modules_disabled: %s", strerror(errno));
	T(write(fd, "0\n", 2) == -1 && file_has("/proc/sys/kernel/modules_disabled", "1"), "modules_disabled taken back");
	T(drop("rxtest") == EPERM && load(mod, len, "") == EPERM, "after modules_disabled: %s", strerror(errno));
	T(file_has("/dev/rxtest", "rxtest 42"), "what was loaded goes on");
	puts(bad ? "FAIL" : "OK");
	return bad;
}
