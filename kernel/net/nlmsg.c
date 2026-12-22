/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * nlmsg.c: building and reading netlink messages (include/kernel/net/netlink.h).
 */
#include <kernel/net/netlink.h>
#include <kernel/mm/heap.h>
#include <kernel/errno.h>

/* ── building ─────────────────────────────────────────────────────────────── */

int nlb_init(nlbuf_t *b, uint32_t cap, uint32_t max)
{
	memset(b, 0, sizeof(*b));
	b->max = max;
	if (cap > max) cap = max;
	b->buf = kmalloc(cap);
	if (!b->buf) { b->err = -ENOMEM; return -ENOMEM; }
	b->cap = cap;
	return 0;
}

void nlb_free(nlbuf_t *b)
{
	kfree(b->buf);
	b->buf = NULL;
	b->len = b->cap = 0;
}

/* room for need more bytes, or err set */
static int nlb_room(nlbuf_t *b, uint32_t need)
{
	if (b->err) return -1;
	if (need <= b->cap - b->len) return 0;
	if (need > b->max || b->len > b->max - need) { b->err = -EMSGSIZE; return -1; }
	uint32_t nc = b->cap ? b->cap : 512;
	while (nc < b->len + need) nc *= 2;
	if (nc > b->max) nc = b->max;
	uint8_t *nb = kmalloc(nc);
	if (!nb) { b->err = -ENOMEM; return -1; }
	if (b->buf) { memcpy(nb, b->buf, b->len); kfree(b->buf); }
	b->buf = nb;
	b->cap = nc;
	return 0;
}

/* n bytes and their padding, zeroed; NULL without room */
static void *nlb_take(nlbuf_t *b, uint32_t n)
{
	uint32_t padded = NLMSG_ALIGN(n);
	if (nlb_room(b, padded)) return NULL;
	uint8_t *p = b->buf + b->len;
	memset(p, 0, padded);
	b->len += padded;
	return p;
}

void nl_raw(nlbuf_t *b, const void *data, uint32_t n)
{
	void *p = nlb_take(b, n);
	if (p && n) memcpy(p, data, n);
}

void *nlmsg_begin(nlbuf_t *b, uint16_t type, uint16_t flags, uint32_t seq, uint32_t portid,
                  const void *hdr, uint32_t hlen)
{
	if (b->err) return NULL;
	b->msg = b->len;
	b->depth = 0;
	uint8_t *p = nlb_take(b, (uint32_t)sizeof(nlmsghdr_t) + hlen);
	if (!p) return NULL;
	nlmsghdr_t *h = (nlmsghdr_t *)p;
	h->nlmsg_type  = type;
	h->nlmsg_flags = flags;
	h->nlmsg_seq   = seq;
	h->nlmsg_pid   = portid;
	if (hdr && hlen) memcpy(h + 1, hdr, hlen);
	return h + 1;
}

nlmsghdr_t *nlmsg_hdr(nlbuf_t *b) { return (nlmsghdr_t *)(b->buf + b->msg); }

void nlmsg_cancel(nlbuf_t *b)
{
	b->len = b->msg;
	b->depth = 0;
	if (b->err == -EMSGSIZE) b->err = 0;     /* the messages before it are whole */
}

int nlmsg_end(nlbuf_t *b)
{
	int err = b->err;
	if (err) { nlmsg_cancel(b); return err; }
	nlmsg_hdr(b)->nlmsg_len = b->len - b->msg;
	return 0;
}

void *nla_reserve(nlbuf_t *b, uint16_t type, uint32_t n)
{
	if (n > 0xffffu - NLA_HDRLEN) { b->err = b->err ? b->err : -EMSGSIZE; return NULL; }
	nlattr_t *a = nlb_take(b, NLA_HDRLEN + n);
	if (!a) return NULL;
	a->nla_len  = (uint16_t)(NLA_HDRLEN + n);
	a->nla_type = type;
	return a + 1;
}

void nla_put(nlbuf_t *b, uint16_t type, const void *data, uint32_t n)
{
	void *p = nla_reserve(b, type, n);
	if (p && n) memcpy(p, data, n);
}

static uint64_t swap_be64(uint64_t v)
{
	return NET_BE ? v : (uint64_t)bswap32((uint32_t)v) << 32 | bswap32((uint32_t)(v >> 32));
}

