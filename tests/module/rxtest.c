/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A small module, and the one userspace/test_modload.c loads: /dev/rxtest answers
 * a read with a line made of its data, its zeroed memory and insmod's options.
 *   ranix-module.sh rxtest.ko example/rxtest.c
 *   ranix-module.sh rxstay.ko example/rxtest.c -- -DSTAY      begins a thread, so it
 *                                                             cannot be taken away */
#include <kernel/hal.h>
#include <kernel/kprintf.h>
#include <kernel/lib/kfmt.h>
#include <kernel/lib/string.h>
#include <kernel/module.h>
#include <kernel/work.h>

#ifdef STAY
#define NAME "rxstay"
#else
#define NAME "rxtest"
#endif

static char options[64];                /* zeroed */
static volatile int number = 41;                /* data */
static volatile int zero[3000];                 /* more than a page of it */
static const char *const words[] = { "one", "two", "three" };   /* addresses in read-only data */

static int add_one(int v) { return v + 1; }
static int (*volatile step)(int) = add_one;

static ssize_t test_read(vfs_file_t *f, void *buf, size_t len)
{
	char line[128];
	int sum = 0;
	for (size_t i = 0; i < sizeof(zero) / sizeof(zero[0]); i++) sum += zero[i];
	int n = ksnprintf(line, sizeof(line), "%s %d %d %s [%s]\n", NAME, step(number), sum, words[2], options);
	if (n < 0 || (uint64_t)f->pos >= (uint64_t)n) return 0;
	size_t left = (size_t)n - (size_t)f->pos;
	if (len > left) len = left;
	if (copy_to_user(buf, line + f->pos, len)) return -EFAULT;
	f->pos += (off_t)len;
	return (ssize_t)len;
}

static const vfs_fops_t test_ops = { .read = test_read };

#ifdef STAY
static void thread(void *arg) { (void)arg; number = 41; }
#endif

static int start(const char *args)
{
	size_t n = strlen(args);
	if (n >= sizeof(options)) return -EINVAL;
	memcpy(options, args, n + 1);
	int r = module_dev_add(NAME, 0644, 0, &test_ops);
	if (r) return r;
#ifdef STAY
	return kthread_run(NAME, thread, NULL) < 0 ? -ENOMEM : 0;
#endif
	return strcmp(args, "fail") ? 0 : -ENODEV;      /* the device goes with the module */
}

static void stop(void) { }      /* no line: a test loads this thousands of times, and the log is short */
MODULE(NAME, "EUPL-1.2", start, stop);
