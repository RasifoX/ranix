/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * USB mass storage for every host controller: Bulk-Only Transport, the SCSI
 * commands a disk needs, the block device each LUN 0 becomes, and the
 * configuration parsing that finds the interface. The controller (xHCI, UHCI)
 * gives bulk transfers, recovery after an error, the BOT reset and its lock
 * (include/drivers/usb/usb_bot.h). This was part of the xHCI driver; it moved
 * out when UHCI needed the same, so the protocol exists once and the usbN names
 * come from one pool.
 *
 * The block layer has no unregister: mounts, open nodes and /dev keep pointers to
 * a device. So a name, once registered, stays; the hardware behind it comes and
 * goes. Pulled, a disk drops its device at once and reads fail; plugged, a new
 * disk takes the first name nothing holds. All of it under the controller's
 * lock, which every transfer holds too.
 */
#include <uapi/types.h>
#include <kernel/block.h>
#include <kernel/kprintf.h>
#include <kernel/lib/string.h>
#include <kernel/lib/kfmt.h>
#include <asm/arch.h>
#include <drivers/usb/usb_bot.h>
#include <drivers/usb/usb_time.h>

#define MAX_DISKS 16          /* names usb0..: a pulled disk's name is reused once nothing holds it */

typedef struct usb_bot_disk {
	block_device_t bd;
	usb_bot_t *dev;            /* NULL while nothing is plugged in behind it */
	const usb_bot_ops_t *ops;  /* its controller's lock, kept when it is pulled */
	uint8_t   registered;
	volatile uint8_t probe;    /* partitions to read, outside the lock */
} usb_bot_disk_t;

static usb_bot_disk_t g_disk[MAX_DISKS];

static void bot_delay_ms(uint32_t ms)
{
	uint64_t t = usb_now();
	while (usb_since(t) < ms * USB_NS_PER_MS) cpu_relax();
}

/* ---- BOT ---- */

typedef struct {
	uint32_t sig;       /* 0x43425355 'USBC' */
	uint32_t tag;
	uint32_t len;       /* data transfer length */
	uint8_t  flags;     /* bit7: 1=IN */
	uint8_t  lun;
	uint8_t  cblen;     /* command block length */
	uint8_t  cb[16];
} __attribute__((packed)) cbw_t;

typedef struct {
	uint32_t sig;       /* 0x53425355 'USBS' */
	uint32_t tag;
	uint32_t residue;
	uint8_t  status;
} __attribute__((packed)) csw_t;

#define BOT_SENSE     96    /* in the command page, behind the CSW */
#define BOT_SENSE_LEN 18

#define BOT_OK      0
#define BOT_CHECK   1       /* the device reports a failure: ask for sense */
#define BOT_FAIL   (-1)     /* the transport lost its place, recovery has been run */

static const char *bot_name(const usb_bot_t *b)
{
	return b->disk ? b->disk->bd.name : "disk";
}

/* Every command fails at once from here on, until it is plugged in again. */
static void bot_dead(usb_bot_t *b)
{
	b->dead = 1;
	kprintf(KERN_ERR "%s: %s: does not answer and is given up; plug it in again, best in another port (USB 2, no hub)\n",
	        b->ops->name, bot_name(b));
}

/* The transport lost its place. First the device's own reset; when it does not take
 * that, or the command after it is lost too, its port's. A line for the log says what
 * was lost, at most one in 5 s: a stick that hangs is otherwise only a slow machine. */
static void bot_abort(usb_bot_t *b, int rc)
{
	const cbw_t *cbw = (const cbw_t *)b->cmd;
	uint64_t now = usb_now();
	b->failed++;
	if (!b->said || usb_since(b->said) > 5000 * USB_NS_PER_MS) {
		const uint8_t *c = cbw->cb;
		b->said = now;
		char how[40];
		if (b->lost_code) ksnprintf(how, sizeof how, "transfer error, code %u", b->lost_code);
		else ksnprintf(how, sizeof how, "no answer in time");
		kprintf(KERN_WARN "%s: %s, %u Mbit/s: command %02x, block %u, %u bytes: %s, try %u\n", b->ops->name,
		        bot_name(b), b->mbit, c[0],
		        (uint32_t)c[2] << 24 | (uint32_t)c[3] << 16 | (uint32_t)c[4] << 8 | c[5], cbw->len,
		        rc == USB_BOT_XFER_STALL ? "stalled" : rc == USB_BOT_XFER_ERROR ? how : "a wrong status", b->failed);
	}
	if (b->ops->reset(b) == 0 && b->failed < 2) return;
	if (!b->ops->restart) return;
	int r = b->ops->restart(b);
	for (uint32_t t = 1; r != 0 && t < 3; t++) {     /* its firmware may be starting again */
		bot_delay_ms(1000 * t);
		r = b->ops->restart(b);
	}
	if (r != 0) bot_dead(b);
	else kprintf(KERN_WARN "%s: %s: port reset, the disk is back\n", b->ops->name, bot_name(b));
}

