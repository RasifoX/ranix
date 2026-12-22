/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * ATA disks behind a PCI IDE controller (class 01:01): Intel ICH/PIIX in IDE
 * mode, which is how many 2005-2010 boards ship their SATA ports, and real
 * parallel-ATA channels, and QEMU's default disk (PIIX). Bus-master DMA where
 * the controller and the drive have it, PIO otherwise; reads, writes and cache
 * flushes. A disk takes writes only when the block layer allows it, as every
 * other disk (the root device, ranix.disk.rw): read-only by default.
 *
 * The driver waits for the drive through block_wait: a short spin, then sleep.
 * It polled with the CPU held: a PIO sector is 256 port reads, each a trap to
 * the hypervisor, and under QEMU a CPU spinning on the ports starves the
 * host's own device and timer work (12-21: the 0.9.4 image on QEMU's default
 * disk had 5-15 s kernel stalls on KVM and a CPU without ticks on TCG). With
 * DMA one command moves 64 KB with a handful of port accesses.
 *
 * Each channel is either at its legacy ports (0x1F0/0x3F6, 0x170/0x376) or, in
 * native mode, at the addresses in BAR0..BAR3 (programming interface bits 0
 * and 2). ATAPI devices (optical drives) answer IDENTIFY with an abort and the
 * 0x14/0xEB signature and are left alone.
 *
 * Written from the ATA/ATAPI-6 and ATA8-ACS command set (IDENTIFY DEVICE,
 * READ/WRITE SECTORS (EXT), READ/WRITE DMA (EXT), FLUSH CACHE (EXT), the
 * status and device-control registers, the IDENTIFY word layout), the PCI IDE
 * Controller Specification 1.0 (programming interface, BAR layout) and the
 * Programming Interface for Bus Master IDE Controller 1.0 (command, status,
 * PRD table). No other driver's code was used.
 */
#include <kernel/sync.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/mmu.h>
#include <asm/mmu.h>
#include <kernel/proc.h>
#include <kernel/pci.h>
#include <kernel/block.h>
#include <kernel/scsi.h>
#include <kernel/lib/string.h>
#include <kernel/kprintf.h>
#include <kernel/errno.h>
#include <kernel/time.h>
#include <kernel/board.h>
#include <asm/io.h>

#define REG_DATA    0
#define REG_ERROR   1
#define REG_COUNT   2
#define REG_LBA0    3
#define REG_LBA1    4
#define REG_LBA2    5
#define REG_DEVICE  6
#define REG_STATUS  7
#define REG_CMD     7

#define ST_ERR  0x01
#define ST_DRQ  0x08
#define ST_DF   0x20
#define ST_DRDY 0x40
#define ST_BSY  0x80
#define CTL_NIEN 0x02          /* no interrupts: this driver polls */
#define CTL_SRST 0x04          /* software reset of both drives on the channel */

#define CMD_IDENTIFY     0xEC
#define CMD_READ         0x20  /* 28-bit LBA */
#define CMD_READ_EXT     0x24  /* 48-bit LBA */
#define CMD_WRITE        0x30
#define CMD_WRITE_EXT    0x34
#define CMD_READ_DMA     0xC8
#define CMD_READ_DMA_EXT 0x25
#define CMD_WRITE_DMA    0xCA
#define CMD_WRITE_DMA_EXT 0x35
#define CMD_FLUSH        0xE7
#define CMD_FLUSH_EXT    0xEA

/* bus master IDE registers, per channel (primary at BAR4, secondary +8) */
#define BM_CMD    0
#define BM_STATUS 2
#define BM_PRD    4
#define BM_CMD_START 0x01
#define BM_CMD_READ  0x08      /* the controller writes memory: a device read */
#define BM_ST_ACTIVE 0x01
#define BM_ST_ERR    0x02
#define BM_ST_IRQ    0x04

#define MAX_CHANNELS 4
#define MAX_DISKS    8
#define XFER_SECTORS 128       /* per command: 64 KB, one PRD entry */
#define ATA_TIMEOUT_NS 10000000000ULL

