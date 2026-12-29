/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * The High Definition Audio controller (hda.h).
 *
 * Every controller becomes a sound card with all its codecs on it; a laptop has
 * often two, the second one in its graphics card. Verbs go out through the CORB
 * ring and answers come back through the RIRB ring, one at a time. Streams are
 * the sound core's rings as they are: one buffer descriptor for each period.
 *
 * The controller interrupts by MSI at the end of a period, when a codec says
 * something on its own (a jack) and after each answer. Without MSI (none left,
 * or a chip known for losing them) the timer tick looks instead, a thousand
 * times a second.
 *
 * Where a stream is: most controllers write it to memory with the data (the
 * position buffer), which for recording is the one that is right, as the link
 * position register counts what has not reached memory yet. A controller that
 * leaves the position buffer at zero is found out at the first period and read
 * by the register. How far the two are apart is the sound in the FIFO.
 */
#include <kernel/cmdline.h>
#include <kernel/hal.h>
#include <kernel/hwdiag.h>
#include <kernel/irq.h>
#include <kernel/kprintf.h>
#include <kernel/lib/kfmt.h>
#include <kernel/lib/string.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/mmu.h>
#include <kernel/mm/vm.h>
#include <kernel/pci.h>
#include <kernel/sleep.h>
#include <kernel/sound.h>
#include <kernel/tick.h>
#include <kernel/time.h>
#include <asm/mmu.h>
#include "hda.h"

#define R_GCAP      0x00
#define R_GCTL      0x08
#define R_WAKEEN    0x0C
#define R_STATESTS  0x0E
#define R_INTCTL    0x20
#define R_INTSTS    0x24
#define R_SSYNC_OLD 0x34         /* the ICH6 to ICH10 chips */
#define R_SSYNC     0x38
#define R_CORBLBASE 0x40
#define R_CORBUBASE 0x44
#define R_CORBWP    0x48
#define R_CORBRP    0x4A
#define R_CORBCTL   0x4C
#define R_CORBSTS   0x4D
#define R_CORBSIZE  0x4E
#define R_RIRBLBASE 0x50
#define R_RIRBUBASE 0x54
#define R_RIRBWP    0x58
#define R_RINTCNT   0x5A
#define R_RIRBCTL   0x5C
#define R_RIRBSTS   0x5D
#define R_RIRBSIZE  0x5E
#define R_DPLBASE   0x70
#define R_DPUBASE   0x74
#define R_STREAMS   0x80
#define GCTL_RUN    0x001        /* 0: held in reset */
#define GCTL_UNSOL  0x100        /* let codecs speak on their own */
#define INT_GLOBAL  0x80000000u
#define INT_CTL     0x40000000u
#define RIRB_IRQ    0x01
#define RIRB_DMA    0x02
#define RIRB_FLAGS  0x05         /* an answer came; overrun */
#define UNSOLICITED 0x10         /* in an answer's upper half; bits 0..3 are the codec */

/* stream descriptor registers */
#define SD_CTL   0x00
#define SD_CTL2  0x02            /* the stream's number in the upper nibble */
#define SD_STS   0x03
#define SD_LPIB  0x04
#define SD_CBL   0x08
#define SD_LVI   0x0C
#define SD_FIFO  0x10
#define SD_FMT   0x12
#define SD_BDPL  0x18
#define SD_BDPU  0x1C
#define SDC_RESET 0x01
#define SDC_RUN   0x02
#define SDC_IRQS  0x1C           /* period, FIFO and descriptor errors */
#define SDS_DONE  0x04
#define SDS_ALL   0x1C
#define SDS_READY 0x20

#define REGS_BYTES     0x4000
#define PERIODS_MAX    32
#define RING_BYTES_MAX (4u << 20)
#define PERIOD_ALIGN   128       /* for the chips that need it */
#define FIFO_SHALLOW   256       /* so many bytes between memory and the link are not worth telling */
#define CTLS_MAX       4
#define ANSWER_NS      50000000ull
#define NEVER_IRQ      (-1)

typedef struct {
	struct hda_ctl *ctl;
	volatile uint8_t *reg;
	volatile uint32_t *posbuf;       /* the word the controller keeps its position in */
	uint32_t *bdl;
	uint64_t  bdl_phys;
	int       idx, tag, use_posbuf;
	uint32_t  bytes, fifo;           /* of the ring; the controller's FIFO */
	snd_sub_t *sub;                  /* who has it */
} hda_sd_t;

typedef struct hda_ctl {
	volatile uint8_t *regs;
	uint8_t   bus, dev, fn;
	uint16_t  vid, did;
	uint64_t  base;
	int       irq;
	spinlock_t lock;                 /* the command rings */
	mutex_t   cmd_lock;              /* one verb at a time */
	uint32_t *corb;
	uint64_t *rirb;
	uint64_t  rings_phys;
	int       corb_n, rirb_n, rirb_rp;
	int       waiting;               /* for the answer of codec waiting - 1 */
	uint32_t  answer;
	uint32_t  intctl;                /* as written; snd_lock */
	hda_sd_t  sd[HDA_STREAMS];
	int       nin, nout;             /* sd[0..nin-1] record, the nout after them play */
	int       align;                 /* periods are multiples of so many bytes */
	int       posbuf_ok;
	uint64_t  pos_phys;              /* the page of position words */
	int       asleep;                /* its registers are left alone; cmd_lock */
	hda_codec_t *codec[HDA_CODECS];
	snd_card_t *card;
} hda_ctl_t;

