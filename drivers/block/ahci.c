/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/sync.h>
#include <kernel/pci.h>
#include <kernel/kout.h>
#include <kernel/block.h>
#include <kernel/scsi.h>
#include <kernel/mm/vm.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/heap.h>
#include <kernel/lib/string.h>
#include <kernel/kprintf.h>
#include <kernel/hwdiag.h>
#include <asm/mmu.h>
#include <kernel/init.h>
#include <kernel/irq.h>
#include <drivers/irqchip/irqchip.h>
#include <kernel/proc.h>
#include <kernel/time.h>
#include <kernel/errno.h>
#include <asm/arch.h>

/*
 * AHCI (SATA) block driver: every controller, and on each every port with a
 * disk. A port (ahci_t) has its own command list, bounce buffer, lock and block
 * device, so two disks work side by side; what they share is the controller
 * (ahci_hba_t: registers, interrupt). Disks are named in controller, then port
 * order, as Linux probes them. QEMU's ich9-ahci exercises the same code path.
 *
 * DMA goes through a physically-contiguous bounce buffer, so callers' buffers
 * need not be contiguous or DMA-aligned.
 *
 * A register access is slow (about a microsecond on real hardware, an exit to
 * the host in a guest), so an ordinary command makes one, the write that issues
 * it. Its end is read in memory, from the register FIS the controller stores
 * before it raises the interrupt; the registers are looked at after an error,
 * for a command that ends without that FIS, and when the wait grows long.
 */

#define GHC_AE   (1u << 31)
/* PxIS: a task file error; a fatal error of the link or the host bus, which ends
 * the command with no FIS; a link error the controller got over by itself */
#define PxIS_TFES (1u << 30)
#define PxIS_LOST ((1u << 27) | (1u << 28) | (1u << 29))
#define PxIS_INFS (1u << 26)

#define ATA_BSY   0x80         /* the status register */
#define ATA_DF    0x20
#define ATA_DRQ   0x08
#define ATA_ERR   0x01

#define FB_D2H    0x40         /* register FIS in the received FIS area */
#define FIS_D2H   0x34
#define FIS_I     0x40         /* it ends a command (a device's signature after a reset has it clear) */

#define PxCMD_ST  (1u << 0)
#define PxCMD_FRE (1u << 4)
#define PxCMD_FR  (1u << 14)
#define PxCMD_CR  (1u << 15)

#define ATA_IDENTIFY   0xEC
#define ATA_READ_DMA   0x25   /* READ DMA EXT  (48-bit LBA) */
#define ATA_WRITE_DMA  0x35   /* WRITE DMA EXT */
#define ATA_FLUSH_EXT  0xEA   /* FLUSH CACHE EXT */
#define ATA_SMART      0xB0   /* ATA8-ACS SMART, sub-command in FEATURE */
#define SMART_READ_DATA 0xD0
#define SMART_STATUS    0xDA
#define SMART_LBA       0xC24F00ull   /* LBA mid 0x4F, high 0xC2: the SMART key */

/* PxSERR.DIAG bits that mean a damaged frame on the SATA link (AHCI 1.3.1, 3.3.12):
 * B 10b to 8b decode, D disparity, C CRC, H handshake. */
#define SERR_LINK_BAD  ((1u << 19) | (1u << 20) | (1u << 21) | (1u << 22))

#define AHCI_POLL_MAX 10000000UL
/* How long a command may take before it counts as lost: Linux sd's 30 s
 * (SD_TIMEOUT). 10 s timed out a read on a host running three emulated
 * machines, and the error reached systemd as a page of zeros. */
#define AHCI_CMD_TIMEOUT_NS 30000000000ULL
#define AHCI_SPIN_NS  20000ULL   /* the issuer watches this long before it sleeps, where that pays */
#define AHCI_SIZES    10         /* no data, then a power of two sectors: up to 256 */
#define AHCI_PAYS     64         /* of 256: one watched command in four ended meanwhile */
#define AHCI_LOOK     16         /* where it does not, one command in so many is watched, to see a change */
#define BOUNCE_ORDER  5       /* 128 KB = 256 sectors per transfer */
#define BOUNCE_BYTES  (1u << (12 + BOUNCE_ORDER))

struct ahci_port;

typedef struct ahci_hba {
	volatile uint32_t *abar;   /* HBA MMIO (ioremap'd) */
	int       irq;             /* < 0: no interrupt, every command is polled */
	irq_action_t line;         /* on the shared line, where it has no message */
	int       nslots;          /* CAP.NCS: command slots of a port */
	int       dma64;           /* CAP.S64A: it takes addresses above 4 GB */
	struct ahci_port *port[32];
	struct ahci_hba  *next;
} ahci_hba_t;

static ahci_hba_t *hbas;       /* in probe order; made at boot, never freed */