void nla_put_u8(nlbuf_t *b, uint16_t type, uint8_t v)     { nla_put(b, type, &v, 1); }
void nla_put_u16(nlbuf_t *b, uint16_t type, uint16_t v)   { nla_put(b, type, &v, 2); }
void nla_put_u32(nlbuf_t *b, uint16_t type, uint32_t v)   { nla_put(b, type, &v, 4); }
void nla_put_u64(nlbuf_t *b, uint16_t type, uint64_t v)   { nla_put(b, type, &v, 8); }
void nla_put_be16(nlbuf_t *b, uint16_t type, uint16_t v)  { v = htons(v); nla_put(b, type, &v, 2); }
void nla_put_be32(nlbuf_t *b, uint16_t type, uint32_t v)  { v = htonl(v); nla_put(b, type, &v, 4); }
void nla_put_be64(nlbuf_t *b, uint16_t type, uint64_t v)  { v = swap_be64(v); nla_put(b, type, &v, 8); }
void nla_put_flag(nlbuf_t *b, uint16_t type)              { nla_put(b, type, NULL, 0); }
void nla_put_str(nlbuf_t *b, uint16_t type, const char *s) { nla_put(b, type, s, (uint32_t)strlen(s) + 1); }

void nla_nest_plain(nlbuf_t *b, uint16_t type)
{
	if (b->err) return;
	if (b->depth >= NL_NEST_MAX) { b->err = -EMSGSIZE; return; }
	uint32_t at = b->len;
	nla_put(b, type, NULL, 0);
	if (!b->err) b->nest[b->depth++] = at;
}

void nla_nest(nlbuf_t *b, uint16_t type) { nla_nest_plain(b, type | NLA_F_NESTED); }

void nla_nest_end(nlbuf_t *b)
{
	if (b->err || b->depth <= 0) return;
	uint32_t at = b->nest[--b->depth], n = b->len - at;
	if (n > 0xffffu) { b->err = -EMSGSIZE; return; }
	((nlattr_t *)(b->buf + at))->nla_len = (uint16_t)n;
}

void nla_nest_cancel(nlbuf_t *b)
{
	if (b->err || b->depth <= 0) return;
	b->len = b->nest[--b->depth];
}

/* ── reading ──────────────────────────────────────────────────────────────── */

uint64_t nla_be64(const nlattr_t *a) { return swap_be64(nla_u64(a)); }

const nlattr_t *nla_ok(const void *p, uint32_t rem)
{
	const nlattr_t *a = p;
	if (rem < NLA_HDRLEN || a->nla_len < NLA_HDRLEN || a->nla_len > rem) return NULL;
	return a;
}

/* 0 when a is as p wants it, else -errno and ext says why */
static int nla_check(const nlattr_t *a, const nla_policy_t *p, nl_ext_t *ext)
{
	static const uint8_t least[] = { [NLA_U8] = 1, [NLA_U16] = 2, [NLA_U32] = 4, [NLA_U64] = 8 };
	uint32_t n = nla_len(a);
	const char *why = NULL;
	int err = -ERANGE;

	switch (p->type) {
	case NLA_U8: case NLA_U16: case NLA_U32: case NLA_U64:
		if (n < least[p->type]) why = "Attribute failed policy validation: too short";
		break;
	case NLA_STR: {
		const char *s = nla_data(a);
		uint32_t len = 0;
		while (len < n && s[len]) len++;
		if (len == n) { why = "Attribute is not a terminated string"; err = -EINVAL; }
		else if (p->len && len > p->len) why = "String is too long";
		break;
	}
	case NLA_BIN:   if (n > p->len)  why = "Attribute is too long"; break;
	case NLA_EXACT: if (n != p->len) why = "Attribute has a wrong length"; break;
	case NLA_MIN:   if (n < p->len)  why = "Attribute is too short"; break;
	case NLA_NEST:
		if (n && n < NLA_HDRLEN) { why = "Nested attribute is broken"; err = -EINVAL; }
		break;
	case NLA_FLAG:  if (n) why = "Flag attribute carries data"; break;
	case NLA_REJECT: why = "Attribute is not allowed here"; err = -EINVAL; break;
	}
	if (!why) return 0;
	if (ext) { ext->msg = why; ext->bad = a; }
	return err;
}

int nla_parse(const nlattr_t **tb, int max, const void *head, uint32_t len,
              const nla_policy_t *pol, nl_ext_t *ext)
{
	const nlattr_t *a;
	memset(tb, 0, sizeof(*tb) * (size_t)(max + 1));
	nla_for_each(a, head, len) {
		int t = nla_type(a);
		if (t > max) continue;
		if (pol && pol[t].type != NLA_ANY) {
			int err = nla_check(a, &pol[t], ext);
			if (err) return err;
		}
		tb[t] = a;
	}
	return 0;
}
