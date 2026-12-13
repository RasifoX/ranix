/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <asm/bios.h>
#include <uapi/types.h>
#include <kernel/kprintf.h>
#include <kernel/fb.h>
#include <kernel/cmdline.h>
#include <asm/mmu.h>
#include <kernel/init.h>
#include <asm/cpu.h>

#define MB2_TAG_TYPE_END        0
#define MB2_TAG_TYPE_CMDLINE    1
#define MB2_TAG_TYPE_MODULE     3
#define MB2_TAG_TYPE_MMAP       6
#define MB2_TAG_TYPE_FRAMEBUFFER 8
#define MB2_TAG_TYPE_ACPI_OLD   14
#define MB2_TAG_TYPE_ACPI_NEW   15

typedef struct {
    uint32_t type;
    uint32_t size;
} mb2_tag_t;

typedef struct {
    uint32_t mod_start;
    uint32_t mod_end;
    char     string[1];
} mb2_module_t;

typedef struct {
    uint64_t addr;
    uint64_t len;
    uint32_t type;
    uint32_t zero;
} mb2_mmap_entry_t;

typedef struct {
    uint32_t total_size;
    uint32_t reserved;
} mb2_info_t;

typedef struct {
	uint64_t addr;
	uint32_t pitch;
	uint32_t width;
	uint32_t height;
	uint8_t  bpp;
	uint8_t  type;
	uint16_t reserved;
	/* type==1 (direct RGB) color info follows */
	uint8_t  red_pos;   uint8_t red_size;
	uint8_t  green_pos; uint8_t green_size;
	uint8_t  blue_pos;  uint8_t blue_size;
} mb2_fb_tag_t;

static fb_info_t mb2_fb;
static int mb2_fb_valid = 0;

static uint64_t _mmap_base = 0;
static uint32_t _mmap_entry_sz = 0;
static uint32_t _mmap_count = 0;
/* the RAM ranges, kept: the boot loader's map is not mapped once the kernel
 * runs, and /dev/mem asks after boot which pages are RAM */
#define MB2_RAM_MAX 128
static uint64_t _ram[MB2_RAM_MAX][2];
static uint32_t _ram_n;

static int _mb2_efi;   /* the loader said EFI */
static int _mb2_efi_bits;   /* 32 or 64: which EFI system table tag came */
/* /sys/firmware/efi: 0 for BIOS, else the firmware's word size (a 64-bit CPU
 * can boot from 32-bit UEFI; GRUB then hands over the EFI32 table, tag 11) */
int firmware_booted_efi(void) { return _mb2_efi ? (_mb2_efi_bits ? _mb2_efi_bits : 64) : 0; }

int mb2_get_fb(fb_info_t *out)
{
	if (!mb2_fb_valid) return -1;
	*out = mb2_fb;
	return 0;
}


static uint64_t _mb2_base = 0;
static uint32_t _mb2_size = 0;

void mb2_get_reserved(uint64_t *base, uint32_t *size) { *base = _mb2_base; *size = _mb2_size; }

static uint64_t _rsdp_phys = 0;
uint64_t mb2_get_rsdp(void) { return _rsdp_phys; }

int x86_bios_numlock(void)
{
    if (_mb2_efi) return 0;
    volatile uint8_t *flags = (volatile uint8_t *)PHYS_TO_VIRT(0x417);
    return (*flags >> 5) & 1;
}