static hda_ctl_t *ctls[CTLS_MAX];
static int nctls;
static uint32_t looked_at;               /* codecs, and controllers without one */

static inline uint8_t  r8(hda_ctl_t *h, int o)  { return *(volatile uint8_t *)(h->regs + o); }
static inline uint16_t r16(hda_ctl_t *h, int o) { return *(volatile uint16_t *)(h->regs + o); }
static inline uint32_t r32(hda_ctl_t *h, int o) { return *(volatile uint32_t *)(h->regs + o); }
static inline void w8(hda_ctl_t *h, int o, uint8_t v)   { *(volatile uint8_t *)(h->regs + o) = v; }
static inline void w16(hda_ctl_t *h, int o, uint16_t v) { *(volatile uint16_t *)(h->regs + o) = v; }
static inline void w32(hda_ctl_t *h, int o, uint32_t v) { *(volatile uint32_t *)(h->regs + o) = v; }
static inline uint8_t  sdr8(hda_sd_t *d, int o)  { return *(volatile uint8_t *)(d->reg + o); }
static inline uint32_t sdr32(hda_sd_t *d, int o) { return *(volatile uint32_t *)(d->reg + o); }
static inline void sdw8(hda_sd_t *d, int o, uint8_t v)   { *(volatile uint8_t *)(d->reg + o) = v; }
static inline void sdw16(hda_sd_t *d, int o, uint16_t v) { *(volatile uint16_t *)(d->reg + o) = v; }
static inline void sdw32(hda_sd_t *d, int o, uint32_t v) { *(volatile uint32_t *)(d->reg + o) = v; }

static void spin_ns(uint64_t ns)
{
	uint64_t end = mono_ns() + ns;
	while (mono_ns() < end) cpu_relax();
}

/* until cond, for us microseconds at most; 1 when it came */
#define WAIT_FOR(cond, us) ({ uint64_t end_ = mono_ns() + (us) * 1000ull; int ok_; \
	while (!(ok_ = !!(cond)) && mono_ns() < end_) cpu_relax(); ok_ || (cond); })

/* ---- verbs ---- */

/* What came into the answer ring: the answer waited for, or a codec's own word. lock held */
static void rirb_read(hda_ctl_t *h)
{
	int wp = r16(h, R_RIRBWP) & 0xFF;
	if (wp >= h->rirb_n) return;                 /* the device is gone: all ones */
	while (h->rirb_rp != wp) {
		h->rirb_rp = (h->rirb_rp + 1) % h->rirb_n;
		uint64_t r = h->rirb[h->rirb_rp];
		uint32_t extra = (uint32_t)(r >> 32);
		int addr = extra & 0xF;
		if (extra & UNSOLICITED) {
			if (addr < HDA_CODECS && h->codec[addr]) hda_jack_event(h->codec[addr]);
		} else if (h->waiting == addr + 1) {
			h->answer = (uint32_t)r;
			h->waiting = 0;
		}
	}
	/* QEMU's controller sends no more answers after RINTCNT of them until this is cleared */
	w8(h, R_RIRBSTS, RIRB_FLAGS);
}

uint32_t hda_cmd(hda_codec_t *c, int nid, uint32_t verb20)
{
	hda_ctl_t *h = c->ctl;
	uint32_t r = HDA_NO_ANSWER;
	if (c->deaf >= HDA_DEAF) return r;               /* a dead codec must not cost the boot minutes */
	mutex_lock(&h->cmd_lock);
	if (h->asleep) {                             /* what it was told is remembered: hda_codec_again */
		mutex_unlock(&h->cmd_lock);
		return r;
	}
	uint64_t fl = spin_lock_irq(&h->lock);
	int wp = (r16(h, R_CORBWP) + 1) % h->corb_n;
	h->corb[wp] = (uint32_t)c->addr << 28 | (uint32_t)nid << 20 | verb20;
	h->waiting = c->addr + 1;
	__sync_synchronize();
	w16(h, R_CORBWP, (uint16_t)wp);
	uint64_t end = mono_ns() + ANSWER_NS;
	for (;;) {
		rirb_read(h);
		if (!h->waiting || mono_ns() > end) break;
		spin_unlock_irq(&h->lock, fl);
		cpu_relax();
		fl = spin_lock_irq(&h->lock);
	}
	if (h->waiting) c->deaf++;
	else { r = h->answer; c->deaf = 0; }
	h->waiting = 0;
	spin_unlock_irq(&h->lock, fl);
	mutex_unlock(&h->cmd_lock);
	return r;
}