/* one SCSI command: the CBW, a data stage at phys, the CSW */
static int bot_scsi(usb_bot_t *b, const uint8_t *cdb, int cdblen, int data_in,
                    uint64_t phys, uint32_t dlen, int want_all)
{
	cbw_t *cbw = (cbw_t *)b->cmd;
	uint32_t tag = ++b->tag;
	memset(cbw, 0, sizeof(*cbw));
	cbw->sig = 0x43425355;
	cbw->tag = tag;
	cbw->len = dlen;
	cbw->flags = data_in ? 0x80 : 0;
	cbw->lun = 0;
	cbw->cblen = (uint8_t)cdblen;
	memcpy(cbw->cb, cdb, (size_t)cdblen);
	uint32_t got = 0;
	int rc = b->ops->bulk(b, 0, b->cmd_phys, 31, &got);
	if (rc != USB_BOT_XFER_OK) { bot_abort(b, rc); return BOT_FAIL; }

	uint32_t moved = 0;
	if (dlen) {
		rc = b->ops->bulk(b, data_in, phys, dlen, &moved);
		if (rc == USB_BOT_XFER_STALL) b->ops->recover(b, data_in, 1);   /* the CSW still follows */
		else if (rc != USB_BOT_XFER_OK) { bot_abort(b, rc); return BOT_FAIL; }
	}

	csw_t *csw = (csw_t *)(b->cmd + 64);
	memset(csw, 0, sizeof(*csw));
	rc = b->ops->bulk(b, 1, b->cmd_phys + 64, 13, &got);
	if (rc == USB_BOT_XFER_STALL) {
		b->ops->recover(b, 1, 1);
		rc = b->ops->bulk(b, 1, b->cmd_phys + 64, 13, &got);
	}
	if (rc != USB_BOT_XFER_OK) { bot_abort(b, rc); return BOT_FAIL; }
	if (got != 13 || csw->sig != 0x53425355 || csw->tag != tag || csw->status > 1) {
		bot_abort(b, USB_BOT_XFER_OK);
		return BOT_FAIL;
	}
	b->failed = b->given_up = 0;
	if (csw->status) return BOT_CHECK;
	if (want_all && (moved != dlen || csw->residue)) return BOT_FAIL;
	return BOT_OK;
}

#define BOT_NO_MEDIUM (-2)   /* NOT READY, medium not present (ASC 3Ah): a card reader with no card */

/* A command with the retries a real bridge needs: a unit attention after reset, or
 * not ready while the drive behind it wakes. No medium is said at once: waiting
 * for a card nobody put in cost seconds per empty reader at every boot. */
static int bot_command(usb_bot_t *b, const uint8_t *cdb, int cdblen, int data_in,
                       uint32_t dlen, int want_all)
{
	const uint8_t *sense = b->cmd + BOT_SENSE;   /* not in b->data: a write is sent again from there */
	int lost = 0;
	for (int t = 0; t < 8 && !b->dead; t++) {
		int rc = bot_scsi(b, cdb, cdblen, data_in, b->data_phys, dlen, want_all);
		if (rc == BOT_OK) return 0;
		if (rc == BOT_CHECK) {
			static const uint8_t rs[6] = {0x03, 0, 0, 0, BOT_SENSE_LEN, 0};
			memset(b->cmd + BOT_SENSE, 0, BOT_SENSE_LEN);
			rc = bot_scsi(b, rs, 6, 1, b->cmd_phys + BOT_SENSE, BOT_SENSE_LEN, 0);
		}
		if (rc != BOT_OK) {
			if (++lost < 3) continue;
			/* two commands given up one after the other, each after resets: the
			 * others on this lock do not wait for it any longer */
			if (b->failed && ++b->given_up >= 2) bot_dead(b);
			return -1;
		}
		uint8_t key = sense[2] & 0xF;
		if (key == 2 && sense[12] == 0x3A) return BOT_NO_MEDIUM;
		/* NOT READY, UNIT ATTENTION and ABORTED COMMAND pass; so may a medium or
		 * hardware error, and "no sense" or "recovered" after a failed status */
		if (key != 2 && key != 6 && key != 0xB && (key > 4 || t >= 3)) return -1;
		bot_delay_ms(key == 2 ? 200 : 10);
	}
	return -1;
}

