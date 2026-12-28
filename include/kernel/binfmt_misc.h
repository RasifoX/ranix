/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Programs that an interpreter named by root runs: kernel/fs/binfmt_misc.c */
#ifndef KERNEL_BINFMT_MISC_H
#define KERNEL_BINFMT_MISC_H

struct vfs_file;

#define BINFMT_MISC_HEAD  127   /* what a rule can look at of a file, from its start */

#define BINFMT_MISC_INTERP 128  /* its path is shorter */

#define BINFMT_MISC_ARGV0 1     /* P: the interpreter gets the caller's argv[0] too, after the path */
#define BINFMT_MISC_OPEN  2     /* O: it finds the file open, AT_EXECFD says where */
#define BINFMT_MISC_CREDS 4     /* C: the new ids are those the file gives, not the interpreter */
#define BINFMT_MISC_FIXED 8     /* F: the interpreter is the file it was when the rule was made */

typedef struct {
	char             interp[BINFMT_MISC_INTERP];   /* its path */
	struct vfs_file *file;      /* with BINFMT_MISC_FIXED, a reference */
	unsigned         flags;
} binfmt_misc_t;

extern int binfmt_misc_active;  /* 0: no file has one */
int  binfmt_misc_find(const char *head, const char *path, binfmt_misc_t *u);   /* 1: yes */
void binfmt_misc_register(void);

#endif
