/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The kernel key retention service, as Linux has it, through the raw system
 * calls (no libkeyutils): add_key of "user", "logon" and "keyring" keys,
 * update in place, the special keyrings (thread, process, session, user,
 * user-session) made on demand, describe and read (a short buffer gets
 * nothing and the length), link/unlink/search/move with their errors, keyring
 * cycles refused, request_key without an upcall, revoke, timeouts, invalidate,
 * the permission mask and possession, per-user quotas, /proc/keys and
 * /proc/key-users, and what fork, threads and exec keep: the session keyring
 * is inherited, the thread keyring never, the process keyring only by threads.
 * Prints FAIL lines, then OK or FAIL. Run as root (it drops to uid 65534 in a
 * child for the quota and permission checks). */
#define _GNU_SOURCE
#include <errno.h>
#include <grp.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef SYS_add_key
#if defined(__x86_64__)
#define SYS_add_key 248
#define SYS_request_key 249
#define SYS_keyctl 250
#elif defined(__aarch64__)
#define SYS_add_key 217
#define SYS_request_key 218
#define SYS_keyctl 219
#endif
#endif

#define K_GET_ID   0
#define K_JOIN     1
#define K_UPDATE   2
#define K_REVOKE   3
#define K_SETPERM  5
#define K_DESCRIBE 6
#define K_CLEAR    7
#define K_LINK     8
#define K_UNLINK   9
#define K_SEARCH   10
#define K_READ     11
#define K_TIMEOUT  15
#define K_INVAL    21
#define K_MOVE     30

#define S_THREAD   -1
#define S_PROCESS  -2
#define S_SESSION  -3
#define S_USER     -4
#define S_USES     -5

static int fails;
#define FAIL(...) do { printf("FAIL: " __VA_ARGS__); printf("\n"); fails++; } while (0)

static long kc(int op, long a, long b, long c, long d) { return syscall(SYS_keyctl, op, a, b, c, d); }
static long addk(const char *t, const char *d, const void *p, size_t n, long ring)
{ return syscall(SYS_add_key, t, d, p, n, ring); }
static long reqk(const char *t, const char *d, const char *co, long dest)
{ return syscall(SYS_request_key, t, d, co, dest); }

/* r must be -1 with errno e */
#define ERR(r, e, what) do { long r_ = (r); int e_ = errno; \
	if (r_ != -1 || e_ != (e)) FAIL("%s: %ld errno %d, want -1 errno %d", what, r_, e_, (e)); } while (0)

static void want_desc(long id, const char *want, const char *what)
{
	char b[512];
	memset(b, 0, sizeof b);
	long r = kc(K_DESCRIBE, id, (long)b, sizeof b, 0);
	if (r != (long)strlen(want) + 1 || strcmp(b, want) != 0)
		FAIL("%s: describe %ld '%s', want '%s'", what, r, b, want);
}

static int proc_line(long id, char *out, size_t n)
{
	char key[16], l[512];
	snprintf(key, sizeof key, "%08lx ", id);
	FILE *f = fopen("/proc/keys", "r");
	if (!f) return 0;
	int found = 0;
	while (fgets(l, sizeof l, f))
		if (strncmp(l, key, 9) == 0) { snprintf(out, n, "%s", l); found = 1; }
	fclose(f);
	return found;
}

static long g_thread_kr, g_process_kr;
static long th_thread, th_process;
static void *thread_fn(void *a)
{
	(void)a;
	th_thread = kc(K_GET_ID, S_THREAD, 0, 0, 0);
	th_process = kc(K_GET_ID, S_PROCESS, 0, 0, 0);
	return NULL;
}

