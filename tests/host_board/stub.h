/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The few kernel interfaces the board code under test uses (kernel/fdt.c,
 * drivers/pci/setup.c, drivers/virtio/queue.c), on the host's C library. */
#ifndef HOST_BOARD_STUB_H
#define HOST_BOARD_STUB_H
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define KERN_ERR
#define KERN_WARN
#define KERN_INFO
#define KERN_DEBUG
#define kprintf(...) ((void)snprintf((char[256]){ 0 }, 256, __VA_ARGS__))

#define PHYS_TO_VIRT(p) (p)
#define VIRT_TO_PHYS(v) (v)

#define PAGE_SIZE 4096
#define buddy_alloc(order)    aligned_alloc(PAGE_SIZE, (size_t)PAGE_SIZE << (order))
#define buddy_free(pa, order) ((void)(order), free((void *)(uintptr_t)(pa)))
#define kmalloc(n) malloc(n)
#define kfree(p)   free(p)
#define cpu_relax() ((void)0)
#define smp_mb()    __atomic_thread_fence(__ATOMIC_SEQ_CST)
#define smp_rmb()   __atomic_thread_fence(__ATOMIC_ACQUIRE)
#define smp_wmb()   __atomic_thread_fence(__ATOMIC_RELEASE)
extern uint64_t boot_initrd_start, boot_initrd_size;

#endif
