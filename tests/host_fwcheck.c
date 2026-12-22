/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* kernel/lib/fwcheck.c on crafted input: multiboot2 tags that run past the
 * information block or are shorter than their type, ACPI tables with short
 * headers and short MADT entries, virtqueue sizes and used entries a device
 * makes up. Every tag the walker hands out is checked to lie inside the
 * block. The "old:" notes say what the code before fwcheck did with it. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <kernel/lib/fwcheck.h>

static int fails, checks;
#define T(cond, ...) do { checks++; if (!(cond)) { printf("FAIL: " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static void p32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void p16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }

static uint8_t *tag(uint8_t *p, uint32_t type, uint32_t size)
{
	p32(p, type); p32(p + 4, size);
	return p + ((size + 7) & ~7u);
}

/* walk and collect the types the walker hands out, checking each stays inside */
static int walk(const uint8_t *info, uint32_t total, uint32_t *types, int max)
{
	uint32_t off = 8;
	fw_mb2_tag_t t;
	int n = 0;
	while (n < max && fw_mb2_next(info, total, &off, &t)) {
		T(t.body >= info + 16 && t.body + t.len <= info + total, "tag %u body outside the block", t.type);
		types[n++] = t.type;
	}
	return n;
}

static void test_mb2(void)
{
	uint8_t b[256];
	uint32_t ty[16];
	/* a good block: cmdline, mmap with two entries, end */
	memset(b, 0, sizeof b);
	uint8_t *p = b + 8;
	p = tag(p, 1, 8 + 6); memcpy(p - 8, "quiet", 6);
	uint8_t *mm = p;
	p = tag(p, 6, 16 + 2 * 24); p32(mm + 8, 24); p32(mm + 12, 0);
	p32(mm + 16 + 16, 1); p32(mm + 40 + 16, 1);
	p = tag(p, 0, 8);
	uint32_t total = (uint32_t)(p - b);
	p32(b, total);
	T(walk(b, total, ty, 16) == 2 && ty[0] == 1 && ty[1] == 6, "good block: two tags");
	fw_mb2_tag_t t;
	uint32_t off = 8, esz;
	fw_mb2_next(b, total, &off, &t);
	T(fw_mb2_string_ok(t.body, t.len), "cmdline with its NUL");
	fw_mb2_next(b, total, &off, &t);
	T(fw_mb2_mmap(&t, &esz) == 2 && esz == 24, "mmap: two 24-byte entries");

	/* a tag whose size runs past the block: the walk ends there */
	memset(b, 0, sizeof b);
	p = tag(b + 8, 1, 16); memcpy(b + 16, "a", 2);
	tag(p, 3, 4000);
	T(walk(b, 64, ty, 16) == 1, "tag past the end of the block not taken");
	/* size below the header: ends */
	memset(b, 0, sizeof b);
	tag(b + 8, 6, 4);
	T(walk(b, 64, ty, 16) == 0, "tag size 4 ends the walk");
	/* mmap shorter than its fixed part (old: (size-16)/esz wrapped): skipped, the next is taken */
	memset(b, 0, sizeof b);
	p = tag(b + 8, 6, 12);
	p = tag(p, 1, 10); memcpy(p - 8, "x", 2);
	tag(p, 0, 8);
	T(walk(b, 64, ty, 16) == 1 && ty[0] == 1, "short mmap skipped, cmdline after it taken");
	/* mmap entry sizes the kernel cannot read */
	uint8_t m[64] = {0};
	t.type = 6; t.body = m; t.len = 56;
	p32(m, 0);  T(fw_mb2_mmap(&t, &esz) == 0, "mmap entry size 0");
	p32(m, 8);  T(fw_mb2_mmap(&t, &esz) == 0, "mmap entry size 8");
	p32(m, 20); T(fw_mb2_mmap(&t, &esz) == 0, "mmap entry size 20");
	p32(m, 24); T(fw_mb2_mmap(&t, &esz) == 2, "mmap entry size 24: 2 in 48 bytes");
	/* string without NUL */
	T(!fw_mb2_string_ok((const uint8_t *)"abcd", 4), "cmdline without NUL");
	/* framebuffer short of its type-1 part is skipped by size */
	memset(b, 0, sizeof b);
	p = tag(b + 8, 8, 24);
	tag(p, 0, 8);
	T(walk(b, 64, ty, 16) == 0, "framebuffer tag of 24 bytes skipped");
	/* block sizes */
	T(walk(b, 8, ty, 16) == 0, "block of 8 bytes");
	T(walk(b, FW_MB2_INFO_MAX + 8, ty, 16) == 0, "block larger than any loader's");
	/* framebuffer geometry */
	T(fw_fb_size(4096, 1024, 768, 32) == 4096u * 768, "1024x768x32");
	T(fw_fb_size(1000, 1024, 768, 32) == 0, "pitch shorter than a row");
	T(fw_fb_size(0x10000, 0x4000, 0x10000, 32) == 0, "size past 4 GiB (old: wrapped to 0)");
	T(fw_fb_size(4096, 1024, 0, 32) == 0, "no rows");
}

static void p64(uint8_t *b, uint64_t v) { p32(b, (uint32_t)v); p32(b + 4, (uint32_t)(v >> 32)); }

