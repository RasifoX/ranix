/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * win_http.so: HTTP for winhttp.dll, by the system's libcurl with the system's certificates.
 * Nobody is called back: a transfer is a number, and whoever wants its headers or its data
 * drives it, in the calling thread, until they are there. One transfer has one such caller at
 * a time; rx_http_end may come from another and ends its wait.
 */
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define API __attribute__((visibility("default")))

/* the same in 32- and 64-bit programs */
typedef struct {
	uint64_t url, method, headers, body, proxy, userpwd;     /* pointers; headers: lines ended by \r\n */
	uint64_t bodylen;
	uint32_t follow, insecure, connect_ms, receive_ms, https_only, decode;
} RXHTTP;

/* libcurl's, by number: its header need not be there */
enum { O_WRITEDATA = 10001, O_URL = 10002, O_PROXY = 10004, O_USERPWD = 10005, O_POSTFIELDS = 10015, O_HTTPHEADER = 10023, O_HEADERDATA = 10029, O_COOKIEFILE = 10031, O_CUSTOMREQUEST = 10036, O_ENCODING = 10102,
	O_WRITEFUNCTION = 20011, O_HEADERFUNCTION = 20079, O_POSTFIELDSIZE_LARGE = 30120, O_NOBODY = 44, O_POST = 47, O_FOLLOWLOCATION = 52, O_LOW_SPEED_LIMIT = 19, O_LOW_SPEED_TIME = 20, O_SSL_VERIFYPEER = 64,
	O_MAXREDIRS = 68, O_SSL_VERIFYHOST = 81, O_NOSIGNAL = 99, O_CONNECTTIMEOUT_MS = 156, O_PROTOCOLS = 181, O_REDIR_PROTOCOLS = 182, O_SUPPRESS_CONNECT_HEADERS = 265 };
#define INFO_EFFECTIVE_URL 0x100001
#define INFO_RESPONSE_CODE 0x200002
#define WRITE_PAUSE 0x10000001u
struct msg { int msg; void *easy; union { void *p; int result; } data; };
struct slist;
static struct {
	int (*global_init)(long), (*easy_setopt)(void *, int, ...), (*easy_getinfo)(void *, int, ...), (*easy_pause)(void *, int),
	    (*multi_add_handle)(void *, void *), (*multi_remove_handle)(void *, void *), (*multi_cleanup)(void *), (*multi_perform)(void *, int *), (*multi_poll)(void *, void *, unsigned, int, int *), (*multi_wakeup)(void *);
	void *(*easy_init)(void), (*easy_cleanup)(void *), *(*multi_init)(void);
	struct msg *(*multi_info_read)(void *, int *);
	struct slist *(*slist_append)(struct slist *, const char *);
	void (*slist_free_all)(struct slist *);
	int ok;
} c;

#define ABORTED (-1000)          /* not one of curl's */
#define ROOM    (1u << 20)       /* data nobody has fetched yet: the transfer pauses */
struct job {
	pthread_mutex_t lock;        /* who drives it */
	volatile int stop;
	int refs;                    /* table_lock */
	void *easy, *multi;
	struct slist *list;
	char *head, *body;
	size_t nhead, capbuf, nbuf, off;
	char *buf;
	int follow, headers, blank, over, result, paused;
};
static struct job *table[256];
static pthread_mutex_t table_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t once = PTHREAD_ONCE_INIT;

static void load(void)
{
	static const char *const names[] = { "libcurl.so.4", "libcurl-gnutls.so.4" };
	void *l = NULL;
	for (int i = 0; i < 2 && !l; i++) l = dlopen(names[i], RTLD_NOW | RTLD_LOCAL);
	if (!l) { fprintf(stderr, "win_http: there is no libcurl: programs get no HTTP\n"); return; }
	int ok = 1;
#define TAKE(f) ok &= (*(void **)&c.f = dlsym(l, "curl_" #f)) != NULL
	TAKE(global_init); TAKE(easy_setopt); TAKE(easy_getinfo); TAKE(easy_pause); TAKE(easy_init); TAKE(easy_cleanup); TAKE(slist_append); TAKE(slist_free_all);
	TAKE(multi_add_handle); TAKE(multi_remove_handle); TAKE(multi_cleanup); TAKE(multi_perform); TAKE(multi_poll); TAKE(multi_wakeup); TAKE(multi_init); TAKE(multi_info_read);
	c.ok = ok && !c.global_init(3);
}