typedef struct ahci_port {
	ahci_hba_t *hba;
	int       port;
	uint64_t  clb_phys;        /* command list (1 KB) */
	uint64_t  fb_phys;         /* received FIS (256 B) */
	uint64_t  ctab_phys;       /* command table */
	uint8_t  *ctab;            /* command table (virt) */
	uint64_t  bounce_phys;
	uint8_t  *bounce;
	volatile uint32_t *d2h;    /* the register FIS as received: type, flags, status, error */
	int       slot;            /* the last one used; see ahci_next_slot */
	int       ready;           /* the last command ended well: nothing in the registers to clear */
	int       no_fis;          /* a command ended without its FIS: ends are read in the registers */
	uint32_t  irq_bad;         /* PxIS error bits the interrupt handler took (wlock) */

	/* /proc/hwdiag. The driver does not retry itself: a timeout comes back as
	 * -ETIMEDOUT and kernel/block.c resets the port (ahci_recover) and sends
	 * the command again; a device error is final. Each is counted here. */
	uint64_t  n_err;           /* task file error */
	uint64_t  n_timeout;       /* command did not complete */
	uint64_t  n_busy;          /* device stayed busy before issue */
	uint64_t  n_reset;         /* COMRESETs after a timeout */
	uint64_t  n_serr;          /* commands that found link errors in PxSERR */
	uint32_t  serr_bits;       /* every PxSERR bit seen since boot */
	int       smart_ok;        /* IDENTIFY: SMART supported and enabled */
	char      model[41];
	uint16_t  id[256];         /* IDENTIFY DEVICE as read at probe */
	int       id_ok;

	/* Completion by interrupt: the issuer sleeps on wq and the MSI handler
	 * wakes it. */
	spinlock_t   wlock;
	wait_queue_t wq;
	uint64_t     n_irq, n_sleep;
	/* Reads and writes by size: of 256 watched, how many ended while they were (a
	 * moving average), and the commands since the last one watched. */
	struct { uint16_t quick; uint8_t since; } watch[2][AHCI_SIZES];

	/* One command slot and one bounce buffer: one transfer at a time. A mutex,
	 * as the issuer may sleep for its completion; the block layer calls in
	 * process context. */
	mutex_t        lock;
	ata_port_ops_t sat;
	block_device_t dev;
} ahci_t;

static int irq_was_on(void);

static volatile uint32_t *port_reg(ahci_t *a)
{
	return (volatile uint32_t *)((uint8_t *)a->hba->abar + 0x100 + a->port * 0x80);
}

/* After a task file error or a command that never finished the port stops
 * taking commands: its slot stays busy until software restarts the command
 * engine (AHCI 1.3.1, 6.2.2.1). Clear ST, wait for CR to drop (it may take
 * up to 500 ms), clear the error bits, start again. A device still BSY or
 * DRQ after that would need a COMRESET; it is reported, not done here. */
static void ahci_port_recover(ahci_t *a)
{
	volatile uint32_t *p = port_reg(a);
	p[0x18 / 4] &= ~PxCMD_ST;
	uint64_t g = 0;
	while ((p[0x18 / 4] & PxCMD_CR) && ++g < AHCI_POLL_MAX / 20) ;
	p[0x30 / 4] = (uint32_t)-1;   /* PxSERR */
	p[0x10 / 4] = (uint32_t)-1;   /* PxIS */
	if (p[0x20 / 4] & 0x88)
		kprintf(KERN_ERR "ahci: device still busy after an error (PxTFD %x)\n", p[0x20 / 4]);
	p[0x18 / 4] |= PxCMD_ST;
}

/* PxSERR, noted for /proc/hwdiag and cleared */
static void ahci_note_serr(ahci_t *a)
{
	volatile uint32_t *p = port_reg(a);
	uint32_t serr = p[0x30 / 4];
	if (!serr) return;
	a->serr_bits |= serr;
	if (serr & SERR_LINK_BAD) a->n_serr++;
	p[0x30 / 4] = serr;
}

/* The slot for the next command. The controller clears a slot's PxCI bit after it
 * has stored the FIS that ends the command, and a bit written while still set is a
 * command lost; the slots are taken in turn, so that one is long clear when it
 * comes round again, and the register is asked once a round. -1: still busy. */
static int ahci_next_slot(ahci_t *a)
{
	int s = a->slot + 1;
	if (s >= a->hba->nslots) {
		s = 0;
		for (uint64_t g = 0; port_reg(a)[0x38 / 4]; )
			if (++g > AHCI_POLL_MAX) return -1;
	}
	return a->slot = s;
}

/* The commands that end with a register FIS. A PIO one that reads ends with its
 * data; what SG_IO sends is not looked into. */
static int ahci_ends_with_fis(uint8_t command)
{
	return command == ATA_READ_DMA || command == ATA_WRITE_DMA || command == ATA_FLUSH_EXT;
}

/* The status the FIS brought, 0 while it is not here. A controller may store it a
 * byte at a time (QEMU does), the type before the status, and a device at the end
 * of a command always has some bit set: without one, it is still on its way. */
static uint8_t ahci_fis_status(const ahci_t *a)
{
	uint32_t v = *a->d2h;
	uint8_t st = (uint8_t)(v >> 16);
	if ((v & 0xFF) != FIS_D2H || !(v >> 8 & FIS_I) || (st & (ATA_BSY | ATA_DRQ))) return 0;
	__atomic_thread_fence(__ATOMIC_ACQUIRE);   /* the data it speaks of came before it */
	return st;
}

/* Has the command in this slot ended: 0 no, 1 well, -EIO with an error,
 * -ETIMEDOUT if the link or the bus lost it (block.c resets the port and sends
 * it again). fis: its FIS says so; regs: ask the registers as well. */
