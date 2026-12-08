/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Landlock's user ABI, as Linux's include/uapi/linux/landlock.h (the same
 * numbers and layouts: programs built for Linux use it unchanged). */
#ifndef UAPI_LANDLOCK_H
#define UAPI_LANDLOCK_H

#include <uapi/types.h>

struct landlock_ruleset_attr {
	uint64_t handled_access_fs;
	uint64_t handled_access_net;   /* ABI 4; must be 0 here */
	uint64_t scoped;               /* ABI 6; must be 0 here */
};

#define LANDLOCK_CREATE_RULESET_VERSION   (1U << 0)

#define LANDLOCK_RULE_PATH_BENEATH        1

struct landlock_path_beneath_attr {
	uint64_t allowed_access;
	int32_t  parent_fd;
} __attribute__((packed));

#define LANDLOCK_ACCESS_FS_EXECUTE        (1ULL << 0)
#define LANDLOCK_ACCESS_FS_WRITE_FILE     (1ULL << 1)
#define LANDLOCK_ACCESS_FS_READ_FILE      (1ULL << 2)
#define LANDLOCK_ACCESS_FS_READ_DIR       (1ULL << 3)
#define LANDLOCK_ACCESS_FS_REMOVE_DIR     (1ULL << 4)
#define LANDLOCK_ACCESS_FS_REMOVE_FILE    (1ULL << 5)
#define LANDLOCK_ACCESS_FS_MAKE_CHAR      (1ULL << 6)
#define LANDLOCK_ACCESS_FS_MAKE_DIR       (1ULL << 7)
#define LANDLOCK_ACCESS_FS_MAKE_REG       (1ULL << 8)
#define LANDLOCK_ACCESS_FS_MAKE_SOCK      (1ULL << 9)
#define LANDLOCK_ACCESS_FS_MAKE_FIFO      (1ULL << 10)
#define LANDLOCK_ACCESS_FS_MAKE_BLOCK     (1ULL << 11)
#define LANDLOCK_ACCESS_FS_MAKE_SYM       (1ULL << 12)
#define LANDLOCK_ACCESS_FS_REFER          (1ULL << 13)   /* ABI 2 */
#define LANDLOCK_ACCESS_FS_TRUNCATE       (1ULL << 14)   /* ABI 3 */

/* the rights a rule on a regular file (not a directory) may grant */
#define LANDLOCK_ACCESS_FS_FILE_RIGHTS (LANDLOCK_ACCESS_FS_EXECUTE | LANDLOCK_ACCESS_FS_WRITE_FILE | \
                                        LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_TRUNCATE)

#endif
