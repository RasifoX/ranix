/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * ATA disks behind a PCI IDE controller (class 01:01): Intel ICH/PIIX in IDE
 * mode, which is how many 2005-2010 boards ship their SATA ports, and real
 * parallel-ATA channels. PIO, polled, READ ONLY: this driver has no write
 * command at all, so a disk it finds can be read and never changed.
 *
 * Each channel is either at its legacy ports (0x1F0/0x3F6, 0x170/0x376) or, in
 * native mode, at the addresses in BAR0..BAR3 (programming interface bits 0
 * and 2). ATAPI devices (optical drives) answer IDENTIFY with an abort and the
 * 0x14/0xEB signature and are left alone.
 *
 * Written from the ATA/ATAPI-6 and ATA8-ACS command set (IDENTIFY DEVICE,
 * READ SECTORS, READ SECTORS EXT, the status and device-control registers,
 * the IDENTIFY word layout) and the PCI IDE Controller Specification 1.0
 * (programming interface, BAR layout). No other driver's code was used.
 */
#include <kernel/sync.h>
#include <kernel/proc.h>
#include <kernel/pci.h>
#include <kernel/block.h>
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

#define MAX_CHANNELS 4
#define MAX_DISKS    8
#define XFER_SECTORS 128       /* per command */

typedef struct {
	uint16_t cmd, ctl;         /* command block base, device control port */
	mutex_t  lock;             /* both drives of a channel share its registers */
	int16_t  ich_bus;          /* an ICH7 SATA function to port-reset first, else -1 */
	uint8_t  ich_dev, ich_fn, ich_unit;
	uint32_t bars[5];          /* its function's BARs, for the probe's log line */
} ata_channel_t;

typedef struct {
	ata_channel_t *ch;
	int      slave;
	int      lba48;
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

/* wait until BSY clears; 0 ok, -1 timeout (the timer tick measures it) */
/* the probe runs in its own thread (atad): long waits there sleep */
static volatile int ata_may_sleep;

static int wait_not_busy(ata_channel_t *c, uint32_t ms)
{
	uint64_t start = kernel_ticks, end = start + (uint64_t)ms * TIMER_HZ / 1000 + 1;
	do {
		if (!(altstatus(c) & ST_BSY)) return 0;
		if (ata_may_sleep && kernel_ticks - start > 2) task_sleep_until(kernel_ticks + 1);
		else ata_udelay(10);
	} while (kernel_ticks < end);
	return (altstatus(c) & ST_BSY) ? -1 : 0;
}

/* wait for data: DRQ with BSY clear, or an error */
static int wait_drq(ata_channel_t *c, uint32_t ms)
{
	uint64_t end = kernel_ticks + (uint64_t)ms * TIMER_HZ / 1000 + 1;
	do {
		uint8_t s = altstatus(c);
		if (!(s & ST_BSY)) {
			if (s & (ST_ERR | ST_DF)) return -1;
			if (s & ST_DRQ) return 0;
		}
		ata_udelay(10);
	} while (kernel_ticks < end);
	return -1;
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

static int ata_read(block_device_t *bd, uint64_t lba, void *buf, uint64_t count)
{
	ata_disk_t *d = bd->priv;
	ata_channel_t *c = d->ch;
	uint8_t *p = buf;
	if (lba + count > bd->size_blocks) return -EIO;
	mutex_lock(&c->lock);
	while (count) {
		uint32_t n = count > XFER_SECTORS ? XFER_SECTORS : (uint32_t)count;
		if (wait_not_busy(c, 1000) < 0) goto fail;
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
			outb((uint16_t)(c->cmd + REG_CMD), CMD_READ_EXT);
		} else {
			select_drive(c, d->slave, (uint8_t)(0x40 | ((lba >> 24) & 0x0F)));
			outb((uint16_t)(c->cmd + REG_COUNT), (uint8_t)n);   /* 128 < 256: never 0 */
			outb((uint16_t)(c->cmd + REG_LBA0), (uint8_t)lba);
			outb((uint16_t)(c->cmd + REG_LBA1), (uint8_t)(lba >> 8));
			outb((uint16_t)(c->cmd + REG_LBA2), (uint8_t)(lba >> 16));
			outb((uint16_t)(c->cmd + REG_CMD), CMD_READ);
		}
		for (uint32_t s = 0; s < n; s++) {
			if (wait_drq(c, 10000) < 0) goto fail;
			read_words(c, (uint16_t *)p, 256);
			p += 512;
		}
		(void)inb((uint16_t)(c->cmd + REG_STATUS));   /* acknowledge */
		lba += n;
		count -= n;
	}
	mutex_unlock(&c->lock);
	return 0;
fail:
	kprintf(KERN_WARN "ata: %s read at lba %llu failed, status 0x%02x error 0x%02x\n", bd->name,
	        (unsigned long long)lba, altstatus(c), inb((uint16_t)(c->cmd + REG_ERROR)));
	mutex_unlock(&c->lock);
	return -EIO;
}

/* this driver writes nothing, whatever ranix.disk.rw says */
static int ata_write(block_device_t *bd, uint64_t lba, const void *buf, uint64_t count)
{
	(void)bd; (void)lba; (void)buf; (void)count;
	return -EROFS;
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
	d->dev.priv = d;
	if (block_device_register(&d->dev) != 0) return;
	ndisks++;
	kprintf(KERN_INFO "ata: %s \"%s\" %llu MB, LBA%s, PIO, read-only driver\n", d->dev.name, model,
	        (unsigned long long)(sectors >> 11), d->lba48 ? "48" : "28");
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
static void add_channel(uint16_t cmd, uint16_t ctl)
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
}

/* Reset a channel and find its drives. A drive the firmware left busy (or still
 * spinning up) gets up to 30 s, as at power-on. */
static void probe_channel(ata_channel_t *c)
{
	if (c->ich_bus >= 0) ich_sata_port_reset((uint8_t)c->ich_bus, c->ich_dev, c->ich_fn, c->ich_unit);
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
 * disk registers when found; nothing boots from these read-only disks. */
static void atad_thread(void)
{
	ata_may_sleep = 1;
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
			if (pi & 0x01) add_channel(io_bar(b, d, f, 0), (uint16_t)(io_bar(b, d, f, 1) + 2));
			else           add_channel(0x1F0, 0x3F6);
			ich_unit = 1;
			if (pi & 0x04) add_channel(io_bar(b, d, f, 2), (uint16_t)(io_bar(b, d, f, 3) + 2));
			else           add_channel(0x170, 0x376);
			ich_bus = -1;
		}
	}
	if (nchannels) proc_create("atad", atad_thread);
}