static int ahci_ended(ahci_t *a, int slot, int fis, int regs)
{
	volatile uint32_t *p = port_reg(a);
	uint8_t st = fis ? ahci_fis_status(a) : 0;
	if (st) return st & (ATA_ERR | ATA_DF) ? -EIO : 1;
	uint32_t bad = __atomic_load_n(&a->irq_bad, __ATOMIC_ACQUIRE);
	if (!regs && !bad) return 0;
	bad |= p[0x10 / 4];
	if (bad & PxIS_TFES) return -EIO;
	if (bad & PxIS_LOST) return -ETIMEDOUT;
	if (p[0x38 / 4] & (1u << slot)) return 0;
	/* PxCI is cleared after the FIS is stored, and reading it let every write
	 * before that arrive: a FIS that is not here now comes late or never. The
	 * next command could take it for its own, so none is waited for again. */
	if (fis && !ahci_fis_status(a)) {
		a->no_fis = 1;
		kprintf(KERN_WARN "ahci: port %d: a command ended without its FIS, using the registers\n", a->port);
	}
	return p[0x20 / 4] & (ATA_ERR | ATA_DF) ? -EIO : 1;                /* PxTFD */
}

/* A command that did not end well: note why, and make the port take the next */
static int ahci_cmd_failed(ahci_t *a, int rc, uint64_t lba)
{
	a->ready = 0;
	ahci_note_serr(a);
	if (rc == -ETIMEDOUT) {
		a->n_timeout++;
		kprintf(KERN_ERR "ahci: %s lba=%lu\n", a->irq_bad & PxIS_LOST ? "lost to a bus or link error," : "timeout", (unsigned long)lba);
	} else a->n_err++;
	ahci_port_recover(a);
	return rc == -ETIMEDOUT ? rc : -1;
}

/* How long to watch for the end of this command. A disk that answers later than
 * that costs a CPU for nothing: it is only looked at now and then. */
static uint64_t ahci_watch_ns(ahci_t *a, int write, int size)
{
	if (a->watch[write][size].quick < AHCI_PAYS && ++a->watch[write][size].since < AHCI_LOOK) return 0;
	a->watch[write][size].since = 0;
	return AHCI_SPIN_NS;
}

static void ahci_watched(ahci_t *a, int write, int size, int ended)
{
	uint16_t *q = &a->watch[write][size].quick;
	*q = (uint16_t)(*q - *q / 8 + (ended ? 32 : 0));
}

/* Issue one ATA command and wait for completion. write picks the
 * PRDT direction; count sectors move to or from data, a physical address: the
 * bounce, or where the caller has them. The registers go as tf gives them. */
static int ahci_cmd_raw(ahci_t *a, const ata_taskfile_t *tf, uint32_t count, int write, uint64_t data)
{
	volatile uint32_t *p = port_reg(a);
	uint64_t lba = tf->lba;

	int slot = ahci_next_slot(a);
	if (slot < 0) { a->n_busy++; a->ready = 0; kprintf(KERN_ERR "ahci: slots busy lba=%lu\n", (unsigned long)lba); return -ETIMEDOUT; }
	int fis_ends = !a->no_fis && ahci_ends_with_fis(tf->command);
	*a->d2h = 0;

	/* its command header */
	uint32_t *hdr = (uint32_t *)PHYS_TO_VIRT(a->clb_phys) + slot * 8;
	hdr[0] = (5) | (write ? (1u << 6) : 0) | ((count ? 1u : 0u) << 16);   /* CFL=5 dwords, W, PRDTL */
	hdr[1] = 0;                                            /* PRDByteCount */
	hdr[2] = (uint32_t)a->ctab_phys;
	hdr[3] = (uint32_t)(a->ctab_phys >> 32);

	memset(a->ctab, 0, 128 + 16);
	uint8_t *fis = a->ctab;                /* command FIS (H2D) */
	fis[0] = 0x27;                         /* FIS type: register H2D */
	fis[1] = 0x80;                         /* C=1 (command) */
	fis[2] = tf->command;
	fis[3] = tf->feature & 0xFF;
	fis[4] = lba & 0xFF;
	fis[5] = (lba >> 8) & 0xFF;
	fis[6] = (lba >> 16) & 0xFF;
	fis[7] = tf->device;                   /* 0x40: LBA mode */
	fis[8] = (lba >> 24) & 0xFF;
	fis[9] = (lba >> 32) & 0xFF;
	fis[10] = (lba >> 40) & 0xFF;
	fis[11] = tf->feature >> 8;
	fis[12] = tf->count & 0xFF;
	fis[13] = (tf->count >> 8) & 0xFF;

	/* PRDT entry at ctab + 0x80 */
	uint32_t *prdt = (uint32_t *)(a->ctab + 0x80);
	prdt[0] = (uint32_t)data;
	prdt[1] = (uint32_t)(data >> 32);
	prdt[2] = 0;
	if (count) prdt[3] = (count * 512u) - 1;   /* byte count - 1 */

	/* wait until not busy, then issue. The bounds are in register reads, about a
	 * microsecond each on real hardware, so roughly ten seconds. */
	uint64_t g = 0;
	while (!a->ready && (p[0x20 / 4] & 0x88)) {        /* PxTFD BSY|DRQ */
		if (++g > AHCI_POLL_MAX) { a->n_busy++; kprintf(KERN_ERR "ahci: busy lba=%lu\n", (unsigned long)lba); return -ETIMEDOUT; }
	}
	if (!a->ready) {                                   /* what an earlier command left */
		ahci_note_serr(a);
		uint64_t f = spin_lock_irq(&a->wlock);
		p[0x10 / 4] = (uint32_t)-1;
		a->irq_bad = 0;
		spin_unlock_irq(&a->wlock, f);
	}
	__atomic_thread_fence(__ATOMIC_SEQ_CST);           /* the tables before the doorbell */
	p[0x38 / 4] = 1u << slot;                          /* PxCI */

	/* Completion. A cached read is back in microseconds, so a short spin
	 * first where it pays; then, with the interrupt, the issuer sleeps and the CPU is free.
	 * It spun the whole time with interrupts off: dpkg on Casper spent 94% of
	 * its samples in this loop, the other CPUs waited on the lock, and a ^C
	 * was not taken until the disk was done (12-19). */
	int sleepy = a->hba->irq >= 0 && sched_running_now() && irq_was_on();
	int size = count ? 32 - __builtin_clz(count) : 0, slept = 0;
	uint64_t start = sleepy ? mono_ns() : 0, watch = sleepy ? ahci_watch_ns(a, write, size) : 0;
	int rc;
	g = 0;
	while (!(rc = ahci_ended(a, slot, fis_ends, !fis_ends || (!sleepy && g % 16 == 0)))) {
		if (!sleepy) {
			if (++g > AHCI_POLL_MAX) { rc = -ETIMEDOUT; break; }
			cpu_relax();
			continue;
		}
		uint64_t now = mono_ns();
		if (now - start < watch) { cpu_relax(); continue; }
		if (now - start > AHCI_CMD_TIMEOUT_NS) { rc = -ETIMEDOUT; break; }
		uint64_t f = spin_lock_irq(&a->wlock);
		if ((rc = ahci_ended(a, slot, fis_ends, !fis_ends))) { spin_unlock_irq(&a->wlock, f); break; }
		a->n_sleep++;
		slept = 1;
		/* 2 ms at most, then the registers: a lost interrupt costs no more than that */
		sleep_on_locked_until_ns(&a->wq, &a->wlock, f, now + 2000000ULL);
		if ((rc = ahci_ended(a, slot, fis_ends, !fis_ends || mono_ns() - now >= 2000000ULL))) break;
	}
	if (rc < 0) return ahci_cmd_failed(a, rc, lba);
	if (watch) ahci_watched(a, write, size, !slept);
	a->ready = 1;
	return 0;
}