typedef struct {
	uint16_t cmd, ctl;         /* command block base, device control port */
	mutex_t  lock;             /* both drives of a channel share its registers */
	int16_t  ich_bus;          /* an ICH7 SATA function to port-reset first, else -1 */
	uint8_t  ich_dev, ich_fn, ich_unit;
	uint32_t bars[5];          /* its function's BARs, for the probe's log line */
	uint16_t bm;               /* bus master IDE registers, 0 when none */
	int      dma;              /* DMA works on this channel (cleared on a DMA error) */
	uint8_t *buf;              /* 64 KB, 64 KB aligned, below 4 GB: the PRD's target */
	uint32_t buf_phys;
	volatile uint32_t *prd;    /* one entry */
	uint32_t prd_phys;
} ata_channel_t;

typedef struct {
	ata_channel_t *ch;
	int      slave;
	int      lba48;
	int      dma;              /* the drive does DMA (IDENTIFY word 49) */
	block_device_t dev;
} ata_disk_t;

static ata_channel_t channels[MAX_CHANNELS];
static uint32_t bar_dump[5];
static int nchannels;
static ata_disk_t disks[MAX_DISKS];
static int ndisks;

/* ~1 us per read of port 0x80 (no calibrated delay here) */
static void ata_udelay(uint32_t us) { while (us--) (void)inb(0x80); }

/* the alternate status: reading it does not clear a pending interrupt */
static uint8_t altstatus(ata_channel_t *c) { return inb(c->ctl); }

static int not_busy(void *arg) { return !(altstatus(arg) & ST_BSY); }

/* wait until BSY clears; 0 ok, -1 timeout */
static int wait_not_busy(ata_channel_t *c, uint32_t ms)
{
	return block_wait(not_busy, c, (uint64_t)ms * 1000000ULL) == 0 ? 0 : -1;
}

static int drq_or_error(void *arg)
{
	uint8_t s = altstatus(arg);
	return !(s & ST_BSY) && (s & (ST_DRQ | ST_ERR | ST_DF));
}

/* wait for data: DRQ with BSY clear, or an error */
static int wait_drq(ata_channel_t *c, uint32_t ms)
{
	if (block_wait(drq_or_error, c, (uint64_t)ms * 1000000ULL) != 0) return -1;
	uint8_t s = altstatus(c);
	return (s & (ST_ERR | ST_DF)) ? -1 : 0;
}

static void select_drive(ata_channel_t *c, int slave, uint8_t extra)
{
	outb((uint16_t)(c->cmd + REG_DEVICE), (uint8_t)(0xA0 | (slave << 4) | extra));
	ata_udelay(1);
	for (int i = 0; i < 4; i++) (void)altstatus(c);   /* the 400 ns the spec asks for */
}

static void read_words(ata_channel_t *c, uint16_t *buf, int n)
{
	for (int i = 0; i < n; i++) buf[i] = inw((uint16_t)(c->cmd + REG_DATA));
}

/* IDENTIFY words hold ASCII with the bytes of each word swapped */
static void ata_string(const uint16_t *w, int words, char *out, size_t cap)
{
	size_t n = 0;
	for (int i = 0; i < words && n + 2 < cap; i++) {
		out[n++] = (char)(w[i] >> 8);
		out[n++] = (char)w[i];
	}
	out[n] = 0;
	while (n && out[n - 1] == ' ') out[--n] = 0;
	size_t s = 0;
	while (out[s] == ' ') s++;
	if (s) memmove(out, out + s, n - s + 1);
}