static int rings_start(hda_ctl_t *h)
{
	if (!h->corb) {
		void *p = buddy_alloc(0);
		if (!p) return -ENOMEM;
		h->rings_phys = (uint64_t)p;
		h->corb = (uint32_t *)PHYS_TO_VIRT(p);
		h->rirb = (uint64_t *)(h->corb + 512);
	}
	memset(h->corb, 0, PAGE_SIZE);
	w8(h, R_CORBCTL, 0);
	w8(h, R_RIRBCTL, 0);
	WAIT_FOR(!(r8(h, R_CORBCTL) & 2) && !(r8(h, R_RIRBCTL) & RIRB_DMA), 1000);
	uint8_t cs = r8(h, R_CORBSIZE), rs = r8(h, R_RIRBSIZE);
	h->corb_n = cs & 0x40 ? 256 : cs & 0x20 ? 16 : 2;
	h->rirb_n = rs & 0x40 ? 256 : rs & 0x20 ? 16 : 2;
	w8(h, R_CORBSIZE, h->corb_n == 256 ? 2 : h->corb_n == 16 ? 1 : 0);
	w8(h, R_RIRBSIZE, h->rirb_n == 256 ? 2 : h->rirb_n == 16 ? 1 : 0);
	w32(h, R_CORBLBASE, (uint32_t)h->rings_phys);
	w32(h, R_CORBUBASE, (uint32_t)(h->rings_phys >> 32));
	w32(h, R_RIRBLBASE, (uint32_t)(h->rings_phys + 2048));
	w32(h, R_RIRBUBASE, (uint32_t)((h->rings_phys + 2048) >> 32));
	w16(h, R_CORBRP, 0x8000);                    /* the read pointer's reset, acknowledged by most */
	WAIT_FOR(r16(h, R_CORBRP) & 0x8000, 1000);
	w16(h, R_CORBRP, 0);
	WAIT_FOR(!(r16(h, R_CORBRP) & 0x8000), 1000);
	w16(h, R_CORBWP, 0);
	w16(h, R_RIRBWP, 0x8000);
	w16(h, R_RINTCNT, 1);
	h->rirb_rp = 0;
	w8(h, R_RIRBSTS, RIRB_FLAGS);
	w8(h, R_RIRBCTL, RIRB_DMA | RIRB_IRQ);
	w8(h, R_CORBCTL, 2);
	return 0;
}

/* ---- interrupts ---- */

static int hda_look(hda_ctl_t *h)
{
	uint32_t sts = r32(h, R_INTSTS);
	if (!(sts & (INT_CTL | ((1u << HDA_STREAMS) - 1))) || sts == ~0u) return 0;
	for (int i = 0; i < h->nin + h->nout; i++) {
		hda_sd_t *d = &h->sd[i];
		if (!(sts >> d->idx & 1)) continue;
		uint8_t s = sdr8(d, SD_STS);
		sdw8(d, SD_STS, s & SDS_ALL);
		if ((s & SDS_DONE) && d->sub) snd_pcm_period(d->sub);
	}
	if (sts & INT_CTL) {
		uint64_t fl = spin_lock_irq(&h->lock);
		rirb_read(h);
		if (r8(h, R_CORBSTS) & 1) w8(h, R_CORBSTS, 1);   /* a memory error: noted by the missing answer */
		uint16_t here = r16(h, R_STATESTS);
		if (here) w16(h, R_STATESTS, here);
		spin_unlock_irq(&h->lock, fl);
	}
	return 1;
}

/* An MSI is one message: what comes while it is served must be seen before it ends */
static void hda_interrupt(int n)
{
	for (int i = 0; i < 8 && hda_look(ctls[n]); i++) { }
}
static void irq_0(void) { hda_interrupt(0); }
static void irq_1(void) { hda_interrupt(1); }
static void irq_2(void) { hda_interrupt(2); }
static void irq_3(void) { hda_interrupt(3); }
static const irq_handler_t irq_fns[CTLS_MAX] = { irq_0, irq_1, irq_2, irq_3 };

static void hda_tick(void)
{
	for (int i = 0; i < nctls; i++)
		if (ctls[i]->irq == NEVER_IRQ && !ctls[i]->asleep) hda_look(ctls[i]);
}

/* ---- streams ---- */

static void sd_halt(hda_sd_t *d)
{
	sdw8(d, SD_CTL, sdr8(d, SD_CTL) & ~(SDC_RUN | SDC_IRQS));
	WAIT_FOR(!(sdr8(d, SD_CTL) & SDC_RUN), 100);
	sdw8(d, SD_STS, SDS_ALL);
}