void multiboot2_parse(uint64_t ptr, uint64_t *mem_size_out)
{
    if (ptr == 0) return;

    mb2_info_t *info = (mb2_info_t *)ptr;
    uint32_t total_size = info->total_size;
    _mb2_base = ptr;
    _mb2_size = total_size;

    uint8_t *p   = (uint8_t *)(ptr + 8);
    uint8_t *end = (uint8_t *)(ptr + total_size);

    uint64_t max_ram = 0;

    while (p < end) {
        mb2_tag_t *tag = (mb2_tag_t *)p;
        if (tag->type == MB2_TAG_TYPE_END) break;
        if (tag->size < 8) break;

        /* EFI system table (11, 12), EFI memory map (17), boot services
         * left on (18), image handles (19, 20): the firmware is EFI, and the
         * BIOS data area means nothing */
        if (tag->type == 11 || tag->type == 12 || (tag->type >= 17 && tag->type <= 20))
            _mb2_efi = 1;
        if (tag->type == 11) _mb2_efi_bits = 32;
        if (tag->type == 12) _mb2_efi_bits = 64;
        if (tag->type == MB2_TAG_TYPE_CMDLINE) {
            /* cmdline string starts right after the 8-byte tag header */
            const char *cl = (const char *)(p + 8);
            cmdline_init(cl);
            klog_setup();      /* "quiet" from the very first line, as on Linux */
        } else if (tag->type == MB2_TAG_TYPE_MMAP) {
            uint32_t entry_size = *(uint32_t *)(p + 8);
            if (entry_size == 0) break;
            uint32_t count = (tag->size - 16) / entry_size;
            _mmap_base     = (uint64_t)(p + 16);
            _mmap_entry_sz = entry_size;
            _mmap_count    = count;
            for (uint32_t i = 0; i < count; i++) {
                mb2_mmap_entry_t *entry = (mb2_mmap_entry_t *)(_mmap_base + (uint64_t)i * entry_size);
                if (entry->type == 1 && entry->addr + entry->len > max_ram)
                    max_ram = entry->addr + entry->len;
                if (entry->type == 1 && entry->len > 0 && _ram_n < MB2_RAM_MAX) {
                    _ram[_ram_n][0] = entry->addr;
                    _ram[_ram_n][1] = entry->len;
                    _ram_n++;
                }
            }
        } else if (tag->type == MB2_TAG_TYPE_MODULE) {
            mb2_module_t *mod = (mb2_module_t *)(p + 8);
            boot_initrd_start = (uint64_t)mod->mod_start;
            boot_initrd_size  = (uint64_t)(mod->mod_end - mod->mod_start);
            kprintf(KERN_DEBUG "boot: module start=0x%x end=0x%x\n", mod->mod_start, mod->mod_end);
        } else if (tag->type == MB2_TAG_TYPE_ACPI_OLD ||
                   tag->type == MB2_TAG_TYPE_ACPI_NEW) {
            /* The tag carries a copy of the RSDP; the boot identity map makes
             * its VA equal its PA, so this is the physical address acpi.c
             * re-reads through the direct map. New (v2) wins if both present. */
            if (_rsdp_phys == 0 || tag->type == MB2_TAG_TYPE_ACPI_NEW)
                _rsdp_phys = (uint64_t)(p + 8);
        } else if (tag->type == MB2_TAG_TYPE_FRAMEBUFFER) {
            mb2_fb_tag_t *fb = (mb2_fb_tag_t *)(p + 8);
            if (fb->type == 1 && (fb->bpp == 32 || fb->bpp == 24 || fb->bpp == 16 || fb->bpp == 15)) {
                mb2_fb.fb          = (void *)fb->addr;
                mb2_fb.width       = fb->width;
                mb2_fb.height      = fb->height;
                mb2_fb.pitch       = fb->pitch;
                mb2_fb.depth       = fb->bpp;
                mb2_fb.fb_size     = fb->pitch * fb->height;
                mb2_fb.red_shift   = fb->red_pos;
                mb2_fb.green_shift = fb->green_pos;
                mb2_fb.blue_shift  = fb->blue_pos;
                mb2_fb_valid       = 1;
                kprintf(KERN_INFO "boot: framebuffer %dx%d %d-bit at 0x%llx r=%d g=%d b=%d\n",
                        fb->width, fb->height, fb->bpp, (unsigned long long)fb->addr,
                        fb->red_pos, fb->green_pos, fb->blue_pos);
            } else {
                /* fb_tty draws 32-bit pixels only: say why the screen stays dark */
                kprintf(KERN_WARN "boot: framebuffer %dx%d type %d, %d bits per pixel: not used "
                        "(the console takes 15, 16, 24 or 32)\n", fb->width, fb->height, fb->type, fb->bpp);
            }
        }
        p += ((uint64_t)tag->size + 7) & ~(uint64_t)7;
    }

    if (max_ram > 0)
        *mem_size_out = max_ram;
}

void mb2_foreach_mem_region(void (*cb)(uint64_t, uint64_t, void *), void *ud)
{
    for (uint32_t i = 0; i < _ram_n; i++)
        cb(_ram[i][0], _ram[i][1], ud);
}