/* One transfer of nb device blocks, in or out of b->data. */
static int bot_rw(usb_bot_t *b, int write, uint64_t blk, uint32_t nb)
{
	uint8_t cdb[16];
	int len;
	memset(cdb, 0, sizeof(cdb));
	if ((blk + nb) >> 32) {
		cdb[0] = write ? 0x8A : 0x88;          /* READ/WRITE(16), past 2 TB of 512s */
		for (int i = 0; i < 8; i++) cdb[2 + i] = (uint8_t)(blk >> (56 - 8 * i));
		cdb[12] = (uint8_t)(nb >> 8);
		cdb[13] = (uint8_t)nb;
		len = 16;
	} else {
		cdb[0] = write ? 0x2A : 0x28;
		cdb[2] = (uint8_t)(blk >> 24);
		cdb[3] = (uint8_t)(blk >> 16);
		cdb[4] = (uint8_t)(blk >> 8);
		cdb[5] = (uint8_t)blk;
		cdb[7] = (uint8_t)(nb >> 8);
		cdb[8] = (uint8_t)nb;
		len = 10;
	}
	return bot_command(b, cdb, len, !write, nb * b->blk, 1);
}

/* ---- the block device ---- */

/* The block layer counts 512-byte sectors, a bridge may show 4 KB blocks. */
static int bot_read(block_device_t *dev, uint64_t lba, void *buf, uint64_t count)
{
	usb_bot_disk_t *k = dev->priv;
	uint8_t *out = buf;
	int rc = 0;
	k->ops->lock();
	usb_bot_t *b = k->dev;
	if (!b) { k->ops->unlock(); return -1; }
	uint32_t spb = b->blk / 512;
	while (count) {
		uint32_t in = (uint32_t)(lba % spb);
		uint64_t want = in + count;
		uint32_t max = b->data_max / 512;
		uint32_t secs = want > max ? max : (uint32_t)want;
		uint32_t nb = (secs + spb - 1) / spb;
		if (nb * b->blk > b->data_max) nb = b->data_max / b->blk;
		if (bot_rw(b, 0, lba / spb, nb) != 0) { rc = -1; break; }
		uint64_t have = (uint64_t)nb * spb - in;
		if (have > count) have = count;
		memcpy(out, b->data + (uint64_t)in * 512, (size_t)have * 512);
		out += have * 512; lba += have; count -= have;
	}
	k->ops->unlock();
	return rc;
}

static int bot_write(block_device_t *dev, uint64_t lba, const void *buf, uint64_t count)
{
	usb_bot_disk_t *k = dev->priv;
	const uint8_t *in = buf;
	int rc = 0;
	k->ops->lock();
	usb_bot_t *b = k->dev;
	if (!b) { k->ops->unlock(); return -1; }
	uint32_t spb = b->blk / 512;
	if ((lba | count) & (spb - 1)) { k->ops->unlock(); return -1; }   /* no partial device block */
	while (count) {
		uint32_t secs = count > b->data_max / 512 ? b->data_max / 512 : (uint32_t)count;
		secs -= secs % spb;
		memcpy(b->data, in, (size_t)secs * 512);
		if (bot_rw(b, 1, lba / spb, secs / spb) != 0) { rc = -1; break; }
		in += (uint64_t)secs * 512; lba += secs; count -= secs;
	}
	k->ops->unlock();
	return rc;
}

#define BOT_FLUSH_MS 60000   /* Linux's SD_FLUSH_TIMEOUT: a disk emptying its cache */

/* SYNCHRONIZE CACHE(10), the whole disk */
static int bot_flush(block_device_t *dev)
{
	static const uint8_t cdb[10] = {0x35};
	usb_bot_disk_t *k = dev->priv;
	int rc = 0;
	k->ops->lock();
	usb_bot_t *b = k->dev;
	if (!b) rc = -1;
	else if (b->write_back) {
		b->wait_ms = BOT_FLUSH_MS;
		rc = bot_command(b, cdb, 10, 0, 0, 0);
		b->wait_ms = 0;
	}
	k->ops->unlock();
	return rc;
}

