/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Classic BPF, checked and interpreted as Linux's net/core/filter.c does for
 * socket filters: A and X registers, 16 words of scratch memory, loads from
 * the packet in network order, Linux's negative offsets (SKF_AD_OFF for
 * ancillary data, SKF_NET_OFF and SKF_LL_OFF for the network and link
 * headers). See include/kernel/net/bpf.h. */
#include <kernel/net/bpf.h>
#include <kernel/errno.h>

/* instruction classes and fields (linux/filter.h, linux/bpf_common.h) */
#define BPF_CLASS(c) ((c) & 0x07)
#define BPF_LD   0x00
#define BPF_LDX  0x01
#define BPF_ST   0x02
#define BPF_STX  0x03
#define BPF_ALU  0x04
#define BPF_JMP  0x05
#define BPF_RET  0x06
#define BPF_MISC 0x07
#define BPF_SIZE(c) ((c) & 0x18)
#define BPF_W 0x00
#define BPF_H 0x08
#define BPF_B 0x10
#define BPF_MODE(c) ((c) & 0xe0)
#define BPF_IMM 0x00
#define BPF_ABS 0x20
#define BPF_IND 0x40
#define BPF_MEM 0x60
#define BPF_LEN 0x80
#define BPF_MSH 0xa0
#define BPF_OP(c) ((c) & 0xf0)
#define BPF_ADD 0x00
#define BPF_SUB 0x10
#define BPF_MUL 0x20
#define BPF_DIV 0x30
#define BPF_OR  0x40
#define BPF_AND 0x50
#define BPF_LSH 0x60
#define BPF_RSH 0x70
#define BPF_NEG 0x80
#define BPF_MOD 0x90
#define BPF_XOR 0xa0
#define BPF_JA   0x00
#define BPF_JEQ  0x10
#define BPF_JGT  0x20
#define BPF_JGE  0x30
#define BPF_JSET 0x40
#define BPF_SRC(c) ((c) & 0x08)
#define BPF_K 0x00
#define BPF_X 0x08
#define BPF_RVAL(c) ((c) & 0x18)
#define BPF_A 0x10
#define BPF_MISCOP(c) ((c) & 0xf8)
#define BPF_TAX 0x00
#define BPF_TXA 0x80

#define SKF_AD_OFF  (-0x1000)
#define SKF_NET_OFF (-0x100000)
#define SKF_LL_OFF  (-0x200000)
#define SKF_AD_PROTOCOL 0
#define SKF_AD_PKTTYPE  4
#define SKF_AD_IFINDEX  8
#define SKF_AD_HATYPE   28
#define SKF_AD_VLAN_TAG 44
#define SKF_AD_VLAN_TAG_PRESENT 48
#define SKF_AD_PAY_OFFSET 52
#define SKF_AD_VLAN_TPID 60

int bpf_check(const bpf_insn_t *p, uint32_t len)
{
	if (len == 0 || len > BPF_MAXINSNS) return -EINVAL;
	for (uint32_t i = 0; i < len; i++) {
		uint16_t c = p[i].code;
		switch (BPF_CLASS(c)) {
		case BPF_LD: case BPF_LDX:
			if (BPF_MODE(c) == BPF_MEM && p[i].k >= BPF_MEMWORDS) return -EINVAL;
			if (BPF_CLASS(c) == BPF_LDX && BPF_MODE(c) == BPF_MSH && BPF_SIZE(c) != BPF_B) return -EINVAL;
			break;
		case BPF_ST: case BPF_STX:
			if (p[i].k >= BPF_MEMWORDS) return -EINVAL;
			break;
		case BPF_ALU:
			if ((BPF_OP(c) == BPF_DIV || BPF_OP(c) == BPF_MOD) && BPF_SRC(c) == BPF_K && p[i].k == 0)
				return -EINVAL;
			if (BPF_OP(c) > BPF_XOR) return -EINVAL;
			break;
		case BPF_JMP:
			if (BPF_OP(c) == BPF_JA) {
				if (p[i].k >= len - i - 1) return -EINVAL;
			} else {
				if (BPF_OP(c) > BPF_JSET) return -EINVAL;
				if ((uint32_t)p[i].jt >= len - i - 1 || (uint32_t)p[i].jf >= len - i - 1) return -EINVAL;
			}
			break;
		case BPF_RET: case BPF_MISC:
			break;
		}
	}
	return BPF_CLASS(p[len - 1].code) == BPF_RET ? 0 : -EINVAL;
}

/* The bytes at k (or k past a negative base) of the frame; NULL if out of it */
static const uint8_t *load_ptr(int32_t k, uint32_t size, const uint8_t *pkt, uint32_t len,
                               const bpf_ctx_t *c)
{
	if (k >= 0) return (uint32_t)k + size <= len ? pkt + k : NULL;
	if (k >= SKF_AD_OFF) return NULL;   /* ancillary: not a packet load */
	if (k >= SKF_NET_OFF) {
		uint32_t o = (uint32_t)(k - SKF_NET_OFF);
		uint32_t nl = len - (uint32_t)(c->net - pkt);
		return c->net >= pkt && o + size <= nl ? c->net + o : NULL;
	}
	if (k >= SKF_LL_OFF) {
		uint32_t o = (uint32_t)(k - SKF_LL_OFF);
		return c->mac && o + size <= c->maclen + (len - (uint32_t)(c->net - pkt)) ? c->mac + o : NULL;
	}
	return NULL;
}

