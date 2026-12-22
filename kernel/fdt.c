/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The flattened device tree the boot loader passes (Devicetree Specification,
 * chapters 2 and 5), read in place: before paging and before any allocator. A
 * node is the offset of its record in the structure block, -1 for none. */
#include <kernel/fdt.h>
#include <kernel/csprng.h>
#include <kernel/kprintf.h>
#include <kernel/lib/string.h>
#include <kernel/init.h>
#include <asm/mmu.h>

static void *_dtb;
static uint64_t _dtb_phys;
static fdt_info_t _info;

/* ── big-endian cells ────────────────────────────────────── */

static uint32_t be32(const void *p)
{
    const volatile uint8_t *b = (const volatile uint8_t *)p;
    return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) |
           ((uint32_t)b[2] << 8)  |  (uint32_t)b[3];
}

uint64_t fdt_cells(const void *p, uint32_t n)
{
    uint64_t v = 0;
    for (uint32_t i = 0; i < n; i++) v = (v << 32) | be32((const uint8_t *)p + 4 * i);
    return v;
}

static void copy_str(char *dst, const void *src, uint32_t len, uint32_t max)
{
    if (len >= max) len = max - 1;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

/* ── the structure block, record by record ───────────────── */

static uint32_t hdr_word(size_t off) { return be32((const uint8_t *)_dtb + off); }
#define HDR(field) hdr_word(__builtin_offsetof(fdt_header_t, field))

static const uint8_t *structs(void) { return (const uint8_t *)_dtb + HDR(off_dt_struct); }

/* The record at off: its token, and in *next the offset after it. FDT_END past
 * the end and for what is no record, so a damaged tree ends every walk. */
static uint32_t fdt_record(uint32_t off, uint32_t *next)
{
    uint32_t size = _dtb ? HDR(size_dt_struct) : 0, len = 4;
    if (size < 4 || off > size - 4) return FDT_END;
    const uint8_t *p = structs() + off;
    uint32_t tok = be32(p);
    if (tok == FDT_BEGIN_NODE) {
        while (off + len < size && p[len]) len++;
        len = (len + 4) & ~3u;                      /* the name and its end */
    } else if (tok == FDT_PROP) {
        if (size < 12 || off > size - 12 || be32(p + 4) > size) return FDT_END;
        len = 12 + ((be32(p + 4) + 3) & ~3u);
    } else if (tok != FDT_END_NODE && tok != FDT_NOP) {
        return FDT_END;
    }
    if (len > size - off) return FDT_END;
    *next = off + len;
    return tok;
}

/* ── nodes ───────────────────────────────────────────────── */

int fdt_next(int node)
{
    uint32_t off = 0, next, tok;
    if (node >= 0 && fdt_record((uint32_t)node, &off) != FDT_BEGIN_NODE) return -1;
    while ((tok = fdt_record(off, &next)) != FDT_END && tok != FDT_BEGIN_NODE) off = next;
    return tok == FDT_BEGIN_NODE ? (int)off : -1;
}

int fdt_child(int parent, int after)
{
    uint32_t off, next, tok;
    int depth = after < 0 ? 0 : 1;                  /* how far below parent the walk is */
    if (parent < 0 || fdt_record((uint32_t)(after < 0 ? parent : after), &off) != FDT_BEGIN_NODE) return -1;
    for (; (tok = fdt_record(off, &next)) != FDT_END; off = next) {
        if (tok == FDT_BEGIN_NODE && depth++ == 0) return (int)off;
        if (tok == FDT_END_NODE && --depth < 0) return -1;
    }
    return -1;
}

#define FDT_MAX_DEPTH 16

int fdt_parent(int node)
{
    int open[FDT_MAX_DEPTH], depth = 0;
    uint32_t off = 0, next, tok;
    for (; (int)off < node && (tok = fdt_record(off, &next)) != FDT_END; off = next) {
        if (tok == FDT_BEGIN_NODE) {
            if (depth < FDT_MAX_DEPTH) open[depth] = (int)off;
            depth++;
        } else if (tok == FDT_END_NODE && --depth < 0) {
            return -1;
        }
    }
    return depth > 0 && depth <= FDT_MAX_DEPTH ? open[depth - 1] : -1;
}

const char *fdt_name(int node) { return (const char *)structs() + node + 4; }

const void *fdt_prop(int node, const char *name, uint32_t *len)
{
    uint32_t off, next, tok;
    if (node < 0 || fdt_record((uint32_t)node, &off) != FDT_BEGIN_NODE) return NULL;
    /* a node's properties come before its children */
    for (; (tok = fdt_record(off, &next)) == FDT_PROP || tok == FDT_NOP; off = next) {
        const uint8_t *p = structs() + off;
        if (tok == FDT_NOP || be32(p + 8) >= HDR(size_dt_strings)) continue;
        if (strcmp((const char *)_dtb + HDR(off_dt_strings) + be32(p + 8), name) != 0) continue;
        if (len) *len = be32(p + 4);
        return p + 12;
    }
    return NULL;
}

uint32_t fdt_u32(int node, const char *name, uint32_t dflt)
{
    uint32_t len;
    const void *p = fdt_prop(node, name, &len);
    return p && len >= 4 ? be32(p) : dflt;
}

int fdt_by_phandle(uint32_t phandle)
{
    int n = fdt_next(-1);
    while (n >= 0 && fdt_u32(n, "phandle", 0) != phandle) n = fdt_next(n);
    return n;
}

int fdt_enabled(int node)
{
    const char *s = fdt_prop(node, "status", NULL);
    return !s || strcmp(s, "okay") == 0 || strcmp(s, "ok") == 0;
}

int fdt_find_compatible(int after, const char *compat)
{
    for (int n = fdt_next(after); n >= 0; n = fdt_next(n)) {
        uint32_t len, i = 0;
        const char *list = fdt_prop(n, "compatible", &len);
        while (list && i < len && strcmp(list + i, compat) != 0) i += (uint32_t)strlen(list + i) + 1;
        if (list && i < len && fdt_enabled(n)) return n;
    }
    return -1;
}

/* How many cells an address and a size take below bus; -1 when no bus has that many. */
#define FDT_MAX_CELLS 4

static int bus_cells(int bus, uint32_t *addr, uint32_t *size)
{
    *addr = fdt_u32(bus, "#address-cells", 2);
    *size = fdt_u32(bus, "#size-cells", 1);
    return *addr && *addr <= FDT_MAX_CELLS && *size <= FDT_MAX_CELLS ? 0 : -1;
}

/* An address below bus as the bus above it sees it: a range of `ranges` covers
 * it, an empty one says they are the same. Without the property nothing below
 * bus can be reached. */
static int through_ranges(int bus, int above, uint64_t *addr)
{
    uint32_t len, ac, sc, pc, unused;
    const uint8_t *r = fdt_prop(bus, "ranges", &len);
    if (!r || bus_cells(bus, &ac, &sc) != 0 || bus_cells(above, &pc, &unused) != 0) return -1;
    if (!len) return 0;
    for (uint32_t step = 4 * (ac + pc + sc); len >= step; len -= step, r += step) {
        uint64_t from = fdt_cells(r, ac), size = fdt_cells(r + 4 * (ac + pc), sc);
        if (*addr < from || *addr - from >= size) continue;
        *addr += fdt_cells(r + 4 * ac, pc) - from;
        return 0;
    }
    return -1;
}

int fdt_reg(int node, uint32_t i, uint64_t *addr, uint64_t *size)
{
    int bus = fdt_parent(node), above;
    uint32_t len, ac, sc;
    const uint8_t *r = fdt_prop(node, "reg", &len);
    if (!r || bus_cells(bus, &ac, &sc) != 0 || len / (4 * (ac + sc)) <= i) return -1;
    r += 4 * (ac + sc) * i;
    *addr = fdt_cells(r, ac);
    if (size) *size = fdt_cells(r + 4 * ac, sc);
    for (; (above = fdt_parent(bus)) >= 0; bus = above)
        if (through_ranges(bus, above, addr) != 0) return -1;
    return 0;
}

/* ── the root and its children by name ───────────────────── */

/* "memory" names memory@40000000 too */
static int node_name_match(const char *node, const char *name)
{
    size_t n = strlen(name);
    return strncmp(node, name, n) == 0 && (node[n] == '\0' || node[n] == '@');
}

static int find_child(int parent, const char *name, int after)
{
    int n = fdt_child(parent, after);
    while (n >= 0 && !node_name_match(fdt_name(n), name)) n = fdt_child(parent, n);
    return n;
}

int fdt_find(int parent, const char *name) { return find_child(parent, name, -1); }

static int top_node(const char *name, int after) { return find_child(fdt_next(-1), name, after); }

const void *fdt_get_prop(const char *path, const char *prop_name, uint32_t *out_len)
{
    if (*path == '/') path++;
    return fdt_prop(*path ? top_node(path, -1) : fdt_next(-1), prop_name, out_len);
}

void fdt_foreach_mem_region(void (*cb)(uint64_t, uint64_t, void *), void *ud)
{
    uint64_t base, size;
    for (int n = top_node("memory", -1); n >= 0; n = top_node("memory", n))
        for (uint32_t i = 0; fdt_reg(n, i, &base, &size) == 0; i++)
            if (size) cb(base, size, ud);
}

void fdt_foreach_node(const char *prefix, void (*cb)(uint64_t, uint64_t, void *), void *ud)
{
    uint64_t base, size;
    for (int n = top_node(prefix, -1); n >= 0; n = top_node(prefix, n))
        if (fdt_reg(n, 0, &base, &size) == 0 && size) cb(base, size, ud);
}

/* ── what the kernel wants early, into fdt_info_t ────────── */

static uint64_t prop_number(int node, const char *name)
{
    uint32_t len;
    const void *p = fdt_prop(node, name, &len);
    return p && (len == 4 || len == 8) ? fdt_cells(p, len / 4) : 0;
}

static void parse_initrd(void)
{
    int chosen = top_node("chosen", -1);
    uint64_t start = prop_number(chosen, "linux,initrd-start"), end = prop_number(chosen, "linux,initrd-end");
    if (start) boot_initrd_start = start;
    if (start && end > start) boot_initrd_size = end - start;
}

static void add_memory(uint64_t base, uint64_t size, void *ud)
{
    (void)ud;
    if (!_info.mem_total) { _info.mem_base = base; _info.mem_size = size; }
    _info.mem_total += size;
}

/* the CPUs, and each one's spin-table release address where it has one */
static void parse_cpus(void)
{
    int cpus = top_node("cpus", -1);
    _info.num_cpus = 0;
    for (int n = fdt_child(cpus, -1); n >= 0; n = fdt_child(cpus, n)) {
        if (!node_name_match(fdt_name(n), "cpu")) continue;
        if (_info.num_cpus < FDT_MAX_RELEASE) _info.cpu_release[_info.num_cpus] = prop_number(n, "cpu-release-addr");
        _info.num_cpus++;
    }
    if (_info.num_cpus == 0)
        _info.num_cpus = 1;
}

/* PSCI conduit: /psci { method = "hvc" | "smc" }. On a Pi 4 the firmware
 * provides PSCI at EL3 via SMC; QEMU virt uses HVC. */
static void parse_psci(void)
{
    const char *m = fdt_get_prop("psci", "method", NULL);
    _info.psci_present = m != NULL;
    _info.psci_use_smc = m && strcmp(m, "smc") == 0;
}

static void parse_info(void)
{
    uint32_t len;
    const void *val;

    memset(&_info, 0, sizeof _info);
    parse_initrd();
    val = fdt_get_prop("/", "model", &len);
    if (val) copy_str(_info.model, val, len, sizeof(_info.model));
    else     copy_str(_info.model, "unknown", 7, sizeof(_info.model));
    val = fdt_get_prop("/", "compatible", &len);
    if (val) copy_str(_info.compatible, val, len, sizeof(_info.compatible));
    fdt_foreach_mem_region(add_memory, NULL);
    parse_cpus();
    parse_psci();
}

/* ── public API ──────────────────────────────────────────── */

int fdt_open(void *dtb_addr)
{
    const fdt_header_t *hdr = dtb_addr;
    if (!hdr || be32(&hdr->magic) != FDT_MAGIC) return -1;
    _dtb = dtb_addr;
    _dtb_phys = (uint64_t)(uintptr_t)dtb_addr;
    return 0;
}

int fdt_init(void *dtb_addr)
{
    if (!dtb_addr)
        return -1;

    if (fdt_open(dtb_addr) != 0) {
    #ifndef __x86_64__
    	kprintf(KERN_ERR "fdt: bad magic: 0x%x\n", be32(dtb_addr));
    #endif
    	return -1;
    }

    parse_info();

    kprintf(KERN_INFO "fdt: %s, ram %d MB, %d cpus\n",
            _info.model, (int)(_info.mem_total >> 20), (int)_info.num_cpus);

    return 0;
}

fdt_info_t *fdt_get_info(void) { return &_info; }
void       *fdt_get_base(void) { return _dtb; }
uint64_t    fdt_get_phys(void) { return _dtb_phys; }

/* Call after mmu_init to remap _dtb from physical to virtual address */
void fdt_remap(void)
{
    if (!_dtb) return;
    /* only while it is still the physical address fdt_init was handed */
    if ((uint64_t)(uintptr_t)_dtb == _dtb_phys)
        _dtb = (void *)(uintptr_t)PHYS_TO_VIRT(_dtb_phys);
}

uint32_t fdt_get_size(void)
{
    return _dtb ? HDR(totalsize) : 0;
}

void fdt_take_rng_seed(void)
{
    uint32_t len;
    void *seed = (void *)(uintptr_t)fdt_prop(top_node("chosen", -1), "rng-seed", &len);
    if (!seed) return;
    csprng_add_entropy(seed, len);
    memset(seed, 0, len);
}
