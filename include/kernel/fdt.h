/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef _KERNEL_FDT_H
#define _KERNEL_FDT_H

#include <uapi/types.h>

#define FDT_MAGIC       0xD00DFEED

#define FDT_BEGIN_NODE  0x00000001
#define FDT_END_NODE    0x00000002
#define FDT_PROP        0x00000003
#define FDT_NOP         0x00000004
#define FDT_END         0x00000009

typedef struct {
    uint32_t magic;
    uint32_t totalsize;
    uint32_t off_dt_struct;
    uint32_t off_dt_strings;
    uint32_t off_mem_rsvmap;
    uint32_t version;
    uint32_t last_comp_version;
    uint32_t boot_cpuid_phys;
    uint32_t size_dt_strings;
    uint32_t size_dt_struct;
} fdt_header_t;

#define FDT_MAX_RELEASE 8

/* parsed system info from DTB */
typedef struct {
    uint64_t mem_base;
    uint64_t mem_size;       /* first region only (legacy fallback) */
    uint64_t mem_total;      /* sum of all /memory regions */
    uint32_t num_cpus;
    /* Per-CPU secondary-boot info read straight from the DTB (no hardcoding):
     * cpu_release[i] = spin-table release address (0 if cpu uses PSCI). */
    uint64_t cpu_release[FDT_MAX_RELEASE];
    uint32_t psci_present;   /* 1 if a /psci node exists */
    uint32_t psci_use_smc;   /* 1 if /psci method = "smc", 0 = "hvc" */
    char     model[64];
    char     compatible[64];
} fdt_info_t;

int         fdt_open(void *dtb_addr);            /* the tree readable by its nodes and no more, for a board's console */
int         fdt_init(void *dtb_addr);
fdt_info_t *fdt_get_info(void);
void        fdt_foreach_mem_region(void (*cb)(uint64_t, uint64_t, void *), void *ud);
void       *fdt_get_base(void);
uint32_t    fdt_get_size(void);
uint64_t    fdt_get_phys(void);
void        fdt_remap(void);
void        fdt_take_rng_seed(void);                /* /chosen's rng-seed: into the generator, and out of the tree */

/* The tree by nodes: a node is an int, -1 for none. */
int         fdt_next(int node);                  /* in the tree's order; after -1: the root */
int         fdt_parent(int node);
int         fdt_child(int parent, int after);    /* its first child (after -1), or the one past after */
const char *fdt_name(int node);                  /* with its unit address */
int         fdt_find(int parent, const char *name);  /* its first child of that name, unit address aside */
int         fdt_enabled(int node);               /* no status, or "okay" */
int         fdt_by_phandle(uint32_t phandle);
int         fdt_find_compatible(int after, const char *compat);   /* past after, enabled ones only */
const void *fdt_prop(int node, const char *name, uint32_t *len);
uint32_t    fdt_u32(int node, const char *name, uint32_t dflt);
uint64_t    fdt_cells(const void *p, uint32_t n);                 /* n cells of a property as one number */
/* the i-th range of reg as the CPU sees it, through the ranges of the buses above; 0 or -1 */
int         fdt_reg(int node, uint32_t i, uint64_t *addr, uint64_t *size);

/* A property of the root ("/") or of its child of that name; NULL when it is not there. */
const void *fdt_get_prop(const char *path, const char *prop_name, uint32_t *out_len);

/* The root's children of that name (unit address aside): cb(base, size, ud) with the first range of each one's reg */
void fdt_foreach_node(const char *prefix, void (*cb)(uint64_t, uint64_t, void *), void *ud);

#endif