static size_t on_head(char *p, size_t s, size_t n, void *v)
{
	struct job *j = v;
	n *= s;
	if (n > 5 && !memcmp(p, "HTTP/", 5)) { j->nhead = 0; j->blank = 0; }       /* a new answer: after 100, or a redirection */
	if (j->nhead + n > 1u << 20) return 0;
	char *q = realloc(j->head, j->nhead + n + 1);
	if (!q) return 0;
	j->head = q;
	memcpy(q + j->nhead, p, n);
	j->nhead += n;
	q[j->nhead] = 0;
	if (n <= 2 && (*p == '\r' || *p == '\n')) {
		long code = 0;
		c.easy_getinfo(j->easy, INFO_RESPONSE_CODE, &code);
		j->blank = 1;
		int on = j->follow && code / 100 == 3 && (strcasestr(q, "\nlocation:") != NULL);
		if (code / 100 != 1 && !on) j->headers = 1;
	}
	return n;
}
static size_t on_data(char *p, size_t s, size_t n, void *v)
{
	struct job *j = v;
	n *= s;
	if (j->nbuf - j->off > ROOM) { j->paused = 1; return WRITE_PAUSE; }
	if (j->off) { memmove(j->buf, j->buf + j->off, j->nbuf - j->off); j->nbuf -= j->off; j->off = 0; }
	if (j->nbuf + n > j->capbuf) {
		char *q = realloc(j->buf, (j->nbuf + n) * 2);
		if (!q) return 0;
		j->buf = q;
		j->capbuf = (j->nbuf + n) * 2;
	}
	memcpy(j->buf + j->nbuf, p, n);
	j->nbuf += n;
	return n;
}

static struct job *hold(int id)
{
	pthread_mutex_lock(&table_lock);
	struct job *j = id >= 0 && id < 256 ? table[id] : NULL;
	if (j) j->refs++;
	pthread_mutex_unlock(&table_lock);
	return j;
}
static void drop(struct job *j)
{
	pthread_mutex_lock(&table_lock);
	int last = !--j->refs;
	pthread_mutex_unlock(&table_lock);
	if (!last) return;
	if (j->multi && j->easy) c.multi_remove_handle(j->multi, j->easy);
	if (j->easy) c.easy_cleanup(j->easy);
	if (j->multi) c.multi_cleanup(j->multi);
	c.slist_free_all(j->list);
	free(j->head); free(j->body); free(j->buf);
	free(j);
}

/* until its headers are there (what 0), or data or the end (1): 0, or what went wrong */
static int drive(struct job *j, int what)
{
	while (!j->stop) {
		if (what ? j->nbuf > j->off : j->headers) return 0;
		if (j->over) return j->result;
		if (j->paused) { j->paused = 0; c.easy_pause(j->easy, 0); }
		int run, left;
		if (c.multi_perform(j->multi, &run)) return -27;
		for (struct msg *m; (m = c.multi_info_read(j->multi, &left)); )
			if (m->msg == 1) { j->over = 1; j->headers = j->headers || !m->data.result; j->result = -m->data.result; }
		if (!j->over && !(what ? j->nbuf > j->off : j->headers)) c.multi_poll(j->multi, NULL, 0, 1000, NULL);
	}
	return ABORTED;
}

static const char *ptr(uint64_t p) { return (const char *)(uintptr_t)p; }

