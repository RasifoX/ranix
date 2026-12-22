/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Input from below the kernel: the boot loader's multiboot2 information, the
 * firmware's ACPI tables, a device's virtqueue answers. Every size, offset and
 * count in them is checked here before the kernel uses it, the same way for
 * each source: a field is taken only when what it describes lies inside what
 * holds it. Pure functions, no kernel state (tests/host_fwcheck.c). */
#ifndef KERNEL_LIB_FWCHECK_H
#define KERNEL_LIB_FWCHECK_H

#ifdef HOST_TEST
#include <stdint.h>
#else
#include <uapi/types.h>
#endif

/* [off, off + len) inside [0, avail), with no wrap */
static inline int fw_span_ok(uint64_t off, uint64_t len, uint64_t avail)
{
	return off <= avail && len <= avail - off;
}

/* ── multiboot2 ── */
#define FW_MB2_INFO_MAX (1u << 20)   /* far above any loader's information block */

typedef struct {
	uint32_t       type;
	uint32_t       len;              /* bytes of body */
	const uint8_t *body;             /* after the 8-byte tag header */
} fw_mb2_tag_t;

/* The next tag from *off of the information block (total bytes, as its header
 * says): 1 and *t for a tag that is whole and at least as long as its type's
 * fixed part (*off moves past it; a whole tag too short for its type is
 * skipped), 0 at the end tag or at a tag that does not fit in the block. */
int      fw_mb2_next(const uint8_t *info, uint32_t total, uint32_t *off, fw_mb2_tag_t *t);
/* memory map tag: its entries (each *esz bytes, at least the 24 the kernel
 * reads), 0 when malformed */
uint32_t fw_mb2_mmap(const fw_mb2_tag_t *t, uint32_t *esz);
/* a string tag (command line): 1 when NUL-terminated inside the tag */
int      fw_mb2_string_ok(const uint8_t *s, uint32_t len);
/* a framebuffer: its size in bytes, 0 when the geometry is impossible
 * (a pitch shorter than a row, a size past 4 GiB) */
uint32_t fw_fb_size(uint32_t pitch, uint32_t width, uint32_t height, uint32_t bpp);

/* ── PVH start info (arch/x86_64/pvh.c) ── */
#define FW_PVH_MAP_MAX 1024          /* far above any monitor's memory map */

typedef struct {
	uint64_t cmdline, rsdp;      /* physical addresses, 0: not given */
	uint64_t map, mod;           /* nmap entries of 24 bytes, nmod of 32 */
	uint32_t nmap, nmod;
} fw_pvh_t;

/* The start info at b (40 bytes of it readable, 56 from version 1 on): 1 and *p,
 * or 0 when its magic is not there. Version 0 has no memory map; a list without
 * an address or longer than any real one counts as empty. */
int      fw_pvh_info(const uint8_t *b, fw_pvh_t *p);

/* ── ACPI ── */
#define FW_ACPI_HDR 36               /* every system description table's header */

/* RSDP at r: signature and the ACPI 1.0 checksum; with revision 2 or later
 * also the extended checksum over the 36-byte structure, as Linux's
 * acpi_tb_validate_rsdp. avail: bytes readable at r. */
int      fw_acpi_rsdp_ok(const uint8_t *r, uint32_t avail);
/* a table's length when its header is whole (>= 36), else 0 */
uint32_t fw_acpi_len(const uint8_t *t);
int      fw_acpi_sum_ok(const uint8_t *t, uint32_t len);
/* MADT: the entry at off when it is whole (2 bytes or more, inside the
 * table), else 0, which ends the walk; the first is after the header and the
 * local APIC address and flags (pass off 0). Its next is at off + its length. */
uint32_t fw_madt_next(const uint8_t *madt, uint32_t len, uint32_t off);
/* an entry of that type is long enough for the fields the kernel reads (local
 * APIC 8, I/O APIC 12, override 10, x2APIC 16, as Linux's BAD_MADT_ENTRY);
 * a shorter one is skipped */
int      fw_madt_entry_ok(const uint8_t *e);

/* ── virtio ── */
/* bytes of a split virtqueue of qsz entries whose used ring starts at the
 * next multiple of align (*used_off); 0 when qsz is not a power of two in
 * 1..32768 (Linux's vring_create_virtqueue refuses those) */
uint32_t fw_vring_bytes(uint32_t qsz, uint32_t align, uint32_t *used_off);
/* a used-ring entry names one of the nbuf buffers posted and fits it */
int      fw_vring_used_ok(uint32_t id, uint32_t len, uint32_t nbuf, uint32_t bufsz);
/* a modern queue's doorbell (offset * multiplier, 2 bytes) inside the notify
 * capability's caplen bytes */
int      fw_virtio_notify_ok(uint32_t qoff, uint32_t mul, uint32_t caplen);

#endif