static int ahci_cmd_f(ahci_t *a, uint8_t cmd, uint8_t feature, uint8_t devbits,
                      uint64_t lba, uint32_t count, int write)
{
	ata_taskfile_t tf = { .command = cmd, .feature = feature, .device = devbits,
	                      .lba = lba, .count = (uint16_t)count };
	return ahci_cmd_raw(a, &tf, count, write, a->bounce_phys);
}

static int ahci_cmd(ahci_t *a, uint8_t cmd, uint64_t lba, uint32_t count, int write)
{
	return ahci_cmd_f(a, cmd, 0, 0x40, lba, count, write);
}

/* interrupts were on where the command was issued: sleeping is allowed */
static int irq_was_on(void)
{
	uint64_t f = irq_save();
	irq_restore(f);
	return (f & 0x200) != 0;   /* RFLAGS.IF */
}

static int ahci_read(block_device_t *dev, uint64_t lba, void *buf, uint64_t count)
{
	ahci_t *a = dev->priv;
	uint8_t *out = buf;
	while (count) {
		uint32_t n = count > (BOUNCE_BYTES / 512) ? (BOUNCE_BYTES / 512) : (uint32_t)count;
		mutex_lock(&a->lock);
		int rc = ahci_cmd(a, ATA_READ_DMA, lba, n, 0);
		if (rc == 0) memcpy(out, a->bounce, n * 512u);
		mutex_unlock(&a->lock);
		if (rc != 0) return rc == -ETIMEDOUT ? rc : -EIO;
		out += n * 512u; lba += n; count -= n;
	}
	return 0;
}

/* Where the controller finds len bytes at p itself, 0 if it cannot: they are in
 * the direct map, so in one piece, and it reads whole words, above 4 GB only with
 * CAP.S64A. Reads keep the bounce: a late one must not land in memory given back. */
static uint64_t ahci_dma_addr(const ahci_t *a, const void *p, uint64_t len)
{
	uint64_t phys = (uint64_t)p - DIRECT_MAP_BASE;
	if ((uint64_t)p >= DIRECT_MAP_END || (uint64_t)p < DIRECT_MAP_BASE || (phys & 1)) return 0;
	return a->hba->dma64 || phys + len <= 1ULL << 32 ? phys : 0;
}

static int ahci_write(block_device_t *dev, uint64_t lba, const void *buf, uint64_t count)
{
	ahci_t *a = dev->priv;
	const uint8_t *in = buf;
	while (count) {
		uint32_t n = count > (BOUNCE_BYTES / 512) ? (BOUNCE_BYTES / 512) : (uint32_t)count;
		uint64_t data = ahci_dma_addr(a, in, n * 512u);
		ata_taskfile_t tf = { .command = ATA_WRITE_DMA, .device = 0x40, .lba = lba, .count = (uint16_t)n };
		mutex_lock(&a->lock);
		if (!data) { memcpy(a->bounce, in, n * 512u); data = a->bounce_phys; }
		int rc = ahci_cmd_raw(a, &tf, n, 1, data);
		mutex_unlock(&a->lock);
		if (rc != 0) return rc == -ETIMEDOUT ? rc : -EIO;
		in += n * 512u; lba += n; count -= n;
	}
	return 0;
}

static int ahci_flush(block_device_t *dev)
{
	ahci_t *a = dev->priv;
	mutex_lock(&a->lock);
	int rc = ahci_cmd(a, ATA_FLUSH_EXT, 0, 0, 0);
	mutex_unlock(&a->lock);
	return rc;
}