/* The ring of s to the controller, from its beginning */
static void sd_setup(hda_sd_t *d, snd_sub_t *s, uint16_t format)
{
	uint32_t period = s->period * s->frame_bytes, n = s->no_wakeup ? 2 : s->periods;
	sd_halt(d);
	sdw8(d, SD_CTL, SDC_RESET);
	WAIT_FOR(sdr8(d, SD_CTL) & SDC_RESET, 300);
	sdw8(d, SD_CTL, 0);
	WAIT_FOR(!(sdr8(d, SD_CTL) & SDC_RESET), 300);

	d->bytes = s->buffer * s->frame_bytes;
	if (s->no_wakeup) period = d->bytes / 2 & ~(uint32_t)(PERIOD_ALIGN - 1);   /* once a lap is enough */
	for (uint32_t i = 0; i < n; i++) {
		uint64_t at = s->area_phys + (uint64_t)i * period;
		d->bdl[i * 4 + 0] = (uint32_t)at;
		d->bdl[i * 4 + 1] = (uint32_t)(at >> 32);
		d->bdl[i * 4 + 2] = i == n - 1 ? d->bytes - i * period : period;
		d->bdl[i * 4 + 3] = !s->no_wakeup || i == n - 1;
	}
	__sync_synchronize();
	sdw8(d, SD_CTL2, (uint8_t)(d->tag << 4));
	sdw32(d, SD_CBL, d->bytes);
	sdw16(d, SD_LVI, (uint16_t)(n - 1));
	sdw16(d, SD_FMT, format);
	sdw32(d, SD_BDPL, (uint32_t)d->bdl_phys);
	sdw32(d, SD_BDPU, (uint32_t)(d->bdl_phys >> 32));
	d->fifo = *(volatile uint16_t *)(d->reg + SD_FIFO);
	d->posbuf[0] = 0;
	d->use_posbuf = d->ctl->posbuf_ok;
}

/* snd_lock held */
static void sd_run(hda_sd_t *d, int on)
{
	hda_ctl_t *h = d->ctl;
	if (on) {
		h->intctl |= 1u << d->idx;
		w32(h, R_INTCTL, h->intctl);
		sdw8(d, SD_CTL, sdr8(d, SD_CTL) | SDC_RUN | SDC_IRQS);
	} else {
		sd_halt(d);
		h->intctl &= ~(1u << d->idx);
		w32(h, R_INTCTL, h->intctl);
	}
}

/* ---- the PCM operations ---- */

static hda_pcm_t *pcm_of(snd_sub_t *s) { return s->pcm->priv; }

static int hda_open(snd_sub_t *s)
{
	hda_pcm_t *p = pcm_of(s);
	hda_ctl_t *h = p->codec->ctl;
	int from = s->dir == SND_CAPTURE ? 0 : h->nin, to = s->dir == SND_CAPTURE ? h->nin : h->nin + h->nout;
	hda_sd_t *d = NULL;
	for (int i = from; i < to && !d; i++)
		if (!h->sd[i].sub) d = &h->sd[i];
	if (!d) return -EBUSY;
	d->sub = s;                              /* snd_reg_lock is held: nobody else looks for one now */
	s->priv = d;
	s->hw = (snd_hw_t){
		.info = SND_INFO_MMAP | SND_INFO_MMAP_VALID | SND_INFO_INTERLEAVED | SND_INFO_BLOCK |
		        SND_INFO_PAUSE | SND_INFO_SYNC_START | SND_INFO_NO_WAKEUP,
		.confs = &p->conf[s->dir], .nconfs = 1,
		.buffer_bytes_max = RING_BYTES_MAX,
		.period_bytes_min = 128, .period_bytes_max = RING_BYTES_MAX / 2,
		.periods_min = 2, .periods_max = PERIODS_MAX,
		.bytes_step = (uint32_t)h->align, .periods_integer = 1,
		.msbits32 = p->msbits[s->dir],
	};
	return 0;
}

static void hda_close(snd_sub_t *s)
{
	hda_sd_t *d = s->priv;
	uint64_t fl = spin_lock_irq(&snd_lock);
	d->sub = NULL;
	spin_unlock_irq(&snd_lock, fl);
	s->priv = NULL;
}

static int hda_hw_params(snd_sub_t *s)
{
	(void)s;
	return 0;                                /* the format goes out with prepare */
}

/* Every converter of the stream to stream number tag; 0 lets go of it */
static void converters_set(snd_sub_t *s, int tag, uint16_t format)
{
	hda_pcm_t *p = pcm_of(s);
	if (s->dir == SND_CAPTURE) {
		hda_converter_set(p->codec, p->adc[s->number], tag, 0, format);
		return;
	}
	for (int i = 0; i < p->ndac; i++)        /* the pairs the stream has none for play the front */
		hda_converter_set(p->codec, p->dac[i], tag, 2 * i < (int)s->channels ? 2 * i : 0, format);
	for (int i = 0; i < p->nalso; i++)
		hda_converter_set(p->codec, p->also[i], tag, 0, format);
}

static void hda_hw_free(snd_sub_t *s)
{
	hda_sd_t *d = s->priv;
	if (s->rate) converters_set(s, 0, 0);
	uint64_t fl = spin_lock_irq(&snd_lock);
	sd_run(d, 0);
	spin_unlock_irq(&snd_lock, fl);
}

static int hda_prepare(snd_sub_t *s)
{
	hda_sd_t *d = s->priv;
	int bits = snd_format_width(s->format) == 32 && s->msbits ? (int)s->msbits : snd_format_width(s->format);
	uint16_t format = (uint16_t)hda_format_word(s->rate, s->channels, bits, 0);
	sd_setup(d, s, format);
	converters_set(s, d->tag, format);
	return pcm_of(s)->codec->deaf >= HDA_DEAF ? -EIO : 0;
}

