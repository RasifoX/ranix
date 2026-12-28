/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/export.h>
#include <asm/bios.h>
#include <asm/bootinfo.h>
#include <uapi/types.h>
#include <kernel/kprintf.h>
#include <kernel/fb.h>
#include <kernel/cmdline.h>
#include <asm/mmu.h>
#include <kernel/init.h>
#include <asm/cpu.h>
#include <kernel/lib/fwcheck.h>
#include <kernel/lib/string.h>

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

/* the RAM ranges, kept: the boot loader's map is not mapped once the kernel
 * runs, and /dev/mem asks after boot which pages are RAM */
#define BOOT_RAM_MAX 128
static uint64_t _ram[BOOT_RAM_MAX][2];
static uint32_t _ram_n;

void boot_ram_add(uint64_t addr, uint64_t len, uint64_t *top)
{
    if (!len || addr + len < addr) return;        /* empty, or wraps */
    if (addr + len > *top) *top = addr + len;
    if (_ram_n == BOOT_RAM_MAX) return;
    _ram[_ram_n][0] = addr;
    _ram[_ram_n][1] = len;
    _ram_n++;
}

/* the whole map as it came, for /sys/firmware/memmap */
static struct { uint64_t base, len; uint32_t type; } _map[BOOT_RAM_MAX];
static uint32_t _map_n;

void boot_map_add(uint64_t base, uint64_t len, uint32_t type)
{
    if (!len || base + len < base || _map_n == BOOT_RAM_MAX) return;
    _map[_map_n].base = base;
    _map[_map_n].len = len;
    _map[_map_n++].type = type;
}

int firmware_map_at(uint32_t i, uint64_t *base, uint64_t *len, uint32_t *type)
{
    if (i >= _map_n) return -1;
    *base = _map[i].base;
    *len = _map[i].len;
    *type = _map[i].type;
    return 0;
}

void boot_ram_foreach(void (*cb)(uint64_t, uint64_t, void *), void *ud)
{
    for (uint32_t i = 0; i < _ram_n; i++)
        cb(_ram[i][0], _ram[i][1], ud);
}

static int _mb2_efi;   /* the loader said EFI */
static int _mb2_efi_bits;   /* 32 or 64: which EFI system table tag came */
/* /sys/firmware/efi: 0 for BIOS, else the firmware's word size (a 64-bit CPU
 * can boot from 32-bit UEFI; GRUB then hands over the EFI32 table, tag 11) */
int firmware_booted_efi(void) { return _mb2_efi ? (_mb2_efi_bits ? _mb2_efi_bits : 64) : 0; }
EXPORT(firmware_booted_efi);

int mb2_get_fb(fb_info_t *out)
{
	if (!mb2_fb_valid) return -1;
	*out = mb2_fb;
	return 0;
}


static uint64_t _kept_base = 0;
static uint32_t _kept_size = 0;

void boot_reserved_get(uint64_t *base, uint32_t *size) { *base = _kept_base; *size = _kept_size; }
void boot_reserved_set(uint64_t base, uint32_t size)   { _kept_base = base; _kept_size = size; }

static uint64_t _rsdp_phys = 0;
static uint32_t _rsdp_len;
void boot_rsdp_set(uint64_t phys, uint32_t len) { _rsdp_phys = phys; _rsdp_len = len; }
uint64_t mb2_get_rsdp(void) { return _rsdp_phys; }
uint32_t mb2_get_rsdp_len(void) { return _rsdp_len; }

int x86_bios_numlock(void)
{
    if (_mb2_efi) return 0;
    volatile uint8_t *flags = (volatile uint8_t *)PHYS_TO_VIRT(0x417);
    return (*flags >> 5) & 1;
}

static void mb2_mmap(const fw_mb2_tag_t *t, uint64_t *max_ram)
{
    uint32_t esz = 0, count = fw_mb2_mmap(t, &esz);
    for (uint32_t i = 0; i < count; i++) {
        mb2_mmap_entry_t e;
        memcpy(&e, t->body + 8 + (uint64_t)i * esz, sizeof e);
        boot_map_add(e.addr, e.len, e.type);
        if (e.type == 1) boot_ram_add(e.addr, e.len, max_ram);
    }
}