/* The task file of one command on d: LBA28 or LBA48 by the drive, n sectors. */
static void ata_taskfile(ata_disk_t *d, uint64_t lba, uint32_t n, uint8_t cmd28, uint8_t cmd48)
{
	ata_channel_t *c = d->ch;
	if (d->lba48) {
		select_drive(c, d->slave, 0x40);
		outb((uint16_t)(c->cmd + REG_COUNT), (uint8_t)(n >> 8));
		outb((uint16_t)(c->cmd + REG_LBA0), (uint8_t)(lba >> 24));
		outb((uint16_t)(c->cmd + REG_LBA1), (uint8_t)(lba >> 32));
		outb((uint16_t)(c->cmd + REG_LBA2), (uint8_t)(lba >> 40));
		outb((uint16_t)(c->cmd + REG_COUNT), (uint8_t)n);
		outb((uint16_t)(c->cmd + REG_LBA0), (uint8_t)lba);
		outb((uint16_t)(c->cmd + REG_LBA1), (uint8_t)(lba >> 8));
		outb((uint16_t)(c->cmd + REG_LBA2), (uint8_t)(lba >> 16));
		outb((uint16_t)(c->cmd + REG_CMD), cmd48);
	} else {
		select_drive(c, d->slave, (uint8_t)(0x40 | ((lba >> 24) & 0x0F)));
		outb((uint16_t)(c->cmd + REG_COUNT), (uint8_t)n);   /* 128 < 256: never 0 */
		outb((uint16_t)(c->cmd + REG_LBA0), (uint8_t)lba);
		outb((uint16_t)(c->cmd + REG_LBA1), (uint8_t)(lba >> 8));
		outb((uint16_t)(c->cmd + REG_LBA2), (uint8_t)(lba >> 16));
		outb((uint16_t)(c->cmd + REG_CMD), cmd28);
	}
}

/* PIO: a sector at a time through the data port, each after DRQ. */
static int ata_pio(ata_disk_t *d, int write, uint64_t lba, uint8_t *p, uint32_t n)
{
	ata_channel_t *c = d->ch;
	ata_taskfile(d, lba, n, write ? CMD_WRITE : CMD_READ, write ? CMD_WRITE_EXT : CMD_READ_EXT);
	for (uint32_t s = 0; s < n; s++, p += 512) {
		if (wait_drq(c, 10000) < 0) return -1;
		uint16_t *w = (uint16_t *)p;
		if (write) for (int i = 0; i < 256; i++) outw((uint16_t)(c->cmd + REG_DATA), w[i]);
		else       read_words(c, w, 256);
	}
	if (write && wait_not_busy(c, 10000) < 0) return -1;
	uint8_t st = inb((uint16_t)(c->cmd + REG_STATUS));   /* acknowledge */
	return (st & (ST_ERR | ST_DF)) ? -1 : 0;
}

static int dma_done(void *arg)
{
	ata_channel_t *c = arg;
	uint8_t bs = inb((uint16_t)(c->bm + BM_STATUS)), s = altstatus(c);
	if (bs & BM_ST_ERR) return 1;
	if (!(s & ST_BSY) && (s & (ST_ERR | ST_DF))) return 1;
	return !(bs & BM_ST_ACTIVE) && !(s & ST_BSY);
}

/* Bus-master DMA through the channel's 64 KB buffer: 0 done, -1 the drive or
 * the controller reported an error, -ETIMEDOUT nothing came. */
static int ata_dma(ata_disk_t *d, int write, uint64_t lba, uint8_t *p, uint32_t n)
{
	ata_channel_t *c = d->ch;
	uint32_t bytes = n * 512;
	if (write) memcpy(c->buf, p, bytes);
	c->prd[0] = c->buf_phys;
	c->prd[1] = (bytes & 0xFFFF) | 0x80000000u;            /* 0 means 64 KB; EOT */
	uint16_t bm = c->bm;
	uint8_t dir = write ? 0 : BM_CMD_READ;
	outb((uint16_t)(bm + BM_CMD), dir);                    /* stopped */
	outl((uint16_t)(bm + BM_PRD), c->prd_phys);
	outb((uint16_t)(bm + BM_STATUS), (uint8_t)(inb((uint16_t)(bm + BM_STATUS)) | BM_ST_ERR | BM_ST_IRQ));
	ata_taskfile(d, lba, n, write ? CMD_WRITE_DMA : CMD_READ_DMA, write ? CMD_WRITE_DMA_EXT : CMD_READ_DMA_EXT);
	outb((uint16_t)(bm + BM_CMD), (uint8_t)(dir | BM_CMD_START));
	int w = block_wait(dma_done, c, ATA_TIMEOUT_NS);
	outb((uint16_t)(bm + BM_CMD), dir);                    /* stop, done or not */
	uint8_t bs = inb((uint16_t)(bm + BM_STATUS));
	uint8_t st = inb((uint16_t)(c->cmd + REG_STATUS));     /* also acknowledges the drive */
	outb((uint16_t)(bm + BM_STATUS), (uint8_t)(bs | BM_ST_ERR | BM_ST_IRQ));
	if (w) return -ETIMEDOUT;
	if ((bs & BM_ST_ERR) || (st & (ST_ERR | ST_DF))) return -1;
	if (!write) memcpy(p, c->buf, bytes);
	return 0;
}

