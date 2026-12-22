/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Sizes and offsets from boot loader, firmware and devices, checked before use.
 * See include/kernel/lib/fwcheck.h. */
#include <kernel/lib/fwcheck.h>
#ifdef HOST_TEST
#include <string.h>
#else
#include <kernel/lib/string.h>
#endif

static uint32_t g16(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static uint32_t g32(const uint8_t *p) { return g16(p) | g16(p + 2) << 16; }
static uint64_t g64(const uint8_t *p) { return g32(p) | (uint64_t)g32(p + 4) << 32; }

/* ── multiboot2 ── */

/* the fixed part of each tag type the kernel reads, header included */
static uint32_t mb2_min(uint32_t type)
{
	switch (type) {
	case 1:  return 9;        /* command line: at least its NUL */
	case 3:  return 17;       /* module: start, end, a string */
	case 6:  return 16;       /* memory map: entry size, version */
	case 8:  return 32;       /* framebuffer, its common part */
	case 11: return 12;       /* EFI 32-bit system table */
	case 12: return 16;       /* EFI 64-bit system table */
	case 14: return 8 + 20;   /* ACPI 1.0 RSDP copy */
	case 15: return 8 + 36;   /* ACPI 2.0 RSDP copy */
	default: return 8;
	}
}

int fw_mb2_next(const uint8_t *info, uint32_t total, uint32_t *off, fw_mb2_tag_t *t)
{
	if (total < 16 || total > FW_MB2_INFO_MAX) return 0;
	uint32_t o = *off < 8 ? 8 : *off;
	for (;;) {
		if (!fw_span_ok(o, 8, total)) return 0;
		uint32_t type = g32(info + o), size = g32(info + o + 4);
		if (type == 0 || size < 8 || !fw_span_ok(o, size, total)) return 0;
		uint64_t next = (uint64_t)o + (((uint64_t)size + 7) & ~(uint64_t)7);
		uint32_t here = o;
		o = next > total ? total : (uint32_t)next;
		if (size < mb2_min(type)) continue;   /* whole but too short for its type: skipped */
		*off = o;
		t->type = type;
		t->len  = size - 8;
		t->body = info + here + 8;
		return 1;
	}
}

uint32_t fw_mb2_mmap(const fw_mb2_tag_t *t, uint32_t *esz)
{
	if (t->len < 8) return 0;
	uint32_t e = g32(t->body);
	if (e < 24 || (e & 7)) return 0;      /* the spec's entries are 8-byte multiples of 24 or more */
	*esz = e;
	return (t->len - 8) / e;
}

int fw_mb2_string_ok(const uint8_t *s, uint32_t len)
{
	for (uint32_t i = 0; i < len; i++)
		if (!s[i]) return 1;
	return 0;
}

/* ── PVH ── */

int fw_pvh_info(const uint8_t *b, fw_pvh_t *p)
{
	memset(p, 0, sizeof *p);
	if (g32(b) != 0x336ec578) return 0;       /* "xEn3", the E's top bit set */
	p->nmod    = g32(b + 12);
	p->mod     = g64(b + 16);
	p->cmdline = g64(b + 24);
	p->rsdp    = g64(b + 32);
	if (g32(b + 4) >= 1) {
		p->map  = g64(b + 40);
		p->nmap = g32(b + 48);
	}
	if (!p->map || p->nmap > FW_PVH_MAP_MAX) p->nmap = 0;
	if (!p->mod || p->nmod > FW_PVH_MAP_MAX) p->nmod = 0;
	return 1;
}

uint32_t fw_fb_size(uint32_t pitch, uint32_t width, uint32_t height, uint32_t bpp)
{
	if (!pitch || !width || !height || !bpp || bpp > 32) return 0;
	if ((uint64_t)width * ((bpp + 7) / 8) > pitch) return 0;
	uint64_t sz = (uint64_t)pitch * height;
	return sz > 0xFFFFFFFFull ? 0 : (uint32_t)sz;
}

/* ── ACPI ── */

static uint8_t sum8(const uint8_t *p, uint32_t n)
{
	uint8_t s = 0;
	for (uint32_t i = 0; i < n; i++) s = (uint8_t)(s + p[i]);
	return s;
}

int fw_acpi_rsdp_ok(const uint8_t *r, uint32_t avail)
{
	if (avail < 20 || memcmp(r, "RSD PTR ", 8) || sum8(r, 20)) return 0;
	if (r[15] < 2) return 1;              /* ACPI 1.0: 20 bytes */
	return avail >= 36 && sum8(r, 36) == 0;   /* the 2.0 structure, as Linux sums it */
}

uint32_t fw_acpi_len(const uint8_t *t)
{
	uint32_t len = g32(t + 4);
	return len >= FW_ACPI_HDR ? len : 0;
}

int fw_acpi_sum_ok(const uint8_t *t, uint32_t len) { return sum8(t, len) == 0; }

/* the fixed part of each MADT entry type the kernel reads */
static uint32_t madt_min(uint8_t type)
{
	switch (type) {
	case 0:  return 8;    /* processor local APIC */
	case 1:  return 12;   /* I/O APIC */
	case 2:  return 10;   /* interrupt source override */
	case 9:  return 16;   /* processor local x2APIC */
	default: return 2;
	}
}

uint32_t fw_madt_next(const uint8_t *madt, uint32_t len, uint32_t off)
{
	if (off < FW_ACPI_HDR + 8) off = FW_ACPI_HDR + 8;   /* local APIC address, flags */
	if (!fw_span_ok(off, 2, len)) return 0;
	uint32_t elen = madt[off + 1];
	if (elen < 2 || !fw_span_ok(off, elen, len)) return 0;
	return off;
}

int fw_madt_entry_ok(const uint8_t *e) { return e[1] >= madt_min(e[0]); }

/* ── virtio ── */

uint32_t fw_vring_bytes(uint32_t qsz, uint32_t align, uint32_t *used_off)
{
	if (!qsz || qsz > 32768 || (qsz & (qsz - 1)) || !align || (align & (align - 1))) return 0;
	uint32_t uo = (16 * qsz + 2 * (3 + qsz) + align - 1) & ~(align - 1);
	*used_off = uo;
	return uo + 2 * 3 + 8 * qsz;
}

int fw_vring_used_ok(uint32_t id, uint32_t len, uint32_t nbuf, uint32_t bufsz)
{
	return id < nbuf && len <= bufsz;
}

int fw_virtio_notify_ok(uint32_t qoff, uint32_t mul, uint32_t caplen)
{
	return fw_span_ok((uint64_t)qoff * mul, 2, caplen);
}