/* The caching mode page (8) of MODE SENSE(6): does the disk hold writes in a
 * volatile cache (WCE). All pages in 192 bytes is what Linux and Windows ask a
 * USB disk; one that shows no such page, as most sticks, writes through. */
static int bot_write_back(usb_bot_t *b)
{
	static const uint8_t cdb[6] = {0x1A, 0, 0x3F, 0, 192, 0};
	memset(b->data, 0, 192);
	if (bot_command(b, cdb, 6, 1, 192, 0) != 0) return 0;
	uint32_t end = b->data[0] + 1u, at = 4u + b->data[3];   /* header, block descriptors */
	if (end > 192) end = 192;
	while (at + 3 <= end) {
		const uint8_t *pg = b->data + at;
		if ((pg[0] & 0x7F) == 8) return (pg[2] & 4) != 0;
		if ((pg[0] & 0x40) && at + 4 > end) break;
		at += pg[0] & 0x40 ? 4u + ((uint32_t)pg[2] << 8 | pg[3]) : 2u + pg[1];
	}
	return 0;
}

/* last block and block size from READ CAPACITY (10, else 16); 0 when usable */
static int bot_capacity(usb_bot_t *b, uint64_t *last_out, uint32_t *bsz_out)
{
	uint8_t rc10[10] = {0x25};
	if (bot_command(b, rc10, 10, 1, 8, 1) != 0) {
		kprintf(KERN_ERR "%s: read capacity failed\n", b->ops->name);
		return -1;
	}
	const uint8_t *d = b->data;
	uint64_t last = (uint32_t)d[0] << 24 | (uint32_t)d[1] << 16 | (uint32_t)d[2] << 8 | d[3];
	uint32_t bsz  = (uint32_t)d[4] << 24 | (uint32_t)d[5] << 16 | (uint32_t)d[6] << 8 | d[7];
	if (last == 0xFFFFFFFFu) {                   /* too big for ten bytes */
		uint8_t rc16[16] = {0x9E, 0x10};
		rc16[13] = 32;
		if (bot_command(b, rc16, 16, 1, 32, 0) != 0) return -1;
		last = 0;
		for (int i = 0; i < 8; i++) last = last << 8 | d[i];
		bsz = (uint32_t)d[8] << 24 | (uint32_t)d[9] << 16 | (uint32_t)d[10] << 8 | d[11];
	}
	if ((bsz != 512 && bsz != 1024 && bsz != 2048 && bsz != 4096) || !last || bsz > b->data_max) {
		kprintf(KERN_ERR "%s: unusable capacity, block size %u\n", b->ops->name, bsz);
		return -1;
	}
	*last_out = last;
	*bsz_out = bsz;
	return 0;
}

/* a free name: registered and held by nothing, else never registered */
static usb_bot_disk_t *disk_name(void)
{
	for (int i = 0; i < MAX_DISKS; i++)
		if (g_disk[i].registered && !g_disk[i].dev && !g_disk[i].bd.users) return &g_disk[i];
	for (int i = 0; i < MAX_DISKS; i++)
		if (!g_disk[i].registered) return &g_disk[i];
	return NULL;
}