static int ancillary(int32_t k, const bpf_ctx_t *c, uint32_t len, uint32_t *a)
{
	switch (k - SKF_AD_OFF) {
	case SKF_AD_PROTOCOL: *a = (uint32_t)((c->protocol >> 8) | ((c->protocol & 0xff) << 8)); return 1;
	case SKF_AD_PKTTYPE:  *a = c->pkttype; return 1;
	case SKF_AD_IFINDEX:  *a = c->ifindex; return 1;
	case SKF_AD_HATYPE:   *a = c->hatype; return 1;
	case SKF_AD_VLAN_TAG: case SKF_AD_VLAN_TAG_PRESENT: case SKF_AD_VLAN_TPID:
		*a = 0; return 1;   /* no VLAN tags are taken apart here */
	case SKF_AD_PAY_OFFSET: (void)len; *a = 0; return 1;
	default: return 0;
	}
}

uint32_t bpf_run(const sk_filter_t *f, const uint8_t *pkt, uint32_t len, const bpf_ctx_t *ctx)
{
	uint32_t A = 0, X = 0, M[BPF_MEMWORDS] = {0};
	for (uint32_t pc = 0; pc < f->len; pc++) {
		const bpf_insn_t *in = &f->insns[pc];
		uint16_t c = in->code;
		uint32_t k = in->k;
		switch (BPF_CLASS(c)) {
		case BPF_LD: {
			uint32_t mode = BPF_MODE(c);
			if (mode == BPF_IMM) { A = k; break; }
			if (mode == BPF_LEN) { A = len; break; }
			if (mode == BPF_MEM) { A = M[k]; break; }
			int32_t off = (int32_t)k;
			if (mode == BPF_IND) off = (int32_t)(X + k);
			else if (mode == BPF_ABS && off < 0 && off >= SKF_AD_OFF && off < SKF_AD_OFF + 0x1000) {
				if (!ancillary(off, ctx, len, &A)) return 0;
				break;
			}
			uint32_t sz = BPF_SIZE(c) == BPF_W ? 4 : BPF_SIZE(c) == BPF_H ? 2 : 1;
			const uint8_t *b = load_ptr(off, sz, pkt, len, ctx);
			if (!b) return 0;
			A = sz == 4 ? (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3]
			  : sz == 2 ? (uint32_t)b[0] << 8 | b[1] : b[0];
			break;
		}
		case BPF_LDX:
			switch (BPF_MODE(c)) {
			case BPF_IMM: X = k; break;
			case BPF_LEN: X = len; break;
			case BPF_MEM: X = M[k]; break;
			case BPF_MSH: {   /* X = 4 * (pkt[k] & 0xf): an IPv4 header's length */
				const uint8_t *b = load_ptr((int32_t)k, 1, pkt, len, ctx);
				if (!b) return 0;
				X = (uint32_t)(b[0] & 0xf) << 2;
				break;
			}
			default: return 0;
			}
			break;
		case BPF_ST:  M[k] = A; break;
		case BPF_STX: M[k] = X; break;
		case BPF_ALU: {
			uint32_t v = BPF_SRC(c) == BPF_X ? X : k;
			switch (BPF_OP(c)) {
			case BPF_ADD: A += v; break;
			case BPF_SUB: A -= v; break;
			case BPF_MUL: A *= v; break;
			case BPF_DIV: if (!v) return 0; A /= v; break;
			case BPF_MOD: if (!v) return 0; A %= v; break;
			case BPF_OR:  A |= v; break;
			case BPF_AND: A &= v; break;
			case BPF_XOR: A ^= v; break;
			case BPF_LSH: A = v < 32 ? A << v : 0; break;
			case BPF_RSH: A = v < 32 ? A >> v : 0; break;
			case BPF_NEG: A = (uint32_t)-(int32_t)A; break;
			default: return 0;
			}
			break;
		}
		case BPF_JMP: {
			uint32_t v = BPF_SRC(c) == BPF_X ? X : k;
			int t;
			switch (BPF_OP(c)) {
			case BPF_JA:   pc += k; continue;
			case BPF_JEQ:  t = A == v; break;
			case BPF_JGT:  t = A > v; break;
			case BPF_JGE:  t = A >= v; break;
			case BPF_JSET: t = (A & v) != 0; break;
			default: return 0;
			}
			pc += t ? in->jt : in->jf;
			break;
		}
		case BPF_RET:
			return BPF_RVAL(c) == BPF_A ? A : BPF_RVAL(c) == BPF_X ? X : k;
		case BPF_MISC:
			if (BPF_MISCOP(c) == BPF_TAX) X = A; else A = X;
			break;
		}
	}
	return 0;
}
