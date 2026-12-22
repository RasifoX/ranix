/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* /proc/PID/task/TID/{stat,status} tell about that one thread, as on Linux, the
 * group's leader included: its directory under task/ gave the whole process's
 * CPU time and faults, so a tool that lists threads (top -H, pidstat -t, a JVM's
 * own profiler) showed the main thread busy with what the others did.
 * An ended thread's faults and switches went to the leader's own (RUSAGE_THREAD
 * showed them too). status had no line for the switches a task made nor for the
 * CPUs it may use; stat's fields 39-41 (CPU, real-time priority, policy) were 0
 * and its priority was 20 at every nice.
 * One thread ends, one works, and the main one only waits. Prints OK. */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define BURN_MS   300
#define PAGES     2000      /* the working thread touches */
#define GONE      3000      /* the one that has ended touched */
#define NAPS      50
#define PAGE      4096

enum { F_MINFLT = 10, F_UTIME = 14, F_STIME = 15, F_PRIO = 18, F_CPU = 39, F_RTPRIO = 40, F_POLICY = 41, F_LAST = 52 };

static int bad;
static volatile int worker_tid, worked, spin_end;

#define CHECK(ok, ...) do { if (!(ok)) { bad++; printf("FAIL " __VA_ARGS__); putchar('\n'); } } while (0)

static size_t slurp(const char *path, char *buf, size_t size)
{
	FILE *f = fopen(path, "r");
	size_t n = f ? fread(buf, 1, size - 1, f) : 0;
	buf[n] = 0;
	if (f) fclose(f);
	return n;
}

/* field n (3 and up) of a stat file; dir is "self", "TID" or "self/task/TID" */
static long stat_field(const char *dir, int n)
{
	char path[64], line[2048];
	snprintf(path, sizeof path, "/proc/%s/stat", dir);
	slurp(path, line, sizeof line);
	char *p = strrchr(line, ')');
	for (int i = 2; p && i < n; i++) p = strchr(p + 1, ' ');
	return p ? atol(p + 1) : -1;
}

/* the rest of the line that starts with key in a status file, "" if none does */
static const char *status_line(const char *dir, const char *key)
{
	static char text[8192];
	char path[64], want[64];
	snprintf(path, sizeof path, "/proc/%s/status", dir);
	text[0] = '\n';
	slurp(path, text + 1, sizeof text - 1);
	snprintf(want, sizeof want, "\n%s:\t", key);
	char *p = strstr(text, want);
	if (!p) return "";
	p += strlen(want);
	p[strcspn(p, "\n")] = 0;
	return p;
}

static const char *task_dir(int tid)
{
	static char dir[2][32];
	static int turn;
	turn ^= 1;
	snprintf(dir[turn], sizeof dir[turn], "self/task/%d", tid);
	return dir[turn];
}

static long cpu_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
	return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* one fault for each of n new pages */