/* One transfer of up to XFER_SECTORS. DMA where the channel and the drive have
 * it; a DMA failure turns the channel to PIO for good (a controller or drive
 * that takes the commands but not the transfer) and the command is redone. */
static int ata_xfer_one(ata_disk_t *d, int write, uint64_t lba, uint8_t *p, uint32_t n)
{
	ata_channel_t *c = d->ch;
	if (wait_not_busy(c, 1000) < 0) return -ETIMEDOUT;
	if (c->dma && d->dma) {
		int r = ata_dma(d, write, lba, p, n);
		if (r == 0) return 0;
		kprintf(KERN_WARN "ata: %s DMA %s at lba %llu failed (%d), status 0x%02x: PIO from now on\n",
		        d->dev.name, write ? "write" : "read", (unsigned long long)lba, r, altstatus(c));
		c->dma = 0;
		outb(c->ctl, CTL_NIEN | CTL_SRST);                 /* whatever the drive was doing */
		ata_udelay(10);
		outb(c->ctl, CTL_NIEN);
		if (wait_not_busy(c, 30000) < 0) return -ETIMEDOUT;
	}
	return ata_pio(d, write, lba, p, n) == 0 ? 0 : -1;
}

static int ata_xfer(block_device_t *bd, int write, uint64_t lba, uint8_t *p, uint64_t count)
{
	ata_disk_t *d = bd->priv;
	ata_channel_t *c = d->ch;
	if (lba + count > bd->size_blocks) return -EIO;
	mutex_lock(&c->lock);
	int r = 0;
	while (count && r == 0) {
		uint32_t n = count > XFER_SECTORS ? XFER_SECTORS : (uint32_t)count;
		r = ata_xfer_one(d, write, lba, p, n);
		if (r) break;
		lba += n; p += (size_t)n * 512; count -= n;
	}
	if (r)
		kprintf(KERN_WARN "ata: %s %s at lba %llu failed, status 0x%02x error 0x%02x\n", bd->name,
		        write ? "write" : "read", (unsigned long long)lba, altstatus(c),
		        inb((uint16_t)(c->cmd + REG_ERROR)));
	mutex_unlock(&c->lock);
	return r == -ETIMEDOUT ? -ETIMEDOUT : r ? -EIO : 0;
}

static int ata_read(block_device_t *bd, uint64_t lba, void *buf, uint64_t count)
{
	return ata_xfer(bd, 0, lba, buf, count);
}

static int ata_write(block_device_t *bd, uint64_t lba, const void *buf, uint64_t count)
{
	return ata_xfer(bd, 1, lba, (uint8_t *)buf, count);
}

/* The drive's write cache to the medium (Linux: sd's SYNCHRONIZE CACHE) */
static int ata_flush(block_device_t *bd)
{
	ata_disk_t *d = bd->priv;
	ata_channel_t *c = d->ch;
	mutex_lock(&c->lock);
	int r = -EIO;
	if (wait_not_busy(c, 1000) == 0) {
		select_drive(c, d->slave, 0x40);
		outb((uint16_t)(c->cmd + REG_CMD), d->lba48 ? CMD_FLUSH_EXT : CMD_FLUSH);
		ata_udelay(1);
		if (wait_not_busy(c, 30000) == 0)
			r = (inb((uint16_t)(c->cmd + REG_STATUS)) & (ST_ERR | ST_DF)) ? -EIO : 0;
		else
			r = -ETIMEDOUT;
	}
	mutex_unlock(&c->lock);
	return r;
}