/* After a timeout (block.c calls it before sending the command again), as
 * libata EH's hard reset: the command engine stopped, a COMRESET on the link
 * (PxSCTL.DET 1 for at least 1 ms, then 0), the link back up (PxSSTS.DET 3)
 * and the device no longer busy, then the engine started again. */
static void ahci_wait_ns(uint64_t ns)
{
	uint64_t end = mono_ns() + ns;
	while (mono_ns() < end) cpu_relax();
}

static int ahci_recover(block_device_t *dev)
{
	ahci_t *a = dev->priv;
	volatile uint32_t *p = port_reg(a);
	mutex_lock(&a->lock);
	a->n_reset++;
	a->ready = 0;
	p[0x18 / 4] &= ~PxCMD_ST;
	uint64_t end = mono_ns() + 500000000ULL;                 /* CR drops within 500 ms (AHCI 10.1.2) */
	while ((p[0x18 / 4] & PxCMD_CR) && mono_ns() < end) cpu_relax();
	p[0x2C / 4] = (p[0x2C / 4] & ~0xFu) | 1;                 /* PxSCTL.DET 1: COMRESET */
	ahci_wait_ns(2000000ULL);
	p[0x2C / 4] &= ~0xFu;
	end = mono_ns() + 1000000000ULL;
	while ((p[0x28 / 4] & 0xF) != 3 && mono_ns() < end) cpu_relax();   /* PxSSTS.DET 3: link up */
	p[0x30 / 4] = (uint32_t)-1;                              /* PxSERR */
	end = mono_ns() + 10000000000ULL;                        /* the device's own reset */
	while ((p[0x20 / 4] & 0x88) && mono_ns() < end) cpu_relax();
	p[0x10 / 4] = (uint32_t)-1;                              /* PxIS */
	int ok = (p[0x28 / 4] & 0xF) == 3 && !(p[0x20 / 4] & 0x88);
	p[0x18 / 4] |= PxCMD_ST;
	mutex_unlock(&a->lock);
	kprintf(ok ? KERN_WARN "ahci: %s link reset, device ready\n"
	           : KERN_ERR "ahci: %s link reset, device not ready (PxTFD %x)\n", dev->name, p[0x20 / 4]);
	return ok ? 0 : -EIO;
}

/* One ATA command for the SCSI translator (SG_IO, ATA PASS-THROUGH). The
 * registers the device answered with come from the received FIS area: a
 * register FIS (34h) ends a non-data command, a PIO setup FIS (5Fh) carries
 * the ending status of a PIO data-in one. Both are cleared first, so what is
 * read is this command's. */
static int ahci_sat_exec(void *priv, ata_taskfile_t *tf, int prot, void *buf, uint32_t nsect)
{
	ahci_t *a = priv;
	if (nsect * 512u > BOUNCE_BYTES || (prot != ATA_PROT_NODATA && !nsect)) return -1;
	uint8_t *fb = (uint8_t *)PHYS_TO_VIRT(a->fb_phys);
	mutex_lock(&a->lock);
	memset(fb + 0x20, 0, 0x34);                      /* PIO setup (0x20) and register (0x40) FIS */
	uint64_t keep_err = a->n_err;                    /* a refused command is not a media error */
	int rc = ahci_cmd_raw(a, tf, prot == ATA_PROT_NODATA ? 0 : nsect, 0, a->bounce_phys);
	a->n_err = keep_err;
	const uint8_t *r = fb[0x40] == 0x34 ? fb + 0x40 : fb[0x20] == 0x5F ? fb + 0x20 : NULL;
	if (r) {
		tf->status = r == fb + 0x20 ? r[15] : r[2];   /* PIO setup: E_Status */
		tf->error  = r[3];
		tf->lba    = (uint64_t)r[4] | ((uint64_t)r[5] << 8) | ((uint64_t)r[6] << 16) |
		             ((uint64_t)r[8] << 24) | ((uint64_t)r[9] << 32) | ((uint64_t)r[10] << 40);
		tf->device = r[7];
		tf->count  = (uint16_t)(r[12] | (r[13] << 8));
	} else {
		uint32_t tfd = port_reg(a)[0x20 / 4];     /* PxTFD: status, error */
		tf->status = (uint8_t)tfd;
		tf->error  = (uint8_t)(tfd >> 8);
	}
	if (rc == 0 && prot != ATA_PROT_NODATA) memcpy(buf, a->bounce, nsect * 512u);
	mutex_unlock(&a->lock);
	return rc;
}

static int ahci_scsi(block_device_t *dev, scsi_req_t *rq)
{
	return ata_sat_command(dev, &((ahci_t *)dev->priv)->sat, rq);
}

/* SMART attribute ids reported raw (the 6-byte raw field, low 32 bits). The
 * numbering is the de facto vendor convention, not part of ATA8-ACS. */
static const struct { uint8_t id; const char *key; } smart_keys[] = {
	{ 5,   "realloc" },        { 9,   "power_on_h" },   { 187, "reported_unc" },
	{ 188, "cmd_timeout" },    { 194, "temp_c" },       { 196, "realloc_events" },
	{ 197, "pending" },        { 198, "offline_unc" },  { 199, "udma_crc" },
};