/* exec'd: the session keyring came along, the thread and process ones not */
static int exec_check(long ses)
{
	int bad = 0;
	if (kc(K_GET_ID, S_SESSION, 0, 0, 0) != ses) { printf("FAIL: exec lost the session keyring\n"); bad = 1; }
	if (kc(K_GET_ID, S_THREAD, 0, 0, 0) != -1 || errno != ENOKEY) { printf("FAIL: exec kept the thread keyring\n"); bad = 1; }
	if (kc(K_GET_ID, S_PROCESS, 0, 0, 0) != -1 || errno != ENOKEY) { printf("FAIL: exec kept the process keyring\n"); bad = 1; }
	return bad;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc == 3 && strcmp(argv[1], "exec-check") == 0) return exec_check(atol(argv[2]));
	uid_t uid = getuid();
	gid_t gid = getgid();
	char want[256], b[512];

	if (kc(K_GET_ID, S_USER, 0, 0, 0) < 0 && errno == ENOSYS) { printf("FAIL: keyctl is ENOSYS\n"); return 1; }

	/* a fresh anonymous session keyring */
	long ses = kc(K_JOIN, 0, 0, 0, 0);
	if (ses <= 0) FAIL("join anonymous session: %ld errno %d", ses, errno);
	snprintf(want, sizeof want, "keyring;%u;%u;3f030000;_ses", uid, gid);
	want_desc(ses, want, "_ses");
	if (kc(K_GET_ID, S_SESSION, 0, 0, 0) != ses) FAIL("session id is not the joined one");

	/* user keyrings: made on demand, gid unset (shown as 65534), the
	 * user-session one links the user one */
	long ukr = kc(K_GET_ID, S_USER, 0, 0, 0), uskr = kc(K_GET_ID, S_USES, 0, 0, 0);
	snprintf(want, sizeof want, "keyring;%u;65534;1f3f0000;_uid.%u", uid, uid);
	want_desc(ukr, want, "user keyring");
	snprintf(want, sizeof want, "keyring;%u;65534;1f3f0000;_uid_ses.%u", uid, uid);
	want_desc(uskr, want, "user-session keyring");
	int32_t ids[16];
	long r = kc(K_READ, uskr, (long)ids, sizeof ids, 0);
	if (r < 4 || ids[0] != (int32_t)ukr) FAIL("user-session keyring does not link the user keyring (%ld)", r);

	/* thread and process keyrings: none until asked for with create */
	ERR(kc(K_GET_ID, S_THREAD, 0, 0, 0), ENOKEY, "thread keyring without create");
	ERR(kc(K_GET_ID, S_PROCESS, 0, 0, 0), ENOKEY, "process keyring without create");
	g_thread_kr = kc(K_GET_ID, S_THREAD, 1, 0, 0);
	g_process_kr = kc(K_GET_ID, S_PROCESS, 1, 0, 0);
	snprintf(want, sizeof want, "keyring;%u;%u;3f010000;_tid", uid, gid);
	want_desc(g_thread_kr, want, "_tid");
	snprintf(want, sizeof want, "keyring;%u;%u;3f010000;_pid", uid, gid);
	want_desc(g_process_kr, want, "_pid");

	/* user keys: add, describe, read, update in place */
	long k = addk("user", "k1", "abc", 3, S_SESSION);
	if (k <= 0) FAIL("add_key user: %ld errno %d", k, errno);
	snprintf(want, sizeof want, "user;%u;%u;3f010000;k1", uid, gid);
	want_desc(k, want, "user key");
	memset(b, 0, sizeof b);
	r = kc(K_READ, k, (long)b, sizeof b, 0);
	if (r != 3 || memcmp(b, "abc", 3)) FAIL("read: %ld '%s'", r, b);
	memcpy(b, "zz", 2);
	r = kc(K_READ, k, (long)b, 2, 0);
	if (r != 3 || memcmp(b, "zz", 2)) FAIL("read into a short buffer: %ld, buffer %.2s (want 3, untouched)", r, b);
	r = kc(K_DESCRIBE, k, (long)b, 4, 0);
	if (r != (long)strlen(want) + 1) FAIL("describe into a short buffer: %ld", r);
	if (addk("user", "k1", "abcd", 4, S_SESSION) != k) FAIL("add_key of the same description is not an update");
	if (kc(K_READ, k, 0, 0, 0) != 4) FAIL("updated length");
	if (kc(K_UPDATE, k, (long)"hello", 5, 0) != 0 || kc(K_READ, k, (long)b, sizeof b, 0) != 5 || memcmp(b, "hello", 5))
		FAIL("keyctl update");
	ERR(kc(K_UPDATE, k, (long)"", 0, 0), EINVAL, "update with nothing");

	/* add_key's errors */
	ERR(addk("user", "e", "", 0, S_SESSION), EINVAL, "user key without payload");
	ERR(addk("user", "", "x", 1, S_SESSION), EINVAL, "empty description");
	ERR(addk("keyring", ".x", NULL, 0, S_SESSION), EPERM, "keyring named with a dot");
	ERR(addk(".user", "x", "x", 1, S_SESSION), EPERM, "type with a dot");
	ERR(addk("nosuch", "x", "x", 1, S_SESSION), ENODEV, "unknown type");
	ERR(addk("keyring", "r9", "x", 1, S_SESSION), EINVAL, "keyring with payload");
	ERR(addk("user", "x", "x", 1, k), ENOTDIR, "add into a user key");
	ERR(addk("user", "x", "x", 1, 2), ENOKEY, "add into no key");

	/* logon keys: "service:" description, never readable */
	ERR(addk("logon", "nocolon", "x", 1, S_SESSION), EINVAL, "logon without service prefix");
	long lg = addk("logon", "svc:abc", "secret", 6, S_SESSION);
	snprintf(want, sizeof want, "logon;%u;%u;3d010000;svc:abc", uid, gid);
	want_desc(lg, want, "logon key");
	ERR(kc(K_READ, lg, (long)b, sizeof b, 0), EOPNOTSUPP, "read of a logon key");

	/* keyrings: link, read, search, cycles, unlink, move, clear */
	long r1 = addk("keyring", "r1", NULL, 0, S_SESSION);
	long r1b = addk("keyring", "r1", NULL, 0, S_SESSION);
	if (r1 <= 0 || r1b <= 0 || r1b == r1) FAIL("a second keyring of a name is a new keyring: %ld %ld", r1, r1b);
	if (kc(K_LINK, k, r1b, 0, 0) != 0) FAIL("link: errno %d", errno);
	r = kc(K_READ, r1b, (long)ids, sizeof ids, 0);
	if (r != 4 || ids[0] != (int32_t)k) FAIL("keyring read: %ld", r);
	ERR(kc(K_LINK, ses, r1b, 0, 0), EDEADLK, "link a keyring under itself");
	ERR(kc(K_LINK, r1b, k, 0, 0), ENOTDIR, "link into a user key");
	ERR(kc(K_CLEAR, k, 0, 0, 0), ENOTDIR, "clear a user key");
	if (kc(K_SEARCH, S_SESSION, (long)"user", (long)"k1", 0) != k) FAIL("search k1");
	if (kc(K_SEARCH, S_SESSION, (long)"keyring", (long)"_ses", 0) != ses) FAIL("search finds the top keyring itself");
	ERR(kc(K_SEARCH, S_SESSION, (long)"user", (long)"none", 0), ENOKEY, "search for a missing key");
	if (kc(K_UNLINK, k, r1b, 0, 0) != 0) FAIL("unlink");
	ERR(kc(K_UNLINK, k, r1b, 0, 0), ENOENT, "unlink what is not linked");
	if (kc(K_MOVE, k, S_SESSION, r1b, 0) != 0) FAIL("move: errno %d", errno);
	if (kc(K_READ, r1b, (long)ids, sizeof ids, 0) != 4 || ids[0] != (int32_t)k) FAIL("moved key not in the target");
	if (kc(K_SEARCH, r1b, (long)"user", (long)"k1", 0) != k) FAIL("search in the target keyring");
	if (kc(K_SEARCH, S_SESSION, (long)"user", (long)"k1", 0) != k) FAIL("search through a nested keyring");
	if (kc(K_MOVE, k, r1b, S_SESSION, 0) != 0) FAIL("move back");
	if (kc(K_LINK, lg, r1b, 0, 0) != 0 || kc(K_CLEAR, r1b, 0, 0, 0) != 0 || kc(K_READ, r1b, 0, 0, 0) != 0)
		FAIL("clear a keyring");

	/* request_key: found in the caller's keyrings, else ENOKEY (no upcall) */
	if (reqk("user", "k1", NULL, 0) != k) FAIL("request_key of an existing key");
	ERR(reqk("user", "none", NULL, 0), ENOKEY, "request_key of a missing key");
	if (reqk("user", "k1", NULL, r1b) != k || kc(K_READ, r1b, 0, 0, 0) != 4) FAIL("request_key links into dest");

	/* special ids that are no keyring here */
	ERR(kc(K_GET_ID, 0, 0, 0, 0), EINVAL, "key id 0");
	ERR(kc(K_GET_ID, -6, 0, 0, 0), EINVAL, "group keyring");
	ERR(kc(K_GET_ID, -7, 0, 0, 0), ENOKEY, "request-key authorisation key");
	ERR(kc(K_GET_ID, 2, 0, 0, 0), ENOKEY, "a serial no key has");

	/* permissions: a possessed key is readable without the read bits; a
	 * mask with bits past the four classes is refused */
	ERR(kc(K_SETPERM, k, 0x40000000, 0, 0), EINVAL, "setperm with an unknown bit");
	if (kc(K_SETPERM, k, 0x3d010000, 0, 0) != 0) FAIL("setperm");
	if (kc(K_READ, k, (long)b, sizeof b, 0) != 5) FAIL("possessor read without the read bit: errno %d", errno);
	kc(K_SETPERM, k, 0x3f010000, 0, 0);

	/* revoke: the key stays but refuses use; /proc/keys shows R and expd */
	long kv = addk("user", "rv", "abc", 3, S_SESSION);
	if (kc(K_REVOKE, kv, 0, 0, 0) != 0) FAIL("revoke");
	ERR(kc(K_READ, kv, (long)b, sizeof b, 0), EKEYREVOKED, "read revoked");
	ERR(kc(K_DESCRIBE, kv, (long)b, sizeof b, 0), EKEYREVOKED, "describe revoked");
	ERR(kc(K_UPDATE, kv, (long)"x", 1, 0), EKEYREVOKED, "update revoked");
	ERR(kc(K_SEARCH, S_SESSION, (long)"user", (long)"rv", 0), EKEYREVOKED, "search revoked");
	ERR(kc(K_LINK, kv, r1b, 0, 0), EKEYREVOKED, "link revoked");
	if (!proc_line(kv, b, sizeof b) || strncmp(b + 9, "IR-Q---", 7) || !strstr(b, " expd ") || !strstr(b, " rv: 0"))
		FAIL("/proc/keys of a revoked key: %s", b);
	long kv2 = addk("user", "rv", "new", 3, S_SESSION);
	if (kv2 <= 0 || kv2 == kv) FAIL("add_key over a revoked key makes a new one");

	/* timeouts */
	long ke = addk("user", "ex", "abc", 3, S_SESSION);
	kc(K_TIMEOUT, ke, 7200, 0, 0);
	if (!proc_line(ke, b, sizeof b) || !strstr(b, "   2h ")) FAIL("/proc/keys timeout 2h: %s", b);
	kc(K_TIMEOUT, ke, 1, 0, 0);
	sleep(2);
	ERR(kc(K_READ, ke, (long)b, sizeof b, 0), EKEYEXPIRED, "read expired");
	ERR(kc(K_SEARCH, S_SESSION, (long)"user", (long)"ex", 0), EKEYEXPIRED, "search expired");
	if (!proc_line(ke, b, sizeof b) || !strstr(b, " expd ")) FAIL("/proc/keys of an expired key: %s", b);

	/* invalidate: gone at once */
	long ki = addk("user", "inv", "abc", 3, S_SESSION);
	if (kc(K_INVAL, ki, 0, 0, 0) != 0) FAIL("invalidate");
	ERR(kc(K_DESCRIBE, ki, (long)b, sizeof b, 0), ENOKEY, "describe invalidated");

	/* /proc/keys and /proc/key-users */
	snprintf(want, sizeof want, "%08lx I--Q---", k);
	if (!proc_line(k, b, sizeof b) || strncmp(b, want, strlen(want)) || !strstr(b, " perm 3f010000 ") ||
	    !strstr(b, " user      k1: 5\n"))
		FAIL("/proc/keys line: %s", b);
	if (!proc_line(ses, b, sizeof b) || !strstr(b, " keyring   _ses: ")) FAIL("/proc/keys session line: %s", b);
	FILE *f = fopen("/proc/key-users", "r");
	int seen = 0;
	char l[256];
	snprintf(want, sizeof want, "%5u: ", uid);
	while (f && fgets(l, sizeof l, f)) if (strncmp(l, want, strlen(want)) == 0) seen = 1;
	if (f) fclose(f);
	if (!seen) FAIL("/proc/key-users has no line for uid %u", uid);
	f = fopen("/proc/sys/kernel/keys/maxkeys", "r");
	if (!f || !fgets(l, sizeof l, f) || atoi(l) <= 0) FAIL("/proc/sys/kernel/keys/maxkeys");
	if (f) fclose(f);

	/* named session keyrings */
	long nk = kc(K_JOIN, (long)"test-keyring-named", 0, 0, 0);
	if (nk <= 0) FAIL("join a named session keyring");
	snprintf(want, sizeof want, "keyring;%u;%u;3f130000;test-keyring-named", uid, gid);
	want_desc(nk, want, "named session keyring");
	/* the name is only found where the user may search it: joining the
	 * session keyring already held returns 0; with no user search right
	 * in its mask a second join makes another */
	kc(K_SETPERM, nk, 0x3f1b0000, 0, 0);
	r = kc(K_JOIN, (long)"test-keyring-named", 0, 0, 0);
	if (r != 0) FAIL("joining the searchable named keyring again: %ld, want 0", r);
	kc(K_SETPERM, nk, 0x3f130000, 0, 0);
	r = kc(K_JOIN, (long)"test-keyring-named", 0, 0, 0);
	if (r <= 0 || r == nk) FAIL("joining an unsearchable named keyring again: %ld (first %ld)", r, nk);
	kc(K_INVAL, r, 0, 0, 0);
	ses = kc(K_JOIN, 0, 0, 0, 0);
	k = addk("user", "k1", "hello", 5, S_SESSION);

	/* fork: the session keyring is inherited, thread and process ones not */
	pid_t c = fork();
	if (c == 0) {
		int bad = 0;
		if (kc(K_GET_ID, S_SESSION, 0, 0, 0) != ses) { printf("FAIL: fork lost the session keyring\n"); bad = 1; }
		if (kc(K_GET_ID, S_THREAD, 0, 0, 0) != -1 || errno != ENOKEY) { printf("FAIL: fork kept the thread keyring\n"); bad = 1; }
		if (kc(K_GET_ID, S_PROCESS, 0, 0, 0) != -1 || errno != ENOKEY) { printf("FAIL: fork kept the process keyring\n"); bad = 1; }
		if (kc(K_READ, k, 0, 0, 0) != 5) { printf("FAIL: child cannot read the inherited key\n"); bad = 1; }
		_exit(bad);
	}
	int st;
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) fails++;

	/* threads: the process keyring is shared, the thread keyring is a new one */
	pthread_t th;
	pthread_create(&th, NULL, thread_fn, NULL);
	pthread_join(th, NULL);
	if (th_process != g_process_kr) FAIL("thread's process keyring %ld, want %ld", th_process, g_process_kr);
	if (th_thread == g_thread_kr) FAIL("thread shares its creator's thread keyring");

	/* exec: the session keyring stays, thread and process ones go */
	c = fork();
	if (c == 0) {
		char sid[24];
		snprintf(sid, sizeof sid, "%ld", ses);
		kc(K_GET_ID, S_THREAD, 1, 0, 0);
		kc(K_GET_ID, S_PROCESS, 1, 0, 0);
		execl("/proc/self/exe", argv[0], "exec-check", sid, (char *)NULL);
		_exit(2);
	}
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) FAIL("exec check: status %#x", st);

	/* another user: no rights on root's key once out of its session; quotas */
	c = fork();
	if (c == 0) {
		int bad = 0;
		if (setgroups(0, NULL) || setresgid(65534, 65534, 65534) || setresuid(65534, 65534, 65534)) _exit(3);
		if (kc(K_READ, k, 0, 0, 0) != 5) { printf("FAIL: possessed key unreadable to another user\n"); bad = 1; }
		if (kc(K_JOIN, 0, 0, 0, 0) <= 0) { printf("FAIL: join as 65534\n"); bad = 1; }
		if (kc(K_READ, k, 0, 0, 0) != -1 || errno != EACCES) { printf("FAIL: read of root's key: errno %d\n", errno); bad = 1; }
		if (kc(K_DESCRIBE, k, 0, 0, 0) != -1 || errno != EACCES) { printf("FAIL: describe of root's key: errno %d\n", errno); bad = 1; }
		static char big[19000];
		if (addk("user", "big", big, sizeof big, S_SESSION) <= 0) { printf("FAIL: 19000-byte key: errno %d\n", errno); bad = 1; }
		if (addk("user", "big2", big, sizeof big, S_SESSION) != -1 || errno != EDQUOT) {
			printf("FAIL: past maxbytes: errno %d\n", errno); bad = 1;
		}
		kc(K_CLEAR, S_SESSION, 0, 0, 0);
		int n = 0;
		char d[16];
		for (; n < 400; n++) {
			snprintf(d, sizeof d, "q%d", n);
			if (addk("user", d, "x", 1, S_SESSION) < 0) break;
		}
		if (n >= 200 || errno != EDQUOT) { printf("FAIL: maxkeys: %d keys, errno %d\n", n, errno); bad = 1; }
		_exit(bad);
	}
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) { if (WEXITSTATUS(st) == 3) FAIL("cannot become uid 65534"); else fails++; }

	printf(fails ? "FAIL\n" : "OK\n");
	return fails ? 1 : 0;
}
