/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * table.c: what the PE side of a Windows process calls in glibc. Used by
 * unix/host on Ranix and by the stand-in on Linux.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include "table.h"

static RX_SYSV void *unix_open(const char *path) { return dlopen(path, RTLD_NOW | RTLD_GLOBAL); }
static RX_SYSV void *unix_sym(void *lib, const char *name) { return dlsym(lib ? lib : RTLD_DEFAULT, name); }
static RX_SYSV const char *unix_error(void) { return dlerror(); }

struct startarg { void (RX_SYSV *entry)(void *); void *arg; };

static void *thread_main(void *p)
{
	struct startarg a = *(struct startarg *)p;
	free(p);
	a.entry(a.arg);
	return NULL;
}

static RX_SYSV int unix_thread(void (RX_SYSV *entry)(void *), void *arg, uint64_t stack)
{
	pthread_attr_t at;
	pthread_t t;
	struct startarg *a = malloc(sizeof *a);
	if (!a) return ENOMEM;
	*a = (struct startarg){ entry, arg };
	pthread_attr_init(&at);
	pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
	pthread_attr_setstacksize(&at, stack < 0x20000 ? 0x20000 : stack);
	int e = pthread_create(&t, &at, thread_main, a);
	pthread_attr_destroy(&at);
	if (e) free(a);
	return e;
}

static RX_SYSV int unix_stack(void **low, void **high)
{
	pthread_attr_t at;
	size_t n;
	int e = pthread_getattr_np(pthread_self(), &at);
	if (e) return e;
	e = pthread_attr_getstack(&at, low, &n);
	*high = (char *)*low + n;
	pthread_attr_destroy(&at);
	return e;
}

const rx_unix_t *unix_table(const char *dir)
{
	static rx_unix_t t = { sizeof t, RX_UNIX_VERSION, unix_open, unix_sym, unix_error, unix_thread, 0, unix_stack };
	t.unixdir = dir;
	return &t;
}