static void probe_drive(ata_channel_t *c, int slave)
{
	static uint16_t id[256];
	if (ndisks == MAX_DISKS) return;
	select_drive(c, slave, 0);
	uint8_t st0 = altstatus(c);
	if (st0 == 0xFF) return;                          /* floating bus: nothing there */
	outb((uint16_t)(c->cmd + REG_COUNT), 0);
	outb((uint16_t)(c->cmd + REG_LBA0), 0);
	outb((uint16_t)(c->cmd + REG_LBA1), 0);
	outb((uint16_t)(c->cmd + REG_LBA2), 0);
	outb((uint16_t)(c->cmd + REG_CMD), CMD_IDENTIFY);
	ata_udelay(1);
	uint8_t st1 = altstatus(c);
	if (st1 == 0) {                                   /* no device */
		kprintf(KERN_INFO "ata: 0x%x %s: no device (status 0x%02x before, 0 after IDENTIFY)\n",
		        c->cmd, slave ? "slave" : "master", st0);
		return;
	}
	if (wait_not_busy(c, 5000) < 0) {
		kprintf(KERN_WARN "ata: 0x%x %s: busy after IDENTIFY (status 0x%02x)\n",
		        c->cmd, slave ? "slave" : "master", altstatus(c));
		return;
	}
	uint8_t m = inb((uint16_t)(c->cmd + REG_LBA1)), h = inb((uint16_t)(c->cmd + REG_LBA2));
	if ((m == 0x14 && h == 0xEB) || (m == 0x69 && h == 0x96)) {
		kprintf(KERN_INFO "ata: %s on 0x%x is ATAPI (optical), not used\n",
		        slave ? "slave" : "master", c->cmd);
		return;
	}
	if (wait_drq(c, 2000) < 0) {
		kprintf(KERN_WARN "ata: 0x%x %s: IDENTIFY gave no data (status 0x%02x error 0x%02x, sig %02x%02x)\n",
		        c->cmd, slave ? "slave" : "master", altstatus(c), inb((uint16_t)(c->cmd + REG_ERROR)), m, h);
		return;
	}
	read_words(c, id, 256);
	(void)inb((uint16_t)(c->cmd + REG_STATUS));

	ata_disk_t *d = &disks[ndisks];
	memset(d, 0, sizeof *d);
	d->ch = c;
	d->slave = slave;
	d->lba48 = (id[83] & (1u << 10)) != 0;
	d->dma = (id[49] & (1u << 8)) != 0;                /* DMA supported */
	uint64_t sectors = d->lba48
	    ? (uint64_t)id[100] | (uint64_t)id[101] << 16 | (uint64_t)id[102] << 32 | (uint64_t)id[103] << 48
	    : (uint64_t)id[60] | (uint64_t)id[61] << 16;
	if (!(id[49] & (1u << 9)) || !sectors) {          /* no LBA: CHS-only drives are not handled */
		kprintf(KERN_WARN "ata: drive on 0x%x without LBA, not used\n", c->cmd);
		return;
	}
	char model[41];
	ata_string(&id[27], 20, model, sizeof model);
	ata_string(&id[10], 10, d->dev.serial, sizeof d->dev.serial);
	block_sd_name(d->dev.name, sizeof d->dev.name);   /* libata names PATA disks sd* too */
	d->dev.alias[0] = 'a'; d->dev.alias[1] = 't'; d->dev.alias[2] = 'a';
	d->dev.alias[3] = (char)('0' + ndisks); d->dev.alias[4] = 0;
	d->dev.size_blocks = sectors;
	d->dev.read = ata_read;
	d->dev.write = ata_write;
	d->dev.flush = ata_flush;
	d->dev.cache = ata_id_write_cache(id) ? BLOCK_CACHE_BACK : BLOCK_CACHE_THROUGH;
	d->dev.priv = d;
	if (block_device_register(&d->dev) != 0) return;
	ndisks++;
	kprintf(KERN_INFO "ata: %s \"%s\" %llu MB, LBA%s, %s\n", d->dev.name, model,
	        (unsigned long long)(sectors >> 11), d->lba48 ? "48" : "28",
	        c->dma && d->dma ? "DMA" : "PIO");
}

/* Intel ICH7 SATA in IDE mode (PCI 8086:27c0, 27c4): a "hard reset" of the
 * channel's SATA ports by switching their enable bits in PCS (config 0x92)
 * off and on, then up to 1 s for the drives to report present again (bits
 * 4..7). A drive the firmware left busy comes back as after power-on. With
 * MAP 0 the primary channel has ports 0 and 2, the secondary 1 and 3.
 * Learned from FreeBSD sys/dev/ata/chipsets/ata-intel.c (ata_intel_reset). */
