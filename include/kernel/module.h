/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_MODULE_H
#define KERNEL_MODULE_H

#include <uapi/types.h>
#include <kernel/config.h>
#include <kernel/errno.h>
#include <kernel/export.h>
#include <kernel/vfs.h>

/*
 * Kernel code loaded from a file (CONFIG_MODULE_LOAD, docs/MODULES.md). It runs
 * with all of the kernel's rights, so a file is taken only from a process that
 * may do anything (CAP_SYS_MODULE), and only when it was built for exactly this
 * kernel. kernel/module.c.
 */

#define MODULE_MAGIC     "RanixMod"
#define MODULE_NAME_MAX  32
#define MODULE_ARGS_MAX  1024
#define MODULE_INFO_SECTION ".ranix_module"

struct module_info {
	char magic[8];
	char build[64];                      /* the kernel it is for: ranix_build_id, no NUL */
	char name[MODULE_NAME_MAX];          /* a-z 0-9 _ */
	char licence[32];
	/* 0, or -errno: then nothing the module started may be left. args is what
	 * insmod was given, gone after the call. */
	int  (*init)(const char *args);
	/* no timer, thread, interrupt or work of the module may be left when it
	 * returns. NULL: the module cannot be taken away. */
	void (*exit)(void);
};

#ifdef MODULE_BUILD_ID
/* once in a module */
#define MODULE(mod_name, mod_licence, init_fn, exit_fn) \
	static const struct module_info __module_info \
	__attribute__((used, section(MODULE_INFO_SECTION))) = { \
		.magic = MODULE_MAGIC, .build = MODULE_BUILD_ID, .name = mod_name, \
		.licence = mod_licence, .init = init_fn, .exit = exit_fn }
#endif

/* A device node of the module, only from its init (del: from init or exit). An open file keeps
 * the module loaded; what is left at the end of the module is taken away. ops is
 * copied. rdev 0: a number is chosen. 0 or -errno. */
int  module_dev_add(const char *name, mode_t mode, dev_t rdev, const vfs_fops_t *ops);
void module_dev_del(const char *name);

#if IS_ENABLED(CONFIG_MODULE_LOAD)
/* 1: the file is for this loader (relocatable), and *ret is the answer */
int  module_is_file(const void *image, size_t len);
long module_load_image(const void *image, size_t len, const char *args);
long module_unload(const char *name, unsigned flags);
int  modules_report(char *buf, size_t sz);              /* /proc/modules */
/* the name of the module that has addr, and the distance from its code's start */
const char *module_of_addr(uint64_t addr, uint64_t *off);
/* the i-th place of the table: 1 with a loaded module there, 0 empty, -1 past the end */
typedef struct {
	char   name[MODULE_NAME_MAX];
	size_t size;
	uint64_t born;                                  /* ino_serial of this load */
	int    refs, permanent;
	const char *state;                              /* "live", "coming", "going" */
} module_view_t;
int  module_view(int i, module_view_t *v);
int  module_name_builtin(const char *name);             /* kernel/fs/sysfs.c */
/* the bytes a relocation of this type writes, -1 for one that is not known; then
 * the write: 0, or -1 when value (symbol + addend) does not fit. arch/ARCH/module.c */
int  arch_module_reloc_width(uint32_t type);
int  arch_module_relocate(uint64_t place, uint32_t type, uint64_t value);
extern int modules_disabled;                            /* kernel.modules_disabled: never back to 0 */
#define MODULE_FILE_BYTES_MAX (128UL << 20)
#define MODULE_MEM_BYTES_MAX  (64UL << 20)
#else
#define modules_disabled 0
#define MODULE_FILE_BYTES_MAX 0UL
static inline int  module_is_file(const void *image, size_t len) { (void)image; (void)len; return 0; }
static inline long module_load_image(const void *image, size_t len, const char *args) { (void)image; (void)len; (void)args; return -ENOEXEC; }
static inline long module_unload(const char *name, unsigned flags) { (void)name; (void)flags; return -ENOENT; }
static inline int  modules_report(char *buf, size_t sz) { (void)buf; (void)sz; return 0; }
static inline const char *module_of_addr(uint64_t addr, uint64_t *off) { (void)addr; (void)off; return NULL; }
#endif

#endif
