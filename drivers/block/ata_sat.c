/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/scsi.h>
#include <kernel/block.h>
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#include <kernel/errno.h>

/*
 * SCSI commands for an ATA disk, as T10's SCSI / ATA Translation (SAT-5)
 * describes them and Linux's libata-scsi answers them: an ATA disk on Linux
 * is an sd device, so tools read its identity with INQUIRY and its health
 * with ATA PASS-THROUGH. Written from SPC-5, SBC-4 and SAT-5; the answers
 * are laid out the way those standards say.
 *
 * Simulated here from what the driver knows: INQUIRY (standard data and VPD
 * pages 00, 80, 83, 89, B0, B1), TEST UNIT READY, READ CAPACITY (10/16),
 * MODE SENSE (6/10), REQUEST SENSE. Turned into ATA commands: READ and
 * WRITE (10/16) through the block layer, so a protected disk stays
 * protected; SYNCHRONIZE CACHE; ATA PASS-THROUGH (12/16) for the commands
 * that only report (IDENTIFY, SMART read data / thresholds / log / return
 * status, CHECK POWER MODE, READ LOG EXT). A pass-through write or a
 * firmware command would go around the disk's write protection, so those
 * are refused: ILLEGAL REQUEST, INVALID FIELD IN CDB.
 */

#define ATA_ID_WORDS 256

static void be16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void be32(uint8_t *p, uint32_t v) { be16(p, v >> 16); be16(p + 2, v); }
static void be64(uint8_t *p, uint64_t v) { be32(p, (uint32_t)(v >> 32)); be32(p + 4, (uint32_t)v); }
static uint32_t get16(const uint8_t *p) { return ((uint32_t)p[0] << 8) | p[1]; }
static uint32_t get32(const uint8_t *p) { return (get16(p) << 16) | get16(p + 2); }
static uint64_t get64(const uint8_t *p) { return ((uint64_t)get32(p) << 32) | get32(p + 4); }

/* An IDENTIFY string: two characters a word, the first in the high byte.
 * Spaces when the disk gave no IDENTIFY data. */
static void id_string(const uint16_t *id, int word, int chars, uint8_t *out)
{
    for (int i = 0; i < chars; i += 2) {
        uint16_t w = id ? id[word + i / 2] : 0x2020;
        out[i] = (uint8_t)(w >> 8);
        if (i + 1 < chars) out[i + 1] = (uint8_t)w;
    }
}

static uint16_t id_word(const uint16_t *id, int w) { return id ? id[w] : 0; }

/* IDENTIFY words 106: logical sectors per physical sector, as a power of two */
static int id_log2_per_phys(const uint16_t *id)
{
    uint16_t w = id_word(id, 106);
    return ((w & 0xC000) == 0x4000 && (w & (1u << 13))) ? (w & 0xF) : 0;
}

static void sat_invalid_field(scsi_req_t *rq) { scsi_sense_fixed(rq, SK_ILLEGAL_REQUEST, 0x24, 0x00); }

/* Hand back n bytes of simulated data, no more than the CDB's allocation length. */
static void sat_reply(scsi_req_t *rq, const uint8_t *data, uint32_t n, uint32_t alloc)
{
    uint32_t c = n < alloc ? n : alloc;
    if (rq->dir != SCSI_DIR_IN) c = 0;
    if (c > rq->len) c = rq->len;
    memcpy(rq->buf, data, c);
    rq->resid = rq->len - c;
}

/* The sense an ATA error register means (SAT-5 table "ATA error to SCSI sense") */
static void sat_ata_error_sense(uint8_t status, uint8_t error, uint8_t *key, uint8_t *asc, uint8_t *ascq)
{
    *key = SK_ABORTED_COMMAND; *asc = 0; *ascq = 0;
    if (!status) return;                                   /* no answer from the device */
    if (status & 0x20) { *key = SK_HARDWARE_ERROR; *asc = 0x44; return; }   /* device fault */
    if (error & 0x80) { *asc = 0x47; return; }             /* ICRC: interface CRC error */
    if (error & 0x40) { *key = SK_MEDIUM_ERROR; *asc = 0x11; *ascq = 0x04; return; }  /* UNC */
    if (error & 0x10) { *key = SK_ILLEGAL_REQUEST; *asc = 0x21; return; }   /* IDNF: no such LBA */
}

