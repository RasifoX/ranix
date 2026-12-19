/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The pure half of root=: how the command line names a device, the names Linux
 * gives Ranix's disks, and a file system's type, UUID and label as blkid reads
 * them. No kernel calls, so tests/host_rootspec.c checks it on a host against
 * mkfs images. The mounting itself is kernel/rootfs.c. */
#ifndef KERNEL_LIB_ROOTSPEC_H
#define KERNEL_LIB_ROOTSPEC_H

#ifdef HOST_TEST
#include <stddef.h>
#include <stdint.h>
#else
#include <uapi/types.h>
#endif

enum {
	ROOTSPEC_NAME,        /* /dev/vda1, /dev/sda, /dev/nvme0n1p2, or a Ranix name */
	ROOTSPEC_UUID,        /* the file system's UUID (UUID=) */
	ROOTSPEC_PARTUUID,    /* the GPT partition GUID, or MBR "SSSSSSSS-PP" (PARTUUID=) */
	ROOTSPEC_LABEL,       /* the file system's label (LABEL=) */
	ROOTSPEC_PARTLABEL,   /* the GPT partition name (PARTLABEL=) */
	ROOTSPEC_DEVNO,       /* MAJ:MIN, or Linux's hex form (root=0801) */
};

typedef struct {
	int      kind;
	char     value[64];   /* the name without "/dev/", or the identity */
	uint32_t major, minor;
} rootspec_t;

/* 0 and *out filled, or -1: empty or too long. */
int rootspec_parse(const char *s, rootspec_t *out);

/* Ranix's disk name families, in Linux's naming */
enum { RS_CLASS_OTHER, RS_CLASS_VD, RS_CLASS_SD, RS_CLASS_NVME, RS_CLASS_MMC };
int  rootspec_disk_class(const char *ranix_name);
/* Linux's name of a whole disk: index is its place among the disks of its
 * class, in the order they were found ("sata0" first of class SD -> "sda") */
void rootspec_linux_disk(const char *ranix_name, int index, char *out, size_t cap);
/* "sd" and the letters of index: 0 "sda", 25 "sdz", 26 "sdaa" */
void rootspec_sd_letters(int index, char *out, size_t cap);
/* Linux's name of partition part_no (from 1) of disk ("vda" 1 -> "vda1",
 * "nvme0n1" 2 -> "nvme0n1p2") */
void rootspec_linux_part(const char *disk, int part_no, char *out, size_t cap);

/* 1 when two identities are the same, ignoring case (UUIDs are written both ways) */
int rootspec_id_equal(const char *a, const char *b);

/* Read count 512-byte sectors from lba; 0 on success */
typedef int (*rootspec_read_t)(void *ctx, uint64_t lba, void *buf, uint32_t count);

typedef struct {
	char type[12];    /* "ext4", "ext3", "ext2", "vfat", "exfat", "ntfs", "iso9660" */
	char uuid[40];    /* as blkid prints it; empty if the file system has none */
	char label[48];   /* empty if none */
} rootspec_fsid_t;

/* The file system on a device: 0 and *id filled, or -1 if none is known.
 * buf is scratch of at least 2048 bytes. */
int rootspec_identify(rootspec_read_t rd, void *ctx, uint8_t *buf, rootspec_fsid_t *id);

#endif