static void ahci_port_diag(hw_out_t *o, ahci_t *a)
{
	volatile uint32_t *p = port_reg(a);
	hw_begin(o, "disk", a->dev.name);
	hw_ks(o, "driver", "ahci");
	if (a->model[0]) hw_ks(o, "model", a->model);
	hw_kv(o, "sata_gen", (p[0x28 / 4] >> 4) & 0xF);    /* PxSSTS.SPD */
	hw_kv(o, "errors", a->n_err);
	hw_kv(o, "timeouts", a->n_timeout);
	hw_kv(o, "resets", a->n_reset);
	hw_kv(o, "busy", a->n_busy);
	hw_kv(o, "retries", 0);
	hw_kv(o, "irq", a->n_irq);
	hw_kv(o, "sleeps", a->n_sleep);
	hw_kv(o, "link_err_cmds", a->n_serr);
	hw_kv(o, "serr_bits", a->serr_bits);
	hw_kv(o, "smart", a->smart_ok);
	if (a->smart_ok) {
		static uint8_t d[512];      /* one report at a time: diag_lock */
		mutex_lock(&a->lock);
		uint64_t keep_err = a->n_err;   /* a refused SMART command is not a media error */
		int st = ahci_cmd_f(a, ATA_SMART, SMART_STATUS, 0, SMART_LBA, 0, 0);
		/* D2H register FIS at FB + 0x40: LBA mid/high become 0xF4/0x2C when a
		 * threshold is exceeded, stay 0x4F/0xC2 otherwise. */
		uint8_t *rf = (uint8_t *)PHYS_TO_VIRT(a->fb_phys) + 0x40;
		uint8_t mid = rf[5], hi = rf[6];
		int rd = ahci_cmd_f(a, ATA_SMART, SMART_READ_DATA, 0, SMART_LBA, 1, 0);
		if (rd == 0) memcpy(d, a->bounce, sizeof d);
		a->n_err = keep_err;
		mutex_unlock(&a->lock);
		hw_ks(o, "smart_health", st != 0 ? "unknown" :
		      (mid == 0x4F && hi == 0xC2) ? "ok" : (mid == 0xF4 && hi == 0x2C) ? "fail" : "unknown");
		hw_kv(o, "smart_read", rd == 0);
		if (rd == 0) {
			for (int i = 0; i < 30; i++) {
				const uint8_t *e = d + 2 + i * 12;
				if (!e[0]) continue;
				for (unsigned k = 0; k < sizeof smart_keys / sizeof smart_keys[0]; k++) {
					if (smart_keys[k].id != e[0]) continue;
					uint64_t raw = (uint64_t)e[5] | ((uint64_t)e[6] << 8) |
					               ((uint64_t)e[7] << 16) | ((uint64_t)e[8] << 24);
					if (e[0] == 194) raw &= 0xFF;   /* the rest are min/max on many drives */
					hw_kv(o, smart_keys[k].key, raw);
				}
			}
		}
	}
	hw_end(o);
}

static void ahci_diag(hw_out_t *o)
{
	static mutex_t diag_lock = MUTEX_INIT;
	mutex_lock(&diag_lock);
	for (ahci_hba_t *h = hbas; h; h = h->next)
		for (int i = 0; i < 32; i++)
			if (h->port[i]) ahci_port_diag(o, h->port[i]);
	mutex_unlock(&diag_lock);
}

/* One handler for every controller's MSI: IS says which ports have something. */
static void ahci_irq(void)
{
	for (ahci_hba_t *h = hbas; h; h = h->next) {
		uint32_t is = h->irq >= 0 ? h->abar[0x08 / 4] : 0;
		for (int i = 0; is && i < 32; i++) {
			ahci_t *a = is & (1u << i) ? h->port[i] : NULL;
			if (!a) continue;
			volatile uint32_t *p = port_reg(a);
			uint64_t f = spin_lock_irq(&a->wlock);
			uint32_t st = p[0x10 / 4];
			p[0x10 / 4] = st;
			if (st & (PxIS_INFS | PxIS_LOST)) ahci_note_serr(a);
			a->n_irq++;
			a->irq_bad |= st & (PxIS_TFES | PxIS_LOST);  /* the issuer's to judge */
			wake_up(&a->wq);
			spin_unlock_irq(&a->wlock, f);
		}
		/* after the ports', or their level would set it again (AHCI 10.7.2.1) */
		if (is) h->abar[0x08 / 4] = is;
		if (is == 0xFFFFFFFFu) break;                        /* the controller is gone from the bus */
	}
}

static void ahci_line_irq(void *arg) { (void)arg; ahci_irq(); }

/* The line the firmware routed, by its legacy number: a controller without
 * messages is from the days of those. -1: none. */
static int ahci_line_attach(ahci_hba_t *h, const pci_fn_t *f)
{
	uint8_t line = (uint8_t)pci_read16(f->bus, f->dev, f->fn, PCI_INT_LINE);
	if (!line || line >= 16) return -1;
	int irq = 0x20 + line;
	h->line = (irq_action_t){ .fn = ahci_line_irq, .arg = h, .name = "ahci" };
	pci_write16(f->bus, f->dev, f->fn, PCI_COMMAND, pci_read16(f->bus, f->dev, f->fn, PCI_COMMAND) & ~PCI_CMD_INTX_OFF);
	irq_register_shared((uint32_t)irq, &h->line);
	irqchip_enable_irq((uint32_t)irq);
	return irq;
}

#if defined(__x86_64__)
/* The disk in /sys where Linux's libata puts it: port N (counted over all
 * controllers, empty ones too) is ataN+1, its own SCSI host N, the disk that
 * host's target N:0:0 and device N:0:0:0 */