static void sat_inquiry_std(const uint16_t *id, uint8_t *d)
{
    memset(d, 0, 96);
    d[0] = 0x00;            /* direct access block device, connected */
    d[2] = 0x05;            /* SPC-3 */
    d[3] = 0x02;            /* response data format 2 */
    d[4] = 96 - 5;          /* additional length */
    d[7] = 0x02;            /* CmdQue */
    memcpy(d + 8, "ATA     ", 8);
    id_string(id, 27, 16, d + 16);            /* model: its first 16 characters */
    id_string(id, 25, 4, d + 32);             /* firmware revision: its last four, */
    if (!memcmp(d + 32, "    ", 4)) id_string(id, 23, 4, d + 32);   /* or the first if blank */
    be16(d + 58, 0x0060);   /* version descriptors: SAM-3, SPC-3, SBC-2 */
    be16(d + 60, 0x0300);
    be16(d + 62, 0x0320);
}

/* Device identification: the serial (vendor specific), the SAT form "ATA" +
 * model + serial (T10 vendor id) and, if the disk has one, its world wide name. */
static uint32_t sat_vpd_83(const uint16_t *id, uint8_t *d)
{
    uint32_t n = 4;
    d[n] = 2; d[n + 3] = 20; n += 4;          /* ASCII, vendor specific */
    id_string(id, 10, 20, d + n); n += 20;
    d[n] = 2; d[n + 1] = 1; d[n + 3] = 68; n += 4;   /* ASCII, T10 vendor id */
    memcpy(d + n, "ATA     ", 8); n += 8;
    id_string(id, 27, 40, d + n); n += 40;
    id_string(id, 10, 20, d + n); n += 20;
    if ((id_word(id, 87) & 0xC100) == 0x4100) {   /* words 108-111 hold the WWN */
        d[n] = 1; d[n + 1] = 3; d[n + 3] = 8; n += 4;   /* binary, NAA */
        for (int i = 0; i < 4; i++) be16(d + n + 2 * i, id_word(id, 108 + i));
        n += 8;
    }
    be16(d + 2, n - 4);
    return n;
}

static int sat_inquiry(block_device_t *dev, const ata_port_ops_t *ops, scsi_req_t *rq)
{
    const uint8_t *c = rq->cdb;
    const uint16_t *id = ops->id;
    uint32_t alloc = get16(c + 3);
    int evpd = c[1] & 1;
    if ((c[1] & 2) || (!evpd && c[2])) { sat_invalid_field(rq); return 0; }
    uint8_t *d = kmalloc(600);
    if (!d) return -ENOMEM;
    uint32_t n = 0;
    if (!evpd) {
        sat_inquiry_std(id, d);
        n = 96;
    } else {
        d[1] = c[2];
        switch (c[2]) {
        case 0x00: {
            static const uint8_t pages[] = { 0x00, 0x80, 0x83, 0x89, 0xB0, 0xB1 };
            memcpy(d + 4, pages, sizeof pages);
            n = 4 + sizeof pages;
            break;
        }
        case 0x80:   /* unit serial number, as IDENTIFY words 10-19 have it */
            id_string(id, 10, 20, d + 4);
            n = 24;
            break;
        case 0x83:
            n = sat_vpd_83(id, d);
            break;
        case 0x89:   /* ATA information: the translator, the signature, IDENTIFY */
            memcpy(d + 8, "RANIX   ", 8);
            memcpy(d + 16, "Ranix SAT       ", 16);
            memcpy(d + 32, "1.0 ", 4);
            d[36] = 0x34;     /* register device to host FIS */
            d[38] = 0x50;     /* status: ready, seek complete */
            d[39] = 0x01;     /* error: diagnostics passed */
            d[40] = 0x01;     /* LBA low and count 1, mid and high 0: an ATA disk */
            d[48] = 0x01;
            d[56] = 0xEC;     /* IDENTIFY DEVICE answered below */
            if (id) memcpy(d + 60, id, 512);
            n = 572;
            break;
        case 0xB0:   /* block limits */
            be16(d + 6, 1u << id_log2_per_phys(id));   /* optimal transfer granularity */
            be32(d + 8, dev->scsi_max_bytes / 512);    /* maximum transfer length */
            n = 64;
            break;
        case 0xB1:   /* block device characteristics */
            be16(d + 4, id_word(id, 217));             /* rotation rate, 1: not rotating */
            d[7] = id_word(id, 168) & 0xF;             /* nominal form factor */
            n = 64;
            break;
        default:
            kfree(d);
            sat_invalid_field(rq);
            return 0;
        }
        be16(d + 2, n - 4);
    }
    sat_reply(rq, d, n, alloc);
    kfree(d);
    return 0;
}

