/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * What the display scans out, asked of the display.
 *
 * The boot loader passes on what the firmware says of the screen, and that can
 * be another mode than the one that is on. A laptop with a 1366x768 panel said
 * 1024x768 with 4096 bytes a row; its display went through memory 5504 bytes
 * (1376 pixels) a row, so every row of text began 352 pixels beside the one
 * above. The display engine's own registers cannot be wrong about it.
 *
 * Intel graphics from the i965 on: a pipe's primary plane has its control word at
 * 70180h, stride at 70188h, surface at 7019Ch, 1000h from one pipe to the next;
 * the pipe's source size is at 6001Ch. From Gen9 on the stride counts 64-byte
 * units and the plane has a size of its own at 70190h (Programmer's Reference
 * Manuals, display registers). The two are told apart by the stride itself: in
 * bytes it is 2560 and more, in units at most 2047.
 *
 * Taken only if the plane shows the very memory the boot loader named, row after
 * row, with 32 bits a pixel, not turned and not compressed; and only if its row
 * is another than the boot loader's: a screen that is right stays as it is. Bay
 * Trail and Cherry Trail keep these registers elsewhere and are not asked.
 * ranix.fb_pitch=BYTES sets the row by hand, for a display that cannot be asked.
 */
#include <kernel/fb.h>

#define CTL_ON          (1u << 31)
#define CTL_TILED       (1u << 10)          /* before Gen9 */
#define CTL_TURNED      (1u << 15)          /* before Gen9 */
#define CTL_TILED_GEN9  (7u << 10)
#define CTL_TURNED_GEN9 3u
#define CTL_COMPR_GEN9  (1u << 15)
#define UNITS_MAX       2047u

int scanout_decode(const scanout_regs_t *r, u64 aperture, u64 fb_phys, scanout_t *out)
{
	if (r->ctl == ~0u || !(r->ctl & CTL_ON)) return -1;
	int gen9 = r->stride <= UNITS_MAX;
	u32 fmt = gen9 ? r->ctl >> 24 & 0xF : r->ctl >> 26 & 0xF;
	if (r->ctl & (gen9 ? CTL_TILED_GEN9 | CTL_TURNED_GEN9 | CTL_COMPR_GEN9 : CTL_TILED | CTL_TURNED)) return -1;
	if (r->offset) return -1;               /* the picture starts inside the surface (Haswell on) */
	if (gen9 ? fmt != 4 : fmt != 6 && fmt != 7 && fmt != 14 && fmt != 15) return -1;   /* 8:8:8:8 */
	if (aperture + (r->surf & ~0xFFFu) + (gen9 ? 0 : r->linoff) != fb_phys) return -1;

	u32 w, h;
	if (gen9) {
		w = (r->size & 0xFFFF) + 1;
		h = (r->size >> 16) + 1;
	} else {
		w = (r->pipesrc >> 16) + 1;
		h = (r->pipesrc & 0xFFFF) + 1;
	}
	u32 pitch = gen9 ? r->stride * 64 : r->stride;
	if (w < 640 || w > 8192 || h < 400 || h > 8192) return -1;
	if (pitch < w * 4 || (u64)pitch * h > 128u << 20) return -1;   /* the smallest aperture */
	out->width = w;
	out->height = h;
	out->pitch = pitch;
	return 0;
}

#ifndef HOST_TEST
#include <kernel/cmdline.h>
#include <kernel/kprintf.h>
#include <kernel/lib/fwcheck.h>
#include <kernel/mm/vm.h>
#include <kernel/pci.h>

#ifdef __x86_64__
static int intel_scanout(u64 fb_phys, scanout_t *out)
{
	/* the processor's own graphics is always 00:02.0 */
	if (pci_read16(0, 2, 0, PCI_VENDOR_ID) != 0x8086 || pci_read32(0, 2, 0, 0x08) >> 24 != 0x03) return -1;
	u32 bar0 = pci_read32(0, 2, 0, PCI_BAR0), bar2 = pci_read32(0, 2, 0, 0x18);
	if ((bar0 & 7) != 4 || (bar2 & 7) != 4) return -1;    /* 64-bit memory both; before the i965 not */
	u64 regs = (bar0 & ~0xFu) | (u64)pci_read32(0, 2, 0, PCI_BAR1) << 32;
	u64 aperture = (bar2 & ~0xFu) | (u64)pci_read32(0, 2, 0, 0x1C) << 32;
	if (!regs || !aperture) return -1;
	/* on the i965 and the G4x either plane may feed either pipe, bits 25:24 say which */
	u8 hi = (u8)(pci_read16(0, 2, 0, PCI_DEVICE_ID) >> 8);
	int gen4 = hi == 0x29 || hi == 0x2A || hi == 0x2E;
	volatile u8 *m = ioremap(regs, 0x80000, VM_READ | VM_WRITE | VM_NOCACHE | VM_DEVICE);
	if (!m) return -1;
	for (u32 p = 0; p < 3 * 0x1000; p += 0x1000) {
#define RD(off) (*(volatile u32 *)(m + (off) + p))
		scanout_regs_t r = { .ctl = RD(0x70180), .linoff = RD(0x70184), .stride = RD(0x70188),
		                     .size = RD(0x70190), .surf = RD(0x7019C), .offset = RD(0x701A4), .pipesrc = RD(0x6001C) };
#undef RD
		if (gen4) r.pipesrc = *(volatile u32 *)(m + 0x6001C + (r.ctl >> 24 & 1) * 0x1000);
		if (scanout_decode(&r, aperture, fb_phys, out) == 0) return 0;
	}
	return -1;
}
#else
static int intel_scanout(u64 fb_phys, scanout_t *out) { (void)fb_phys; (void)out; return -1; }
#endif

static u32 pitch_by_hand(void)
{
	char b[12];
	u32 v = 0;
	if (!cmdline_get("ranix.fb_pitch", b, sizeof b)) return 0;
	for (const char *s = b; *s; s++) {
		if (*s < '0' || *s > '9' || v > 1000000) return 0;
		v = v * 10 + (u32)(*s - '0');
	}
	return v;
}

void fb_ask_display(fb_info_t *fb, u64 phys)
{
	scanout_t s = { fb->width, fb->height, fb->pitch }, d;
	const char *who = "the display";
	if (fb->depth == 32 && !fb->virt_height && intel_scanout(phys, &d) == 0 && d.pitch != fb->pitch) s = d;
	u32 hand = pitch_by_hand();
	if (hand) {
		if (!fw_fb_size(hand, s.width, s.height, fb->depth)) {
			kprintf(KERN_ERR "console: ranix.fb_pitch=%u is less than a row of %u pixels, not used\n", hand, s.width);
		} else {
			s.pitch = hand;
			who = "ranix.fb_pitch";
		}
	}
	if (s.pitch == fb->pitch) return;
	kprintf(KERN_WARN "console: the boot loader said %ux%u, %u bytes a row; %s says %ux%u, %u\n",
	        fb->width, fb->height, fb->pitch, who, s.width, s.height, s.pitch);
	fb->width = s.width;
	fb->height = s.height;
	fb->pitch = s.pitch;
	fb->fb_size = fw_fb_size(s.pitch, s.width, s.height, fb->depth);
}
#endif