static void touch(int n)
{
	char *m = mmap(NULL, (size_t)n * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (m == MAP_FAILED) { puts("FAIL mmap"); exit(1); }
	madvise(m, (size_t)n * PAGE, MADV_NOHUGEPAGE);
	for (int i = 0; i < n; i++) m[(size_t)i * PAGE] = 1;
	munmap(m, (size_t)n * PAGE);
}

static void *touch_and_end(void *arg)
{
	touch(GONE);
	return arg;
}

static void *work(void *arg)
{
	(void)arg;
	worker_tid = (int)syscall(SYS_gettid);
	touch(PAGES);
	for (long t0 = cpu_ms(); cpu_ms() - t0 < BURN_MS;) ;
	for (int i = 0; i < NAPS; i++) usleep(2000);
	worked = 1;
	while (!spin_end) usleep(1000);   /* stays, to be looked at */
	return NULL;
}

static void *spin(void *arg)
{
	(void)arg;
	while (!spin_end) ;
	return NULL;
}

static void pin(int cpu)
{
	cpu_set_t one;
	CPU_ZERO(&one);
	CPU_SET(cpu, &one);
	sched_setaffinity(0, sizeof one, &one);
}

/* What stat and status say of the main thread and of the one that worked */
static void check_counts(int main_tid)
{
	long hz = sysconf(_SC_CLK_TCK), burnt = BURN_MS * hz / 1000;
	const char *m = task_dir(main_tid), *w = task_dir(worker_tid);
	long all = stat_field("self", F_UTIME) + stat_field("self", F_STIME);
	long mine = stat_field(m, F_UTIME) + stat_field(m, F_STIME), its = stat_field(w, F_UTIME) + stat_field(w, F_STIME);
	CHECK(all >= burnt * 8 / 10, "the process's CPU time is %ld ticks, a thread of it used %ld", all, burnt);
	CHECK(its >= burnt * 8 / 10, "the working thread's CPU time is %ld ticks, it used %ld", its, burnt);
	/* its own share: the two add up to no more than the whole (a few ticks of rounding) */
	CHECK(mine + its <= all + 5, "the waiting main thread's CPU time is %ld ticks, the working one's %ld, of %ld in all", mine, its, all);
	char top[16];
	snprintf(top, sizeof top, "%d", worker_tid);   /* /proc/TID: the process, whichever thread names it */
	CHECK(stat_field("self", F_MINFLT) >= PAGES + GONE, "the process's minflt %ld, %d pages touched", stat_field("self", F_MINFLT), PAGES + GONE);
	CHECK(stat_field(top, F_MINFLT) >= PAGES + GONE, "/proc/TID/stat of a thread: minflt %ld, the process has %d", stat_field(top, F_MINFLT), PAGES + GONE);
	CHECK(stat_field(w, F_MINFLT) >= PAGES && stat_field(w, F_MINFLT) < PAGES + GONE, "the working thread's minflt %ld, it touched %d pages", stat_field(w, F_MINFLT), PAGES);
	CHECK(stat_field(m, F_MINFLT) < PAGES, "the main thread's minflt %ld, others touched the pages", stat_field(m, F_MINFLT));
	struct rusage own, group;
	getrusage(RUSAGE_THREAD, &own);
	getrusage(RUSAGE_SELF, &group);
	CHECK(own.ru_minflt < PAGES, "RUSAGE_THREAD minflt %ld, others touched the pages", own.ru_minflt);
	CHECK(group.ru_minflt >= PAGES + GONE, "RUSAGE_SELF minflt %ld, %d pages touched", group.ru_minflt, PAGES + GONE);

	long v_all = atol(status_line("self", "voluntary_ctxt_switches"));
	long v_main = atol(status_line(m, "voluntary_ctxt_switches")), v_its = atol(status_line(w, "voluntary_ctxt_switches"));
	CHECK(*status_line("self", "voluntary_ctxt_switches"), "status has no voluntary_ctxt_switches");
	/* a sleep that is over before the CPU is given up (a busy host) counts none */
	CHECK(v_its >= NAPS / 2, "voluntary_ctxt_switches %ld of a thread that slept %d times", v_its, NAPS);
	CHECK(v_all < v_main + NAPS / 2, "/proc/PID/status counts another thread's switches: %ld, its own %ld", v_all, v_main);
}

/* Two loops on one CPU: each is made to give way, and stat names the CPU */
static void check_forced(void)
{
	pthread_t t;
	cpu_set_t was;
	sched_getaffinity(0, sizeof was, &was);
	int last = 0;
	for (int i = 0; i < CPU_SETSIZE; i++) if (CPU_ISSET(i, &was)) last = i;
	pin(last);
	pthread_create(&t, NULL, spin, NULL);   /* inherits the mask */
	long before = atol(status_line("thread-self", "nonvoluntary_ctxt_switches"));
	for (long t0 = cpu_ms(); cpu_ms() - t0 < 100;) ;
	long forced = atol(status_line("thread-self", "nonvoluntary_ctxt_switches")) - before;
	CHECK(forced > 0, "nonvoluntary_ctxt_switches did not move beside a loop on the same CPU");
	CHECK(stat_field("thread-self", F_CPU) == last, "stat's processor is %ld on CPU %d", stat_field("thread-self", F_CPU), last);
	char list[16];
	snprintf(list, sizeof list, "%d", last);
	CHECK(!strcmp(status_line("thread-self", "Cpus_allowed_list"), list), "Cpus_allowed_list '%s' of a task bound to CPU %s", status_line("thread-self", "Cpus_allowed_list"), list);
	spin_end = 1;
	pthread_join(t, NULL);
	sched_setaffinity(0, sizeof was, &was);
}

/* Cpus_allowed (32-bit groups of hex, the highest first) and its list say the
 * same as sched_getaffinity */
static void check_mask(void)
{
	cpu_set_t want, hex, list;
	char s[1024], *e;
	sched_getaffinity(0, sizeof want, &want);
	CPU_ZERO(&hex);
	CPU_ZERO(&list);
	snprintf(s, sizeof s, "%s", status_line("self", "Cpus_allowed"));
	int bit = 0;
	for (size_t i = strlen(s); i-- > 0;) {
		if (s[i] == ',') { CHECK(bit % 32 == 0, "Cpus_allowed '%s' is not in groups of 32 bits", s); continue; }
		char digit[2] = { s[i], 0 };
		long v = strtol(digit, NULL, 16);
		for (int b = 0; b < 4; b++, bit++) if (v & (1 << b)) CPU_SET(bit, &hex);
	}
	CHECK(CPU_EQUAL(&hex, &want), "Cpus_allowed '%s' is not what sched_getaffinity says", s);
	snprintf(s, sizeof s, "%s", status_line("self", "Cpus_allowed_list"));
	for (char *p = s; *p; p = *e == ',' ? e + 1 : e) {
		long a = strtol(p, &e, 10), z = a;
		if (e == p) break;
		if (*e == '-') z = strtol(e + 1, &e, 10);
		for (; a <= z; a++) CPU_SET(a, &list);
	}
	CHECK(CPU_EQUAL(&list, &want), "Cpus_allowed_list '%s' is not what sched_getaffinity says", s);
}

/* fields 40 and 41: a task's real-time priority and policy */
static void check_policy(void)
{
	struct sched_param rt = { .sched_priority = 7 }, none = { 0 };
	CHECK(stat_field("self", F_POLICY) == SCHED_OTHER && stat_field("self", F_RTPRIO) == 0, "policy %ld rt_priority %ld of a normal task", stat_field("self", F_POLICY), stat_field("self", F_RTPRIO));
	if (sched_setscheduler(0, SCHED_RR, &rt)) return;   /* only root may */
	CHECK(stat_field("self", F_POLICY) == SCHED_RR && stat_field("self", F_RTPRIO) == 7, "policy %ld rt_priority %ld of a SCHED_RR 7 task", stat_field("self", F_POLICY), stat_field("self", F_RTPRIO));
	sched_setscheduler(0, SCHED_OTHER, &none);
	CHECK(stat_field("self", F_POLICY) == SCHED_OTHER && stat_field("self", F_RTPRIO) == 0, "policy %ld rt_priority %ld, normal again", stat_field("self", F_POLICY), stat_field("self", F_RTPRIO));
}

int main(void)
{
	pthread_t t;
	int me = (int)syscall(SYS_gettid);
	pthread_create(&t, NULL, touch_and_end, NULL);
	pthread_join(t, NULL);
	pthread_create(&t, NULL, work, NULL);
	while (!worked) usleep(20000);
	check_counts(me);
	check_mask();
	check_policy();
	CHECK(stat_field("self", F_LAST) == 0, "stat has no field %d", F_LAST);
	check_forced();
	pthread_join(t, NULL);
	CHECK(stat_field("self", F_PRIO) == 20, "priority %ld at nice 0", stat_field("self", F_PRIO));
	setpriority(PRIO_PROCESS, 0, 3);
	CHECK(stat_field("self", F_PRIO) == 23, "priority %ld at nice 3", stat_field("self", F_PRIO));
	puts(bad ? "FAIL" : "OK");
	return bad != 0;
}