static void ahci_sysfs_place(block_device_t *d, uint8_t bus, uint8_t dev, uint8_t fn, int port)
{
	kout_t o;
	d->sysfs_pci = 1 + ((bus << 8) | (dev << 3) | fn);
	kout_init(&o, d->sysfs_dir, sizeof d->sysfs_dir);
	kout_s(&o, "ata"); kout_u(&o, (uint64_t)port + 1);
	kout_s(&o, "/host"); kout_u(&o, (uint64_t)port);
	kout_s(&o, "/target"); kout_u(&o, (uint64_t)port); kout_s(&o, ":0:0/");
	kout_u(&o, (uint64_t)port); kout_s(&o, ":0:0:0/block");
}

/* Port i of h, which has a disk: its memory, and its command engine started. */
static ahci_t *ahci_port_start(ahci_hba_t *h, int i)
{
	ahci_t *a = kmalloc(sizeof(*a));
	/* One page holds the command list (1 KB) + received FIS (256 B) + command
	 * table (256 B); a separate buffer is the DMA bounce. */
	void *page = buddy_alloc(0);
	void *bnc  = buddy_alloc(BOUNCE_ORDER);
	if (!a || !page || !bnc) {
		kprintf(KERN_ERR "ahci: port %d: out of memory\n", i);
		if (bnc) buddy_free((uint64_t)bnc, BOUNCE_ORDER);
		if (page) buddy_free((uint64_t)page, 0);
		kfree(a);
		return NULL;
	}
	memset(a, 0, sizeof(*a));
	a->hba = h;
	a->port = i;
	a->lock = (mutex_t)MUTEX_INIT;
	a->wlock = (spinlock_t)SPINLOCK_INIT;
	wait_queue_init(&a->wq);
	memset((void *)PHYS_TO_VIRT((uint64_t)page), 0, 4096);
	a->clb_phys    = (uint64_t)page;
	a->fb_phys     = (uint64_t)page + 0x400;
	a->ctab_phys   = (uint64_t)page + 0x500;
	a->ctab        = (uint8_t *)PHYS_TO_VIRT(a->ctab_phys);
	a->bounce_phys = (uint64_t)bnc;
	a->bounce      = (uint8_t *)PHYS_TO_VIRT((uint64_t)bnc);
	a->d2h         = (volatile uint32_t *)PHYS_TO_VIRT(a->fb_phys + FB_D2H);
	a->slot        = -1;

	volatile uint32_t *p = port_reg(a);
	p[0x18 / 4] &= ~(PxCMD_ST | PxCMD_FRE);                /* stop */
	uint64_t g = 0;
	while ((p[0x18 / 4] & (PxCMD_CR | PxCMD_FR)) && ++g < 100000000UL) ;
	p[0x00 / 4] = (uint32_t)a->clb_phys;                   /* PxCLB */
	p[0x04 / 4] = (uint32_t)(a->clb_phys >> 32);
	p[0x08 / 4] = (uint32_t)a->fb_phys;                    /* PxFB */
	p[0x0C / 4] = (uint32_t)(a->fb_phys >> 32);
	p[0x30 / 4] = (uint32_t)-1;                            /* clear PxSERR */
	p[0x18 / 4] |= PxCMD_FRE;
	p[0x18 / 4] |= PxCMD_ST;                               /* start */
	return a;
}

/* IDENTIFY: sector count (words 100-103, 48-bit LBA), serial, model, cache */
static uint64_t ahci_identify(ahci_t *a)
{
	if (ahci_cmd(a, ATA_IDENTIFY, 0, 1, 0) != 0) return 0;
	memcpy(a->id, a->bounce, sizeof a->id);
	a->id_ok = 1;
	const uint16_t *id = a->id;
	uint64_t sectors = (uint64_t)id[100] | ((uint64_t)id[101] << 16) |
	                   ((uint64_t)id[102] << 32) | ((uint64_t)id[103] << 48);
	if (!sectors) sectors = id[60] | ((uint32_t)id[61] << 16);   /* 28-bit fallback */
	char sn[20];                                     /* words 10-19, bytes swapped */
	for (int i = 0; i < 10; i++) {
		sn[2 * i]     = (char)(id[10 + i] >> 8);
		sn[2 * i + 1] = (char)(id[10 + i] & 0xFF);
	}
	block_copy_serial(a->dev.serial, sizeof(a->dev.serial), sn, sizeof(sn));
	/* words 27-46 model, byte-swapped; words 82/85 bit 0: SMART supported/enabled */
	int m = 0;
	for (int i = 0; i < 20; i++) {
		a->model[m++] = (char)(id[27 + i] >> 8);
		a->model[m++] = (char)(id[27 + i] & 0xFF);
	}
	while (m > 0 && (a->model[m - 1] == ' ' || !a->model[m - 1])) m--;
	a->model[m] = 0;
	for (int i = 0; i < m; i++)
		if ((unsigned char)a->model[i] < 0x21 || (unsigned char)a->model[i] > 0x7E)
			a->model[i] = '_';
	a->smart_ok = (id[82] & 1) && (id[85] & 1) && id[82] != 0xFFFF;
	a->dev.cache = ata_id_write_cache(id) ? BLOCK_CACHE_BACK : BLOCK_CACHE_THROUGH;
	return sectors;
}

