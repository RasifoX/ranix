/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_SCSI_H
#define KERNEL_SCSI_H

#include <uapi/types.h>

/*
 * SCSI commands from user space (SG_IO). kernel/scsi_sg.c takes the Linux
 * ioctls, checks who may send what and hands one scsi_req_t to the disk's
 * scsi hook (block_device_t.scsi). A driver whose disk speaks SCSI natively
 * would pass the command on; an ATA disk answers through the SAT translator
 * (drivers/block/ata_sat.c), as Linux's libata-scsi does.
 */

#define SCSI_DIR_NONE 0
#define SCSI_DIR_IN   1   /* device to memory */
#define SCSI_DIR_OUT  2   /* memory to device */

#define SCSI_SENSE_MAX 96   /* Linux SCSI_SENSE_BUFFERSIZE */

/* SCSI status byte (SAM) */
#define SAM_GOOD            0x00
#define SAM_CHECK_CONDITION 0x02

/* sense keys (SPC) */
#define SK_NO_SENSE        0x0
#define SK_RECOVERED_ERROR 0x1
#define SK_NOT_READY       0x2
#define SK_MEDIUM_ERROR    0x3
#define SK_HARDWARE_ERROR  0x4
#define SK_ILLEGAL_REQUEST 0x5
#define SK_DATA_PROTECT    0x7
#define SK_ABORTED_COMMAND 0xB

typedef struct scsi_req {
    const uint8_t *cdb;
    int            cdb_len;
    uint8_t       *buf;           /* kernel buffer, len bytes */
    uint32_t       len;
    int            dir;           /* SCSI_DIR_* */
    uint32_t       timeout_ms;    /* what the caller asked for, 0: the driver's own */
    /* filled by the hook */
    uint32_t       resid;         /* bytes of len not transferred */
    uint8_t        status;        /* SAM status */
    int            sense_len;
    uint8_t        sense[SCSI_SENSE_MAX];
} scsi_req_t;

/* Fixed format sense (SPC 0x70) with key/asc/ascq and CHECK CONDITION status. */
void scsi_sense_fixed(scsi_req_t *rq, uint8_t key, uint8_t asc, uint8_t ascq);

/* SG_IO and the other SCSI ioctls on a disk node. -ENOTTY when cmd is none of
 * them or the disk takes no SCSI commands. write_open: the node was opened for
 * writing. kernel/block.c calls it before the driver's own ioctls. */
struct block_device;
int scsi_block_ioctl(struct block_device *bd, int write_open, uint32_t cmd, uint64_t arg);
/* /dev/bsg/H:C:T:L for a disk with a scsi hook (Linux bsg, SG_IO v4) */
void scsi_bsg_register(struct block_device *bd);

/*
 * SCSI to ATA translation (SAT-5), for an AHCI or other ATA disk.
 */
typedef struct ata_taskfile {
    uint8_t  command;
    uint16_t feature;
    uint16_t count;
    uint64_t lba;      /* 48 bits */
    uint8_t  device;
    /* out: the device's final registers */
    uint8_t  status;
    uint8_t  error;
} ata_taskfile_t;

/* data protocol of one ATA command */
#define ATA_PROT_NODATA 0
#define ATA_PROT_PIO_IN 1
#define ATA_PROT_DMA_IN 2

typedef struct ata_port_ops {
    /* Run one command. buf takes nsect * 512 bytes for a data-in protocol.
     * The registers the device returned are written back into tf, also on
     * failure. 0: done without error; -1: ERR/DF set (tf says why) or no
     * answer (tf->status 0). Sleeps; serializes with the driver's own I/O. */
    int (*exec)(void *priv, ata_taskfile_t *tf, int prot, void *buf, uint32_t nsect);
    void *priv;
    const uint16_t *id;   /* IDENTIFY DEVICE data read at probe, 256 words */
} ata_port_ops_t;

/* Answer rq for an ATA disk (block_device_t.scsi of an ATA driver calls this). */
int ata_sat_command(struct block_device *dev, const ata_port_ops_t *ops, scsi_req_t *rq);

/* IDENTIFY words 85 and 87: the drive's write cache is on. For what is reported
 * only: SET FEATURES can turn it on later, so the drive is flushed either way. */
static inline int ata_id_write_cache(const uint16_t *id)
{
    return (id[87] & 0xC000) == 0x4000 && (id[85] & (1u << 5));
}

#endif