static int hda_trigger(snd_sub_t *s, int cmd)
{
	sd_run(s->priv, cmd == SND_TRIG_START || cmd == SND_TRIG_RELEASE);
	return 0;
}

/* Streams that start together: held by SSYNC until each has data in its FIFO */
static int hda_trigger_group(snd_sub_t **list, int n, int cmd)
{
	hda_ctl_t *h = ((hda_sd_t *)list[0]->priv)->ctl;
	int reg = h->did < 0x3B00 && h->vid == 0x8086 ? R_SSYNC_OLD : R_SSYNC;
	int on = cmd == SND_TRIG_START || cmd == SND_TRIG_RELEASE;
	uint32_t bits = 0;
	for (int i = 0; i < n; i++) bits |= 1u << ((hda_sd_t *)list[i]->priv)->idx;
	w32(h, reg, r32(h, reg) | bits);
	for (int i = 0; i < n; i++) sd_run(list[i]->priv, on);
	for (int i = 0; on && i < n; i++) {
		hda_sd_t *d = list[i]->priv;
		if (list[i]->dir == SND_PLAYBACK) WAIT_FOR(sdr8(d, SD_STS) & SDS_READY, 50);
	}
	w32(h, reg, r32(h, reg) & ~bits);
	return 0;
}

/* The register is read only where it says something the position in memory does not: it
 * is a trip to the device, and in a virtual machine one out of it, for every look. */
static uint32_t hda_pointer(snd_sub_t *s)
{
	hda_sd_t *d = s->priv;
	uint32_t pos = d->use_posbuf ? d->posbuf[0] : 0, link;
	if (pos && pos < d->bytes && d->fifo <= FIFO_SHALLOW) return pos / s->frame_bytes;
	link = sdr32(d, SD_LPIB);
	if (link == ~0u) return SND_POS_XRUN;        /* the controller is gone */
	if (d->use_posbuf && !pos && link >= d->bytes / 4 && link < d->bytes / 2 && !s->hw_ptr)
		d->use_posbuf = d->ctl->posbuf_ok = 0;   /* it is never written */
	if (!d->use_posbuf) pos = link;
	if (pos >= d->bytes) pos = 0;
	if (d->use_posbuf && d->fifo > FIFO_SHALLOW && link < d->bytes) {
		uint32_t apart = s->dir == SND_PLAYBACK ? pos + d->bytes - link : link + d->bytes - pos;
		apart %= d->bytes;
		s->delay = apart <= d->fifo + 256u ? (int64_t)(apart / s->frame_bytes) : 0;
	}
	return pos / s->frame_bytes;
}

const snd_pcm_ops_t hda_pcm_ops = {
	.open = hda_open, .close = hda_close, .hw_params = hda_hw_params, .hw_free = hda_hw_free,
	.prepare = hda_prepare, .trigger = hda_trigger, .trigger_group = hda_trigger_group, .pointer = hda_pointer,
};

/* ---- the controller's start ---- */

static const char *short_name(const hda_ctl_t *h)
{
	static const uint16_t ich[] = { 0x2668, 0x27d8, 0x269a, 0x284b, 0x293e, 0x293f, 0x3a3e, 0x3a6e };
	static const uint16_t gpu[] = { 0x0a0c, 0x0c0c, 0x0d0c, 0x160c };
	if (h->vid == 0x8086) {
		for (size_t i = 0; i < sizeof ich / sizeof ich[0]; i++) if (h->did == ich[i]) return "HDA Intel";
		for (size_t i = 0; i < sizeof gpu / sizeof gpu[0]; i++) if (h->did == gpu[i]) return "HDA Intel HDMI";
		return h->did == 0x811b || h->did == 0x080a ? "HDA Intel MID" : "HDA Intel PCH";
	}
	if (h->vid == 0x1002) return h->did == 0x437b || h->did == 0x4383 ? "HDA ATI SB" : "HDA ATI HDMI";
	return h->vid == 0x10de ? "HDA NVidia" : "HD-Audio Generic";
}

static uint8_t cfg_read8(hda_ctl_t *h, uint8_t reg)
{
	return (uint8_t)(pci_read32(h->bus, h->dev, h->fn, reg & 0xFC) >> (8 * (reg & 3)));
}

static void cfg_bits(hda_ctl_t *h, uint8_t reg, uint8_t mask, uint8_t val)
{
	uint8_t v = cfg_read8(h, reg);
	if ((v & mask) != val) pci_write8(h->bus, h->dev, h->fn, reg, (uint8_t)((v & ~mask) | val));
}

/* Memory access on, awake, and its reads and writes seen by the CPUs' caches: the
 * chips have each their own bit for that, from their datasheets */