static void ich_sata_port_reset(uint8_t b, uint8_t d, uint8_t f, int unit)
{
	if ((pci_read16(b, d, f, 0x90) & 0x03) != 0) return;   /* combined mode: not handled here */
	uint16_t mask = unit == 0 ? 0x05 : 0x0A;
	uint16_t pcs = pci_read16(b, d, f, 0x92);
	pci_write16(b, d, f, 0x92, (uint16_t)(pcs & ~mask));
	ata_udelay(100);
	pci_write16(b, d, f, 0x92, (uint16_t)(pci_read16(b, d, f, 0x92) | mask));
	uint64_t end = kernel_ticks + TIMER_HZ;
	while (kernel_ticks < end && ((pci_read16(b, d, f, 0x92) >> 4) & mask) != (pcs >> 4 & mask))
		ata_udelay(1000);
	kprintf(KERN_INFO "ata: ich7 sata ports 0x%x reset, PCS 0x%04x -> 0x%04x\n", mask, pcs,
	        pci_read16(b, d, f, 0x92));
}

static int ich_bus = -1, ich_dev, ich_fn, ich_unit;

/* found at boot: recorded only; probed by atad */
static void add_channel(uint16_t cmd, uint16_t ctl, uint16_t bm)
{
	for (int i = 0; i < nchannels; i++)
		if (channels[i].cmd == cmd) return;            /* SATA and PATA functions can share legacy ports */
	if (nchannels == MAX_CHANNELS || !cmd) return;
	ata_channel_t *c = &channels[nchannels++];
	c->cmd = cmd;
	c->ctl = ctl;
	c->lock = (mutex_t)MUTEX_INIT;
	c->ich_bus = (int16_t)ich_bus;
	c->ich_dev = (uint8_t)ich_dev; c->ich_fn = (uint8_t)ich_fn; c->ich_unit = (uint8_t)ich_unit;
	memcpy(c->bars, bar_dump, sizeof(c->bars));
	c->bm = bm;
}

/* The channel's DMA memory: the 64 KB buffer (a buddy block of that size is
 * aligned to it, so its one PRD entry crosses no 64 KB line) and the PRD
 * table, both where a 32-bit bus master reaches. Without them the channel
 * stays on PIO. */
static void dma_setup(ata_channel_t *c)
{
	if (!c->bm) return;
	void *b = buddy_alloc(4), *t = buddy_alloc(0);
	if (!b || !t || ((uint64_t)b + 65536 - 1) >> 32 || (uint64_t)t >> 32) {
		if (b) buddy_free((uint64_t)b, 4);
		if (t) buddy_free((uint64_t)t, 0);
		kprintf(KERN_INFO "ata: channel 0x%x: no DMA memory below 4 GB, PIO\n", c->cmd);
		return;
	}
	c->buf = (uint8_t *)PHYS_TO_VIRT((uint64_t)b);
	c->buf_phys = (uint32_t)(uint64_t)b;
	c->prd = (volatile uint32_t *)PHYS_TO_VIRT((uint64_t)t);
	c->prd_phys = (uint32_t)(uint64_t)t;
	c->dma = 1;
}

/* Reset a channel and find its drives. A drive the firmware left busy (or still
 * spinning up) gets up to 30 s, as at power-on. */
static void probe_channel(ata_channel_t *c)
{
	if (c->ich_bus >= 0) ich_sata_port_reset((uint8_t)c->ich_bus, c->ich_dev, c->ich_fn, c->ich_unit);
	dma_setup(c);
	uint8_t before = altstatus(c);
	kprintf(KERN_INFO "ata: channel 0x%x: status 0x%02x at cmd+7, alt 0x%02x at 0x%x, BARs %x %x %x %x %x\n",
	        c->cmd, inb((uint16_t)(c->cmd + REG_STATUS)), before, c->ctl, c->bars[0], c->bars[1],
	        c->bars[2], c->bars[3], c->bars[4]);
	if (before != 0xFF) {
		outb(c->ctl, CTL_NIEN | CTL_SRST);
		ata_udelay(10);
		outb(c->ctl, CTL_NIEN);
		ata_udelay(2000);
		if (wait_not_busy(c, 30000) < 0)
			kprintf(KERN_WARN "ata: channel 0x%x still busy 30 s after reset\n", c->cmd);
	}
	kprintf(KERN_INFO "ata: channel at 0x%x, control 0x%x, status 0x%02x, after reset 0x%02x\n",
	        c->cmd, c->ctl, before, altstatus(c));
	probe_drive(c, 0);
	probe_drive(c, 1);
}