/* a number for it, or -1: no libcurl, no memory, too many */
API int rx_http_begin(const RXHTTP *q)
{
	pthread_once(&once, load);
	if (!c.ok) return -1;
	struct job *j = calloc(1, sizeof *j);
	if (!j) return -1;
	pthread_mutex_init(&j->lock, NULL);
	j->refs = 1;
	j->follow = q->follow != 0;
	j->easy = c.easy_init();
	j->multi = c.multi_init();
	j->body = malloc(q->bodylen + 1);
	int id = -1;
	if (!j->easy || !j->multi || !j->body) goto no;
	if (q->bodylen) memcpy(j->body, ptr(q->body), q->bodylen);
	const char *m = ptr(q->method);
	void *e = j->easy;
	int accept = 0, type = 0;
	for (const char *h = ptr(q->headers); h && *h; ) {
		size_t n = strcspn(h, "\r\n");
		char *l = strndup(h, n);
		/* "Name:" with nothing after it is sent as such: curl wants a semicolon for that */
		if (l && n && l[n - 1] == ':') l[n - 1] = ';';
		accept |= l && !strncasecmp(l, "accept:", 7);
		type |= l && !strncasecmp(l, "content-type", 12);
		if (l && n) j->list = c.slist_append(j->list, l);
		free(l);
		h += n;
		h += strspn(h, "\r\n");
	}
	if (!accept) j->list = c.slist_append(j->list, "Accept:");
	if (!type) j->list = c.slist_append(j->list, "Content-Type:");
	j->list = c.slist_append(j->list, "Expect:");
	c.easy_setopt(e, O_NOSIGNAL, 1L);
	c.easy_setopt(e, O_URL, ptr(q->url));
	c.easy_setopt(e, O_PROTOCOLS, 3L);
	c.easy_setopt(e, O_REDIR_PROTOCOLS, q->https_only ? 2L : 3L);
	c.easy_setopt(e, O_FOLLOWLOCATION, (long)j->follow);
	c.easy_setopt(e, O_MAXREDIRS, 10L);
	c.easy_setopt(e, O_COOKIEFILE, "");             /* those of this chain of answers, in memory */
	c.easy_setopt(e, O_HTTPHEADER, j->list);
	c.easy_setopt(e, O_SUPPRESS_CONNECT_HEADERS, 1L);
	c.easy_setopt(e, O_WRITEFUNCTION, on_data);
	c.easy_setopt(e, O_WRITEDATA, j);
	c.easy_setopt(e, O_HEADERFUNCTION, on_head);
	c.easy_setopt(e, O_HEADERDATA, j);
	if (q->proxy) c.easy_setopt(e, O_PROXY, ptr(q->proxy));
	if (q->userpwd) c.easy_setopt(e, O_USERPWD, ptr(q->userpwd));
	if (q->decode) c.easy_setopt(e, O_ENCODING, "gzip, deflate");
	if (q->connect_ms) c.easy_setopt(e, O_CONNECTTIMEOUT_MS, (long)q->connect_ms);
	if (q->receive_ms) { c.easy_setopt(e, O_LOW_SPEED_LIMIT, 1L); c.easy_setopt(e, O_LOW_SPEED_TIME, (long)(q->receive_ms + 999) / 1000); }
	if (q->insecure) { c.easy_setopt(e, O_SSL_VERIFYPEER, 0L); c.easy_setopt(e, O_SSL_VERIFYHOST, 0L); }     /* the program asked for it by its flags */
	if (!strcasecmp(m, "HEAD")) c.easy_setopt(e, O_NOBODY, 1L);
	else if (!strcasecmp(m, "POST") || q->bodylen) {
		c.easy_setopt(e, O_POST, 1L);
		c.easy_setopt(e, O_POSTFIELDS, j->body);
		c.easy_setopt(e, O_POSTFIELDSIZE_LARGE, (long)q->bodylen);
	}
	if (strcasecmp(m, "GET") && strcasecmp(m, "HEAD") && strcasecmp(m, "POST")) c.easy_setopt(e, O_CUSTOMREQUEST, m);
	if (c.multi_add_handle(j->multi, e)) goto no;
	pthread_mutex_lock(&table_lock);
	for (int i = 0; i < 256 && id < 0; i++) if (!table[i]) { table[i] = j; id = i; }
	pthread_mutex_unlock(&table_lock);
	if (id >= 0) return id;
no:
	drop(j);
	return -1;
}

/* its headers, as they came: their length (more than max: they were cut), or -curl's error */
API int rx_http_headers(int id, char *out, int max)
{
	struct job *j = hold(id);
	if (!j) return ABORTED;
	pthread_mutex_lock(&j->lock);
	int r = drive(j, 0);
	if (!r) {
		r = (int)j->nhead;
		int n = r < max ? r : max;
		if (n > 0) memcpy(out, j->head, (size_t)n);
	}
	pthread_mutex_unlock(&j->lock);
	drop(j);
	return r;
}
/* up to max bytes, at least one if any more come: how many, 0 at the end, or -error. out NULL: only how many there are */
API int rx_http_read(int id, void *out, int max)
{
	struct job *j = hold(id);
	if (!j) return ABORTED;
	pthread_mutex_lock(&j->lock);
	int r = drive(j, 1);
	if (!r || j->nbuf > j->off) {
		size_t n = j->nbuf - j->off;
		if (n > (size_t)max) n = (size_t)max;
		if (out && n) { memcpy(out, j->buf + j->off, n); j->off += n; }
		r = (int)n;
	}
	pthread_mutex_unlock(&j->lock);
	drop(j);
	return r;
}
/* where it ended up after redirections */
API int rx_http_url(int id, char *out, int max)
{
	struct job *j = hold(id);
	char *u = NULL;
	if (!j) return ABORTED;
	pthread_mutex_lock(&j->lock);
	c.easy_getinfo(j->easy, INFO_EFFECTIVE_URL, &u);
	int r = u ? snprintf(out, (size_t)max, "%s", u) : 0;
	pthread_mutex_unlock(&j->lock);
	drop(j);
	return r;
}
API void rx_http_end(int id)
{
	pthread_mutex_lock(&table_lock);
	struct job *j = id >= 0 && id < 256 ? table[id] : NULL;
	if (j) { table[id] = NULL; j->stop = 1; }
	pthread_mutex_unlock(&table_lock);
	if (!j) return;
	c.multi_wakeup(j->multi);
	drop(j);
}
