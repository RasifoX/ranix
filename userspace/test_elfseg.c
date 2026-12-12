/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* exec checks every PT_LOAD before mapping it, as Linux load_elf_binary: no
 * more file than memory (filesz > memsz), none with memory 0 and file bytes,
 * and, under PR_SET_MDWE, no segment both writable and executable. Small ELF
 * files are built here:
 * a good one must run (exit 42), the bad ones must not run at all.
 * x86_64. Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define BASE 0x400000UL
static const unsigned char code[] = { 0xb8, 0x3c, 0, 0, 0, 0xbf, 42, 0, 0, 0, 0x0f, 0x05 };  /* exit(42) */

/* text: one RX (or RWX) segment over the whole file; extra: a second PT_LOAD */
static int build(const char *path, unsigned text_flags, int extra, Elf64_Xword efile, Elf64_Xword emem)
{
	unsigned char f[0x1000];
	memset(f, 0, sizeof f);
	Elf64_Ehdr *h = (Elf64_Ehdr *)f;
	memcpy(h->e_ident, ELFMAG, SELFMAG);
	h->e_ident[EI_CLASS] = ELFCLASS64; h->e_ident[EI_DATA] = ELFDATA2LSB; h->e_ident[EI_VERSION] = EV_CURRENT;
	h->e_type = ET_EXEC; h->e_machine = EM_X86_64; h->e_version = EV_CURRENT;
	h->e_entry = BASE + 0x200; h->e_phoff = sizeof *h; h->e_ehsize = sizeof *h;
	h->e_phentsize = sizeof(Elf64_Phdr); h->e_phnum = extra ? 2 : 1;
	Elf64_Phdr *p = (Elf64_Phdr *)(f + sizeof *h);
	p[0] = (Elf64_Phdr){ .p_type = PT_LOAD, .p_flags = text_flags, .p_offset = 0, .p_vaddr = BASE,
	                     .p_paddr = BASE, .p_filesz = sizeof f, .p_memsz = sizeof f, .p_align = 0x1000 };
	if (extra)
		p[1] = (Elf64_Phdr){ .p_type = PT_LOAD, .p_flags = PF_R | PF_W, .p_offset = 0, .p_vaddr = BASE + 0x200000,
		                     .p_paddr = BASE + 0x200000, .p_filesz = efile, .p_memsz = emem, .p_align = 0x1000 };
	memcpy(f + 0x200, code, sizeof code);
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0755);
	if (fd < 0 || write(fd, f, sizeof f) != (ssize_t)sizeof f) return -1;
	close(fd);
	return 0;
}

/* exit status, or -1 when execve failed (the child reports 99) */
static int run(const char *path, int mdwe)
{
	pid_t c = fork();
	if (c == 0) {
		if (mdwe && prctl(65 /* PR_SET_MDWE */, 1 /* REFUSE_EXEC_GAIN */, 0, 0, 0) != 0) _exit(98);
		char *argv[] = { (char *)path, NULL }, *envp[] = { NULL };
		execve(path, argv, envp);
		_exit(99);
	}
	int st = 0;
	waitpid(c, &st, 0);
	if (!WIFEXITED(st)) return -2;
	return WEXITSTATUS(st) == 99 ? -1 : WEXITSTATUS(st);
}

int main(void)
{
	const char *path = "/tmp/test_elfseg.bin";
	int fails = 0, r;
	if (build(path, PF_R | PF_X, 0, 0, 0) || (r = run(path, 0)) != 42) { printf("FAIL a good ELF did not run (%d)\n", r); fails++; }
	if (build(path, PF_R | PF_X, 1, 0x100, 0x10) || (r = run(path, 0)) != -1) { printf("FAIL filesz > memsz ran (%d), Linux refuses it\n", r); fails++; }
	if (build(path, PF_R | PF_X, 1, 0x100, 0) || (r = run(path, 0)) != -1) { printf("FAIL memsz 0 with file bytes ran (%d)\n", r); fails++; }
	if (build(path, PF_R | PF_W | PF_X, 0, 0, 0) || (r = run(path, 0)) != 42) { printf("FAIL a W+X ELF without MDWE did not run (%d)\n", r); fails++; }
	if ((r = run(path, 1)) != -1) { printf("FAIL a W+X ELF ran under PR_SET_MDWE (%d)\n", r); fails++; }
	if (build(path, PF_R | PF_X, 0, 0, 0) || (r = run(path, 1)) != 42) { printf("FAIL a good ELF did not run under PR_SET_MDWE (%d)\n", r); fails++; }
	unlink(path);
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
