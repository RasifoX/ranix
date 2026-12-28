/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The display's registers read as a mode (drivers/video/scanout.c). */
int printf(const char *, ...);   /* stdio.h has an off_t of its own */
#include <kernel/fb.h>

static int fails;
#define T(cond, what) do { if (!(cond)) { printf("FAIL: %s\n", what); fails++; } } while (0)

static scanout_t o;
static int dec(scanout_regs_t r, u64 ap, u64 fb) { o = (scanout_t){ 0, 0, 0 }; return scanout_decode(&r, ap, fb, &o); }
static int is(u32 w, u32 h, u32 p) { return o.width == w && o.height == h && o.pitch == p; }

int main(void)
{
	/* Haswell, a 1366x768 panel, the firmware having said 1024x768 with 4096 */
	scanout_regs_t hsw = { .ctl = 0x98004000, .stride = 5504, .pipesrc = 0x055502FF };
	T(!dec(hsw, 0xD0000000, 0xD0000000) && is(1366, 768, 5504), "1366x768 with 5504 bytes a row");
	/* Kaby Lake: the stride in 64-byte units, the plane's own size */
	scanout_regs_t kbl = { .ctl = 0x84000008, .stride = 86, .size = 0x02FF0555, .pipesrc = 0x055502FF };
	T(!dec(kbl, 0xB0000000, 0xB0000000) && is(1366, 768, 5504), "Gen9: 86 units are 5504 bytes");
	scanout_regs_t r = kbl;
	r.stride = 239; r.size = 0x086F0EFF;
	T(dec(r, 0xB0000000, 0xB0000000), "a row shorter than its pixels");
	r.stride = 256;
	T(!dec(r, 0x4000000000, 0x4000000000) && is(3840, 2160, 16384), "4K, aperture above 4 GB");

	r = hsw; r.surf = 0x40000;
	T(dec(r, 0xD0000000, 0xD0000000), "another surface than the boot loader's");
	T(!dec(r, 0xD0000000, 0xD0040000), "a surface further on");
	r = hsw; r.linoff = 0x1000;
	T(dec(r, 0xD0000000, 0xD0000000), "an offset into the surface");
	r = hsw; r.ctl &= ~(1u << 31);
	T(dec(r, 0xD0000000, 0xD0000000), "a plane that is off");
	r = hsw; r.ctl |= 1u << 10;
	T(dec(r, 0xD0000000, 0xD0000000), "a tiled plane");
	r = kbl; r.ctl |= 1u << 12;
	T(dec(r, 0xB0000000, 0xB0000000), "Gen9: a tiled plane");
	r = hsw; r.ctl |= 1u << 15;
	T(dec(r, 0xD0000000, 0xD0000000), "a picture turned round");
	r = hsw; r.offset = 0x10;
	T(dec(r, 0xD0000000, 0xD0000000), "a picture that starts inside its surface");
	r = kbl; r.ctl |= 2;
	T(dec(r, 0xB0000000, 0xB0000000), "Gen9: a picture turned round");
	r = kbl; r.ctl |= 1u << 15;
	T(dec(r, 0xB0000000, 0xB0000000), "Gen9: a compressed plane");
	r = hsw; r.ctl = 0x94000000;
	T(dec(r, 0xD0000000, 0xD0000000), "16 bits a pixel");
	r = (scanout_regs_t){ ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u };
	T(dec(r, 0xD0000000, 0xD0000000), "registers that do not answer");
	r = (scanout_regs_t){ 0 };
	T(dec(r, 0xD0000000, 0xD0000000), "registers that are all zero");
	if (!fails) printf("OK\n");
	return fails != 0;
}