static void test_pvh(void)
{
	uint8_t b[56] = { 0 };
	fw_pvh_t p;
	T(!fw_pvh_info(b, &p), "PVH start info without its magic");
	p32(b, 0x336ec578); p32(b + 4, 1);
	p32(b + 12, 2); p64(b + 16, 0x1000);
	p64(b + 24, 0x2000); p64(b + 32, 0x100000000ULL + 0xf5a0);
	p64(b + 40, 0x3000); p32(b + 48, 7);
	T(fw_pvh_info(b, &p), "PVH start info");
	T(p.nmod == 2 && p.mod == 0x1000 && p.cmdline == 0x2000 && p.rsdp == 0x10000f5a0ULL && p.map == 0x3000 && p.nmap == 7, "its fields");
	p32(b + 4, 0);
	T(fw_pvh_info(b, &p) && !p.map && !p.nmap && p.nmod == 2, "version 0 has no memory map");
	p32(b + 4, 2); p32(b + 48, 0xFFFFFFFFu);
	T(fw_pvh_info(b, &p) && !p.nmap, "a memory map of 2^32-1 entries is not walked");
	p32(b + 48, 7); p64(b + 40, 0); p64(b + 16, 0);
	T(fw_pvh_info(b, &p) && !p.nmap && !p.nmod, "lists without an address are empty");
}

static uint8_t sum(const uint8_t *p, int n) { uint8_t s = 0; while (n--) s = (uint8_t)(s + *p++); return s; }

static void test_acpi(void)
{
	uint8_t r[36] = "RSD PTR ";
	r[15] = 0;
	r[8] = (uint8_t)-sum(r, 20);
	T(fw_acpi_rsdp_ok(r, 20), "RSDP 1.0");
	r[9] ^= 1;
	T(!fw_acpi_rsdp_ok(r, 20), "RSDP 1.0 with a bad checksum (the multiboot2 copy was taken unchecked)");
	r[9] ^= 1;
	r[15] = 2; p32(r + 20, 36);
	r[8] = 0; r[8] = (uint8_t)-sum(r, 20);
	r[32] = 0; r[32] = (uint8_t)-sum(r, 36);
	T(fw_acpi_rsdp_ok(r, 36), "RSDP 2.0");
	T(!fw_acpi_rsdp_ok(r, 24), "RSDP 2.0 cut short");
	r[30] ^= 1;
	T(!fw_acpi_rsdp_ok(r, 36), "RSDP 2.0 with a bad extended checksum");

	uint8_t h[64] = "APIC";
	p32(h + 4, 20); T(fw_acpi_len(h) == 0, "table length 20 (old: (20-36)/4 entries wrapped)");
	p32(h + 4, 36); T(fw_acpi_len(h) == 36, "table length 36");

	/* MADT: header + 8, then a local APIC (8), an x2APIC of 12 (short), an entry past the end */
	uint8_t m[80] = "APIC";
	uint32_t o = 44;
	m[o] = 0; m[o + 1] = 8; o += 8;
	m[o] = 9; m[o + 1] = 12; o += 12;
	m[o] = 0; m[o + 1] = 40;
	uint32_t len = o + 8;
	p32(m + 4, len);
	uint32_t e = fw_madt_next(m, len, 0);
	T(e == 44 && fw_madt_entry_ok(m + e), "first local APIC taken");
	e = fw_madt_next(m, len, e + m[e + 1]);
	T(e == 52 && !fw_madt_entry_ok(m + e), "x2APIC of 12 bytes is whole but too short to read");
	e = fw_madt_next(m, len, e + m[e + 1]);
	T(e == 0, "entry running past the table ends the walk");
	m[44 + 1] = 1;
	T(fw_madt_next(m, len, 0) == 0, "entry length 1 ends the walk");
	p16(m, 0);
}

static void test_virtio(void)
{
	uint32_t uo;
	T(fw_vring_bytes(256, 4096, &uo) == 8192 + 6 + 8 * 256 && uo == 8192, "256 entries");
	T(fw_vring_bytes(1024, 4096, &uo) == 20480 + 6 + 8 * 1024 && uo == 20480, "1024 entries (old: 12 KiB buffer)");
	T(fw_vring_bytes(32768, 4096, &uo) != 0, "32768 entries");
	T(fw_vring_bytes(0, 4096, &uo) == 0, "0 entries (old: taken as 256)");
	T(fw_vring_bytes(100, 4096, &uo) == 0, "100 entries");
	T(fw_vring_bytes(65536, 4096, &uo) == 0, "65536 entries");
	T(fw_vring_used_ok(63, 1526, 64, 1526), "last posted buffer, full");
	T(!fw_vring_used_ok(64, 100, 64, 1526), "id past the posted buffers");
	T(!fw_vring_used_ok(0xFFFFFFFFu, 100, 64, 1526), "id 2^32-1");
	T(!fw_vring_used_ok(0, 1536, 64, 1526), "length past the buffer (old: clamped to 1536)");
	T(fw_virtio_notify_ok(3, 4, 16), "doorbell 12..14 in 16");
	T(!fw_virtio_notify_ok(4, 4, 16), "doorbell 16..18 past 16");
	T(!fw_virtio_notify_ok(0xFFFF, 0xFFFFFFFFu, 4096), "doorbell far past the window (old: any VA)");
	T(fw_span_ok(0, 0, 0) && !fw_span_ok(1, 0, 0) && !fw_span_ok(8, UINT64_MAX, 16), "spans");
}

int main(void)
{
	test_mb2();
	test_pvh();
	test_acpi();
	test_virtio();
	printf(fails ? "host_fwcheck: %d of %d FAIL\n" : "host_fwcheck: OK, %d checks\n", fails ? fails : checks, checks);
	return fails != 0;
}