static void sat_read_capacity(block_device_t *dev, const ata_port_ops_t *ops, scsi_req_t *rq)
{
    const uint8_t *c = rq->cdb;
    uint8_t d[32];
    memset(d, 0, sizeof d);
    uint64_t last = dev->size_blocks ? dev->size_blocks - 1 : 0;
    if (c[0] == 0x25) {
        be32(d, last > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)last);   /* past it: ask with (16) */
        be32(d + 4, BLOCK_SIZE);
        sat_reply(rq, d, 8, 8);
        return;
    }
    be64(d, last);
    be32(d + 8, BLOCK_SIZE);
    d[13] = (uint8_t)id_log2_per_phys(ops->id);
    uint16_t align = id_word(ops->id, 209);       /* logical sector offset in the physical one */
    if ((align & 0xC000) == 0x4000) be16(d + 14, align & 0x3FFF);
    sat_reply(rq, d, 32, get32(c + 10));
}

/* MODE SENSE pages: read-write error recovery (01), caching (08), control (0A).
 * Nothing is changeable: there is no MODE SELECT. */
static uint32_t sat_mode_page(const uint16_t *id, int page, int pc, uint8_t *p)
{
    uint32_t n;
    switch (page) {
    case 0x01: n = 12; memset(p, 0, n); if (pc != 1) p[2] = 0x80; break;          /* AWRE */
    case 0x08:
        n = 20; memset(p, 0, n);
        if (pc != 1) {
            if (id_word(id, 85) & (1u << 5)) p[2] |= 1u << 2;          /* WCE: write cache on */
            if (!(id_word(id, 85) & (1u << 6))) p[12] |= 1u << 5;      /* DRA: no read look-ahead */
        }
        break;
    case 0x0A: n = 12; memset(p, 0, n); if (pc != 1) { p[8] = 0xFF; p[9] = 0xFF; } break;  /* busy timeout */
    default: return 0;
    }
    p[0] = (uint8_t)page;
    p[1] = (uint8_t)(n - 2);
    return n;
}

static void sat_mode_sense(const uint16_t *id, scsi_req_t *rq)
{
    const uint8_t *c = rq->cdb;
    int ten = c[0] == 0x5A;
    int dbd = c[1] & 0x08, pc = c[2] >> 6, page = c[2] & 0x3F, sub = c[3];
    uint32_t alloc = ten ? get16(c + 7) : c[4];
    if (pc == 3) { scsi_sense_fixed(rq, SK_ILLEGAL_REQUEST, 0x39, 0x00); return; }   /* saving not supported */
    if (sub != 0 && !(page == 0x3F && sub == 0xFF)) { sat_invalid_field(rq); return; }

    uint8_t d[128];
    memset(d, 0, sizeof d);
    uint32_t hl = ten ? 8 : 4, n = hl;
    if (!dbd) {                            /* one block descriptor: count unspecified, 512-byte blocks */
        be32(d + n + 4, BLOCK_SIZE);
        n += 8;
    }
    if (page == 0x3F) {
        static const int all[] = { 0x01, 0x08, 0x0A };
        for (unsigned i = 0; i < sizeof all / sizeof all[0]; i++) n += sat_mode_page(id, all[i], pc, d + n);
    } else {
        uint32_t m = sat_mode_page(id, page, pc, d + n);
        if (!m) { sat_invalid_field(rq); return; }
        n += m;
    }
    if (ten) { be16(d, n - 2); be16(d + 6, dbd ? 0 : 8); }
    else     { d[0] = (uint8_t)(n - 1); d[3] = dbd ? 0 : 8; }
    sat_reply(rq, d, n, alloc);
}