int usb_bot_attach(usb_bot_t *b)
{
	uint8_t inq[6] = {0x12, 0, 0, 0, 36, 0};
	if (bot_command(b, inq, 6, 1, 36, 0) != 0) {
		kprintf(KERN_ERR "%s: inquiry failed\n", b->ops->name);
		return -1;
	}
	if ((b->data[0] & 0x1F) != 0) {              /* peripheral type 0: a disk */
		kprintf(KERN_INFO "%s: lun 0 is not a disk (type %u)\n", b->ops->name, b->data[0] & 0x1F);
		return -1;
	}
	uint8_t rmb = b->data[1] >> 7;               /* the medium comes out: a card reader, most sticks */
	uint8_t tur[6] = {0};
	for (int t = 0; t < 25; t++) {               /* five seconds for a drive to wake */
		int r = bot_command(b, tur, 6, 0, 0, 0);
		if (r == 0 || b->dead) break;
		if (r == BOT_NO_MEDIUM) {
			kprintf(KERN_INFO "%s: a card reader with no card in it\n", b->ops->name);
			return USB_BOT_NO_MEDIUM;
		}
		bot_delay_ms(200);
	}
	uint64_t last;
	uint32_t bsz;
	if (bot_capacity(b, &last, &bsz) != 0) return -1;
	b->blk = bsz;
	b->write_back = (uint8_t)bot_write_back(b);

	usb_bot_disk_t *k = disk_name();
	if (!k) {
		kprintf(KERN_WARN "%s: all %d disk names are held\n", b->ops->name, MAX_DISKS);
		return -1;
	}
	int nr = (int)(k - g_disk);
	block_device_t *bd = &k->bd;
	bd->size_blocks = (last + 1) * (bsz / 512);
	bd->lba_size = bsz;
	bd->removable = rmb;
	bd->cache = b->write_back ? BLOCK_CACHE_BACK : BLOCK_CACHE_THROUGH;
	memcpy(bd->serial, b->serial, sizeof(bd->serial));
	b->disk = k;
	k->dev = b;
	k->ops = b->ops;
	if (k->registered) {
		block_device_rebind(bd);
		if (bd->ro) kprintf(KERN_INFO "block: %s read-only until allowed\n", bd->name);
	} else {
		int n = 0;
		block_sd_name(bd->name, sizeof bd->name);   /* usb-storage disks are sd* on Linux */
		bd->alias[n++] = 'u'; bd->alias[n++] = 's'; bd->alias[n++] = 'b';
		if (nr >= 10) bd->alias[n++] = (char)('0' + nr / 10);
		bd->alias[n++] = (char)('0' + nr % 10);
		bd->alias[n] = '\0';
		bd->read  = bot_read;
		bd->write = bot_write;
		bd->flush = bot_flush;
		bd->priv  = k;
		block_device_register(bd);
		k->registered = 1;
	}
	k->probe = 1;
	kprintf(KERN_INFO "%s: %s %lu sectors (bsz %u)\n", b->ops->name, bd->name,
	        (unsigned long)bd->size_blocks, bsz);
	return 0;
}

void usb_bot_detach(usb_bot_t *b)
{
	usb_bot_disk_t *k = b->disk;
	if (!k) return;
	k->dev = NULL;
	k->probe = 0;
	block_device_rebind(&k->bd);   /* partitions empty, protection back */
	k->bd.size_blocks = 0;
	b->disk = NULL;
	kprintf(KERN_INFO "%s: %s pulled%s\n", b->ops->name, k->bd.name,
	        k->bd.users ? ", still mounted or open" : "");
}

void usb_bot_probe(void)
{
	for (int i = 0; i < MAX_DISKS; i++) {
		usb_bot_disk_t *k = &g_disk[i];
		if (!k->probe || !__atomic_exchange_n(&k->probe, 0, __ATOMIC_SEQ_CST)) continue;
		block_probe_partitions(&k->bd);
	}
}

/* Find a BOT interface in the configuration descriptor. */
void usb_bot_find(const uint8_t *c, uint32_t total, usb_bot_desc_t *m)
{
	int in_bot = 0, last_in = 0, any_uas = 0;
	memset(m, 0, sizeof(*m));
	for (uint32_t i = 0; i + 2 <= total; ) {
		uint8_t blen = c[i], btype = c[i + 1];
		if (blen < 2 || blen > total - i) break;
		if (btype == 4 && blen >= 9) {            /* interface */
			uint8_t cls = c[i + 5], sub = c[i + 6], proto = c[i + 7];
			in_bot = cls == 8 && sub == 6 && proto == 0x50 && c[i + 3] == 0 && !m->found;
			if (in_bot) { m->found = 1; m->iface = c[i + 2]; }
			if (cls == 8 && proto == 0x62) any_uas = 1;
		} else if (btype == 5 && blen >= 7 && in_bot) {   /* endpoint */
			uint8_t addr = c[i + 2];
			uint16_t mps = (uint16_t)(c[i + 4] | c[i + 5] << 8) & 0x7FF;
			if ((c[i + 3] & 3) == 2) {
				last_in = addr & 0x80;
				if (last_in) { m->ep_in = addr; m->mps_in = mps; }
				else { m->ep_out = addr; m->mps_out = mps; }
			}
		} else if (btype == 0x30 && blen >= 6 && in_bot) {  /* SS endpoint companion */
			if (last_in) m->burst_in = c[i + 2];
			else m->burst_out = c[i + 2];
		}
		i += blen;
	}
	m->uas_only = any_uas && !m->found;
	if (!m->ep_in || !m->ep_out || !m->mps_in || !m->mps_out) m->found = 0;
}
