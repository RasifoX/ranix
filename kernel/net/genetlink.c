/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ── NETLINK_GENERIC ─────────────────────────────────────────────────────
 * Generic netlink carries many protocols over one netlink protocol number:
 * each "family" has a name, a message type (its id) given at registration,
 * a list of commands and named multicast groups. Userspace learns the id and
 * the group numbers from the controller, family "nlctrl" (id 0x10), by name
 * (libnl's genl_ctrl_resolve, wpa_supplicant's nl_get_multicast_id) or by a
 * dump of every family (genl-ctrl-list).
 *
 * A request is answered in full while it is sent, as rtnetlink is here: the
 * family's handler builds each reply message in a heap buffer (genl_msg_*)
 * and queues it as its own datagram; a dump ends with NLMSG_DONE, and a plain
 * request that asked for an ACK, or that failed, gets NLMSG_ERROR after its
 * replies. Group ids are numbered from 16 (nlctrl's "notify", as on Linux)
 * upward in registration order, inside the 32 groups a socket can join.
 * ───────────────────────────────────────────────────────────────────────── */

#include <kernel/net/genetlink.h>
#include <kernel/net/socket.h>
#include <kernel/capabilities.h>
#include <kernel/proc.h>
#include <kernel/mm/heap.h>
#include <kernel/lib/string.h>
#include <kernel/errno.h>
#include <uapi/nl80211.h>

#define NETLINK_GENERIC_ 16
#define NLMSG_ERROR_ 2
#define NLMSG_DONE_  3
#define GENL_HDRLEN  4
#define GENL_MSG_MAX (60u * 1024)    /* one message: an skb's 16-bit length, with room */
#define GENL_FAMILIES 8
#define GENL_GROUP_LAST 32           /* the highest group a socket can join here */

static genl_family_t *families[GENL_FAMILIES];
static int nfamilies;
static uint16_t next_id = GENL_ID_CTRL;
static uint32_t next_group = GENL_ID_CTRL;   /* nlctrl's notify group is 16 */

/* ── building ─────────────────────────────────────────────────────────── */

int genl_msg_init(genl_msg_t *m, uint32_t cap)
{
    memset(m, 0, sizeof(*m));
    m->buf = kmalloc(cap);
    if (!m->buf) { m->err = -ENOMEM; return -ENOMEM; }
    m->cap = cap;
    return 0;
}

void genl_msg_free(genl_msg_t *m)
{
    if (m->buf) kfree(m->buf);
    m->buf = NULL;
    m->len = m->cap = 0;
}

static int genl_room(genl_msg_t *m, uint32_t need)
{
    if (m->err) return -1;
    if (m->len + need <= m->cap) return 0;
    uint32_t nc = m->cap ? m->cap : 512;
    while (nc < m->len + need) nc *= 2;
    if (nc > GENL_MSG_MAX) { m->err = -EMSGSIZE; return -1; }
    uint8_t *nb = kmalloc(nc);
    if (!nb) { m->err = -ENOMEM; return -1; }
    if (m->buf) { memcpy(nb, m->buf, m->len); kfree(m->buf); }
    m->buf = nb;
    m->cap = nc;
    return 0;
}

/* n bytes, padded to 4 as every netlink object is */
static void genl_raw(genl_msg_t *m, const void *data, uint32_t n)
{
    uint32_t padded = (n + 3u) & ~3u;
    if (genl_room(m, padded)) return;
    if (n) memcpy(m->buf + m->len, data, n);
    memset(m->buf + m->len + n, 0, padded - n);
    m->len += padded;
}

void genl_msg_begin(genl_msg_t *m, uint16_t type, uint16_t flags, uint32_t seq, uint32_t pid,
                    uint8_t cmd, uint8_t version)
{
    genl_nlhdr_t h = { 0, type, flags, seq, pid };
    uint8_t gh[GENL_HDRLEN] = { cmd, version, 0, 0 };
    m->len = 0;
    m->depth = 0;
    genl_raw(m, &h, sizeof(h));
    genl_raw(m, gh, sizeof(gh));
}

void genl_msg_end(genl_msg_t *m)
{
    if (!m->err && m->len >= sizeof(genl_nlhdr_t)) ((genl_nlhdr_t *)m->buf)->len = m->len;
}

void genl_put(genl_msg_t *m, uint16_t type, const void *data, uint32_t n)
{
    if (n > 0xffffu - 4) { m->err = -EMSGSIZE; return; }
    uint16_t a[2] = { (uint16_t)(4 + n), type };
    if (genl_room(m, 4 + ((n + 3u) & ~3u))) return;
    genl_raw(m, a, 4);
    genl_raw(m, data, n);
}

void genl_put_u8(genl_msg_t *m, uint16_t type, uint8_t v)   { genl_put(m, type, &v, 1); }
void genl_put_u16(genl_msg_t *m, uint16_t type, uint16_t v) { genl_put(m, type, &v, 2); }
void genl_put_u32(genl_msg_t *m, uint16_t type, uint32_t v) { genl_put(m, type, &v, 4); }
void genl_put_u64(genl_msg_t *m, uint16_t type, uint64_t v) { genl_put(m, type, &v, 8); }
void genl_put_flag(genl_msg_t *m, uint16_t type)            { genl_put(m, type, NULL, 0); }
void genl_put_str(genl_msg_t *m, uint16_t type, const char *s)
{
    genl_put(m, type, s, (uint32_t)strlen(s) + 1);
}

/* a nested attribute: its header now, its length at genl_nest_end */
void genl_nest(genl_msg_t *m, uint16_t type)
{
    if (m->depth >= GENL_NEST_MAX) { m->err = -EMSGSIZE; return; }
    uint16_t a[2] = { 4, type };
    uint32_t at = m->len;
    genl_raw(m, a, 4);
    if (!m->err) m->nest[m->depth++] = at;
}

void genl_nest_end(genl_msg_t *m)
{
    if (m->err || m->depth <= 0) return;
    uint32_t at = m->nest[--m->depth];
    uint32_t n = m->len - at;
    if (n > 0xffffu) { m->err = -EMSGSIZE; return; }
    uint16_t l = (uint16_t)n;
    memcpy(m->buf + at, &l, 2);
}

void genl_reply_begin(genl_msg_t *m, const genl_req_t *r, const genl_family_t *f, uint8_t cmd)
{
    genl_msg_begin(m, f->id, r->dump ? NLM_F_MULTI_ : 0, r->h->seq, r->s->nl_pid, cmd, f->version);
}

int genl_reply(const genl_req_t *r, genl_msg_t *m)
{
    genl_msg_end(m);
    if (m->err) return m->err;
    return netlink_reply(r->s, m->buf, m->len);
}

void genl_event_begin(genl_msg_t *m, const genl_family_t *f, uint8_t cmd)
{
    genl_msg_begin(m, f->id, 0, 0, 0, cmd, f->version);
}

void genl_multicast(const genl_family_t *f, int g, struct net_namespace *ns, genl_msg_t *m)
{
    genl_msg_end(m);
    if (m->err || g < 0 || g >= f->nmcgrps || !f->mcgrp_first) return;
    netlink_ns_multicast(NETLINK_GENERIC_, ns, f->mcgrp_first + (uint32_t)g, m->buf, m->len);
}

int genl_unicast(struct net_namespace *ns, uint32_t portid, genl_msg_t *m)
{
    genl_msg_end(m);
    if (m->err) return m->err;
    return netlink_unicast_port(NETLINK_GENERIC_, ns, portid, m->buf, m->len);
}

void genl_port_gone(const socket_t *s)
{
    for (int i = 0; i < nfamilies; i++) if (families[i]->gone) families[i]->gone(s->net_ns, s->nl_pid);
}

/* ── attributes ───────────────────────────────────────────────────────── */

int genl_attr_next(const uint8_t *attrs, uint32_t alen, uint32_t *off, uint16_t *type,
                   const uint8_t **data, uint16_t *len)
{
    if (*off + 4 > alen) return -1;
    uint16_t a[2];
    memcpy(a, attrs + *off, 4);
    if (a[0] < 4 || *off + a[0] > alen) return -1;
    *type = a[1] & 0x3fff;              /* without NLA_F_NESTED and NLA_F_NET_BYTEORDER */
    *data = attrs + *off + 4;
    *len  = (uint16_t)(a[0] - 4);
    *off += (a[0] + 3u) & ~3u;
    return 0;
}

const void *genl_attr(const uint8_t *attrs, uint32_t alen, uint16_t type, uint16_t *len)
{
    uint32_t off = 0;
    uint16_t t, n;
    const uint8_t *d;
    while (genl_attr_next(attrs, alen, &off, &t, &d, &n) == 0)
        if (t == type) { if (len) *len = n; return d; }
    return NULL;
}

int genl_attr_u32(const uint8_t *attrs, uint32_t alen, uint16_t type, uint32_t *v)
{
    uint16_t n;
    const void *d = genl_attr(attrs, alen, type, &n);
    if (!d || n < 4) return -1;
    memcpy(v, d, 4);
    return 0;
}

int genl_attr_u64(const uint8_t *attrs, uint32_t alen, uint16_t type, uint64_t *v)
{
    uint16_t n;
    const void *d = genl_attr(attrs, alen, type, &n);
    if (!d || n < 8) return -1;
    memcpy(v, d, 8);
    return 0;
}

/* ── registry ─────────────────────────────────────────────────────────── */

static genl_family_t ctrl_family;

int genl_register(genl_family_t *f)
{
    if (!nfamilies && f != &ctrl_family) genl_register(&ctrl_family);   /* nlctrl is id 0x10 */
    if (nfamilies >= GENL_FAMILIES) return -ENOSPC;
    if (next_group + (uint32_t)f->nmcgrps - 1 > GENL_GROUP_LAST) return -ENOSPC;
    f->id = next_id++;
    f->mcgrp_first = f->nmcgrps ? next_group : 0;
    next_group += (uint32_t)f->nmcgrps;
    families[nfamilies++] = f;
    return 0;
}

static genl_family_t *genl_by_id(uint16_t id)
{
    for (int i = 0; i < nfamilies; i++) if (families[i]->id == id) return families[i];
    return NULL;
}

static const genl_op_t *genl_op(const genl_family_t *f, uint8_t cmd)
{
    for (int i = 0; i < f->nops; i++) if (f->ops[i].cmd == cmd) return &f->ops[i];
    return NULL;
}

/* ── the controller ───────────────────────────────────────────────────── */

static int ctrl_handle(genl_req_t *r);
static const genl_op_t ctrl_ops[] = { { CTRL_CMD_GETFAMILY, GENL_CMD_CAP_DO | GENL_CMD_CAP_DUMP } };
static const char *const ctrl_groups[] = { "notify" };
static genl_family_t ctrl_family = {
    .name = "nlctrl", .version = 2, .maxattr = 10,
    .ops = ctrl_ops, .nops = 1, .mcgrps = ctrl_groups, .nmcgrps = 1, .handle = ctrl_handle,
};

/* one family as CTRL_CMD_NEWFAMILY: what libnl's genl_family parser takes */
static int ctrl_put_family(genl_req_t *r, const genl_family_t *f)
{
    genl_msg_t m;
    if (genl_msg_init(&m, 512)) return -ENOMEM;
    genl_reply_begin(&m, r, &ctrl_family, CTRL_CMD_NEWFAMILY);
    genl_put_u16(&m, CTRL_ATTR_FAMILY_ID, f->id);
    genl_put_str(&m, CTRL_ATTR_FAMILY_NAME, f->name);
    genl_put_u32(&m, CTRL_ATTR_VERSION, f->version);
    genl_put_u32(&m, CTRL_ATTR_HDRSIZE, 0);
    genl_put_u32(&m, CTRL_ATTR_MAXATTR, f->maxattr);
    genl_nest(&m, CTRL_ATTR_OPS);
    for (int i = 0; i < f->nops; i++) {
        genl_nest(&m, (uint16_t)(i + 1));
        genl_put_u32(&m, CTRL_ATTR_OP_ID, f->ops[i].cmd);
        genl_put_u32(&m, CTRL_ATTR_OP_FLAGS, f->ops[i].flags);
        genl_nest_end(&m);
    }
    genl_nest_end(&m);
    if (f->nmcgrps) {
        genl_nest(&m, CTRL_ATTR_MCAST_GROUPS);
        for (int i = 0; i < f->nmcgrps; i++) {
            genl_nest(&m, (uint16_t)(i + 1));
            genl_put_u32(&m, CTRL_ATTR_MCAST_GRP_ID, f->mcgrp_first + (uint32_t)i);
            genl_put_str(&m, CTRL_ATTR_MCAST_GRP_NAME, f->mcgrps[i]);
            genl_nest_end(&m);
        }
        genl_nest_end(&m);
    }
    int err = genl_reply(r, &m);
    genl_msg_free(&m);
    return err;
}

/* GETFAMILY by name or id; a dump lists them all */
static int ctrl_handle(genl_req_t *r)
{
    if (r->dump) {
        for (int i = 0; i < nfamilies; i++) {
            int err = ctrl_put_family(r, families[i]);
            if (err) return err;
        }
        return 0;
    }
    uint16_t n = 0, idn = 0;
    const char *name = genl_attr(r->attrs, r->alen, CTRL_ATTR_FAMILY_NAME, &n);
    const uint16_t *idp = genl_attr(r->attrs, r->alen, CTRL_ATTR_FAMILY_ID, &idn);
    if (name) {
        if (n > 16 || !n || name[n - 1]) return -EINVAL;   /* NUL-ended, at most GENL_NAMSIZ */
        for (int i = 0; i < nfamilies; i++)
            if (strcmp(families[i]->name, name) == 0) return ctrl_put_family(r, families[i]);
        return -ENOENT;   /* as Linux for a family whose module is absent */
    }
    if (idp) {
        uint16_t id;
        if (idn < sizeof(id)) return -ERANGE;   /* what netlink(7)'s attribute checks answer on Linux */
        memcpy(&id, idp, sizeof(id));
        genl_family_t *f = genl_by_id(id);
        return f ? ctrl_put_family(r, f) : -ENOENT;
    }
    return -EINVAL;
}

/* ── requests ─────────────────────────────────────────────────────────── */

static void genl_ack(socket_t *s, const genl_nlhdr_t *h, int err, uint16_t flags)
{
    struct { genl_nlhdr_t h; int32_t err; genl_nlhdr_t req; } a;
    uint32_t n = flags == NLM_F_MULTI_ ? sizeof(genl_nlhdr_t) + 4 : sizeof(a);   /* DONE: an int 0 */
    a.h.len = n;
    a.h.type = (uint16_t)(flags == NLM_F_MULTI_ ? NLMSG_DONE_ : NLMSG_ERROR_);
    a.h.flags = flags ? flags : 0x100;   /* NLM_F_CAPPED: the request's header only */
    a.h.seq = h->seq;
    a.h.pid = s->nl_pid;
    a.err = err;
    a.req = *h;
    netlink_reply(s, &a, n);
}

void genl_request(socket_t *s, const genl_nlhdr_t *h, const uint8_t *body, uint32_t blen)
{
    if (!(h->flags & NLM_F_REQUEST_)) return;
    if (!nfamilies) genl_register(&ctrl_family);
    genl_family_t *f = genl_by_id(h->type);
    genl_req_t r = { .s = s, .h = h };
    int err;
    const genl_op_t *op;
    if (!f) {
        err = -ENOENT;
    } else if (blen < GENL_HDRLEN) {
        err = -EINVAL;
    } else if (!(op = genl_op(f, body[0]))) {
        err = -EOPNOTSUPP;
    } else if ((op->flags & GENL_ADMIN_PERM) && !capable_task(task_current(), CAP_NET_ADMIN)) {
        err = -EPERM;
    } else if ((op->flags & GENL_UNS_ADMIN_PERM) && !net_capable(s->net_ns, CAP_NET_ADMIN)) {
        err = -EPERM;
    } else {
        r.cmd = body[0];
        r.version = body[1];
        r.attrs = body + GENL_HDRLEN;
        r.alen = blen - GENL_HDRLEN;
        r.dump = (h->flags & NLM_F_DUMP_) == NLM_F_DUMP_;
        if (r.dump && !(op->flags & GENL_CMD_CAP_DUMP)) err = -EOPNOTSUPP;
        else if (!r.dump && !(op->flags & GENL_CMD_CAP_DO)) err = -EOPNOTSUPP;
        else err = f->handle(&r);
        if (r.dump && !err) { genl_ack(s, h, 0, NLM_F_MULTI_); return; }   /* NLMSG_DONE */
    }
    if (err || (h->flags & NLM_F_ACK_)) genl_ack(s, h, err, 0);
}