static void pci_setup(hda_ctl_t *h)
{
	uint8_t pm = pci_find_cap(h->bus, h->dev, h->fn, PCI_CAP_PM);
	if (pm && (pci_read16(h->bus, h->dev, h->fn, (uint8_t)(pm + 4)) & 3)) {
		pci_write16(h->bus, h->dev, h->fn, (uint8_t)(pm + 4),
		            (uint16_t)(pci_read16(h->bus, h->dev, h->fn, (uint8_t)(pm + 4)) & ~3));
		ksleep_ms(10);
	}
	pci_write16(h->bus, h->dev, h->fn, PCI_COMMAND,
	            (uint16_t)(pci_read16(h->bus, h->dev, h->fn, PCI_COMMAND) | PCI_CMD_MEM | PCI_CMD_MASTER));
	switch (h->vid) {
	case 0x1002: case 0x1022: cfg_bits(h, 0x42, 0x07, 0x02); break;
	case 0x10de:
		cfg_bits(h, 0x4e, 0x0f, 0x0f);
		cfg_bits(h, 0x4d, 0x01, 0x01);
		cfg_bits(h, 0x4c, 0x01, 0x01);
		break;
	case 0x8086:
		cfg_bits(h, 0x44, 0x07, 0x00);           /* traffic class 0, the one that is snooped */
		if (h->did >= 0x1c00) cfg_bits(h, 0x79, 0x08, 0x00);   /* "no snoop" off */
		break;
	}
}

/* Out of its reset, with nothing running; here: a bit for each codec that is there */
static int ctl_reset(hda_ctl_t *h, uint16_t *here)
{
	w32(h, R_INTCTL, 0);
	w16(h, R_STATESTS, 0x7FFF);
	w32(h, R_GCTL, r32(h, R_GCTL) & ~GCTL_RUN);
	if (!WAIT_FOR(!(r32(h, R_GCTL) & GCTL_RUN), 100000)) return -EIO;
	spin_ns(100000);                             /* the link's reset lasts 100 us at least */
	w32(h, R_GCTL, r32(h, R_GCTL) | GCTL_RUN);
	if (!WAIT_FOR(r32(h, R_GCTL) & GCTL_RUN, 100000)) return -EIO;
	WAIT_FOR(0, 1000);                           /* codecs announce themselves within 521 us */
	w32(h, R_GCTL, r32(h, R_GCTL) | GCTL_UNSOL);
	*here = r16(h, R_STATESTS);
	w16(h, R_STATESTS, *here);
	w16(h, R_WAKEEN, 0);
	return 0;
}

static void posbuf_start(hda_ctl_t *h)
{
	w32(h, R_DPLBASE, (uint32_t)h->pos_phys | 1);
	w32(h, R_DPUBASE, (uint32_t)(h->pos_phys >> 32));
}

static int streams_init(hda_ctl_t *h)
{
	uint16_t cap = r16(h, R_GCAP);
	h->nin = cap >> 8 & 0xF;
	h->nout = cap >> 12 & 0xF;
	int n = h->nin + h->nout;
	if (n > HDA_STREAMS) { h->nout -= n - HDA_STREAMS; n = HDA_STREAMS; }
	void *pos = buddy_alloc(0), *bdl = buddy_alloc(2);
	if (!pos || !bdl) return -ENOMEM;            /* as in ctl_free: what the chip was told of stays */
	memset((void *)PHYS_TO_VIRT(pos), 0, PAGE_SIZE);
	memset((void *)PHYS_TO_VIRT(bdl), 0, PAGE_SIZE << 2);
	for (int i = 0; i < n; i++) {
		hda_sd_t *d = &h->sd[i];
		d->ctl = h;
		d->idx = i;
		d->tag = (i < h->nin ? i : i - h->nin) % 15 + 1;
		d->reg = h->regs + R_STREAMS + 0x20 * i;
		d->posbuf = (volatile uint32_t *)PHYS_TO_VIRT(pos) + 2 * i;
		d->bdl_phys = (uint64_t)bdl + (uint64_t)i * PERIODS_MAX * 16;
		d->bdl = (uint32_t *)PHYS_TO_VIRT(d->bdl_phys);
		sdw8(d, SD_STS, SDS_ALL);
	}
	h->pos_phys = (uint64_t)pos;
	posbuf_start(h);
	h->posbuf_ok = h->vid == 0x8086 || h->vid == 0x10de;
	h->align = h->vid == 0x8086 ? 4 : PERIOD_ALIGN;
	return 0;
}

static int codec_add(hda_ctl_t *h, int addr)
{
	hda_codec_t *c = kmalloc(sizeof *c);
	if (!c) return -ENOMEM;
	looked_at++;
	c->ctl = h;
	c->addr = addr;
	c->card = h->card;
	if (hda_codec_read(c) || !hda_codec_parse(c)) {
		kprintf(KERN_INFO "hda: %02x:%02x.%x codec %d (0x%08x): no analog path to a speaker, headphone, line or microphone\n",
		        h->bus, h->dev, h->fn, addr, c->vendor);
		kfree(c->w);
		kfree(c);
		return -ENODEV;
	}
	h->codec[addr] = c;
	return 0;
}

