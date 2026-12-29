/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What kernel/firmware.c takes from the kernel, for tests/host_firmware.c */
#define KERN_WARN ""
#define kprintf(...) ((void)printf(__VA_ARGS__))
typedef struct { off_t size; } vfs_stat_t;
static int vfs_stat(const char *p, vfs_stat_t *s) { struct stat st; int r = stat(p, &st); s->size = st.st_size; return r; }
static int vfs_open(const char *p, int f, int m) { return open(p, f, m); }
static ssize_t vfs_kread_fd(int fd, void *b, size_t n) { return read(fd, b, n > 5000 ? 5000 : n); }
static void vfs_close(int fd) { close(fd); }
void *kmalloc(size_t n) { return malloc(n); }
void *kmalloc_buf(size_t n) { return malloc(n); }
void  kfree(void *p) { free(p); }