static int sat_rw(block_device_t *dev, scsi_req_t *rq)
{
    const uint8_t *c = rq->cdb;
    int write = c[0] == 0x2A || c[0] == 0x8A;
    int sixteen = c[0] == 0x88 || c[0] == 0x8A;
    if (rq->cdb_len < (sixteen ? 16 : 10)) { sat_invalid_field(rq); return 0; }
    uint64_t lba = sixteen ? get64(c + 2) : get32(c + 2);
    uint32_t cnt = sixteen ? get32(c + 10) : get16(c + 7);
    rq->resid = rq->len;
    if (!cnt) return 0;
    if (lba >= dev->size_blocks || cnt > dev->size_blocks - lba) {
        scsi_sense_fixed(rq, SK_ILLEGAL_REQUEST, 0x21, 0x00);   /* LBA out of range */
        return 0;
    }
    if ((uint64_t)cnt * BLOCK_SIZE > rq->len || rq->dir != (write ? SCSI_DIR_OUT : SCSI_DIR_IN)) {
        sat_invalid_field(rq);
        return 0;
    }
    if (write && dev->ro) { scsi_sense_fixed(rq, SK_DATA_PROTECT, 0x27, 0x00); return 0; }
    int rc = write ? block_write(dev, lba, rq->buf, cnt) : block_read(dev, lba, rq->buf, cnt);
    if (rc != 0) {
        scsi_sense_fixed(rq, SK_MEDIUM_ERROR, write ? 0x0C : 0x11, 0x00);   /* write error / unrecovered read */
        return 0;
    }
    rq->resid = rq->len - cnt * BLOCK_SIZE;
    return 0;
}

/* Descriptor format sense with the ATA Status Return descriptor (SAT-5 12.2.2.6):
 * the registers the device left, which is how smartctl reads the SMART verdict. */
static void sat_ata_sense(scsi_req_t *rq, const ata_taskfile_t *tf, int ext,
                          uint8_t key, uint8_t asc, uint8_t ascq)
{
    uint8_t *s = rq->sense;
    memset(s, 0, 22);
    s[0] = 0x72;
    s[1] = key; s[2] = asc; s[3] = ascq;
    s[7] = 14;
    uint8_t *d = s + 8;
    d[0] = 0x09; d[1] = 0x0C;
    d[2] = ext ? 1 : 0;
    d[3] = tf->error;
    d[4] = (uint8_t)(tf->count >> 8);  d[5] = (uint8_t)tf->count;
    d[6] = (uint8_t)(tf->lba >> 24);   d[7] = (uint8_t)tf->lba;
    d[8] = (uint8_t)(tf->lba >> 32);   d[9] = (uint8_t)(tf->lba >> 8);
    d[10] = (uint8_t)(tf->lba >> 40);  d[11] = (uint8_t)(tf->lba >> 16);
    d[12] = tf->device;
    d[13] = tf->status;
    rq->sense_len = 22;
    rq->status = SAM_CHECK_CONDITION;
}

/* The pass-through commands taken, with their data protocol and length in
 * sectors (-1: the COUNT field says). Every one of them only reports. */
static int sat_pt_allowed(const ata_taskfile_t *tf, int *prot, int *nsect)
{
    *prot = ATA_PROT_PIO_IN; *nsect = 1;
    switch (tf->command) {
    case 0xEC: return 1;                                  /* IDENTIFY DEVICE */
    case 0xE5: *prot = ATA_PROT_NODATA; *nsect = 0; return 1;   /* CHECK POWER MODE */
    case 0x2F: *nsect = -1; return 1;                     /* READ LOG EXT */
    case 0xB0:                                            /* SMART */
        switch (tf->feature & 0xFF) {
        case 0xD0: case 0xD1: return 1;                   /* READ DATA, READ THRESHOLDS */
        case 0xD5: *nsect = -1; return 1;                 /* READ LOG */
        case 0xDA: *prot = ATA_PROT_NODATA; *nsect = 0; return 1;   /* RETURN STATUS */
        }
        return 0;
    }
    return 0;
}

static void sat_pt_taskfile(const uint8_t *c, int ata16, int ext, ata_taskfile_t *tf)
{
    memset(tf, 0, sizeof *tf);
    if (ata16) {
        tf->feature = (uint16_t)(c[4] | (ext ? c[3] << 8 : 0));
        tf->count   = (uint16_t)(c[6] | (ext ? c[5] << 8 : 0));
        tf->lba     = (uint64_t)c[8] | ((uint64_t)c[10] << 8) | ((uint64_t)c[12] << 16);
        if (ext) tf->lba |= ((uint64_t)c[7] << 24) | ((uint64_t)c[9] << 32) | ((uint64_t)c[11] << 40);
        tf->device  = c[13];
        tf->command = c[14];
    } else {
        tf->feature = c[3];
        tf->count   = c[4];
        tf->lba     = (uint64_t)c[5] | ((uint64_t)c[6] << 8) | ((uint64_t)c[7] << 16);
        tf->device  = c[8];
        tf->command = c[9];
    }
}