static int codec_build(hda_ctl_t *h, hda_codec_t *c, int device)
{
	char name[48];
	ksnprintf(name, sizeof name, "%s Analog", c->chip);
	hda_codec_start(c);
	int r = hda_mixer_build(c);
	if (r) return r;
	snd_pcm_t *p = snd_pcm_new(h->card, device, name, c->pcm.ndac > 0, c->pcm.nadc, &hda_pcm_ops, &c->pcm);
	if (!p) return -ENOMEM;
	p->ring_max = RING_BYTES_MAX;
	c->device = device;
	for (int d = 0; d < 2 && !r; d++) r = snd_pcm_usual_chmaps(p, d, c->pcm.conf[d].ch_max);
	if (r) return r;
	ksnprintf(name, sizeof name, "codec#%d", c->addr);
	snd_card_proc(h->card, name, hda_proc_show, c);
	size_t n = strlen(h->card->components);
	ksnprintf(h->card->components + n, sizeof h->card->components - n, "%sHDA:%08x,%08x,%08x", n ? " " : "",
	          c->vendor, c->subsys, c->revision);
	if (!h->card->mixername[0]) ksnprintf(h->card->mixername, sizeof h->card->mixername, "%s %s", c->maker, c->chip);
	return 0;
}

static int card_make(hda_ctl_t *h)
{
	char path[128];
	int bdf = h->bus << 8 | h->dev << 3 | h->fn;
	int sys = sysfs_pci_devpath(bdf, path, sizeof path);
	h->card = snd_card_new(NULL, "HDA-Intel", NULL, sys < 0 ? NULL : path);
	if (!h->card) return -ENOMEM;
	h->card->module = "snd_hda_intel";
	ksnprintf(h->card->shortname, sizeof h->card->shortname, "%s", short_name(h));
	ksnprintf(h->card->longname, sizeof h->card->longname, "%s at 0x%llx irq %d", h->card->shortname,
	          (unsigned long long)h->base, h->irq < 0 ? 0 : h->irq);
	return 0;
}

/* The controller at bus:dev.fn. 0: a card with its codecs is there. Else it is held
 * in reset and forgotten; the pages it was told of stay with it, as one that is
 * not quite stopped must not write into memory given to somebody else. */
static int hda_try(uint8_t bus, uint8_t dev, uint8_t fn)
{
	hda_ctl_t *h = nctls < CTLS_MAX ? kmalloc(sizeof *h) : NULL;
	if (!h) return -ENOMEM;
	h->bus = bus; h->dev = dev; h->fn = fn;
	h->vid = pci_read16(bus, dev, fn, 0);
	h->did = pci_read16(bus, dev, fn, 2);
	h->irq = NEVER_IRQ;
	uint32_t bar = pci_read32(bus, dev, fn, PCI_BAR0);
	h->base = bar & ~0xFull;
	if ((bar & 6) == 4) h->base |= (uint64_t)pci_read32(bus, dev, fn, PCI_BAR1) << 32;
	int r = -ENODEV, found = 0;
	if (h->base && !(bar & 1)) h->regs = ioremap(h->base, REGS_BYTES, VM_READ | VM_WRITE | VM_NOCACHE | VM_DEVICE);
	if (!h->regs) goto out;
	pci_setup(h);
	uint16_t here = 0;
	r = ctl_reset(h, &here);
	if (r) goto out;
	looked_at += !here;
	r = !here ? -ENODEV : rings_start(h);
	if (!r) r = streams_init(h);
	if (r) goto stop;

	ctls[nctls] = h;
	if (h->vid != 0x10de) h->irq = pci_msi_attach(bus, dev, fn, irq_fns[nctls], "snd_hda_intel");
	if (h->irq < 0) h->irq = NEVER_IRQ;
	nctls++;
	h->intctl = INT_GLOBAL | INT_CTL;
	w32(h, R_INTCTL, h->intctl);
	r = card_make(h);
	for (int c = 0; !r && c < HDA_CODECS; c++)
		if (here >> c & 1) found += codec_add(h, c) == 0;
	int device = 0;
	for (int c = 0; !r && c < HDA_CODECS; c++)
		if (h->codec[c]) r = codec_build(h, h->codec[c], device++);
	if (!r && !found) r = -ENODEV;
	if (!r) r = snd_card_register(h->card);
	if (!r) return 0;
	if (h->card) snd_card_gone(h->card);
	w32(h, R_INTCTL, 0);
	h->intctl = 0;
	return r;                                    /* h stays: its interrupt may still come */
stop:
	w8(h, R_CORBCTL, 0);
	w8(h, R_RIRBCTL, 0);
	w32(h, R_GCTL, r32(h, R_GCTL) & ~GCTL_RUN);
out:
	kprintf(KERN_INFO "hda: %02x:%02x.%x (%04x:%04x): %s\n", bus, dev, fn, h->vid, h->did,
	        !h->regs ? "no memory region" : r == -ENODEV ? "no codec" : "does not start");
	kfree(h);
	return r;
}