/* The channels are probed here, after boot goes on: a drive that stays busy
 * held the whole boot for 40 s on the G31 (its failing Maxtor), as a busy
 * drive would at every boot. Linux probes its ports asynchronously too. A
 * disk registers when found; root= waits for it (rootwait) like any disk. */
static void atad_thread(void)
{
	for (int i = 0; i < nchannels; i++) probe_channel(&channels[i]);
	kprintf(KERN_INFO "ata: %d channel(s) probed, %d disk(s)\n", nchannels, ndisks);
	task_exit();
}

static uint16_t io_bar(uint8_t b, uint8_t d, uint8_t f, int i)
{
	uint32_t v = pci_read32(b, d, f, (uint8_t)(0x10 + 4 * i));
	return (v & 1) ? (uint16_t)(v & 0xFFFC) : 0;
}

void ata_init(void)
{
	static const uint8_t progs[] = { 0x80, 0x8A, 0x8F, 0x85, 0x05, 0x0F, 0x00, 0x8E, 0x8B, 0x8D };
	for (unsigned k = 0; k < sizeof progs; k++) {
		uint8_t b, d, f;
		for (int n = 0; pci_find_class_nth(0x01, 0x01, progs[k], n, &b, &d, &f) == 0; n++) {
			uint8_t pi = progs[k];
			uint16_t cmd = pci_read16(b, d, f, 0x04);
			kprintf(KERN_INFO "ata: %02x:%02x.%u %04x:%04x prog-if 0x%02x command 0x%04x\n", b, d, f,
			        pci_read16(b, d, f, 0), pci_read16(b, d, f, 2), pi, cmd);
			if (pci_read16(b, d, f, 0) == 0x8086 && pci_read16(b, d, f, 0x0A) == 0x0101) {
				/* Intel ICH SATA in IDE mode: port mapping (MAP, 0x90) and port
				 * control/status (PCS, 0x92: low bits enable, high bits present) */
				kprintf(KERN_INFO "ata: ich sata MAP 0x%02x PCS 0x%04x IDE_TIM 0x%04x/0x%04x\n",
				        pci_read16(b, d, f, 0x90) & 0xFF, pci_read16(b, d, f, 0x92),
				        pci_read16(b, d, f, 0x40), pci_read16(b, d, f, 0x42));
			}
			if (!(cmd & 1)) continue;                     /* I/O decode off: the BIOS left it unused */
			for (int i = 0; i < 5; i++) bar_dump[i] = pci_read32(b, d, f, (uint8_t)(0x10 + 4 * i));
			uint16_t ven = pci_read16(b, d, f, 0), did = pci_read16(b, d, f, 2);
			int ich7 = ven == 0x8086 && (did == 0x27c0 || did == 0x27c4);
			ich_bus = ich7 ? b : -1; ich_dev = d; ich_fn = f; ich_unit = 0;
			/* bus master IDE (prog-if bit 7): BAR4, the primary's registers
			 * first, the secondary's 8 above; the function must master the bus */
			uint16_t bm = (pi & 0x80) ? io_bar(b, d, f, 4) : 0;
			if (bm) pci_write16(b, d, f, 0x04, (uint16_t)(pci_read16(b, d, f, 0x04) | 0x04));
			if (pi & 0x01) add_channel(io_bar(b, d, f, 0), (uint16_t)(io_bar(b, d, f, 1) + 2), bm);
			else           add_channel(0x1F0, 0x3F6, bm);
			ich_unit = 1;
			if (pi & 0x04) add_channel(io_bar(b, d, f, 2), (uint16_t)(io_bar(b, d, f, 3) + 2), bm ? (uint16_t)(bm + 8) : 0);
			else           add_channel(0x170, 0x376, bm ? (uint16_t)(bm + 8) : 0);
			ich_bus = -1;
		}
	}
	if (nchannels) proc_create("atad", atad_thread);
}