static int sat_passthru(const ata_port_ops_t *ops, scsi_req_t *rq)
{
    const uint8_t *c = rq->cdb;
    int ata16 = c[0] == 0x85;
    if (rq->cdb_len < (ata16 ? 16 : 12)) { sat_invalid_field(rq); return 0; }
    int proto = (c[1] >> 1) & 0xF, ext = ata16 ? (c[1] & 1) : 0;
    int ck_cond = c[2] & 0x20, from_dev = c[2] & 0x08, t_length = c[2] & 3;
    ata_taskfile_t tf;
    sat_pt_taskfile(c, ata16, ext, &tf);
    int prot, nsect;
    if (!sat_pt_allowed(&tf, &prot, &nsect)) { sat_invalid_field(rq); return 0; }
    if (nsect < 0) nsect = tf.count;
    /* the CDB must describe the transfer the command makes: PIO data-in (4) of
     * nsect sectors into a buffer that holds them, or non-data (3) */
    if (prot == ATA_PROT_NODATA ? (proto != 3 || t_length)
                                : (proto != 4 || !from_dev || !t_length || !nsect ||
                                   rq->dir != SCSI_DIR_IN || (uint64_t)nsect * 512 > rq->len)) {
        sat_invalid_field(rq);
        return 0;
    }
    rq->resid = rq->len;
    int rc = ops->exec(ops->priv, &tf, prot, rq->buf, (uint32_t)nsect);
    if (rc == 0) rq->resid = rq->len - (uint32_t)nsect * 512;
    if (rc != 0) {
        uint8_t key, asc, ascq;
        sat_ata_error_sense(tf.status, tf.error, &key, &asc, &ascq);
        sat_ata_sense(rq, &tf, ext, key, asc, ascq);
    } else if (ck_cond) {
        sat_ata_sense(rq, &tf, ext, SK_RECOVERED_ERROR, 0x00, 0x1D);   /* ATA pass-through information available */
    }
    return 0;
}

static void sat_sync_cache(const ata_port_ops_t *ops, scsi_req_t *rq)
{
    ata_taskfile_t tf;
    memset(&tf, 0, sizeof tf);
    tf.command = (id_word(ops->id, 83) & (1u << 10)) ? 0xEA : 0xE7;   /* FLUSH CACHE EXT on 48-bit disks */
    tf.device = 0x40;
    if (ops->exec(ops->priv, &tf, ATA_PROT_NODATA, NULL, 0) != 0) {
        uint8_t key, asc, ascq;
        sat_ata_error_sense(tf.status, tf.error, &key, &asc, &ascq);
        scsi_sense_fixed(rq, key, asc, ascq);
    }
}

int ata_sat_command(block_device_t *dev, const ata_port_ops_t *ops, scsi_req_t *rq)
{
    const uint8_t *c = rq->cdb;
    rq->resid = rq->len;
    switch (c[0]) {
    case 0x00: return 0;                                   /* TEST UNIT READY */
    case 0x03: {                                           /* REQUEST SENSE: nothing pending */
        uint8_t d[18];
        memset(d, 0, sizeof d);
        int desc = c[1] & 1;
        d[0] = desc ? 0x72 : 0x70;
        if (!desc) d[7] = 10;
        sat_reply(rq, d, desc ? 8 : 18, c[4]);
        return 0;
    }
    case 0x12: return sat_inquiry(dev, ops, rq);
    case 0x25: sat_read_capacity(dev, ops, rq); return 0;
    case 0x9E:                                             /* SERVICE ACTION IN (16) */
        if ((c[1] & 0x1F) == 0x10) { sat_read_capacity(dev, ops, rq); return 0; }
        break;
    case 0x1A: case 0x5A: sat_mode_sense(ops->id, rq); return 0;
    case 0x28: case 0x88: case 0x2A: case 0x8A: return sat_rw(dev, rq);
    case 0x35: case 0x91: sat_sync_cache(ops, rq); return 0;
    case 0x85: case 0xA1: return sat_passthru(ops, rq);
    }
    scsi_sense_fixed(rq, SK_ILLEGAL_REQUEST, 0x20, 0x00);   /* invalid command operation code */
    return 0;
}
