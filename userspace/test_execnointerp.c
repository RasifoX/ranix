/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * execve of a program whose interpreter (PT_INTERP) is missing fails with
 * ENOENT, as Linux's open_exec of the interpreter: what a shell prints when a
 * glibc program meets a system without glibc. It read EPERM ("Operation not
 * permitted"). An empty interpreter file is EIO, as Linux 5.15. FAIL lines,
 * then OK or FAIL. */
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__aarch64__)
#define MACHINE EM_AARCH64
#elif defined(__riscv)
#define MACHINE EM_RISCV
#else
#define MACHINE EM_X86_64
#endif

static int build(const char *path, const char *interp)
{
	unsigned char b[4096];
	memset(b, 0, sizeof b);
	Elf64_Ehdr *e = (Elf64_Ehdr *)b;
	memcpy(e->e_ident, ELFMAG, SELFMAG);
	e->e_ident[EI_CLASS] = ELFCLASS64; e->e_ident[EI_DATA] = ELFDATA2LSB; e->e_ident[EI_VERSION] = EV_CURRENT;
	e->e_type = ET_EXEC; e->e_machine = MACHINE; e->e_version = EV_CURRENT;
	e->e_entry = 0x400000 + 0x200; e->e_phoff = sizeof *e; e->e_ehsize = sizeof *e;
	e->e_phentsize = sizeof(Elf64_Phdr); e->e_phnum = 2;
	Elf64_Phdr *ph = (Elf64_Phdr *)(b + sizeof *e);
	size_t il = strlen(interp) + 1;
	ph[0].p_type = PT_INTERP; ph[0].p_flags = PF_R; ph[0].p_offset = 0x100; ph[0].p_vaddr = 0x400100;
	ph[0].p_filesz = ph[0].p_memsz = il; ph[0].p_align = 1;
	memcpy(b + 0x100, interp, il);
	ph[1].p_type = PT_LOAD; ph[1].p_flags = PF_R | PF_X; ph[1].p_offset = 0; ph[1].p_vaddr = 0x400000;
	ph[1].p_filesz = ph[1].p_memsz = 0x300; ph[1].p_align = 0x1000;
	b[0x200] = 0xeb; b[0x201] = 0xfe;   /* never runs: the loader is missing */
	int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0755);
	if (fd < 0) return -1;
	int ok = write(fd, b, 0x300) == 0x300;
	close(fd);
	return ok ? 0 : -1;
}

int main(void)
{
	int bad = 0;
	const char *p = "/tmp/execnointerp", *empty = "/tmp/execnointerp-ld";
	char *av[] = { (char *)p, NULL }, *ev[] = { NULL };
	if (build(p, "/nonexistent/ld-linux-x86-64.so.2")) { printf("FAIL build\nFAIL\n"); return 1; }
	errno = 0;
	execve(p, av, ev);
	if (errno != ENOENT) { printf("FAIL missing interpreter: errno %d (%s), want ENOENT\n", errno, strerror(errno)); bad = 1; }
	int fd = open(empty, O_CREAT | O_TRUNC | O_WRONLY, 0755);
	if (fd >= 0) close(fd);
	if (build(p, empty)) { printf("FAIL build 2\n"); bad = 1; }
	errno = 0;
	execve(p, av, ev);
	if (errno != EIO) { printf("FAIL empty interpreter: errno %d (%s), want EIO\n", errno, strerror(errno)); bad = 1; }
	unlink(p); unlink(empty);
	printf(bad ? "FAIL\n" : "OK\n");
	return bad;
}