static int ahci_probe(const pci_fn_t *f)
{
	static int nhosts, ndisks;               /* probing is one at a time, at boot */
	uint16_t cmd = pci_read16(f->bus, f->dev, f->fn, PCI_COMMAND);
	pci_write16(f->bus, f->dev, f->fn, PCI_COMMAND, cmd | PCI_CMD_MEM | PCI_CMD_MASTER);

	uint64_t abar = pci_read32(f->bus, f->dev, f->fn, PCI_BAR5) & ~0xFUL;
	ahci_hba_t *h = abar ? kmalloc(sizeof(*h)) : NULL;
	if (!h) return -1;
	memset(h, 0, sizeof(*h));
	h->irq = -1;                             /* polled until the interrupt is set up below */
	h->abar = (volatile uint32_t *)ioremap(abar, 0x2000, VM_READ | VM_WRITE | VM_NOCACHE | VM_DEVICE);
	if (!h->abar) { kfree(h); return -1; }
	/* Firmware need not leave these on, and without bus mastering DMA never runs. */
	pci_write16(f->bus, f->dev, f->fn, PCI_COMMAND,
	            pci_read16(f->bus, f->dev, f->fn, PCI_COMMAND) | PCI_CMD_MEM | PCI_CMD_MASTER);
	h->abar[0x04 / 4] |= GHC_AE;             /* GHC.AE */

	/* Linux makes a host of every port the controller has, disk or not: as many
	 * as CAP.NP says, or up to the last one implemented */
	uint32_t pi = h->abar[0x0C / 4];         /* ports implemented */
	int nports = (int)(h->abar[0] & 0x1F) + 1, disks = 0;
	h->nslots = (int)((h->abar[0] >> 8) & 0x1F) + 1;
	h->dma64 = h->abar[0] >> 31;
	for (int i = 0; i < 32; i++) if ((pi & (1u << i)) && i >= nports) nports = i + 1;
	uint64_t sectors[32];
	for (int i = 0; i < 32; i++) {
		if (!(pi & (1u << i))) continue;
		volatile uint32_t *p = (volatile uint32_t *)((uint8_t *)h->abar + 0x100 + i * 0x80);
		if ((p[0x28 / 4] & 0x0F) != 3) continue;          /* PxSSTS.DET != 3 */
		if (p[0x24 / 4] != 0x00000101) continue;          /* PxSIG != SATA disk */
		ahci_t *a = ahci_port_start(h, i);
		if (!a) continue;
		sectors[i] = ahci_identify(a);
		h->port[i] = a;
		disks++;
	}
	int first = nhosts;
	nhosts += nports;
	if (!disks) { kprintf(KERN_INFO "ahci: no sata disk\n"); return 0; }

	/* Completion by MSI from here on: D2H register FIS, PIO setup, DMA setup,
	 * set device bits, task file error. */
	ahci_hba_t **end = &hbas;
	while (*end) end = &(*end)->next;
	*end = h;
	const char *by = "MSI";
	int vec = pci_msi_attach(f->bus, f->dev, f->fn, ahci_irq, "ahci");
	if (vec < 0) { by = "MSI-X"; vec = pci_msix_attach(f->bus, f->dev, f->fn, 0, ahci_irq, "ahci"); }
	if (vec < 0) { by = "its interrupt line"; vec = ahci_line_attach(h, f); }
	if (vec >= 0) {
		for (int i = 0; i < 32; i++) {
			if (!h->port[i]) continue;
			volatile uint32_t *p = port_reg(h->port[i]);
			p[0x10 / 4] = (uint32_t)-1;
			/* PxIE: DHRE PSE DSE SDBE, and the errors */
			p[0x14 / 4] = 0x0Fu | PxIS_TFES | PxIS_LOST | PxIS_INFS;
		}
		h->abar[0x08 / 4] = (uint32_t)-1;
		h->irq = vec;
		h->abar[0x04 / 4] |= 1u << 1;               /* GHC.IE */
	}
	kprintf(KERN_INFO "ahci: completion by %s\n", vec >= 0 ? by : "polling");

	for (int i = 0; i < 32; i++) {
		ahci_t *a = h->port[i];
		if (!a) continue;
		block_device_t *d = &a->dev;
		kout_t o;
		block_sd_name(d->name, sizeof d->name);   /* sda: udev's disk rules match sd* only */
		kout_init(&o, d->alias, sizeof d->alias);
		kout_s(&o, "sata"); kout_u(&o, (uint64_t)ndisks++);
		d->size_blocks = sectors[i];
		d->flush = ahci_flush;
		d->recover = ahci_recover;
		d->read  = ahci_read;
		d->write = ahci_write;
		d->priv  = a;
		/* SG_IO: an AHCI port is a SCSI host of its own on Linux, the disk its 0:0:0 */
		a->sat.exec = ahci_sat_exec;
		a->sat.priv = a;
		a->sat.id = a->id_ok ? a->id : NULL;
		d->scsi = ahci_scsi;
		d->scsi_max_bytes = BOUNCE_BYTES;
		d->scsi_hctl[0] = (uint8_t)(first + i);
		ahci_sysfs_place(d, f->bus, f->dev, f->fn, first + i);
		block_device_register(d);
		kprintf(KERN_INFO "ahci: %s port %d, %lu MB\n", d->name, i, (unsigned long)(sectors[i] / 2048));
	}
	return 0;
}
#endif

void ahci_init(void)
{
#if defined(__x86_64__)
	static const pci_driver_t drv = { .name = "ahci", .probe = ahci_probe, .cls = 0x010601 };
	pci_register_driver(&drv);
	if (hbas) hwdiag_register(ahci_diag);
#endif
}