static void mb2_framebuffer(const fw_mb2_tag_t *t)
{
    const mb2_fb_tag_t *fb = (const mb2_fb_tag_t *)t->body;
    uint32_t size = fw_fb_size(fb->pitch, fb->width, fb->height, fb->bpp);
    if (fb->type == 1 && t->len >= 30 && size && (fb->bpp == 32 || fb->bpp == 24 || fb->bpp == 16 || fb->bpp == 15)) {
        mb2_fb.fb          = (void *)fb->addr;
        mb2_fb.width       = fb->width;
        mb2_fb.height      = fb->height;
        mb2_fb.pitch       = fb->pitch;
        mb2_fb.depth       = fb->bpp;
        mb2_fb.fb_size     = size;
        mb2_fb.red_shift   = fb->red_pos;
        mb2_fb.green_shift = fb->green_pos;
        mb2_fb.blue_shift  = fb->blue_pos;
        mb2_fb_valid       = 1;
        kprintf(KERN_INFO "boot: framebuffer %dx%d %d-bit, %d bytes a row, at 0x%llx r=%d g=%d b=%d\n",
                fb->width, fb->height, fb->bpp, fb->pitch, (unsigned long long)fb->addr,
                fb->red_pos, fb->green_pos, fb->blue_pos);
    } else {
        /* fb_tty draws 32-bit pixels only: say why the screen stays dark */
        kprintf(KERN_WARN "boot: framebuffer %dx%d type %d, %d bits per pixel, pitch %d: not used "
                "(the console takes 15, 16, 24 or 32 with whole rows)\n", fb->width, fb->height, fb->type,
                fb->bpp, fb->pitch);
    }
}

/* The boot loader's information: every tag is taken through fw_mb2_next, so a
 * field is read only when its tag holds it (kernel/lib/fwcheck.c). */
void multiboot2_parse(uint64_t ptr, uint64_t *mem_size_out)
{
    if (ptr == 0) return;

    /* anywhere below 4 GB, which the direct map has from the start; GRUB puts it
     * behind a large initramfs */
    const uint8_t *info = (const uint8_t *)PHYS_TO_VIRT(ptr);
    uint32_t total_size = ((const mb2_info_t *)info)->total_size;
    if (total_size > FW_MB2_INFO_MAX) total_size = FW_MB2_INFO_MAX;
    boot_reserved_set(ptr, total_size);

    uint64_t max_ram = 0, efi_table = 0;
    uint32_t off = 8;
    fw_mb2_tag_t t;
    while (fw_mb2_next(info, total_size, &off, &t)) {
        /* EFI system table (11, 12), EFI memory map (17), boot services
         * left on (18), image handles (19, 20): the firmware is EFI, and the
         * BIOS data area means nothing */
        if (t.type == 11 || t.type == 12 || (t.type >= 17 && t.type <= 20))
            _mb2_efi = 1;
        if ((t.type == 11 && !efi_table) || t.type == 12) {
            _mb2_efi_bits = t.type == 11 ? 32 : 64;
            efi_table = 0;
            memcpy(&efi_table, t.body, t.type == 11 ? 4 : 8);
        }
        if (t.type == MB2_TAG_TYPE_CMDLINE) {
            if (!fw_mb2_string_ok(t.body, t.len)) continue;
            cmdline_init((const char *)t.body);
            klog_setup();      /* "quiet" from the very first line, as on Linux */
        } else if (t.type == MB2_TAG_TYPE_MMAP) {
            mb2_mmap(&t, &max_ram);
        } else if (t.type == MB2_TAG_TYPE_MODULE) {
            const mb2_module_t *mod = (const mb2_module_t *)t.body;
            if (mod->mod_end < mod->mod_start) continue;
            boot_initrd_start = (uint64_t)mod->mod_start;
            boot_initrd_size  = (uint64_t)(mod->mod_end - mod->mod_start);
            kprintf(KERN_DEBUG "boot: module start=0x%x end=0x%x\n", mod->mod_start, mod->mod_end);
        } else if (t.type == MB2_TAG_TYPE_ACPI_OLD || t.type == MB2_TAG_TYPE_ACPI_NEW) {
            /* The tag carries a copy of the RSDP, which acpi.c reads again
             * later, by its physical address. New (v2) wins if both present;
             * one that does not check out is not taken. */
            if (!fw_acpi_rsdp_ok(t.body, t.len)) continue;
            if (_rsdp_phys == 0 || t.type == MB2_TAG_TYPE_ACPI_NEW)
                boot_rsdp_set(VIRT_TO_PHYS(t.body), t.len);
        } else if (t.type == MB2_TAG_TYPE_FRAMEBUFFER) {
            mb2_framebuffer(&t);
        }
    }

    if (efi_table || !_mb2_efi) smbios_read(efi_table, _mb2_efi_bits);

    if (max_ram > 0)
        *mem_size_out = max_ram;
}