/* /proc/hwdiag: a line for each codec that plays or records, "sound hda" the first */
static void hda_diag(hw_out_t *o)
{
	char name[12] = "hda";
	int line = 0;
	for (int i = 0; i < nctls * HDA_CODECS; i++) {
		hda_ctl_t *h = ctls[i / HDA_CODECS];
		hda_codec_t *c = h->codec[i % HDA_CODECS];
		uint32_t kinds[3] = { 0, 0, 0 }, running = 0, plugged = 0;
		if (!c) continue;
		for (int k = 0; k < c->nouts; k++) kinds[c->outs[k].kind]++;      /* DEV_LINE_OUT, DEV_SPEAKER, DEV_HP */
		for (int k = 0; k < c->njacks; k++) plugged |= c->jacks[k].kind == DEV_HP && !c->jacks[k].phantom && c->jacks[k].there;
		for (int k = 0; k < h->nin + h->nout; k++) running += (sdr8(&h->sd[k], SD_CTL) & SDC_RUN) != 0;
		if (line++) ksnprintf(name, sizeof name, "hda%d", line);
		hw_begin(o, "sound", name);
		hw_kv(o, "controller", (uint64_t)h->vid << 16 | h->did);
		hw_kv(o, "looked_at", looked_at);
		hw_kv(o, "codec", c->vendor);
		hw_kv(o, "subsystem", c->subsys);
		hw_kv(o, "dacs", (uint64_t)(c->pcm.ndac + c->pcm.nalso));
		hw_kv(o, "adcs", c->pcm.nadc);
		hw_kv(o, "lines", kinds[DEV_LINE_OUT]);
		hw_kv(o, "speakers", kinds[DEV_SPEAKER]);
		hw_kv(o, "headphones", kinds[DEV_HP]);
		hw_kv(o, "hp_in", plugged);
		hw_kv(o, "automute", (uint64_t)c->automute);
		hw_kv(o, "running", running);
		hw_kv(o, "msi", h->irq != NEVER_IRQ);
		hw_kv(o, "dead_verbs", (uint64_t)c->deaf);
		hw_end(o);
	}
}

/* ---- sleep ---- */

/* The streams have been stopped by the core. A codec's own word, or a key for the
 * volume, may still come: from here on it changes only what is remembered. */
static int hda_suspend(int kind)
{
	(void)kind;
	for (int i = 0; i < nctls; i++) {
		hda_ctl_t *h = ctls[i];
		mutex_lock(&h->cmd_lock);
		h->asleep = 1;
		w32(h, R_INTCTL, 0);
		mutex_unlock(&h->cmd_lock);
	}
	return 0;
}

/* The controller as after its first start, and to its codecs what they had been told */
static void ctl_again(hda_ctl_t *h)
{
	uint16_t here = 0;
	pci_setup(h);
	if (ctl_reset(h, &here)) kprintf(KERN_ERR "hda: %02x:%02x.%x does not start again\n", h->bus, h->dev, h->fn);
	rings_start(h);
	posbuf_start(h);
	for (int c = 0; c < HDA_CODECS; c++)
		if (h->codec[c]) h->codec[c]->deaf = here >> c & 1 ? 0 : HDA_DEAF;
}

static void hda_resume(int kind)
{
	for (int i = 0; i < nctls; i++) {
		hda_ctl_t *h = ctls[i];
		/* held in reset: its power was off (kernel/pci_sleep.c), whatever kind of sleep it was */
		int lost = kind != SLEEP_S2IDLE || !(r32(h, R_GCTL) & GCTL_RUN);
		if (lost) ctl_again(h);
		mutex_lock(&h->cmd_lock);
		h->asleep = 0;
		mutex_unlock(&h->cmd_lock);
		w32(h, R_INTCTL, h->intctl);
		for (int c = 0; c < HDA_CODECS; c++) {
			if (!h->codec[c]) continue;
			mutex_lock(&h->card->ctl_lock);
			if (lost) hda_codec_again(h->codec[c]);
			mutex_unlock(&h->card->ctl_lock);
			hda_jack_event(h->codec[c]);     /* something may have been plugged in meanwhile */
		}
	}
}

static pm_ops_t hda_pm = { .name = "hda", .suspend = hda_suspend, .resume = hda_resume };

void hda_init(void)
{
	static const uint8_t progs[] = { 0x00, 0x80 };
	/* 0403 is HD audio. Intel laptops with a DSP say 0401 for the same controller;
	 * after its reset it drives the codecs like any other, the DSP stays off. Their old
	 * AC'97 parts say 0401 too: those have I/O ports there and are left alone. */
	static const uint8_t subs[] = { 3, 1 };
	uint8_t bus, dev, fn;
	if (cmdline_has("ranix.nohda")) return;
	pm_register(&hda_pm);                        /* before the core does, with the first card: snd_core.c */
	for (int s = 0; s < 2; s++)
		for (int p = 0; p < 2; p++)
			for (int n = 0; pci_find_class_nth(4, subs[s], progs[p], n, &bus, &dev, &fn) == 0; n++) {
				if (subs[s] != 3 && pci_read16(bus, dev, fn, 0) != 0x8086) continue;
				if (hda_try(bus, dev, fn) == 0) { pci_set_driver(bus, dev, fn, "snd_hda_intel"); pci_survives_cut(bus, dev, fn); }
			}
	int ticked = 0;
	for (int i = 0; i < nctls; i++) ticked |= ctls[i]->irq == NEVER_IRQ;
	if (ticked) tick_register(hda_tick);
	if (nctls) hwdiag_register(hda_diag);
}
