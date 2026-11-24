/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * Broadcom BCM63268-family Ethernet switch (the "enetsw" of the BCM63168 in
 * the ZTE H168N modem): the built-in Robo switch, its four internal PHYs,
 * and the shared IUDMA engine that carries frames between the switch's CPU
 * port (IMP, port 8) and memory. Polled; no interrupt controller is wired
 * on this board yet.
 *
 * The switch runs as a plain learning switch: every front port and the CPU
 * port in one broadcast domain, no Broadcom tags. One netdev, eth0.
 *
 * Learned from (behaviour and register layout, no code taken): Linux
 * drivers/net/ethernet/broadcom/bcm63xx_enet.c and the BCM63xx register
 * header, OpenWrt's bcm6368-enetsw.c, Linux b53_mmap.c (PHY power bits) and
 * the BCM63268 device tree (addresses, clocks, resets, DMA channels). The
 * board's own CFE state was read over the serial console to check them.
 */
#include <kernel/net/net.h>
#include <kernel/sync.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/pmm.h>
#include <kernel/cmdline.h>
#include <kernel/lib/string.h>
#include <kernel/kprintf.h>
#include <asm/mmu.h>
#include <asm/arch.h>
#include <asm/cp0.h>
#include <asm/cpu.h>

/* ── addresses (kseg1, uncached) ───────────────────────────── */
#define PERIPH          0xB0000000u
#define CLK_CTRL        (PERIPH + 0x04)       /* gate: 1 = clock on */
#define SOFT_RESET      (PERIPH + 0x10)       /* 0 = held in reset */
#define TIMER_CLK       (PERIPH + 0xac)
#define EPHY_CTRL       (PERIPH + 0xc0 + 0x3c)
#define GPHY_CTRL       (PERIPH + 0xc0 + 0x54)
#define DMA_BASE        (PERIPH + 0xd800)     /* global IUDMA */
#define DMAC_BASE       (PERIPH + 0xda00)     /* per-channel config */
#define DMAS_BASE       (PERIPH + 0xdc00)     /* per-channel state RAM */
#define SW_BASE         (PERIPH + 0x700000)   /* Robo switch, page << 8 | reg */

#define CLK_ROBOSW      (1u << 10)
#define CLK_GMAC        (1u << 19)
#define CLK_ROBOSW250   (1u << 31)
#define TCLK_PHYS       0xfu                  /* EPHY1..3, GPHY1 */
#define RST_EPHY        (1u << 2)
#define RST_ENETSW      (1u << 4)
#define EPHY_POWER_OFF  ((0x1fu << 4) | (0x1fu << 9) | (0x1fu << 14) | (1u << 24))
#define GPHY_POWER_OFF  ((1u << 3) | (1u << 0))   /* low power, IDDQ bias */

/* IUDMA */
#define DMA_CFG         0x00
#define DMA_CFG_EN      1u
#define DMA_FLOW_LO(c)  (0x04 + (c) * 6)
#define DMA_FLOW_HI(c)  (0x08 + (c) * 6)
#define DMA_BUFALLOC(c) (0x0c + (c) * 6)
#define DMA_BUFALLOC_FORCE (1u << 31)
#define CH_CFG          0x00
#define CH_CFG_EN       1u
#define CH_IR           0x04
#define CH_IRMASK       0x08
#define CH_MAXBURST     0x0c
#define CHS_RSTART      0x00
#define CHS_STATE2      0x04
#define CHS_STATE3      0x08
#define CHS_STATE4      0x0c
#define CH_STRIDE       0x10
#define RX_CH           0
#define TX_CH           1

#define D_OWNER         (1u << 15)
#define D_EOP           (1u << 14)
#define D_SOP           (1u << 13)
#define D_WRAP          (1u << 12)
#define D_APPEND_CRC    (1u << 8)
#define D_LEN(ls)       (((ls) >> 16) & 0xfff)

/* Robo switch registers (page << 8 | offset) */
#define SW_PORT_CTRL(p) (0x0000 + (p))
#define PCTRL_RX_OFF    1u
#define PCTRL_TX_OFF    2u
#define SW_MODE         0x000b
#define MODE_FWD_EN     (1u << 1)
#define SW_IMP_OVERRIDE 0x000e
#define IMP_FORCE       (1u << 7)
#define SW_PORT_OVERRIDE(p) (0x0058 + (p))
#define OV_ENABLE       (1u << 6)
#define OV_1000         (1u << 3)
#define OV_100          (1u << 2)
#define OV_FDX          (1u << 1)
#define OV_LINK         (1u << 0)
#define SW_MDIO_CTRL    0x00b0
#define MDIO_WR         (1u << 31)
#define MDIO_RD         (1u << 30)
#define SW_MDIO_DATA    0x00b4
#define SW_GLOBAL_MGMT  0x0200
#define GMGMT_RST_MIB   1u
#define SW_MIB(p, off)  (0x2000 + ((p) << 8) + (off))
#define IMP_PORT        8
#define NPORTS          4                     /* front ports 0..3 = PHY 1..4 */

#define MII_BMCR        0
#define MII_BMSR        1
#define MII_PHYID1      2
#define MII_PHYID2      3
#define MII_ADV         4
#define MII_LPA         5
#define MII_GCTRL       9
#define MII_GSTAT       10
#define BMCR_LOOPBACK   (1u << 14)
#define BMCR_100        (1u << 13)
#define BMCR_ANEN       (1u << 12)
#define BMCR_FDX        (1u << 8)
#define BMSR_LINK       (1u << 2)

#define RX_COUNT        64
#define TX_COUNT        32
#define BUF_SIZE        2048
#define BUF_ORDER       5                     /* 32 pages: 64 x 2 KiB */
#define ETH_MIN         60

typedef struct { uint32_t len_stat, addr; } desc_t;

static struct {
	desc_t  *rx, *tx;             /* uncached views of the rings */
	uint32_t rx_ring_pa, tx_ring_pa;
	uint8_t *rxbuf, *txbuf;       /* uncached views of the buffers */
	uint32_t rxbuf_pa, txbuf_pa;
	uint32_t rx_next, tx_next, tx_done;
	uint8_t  port_up[NPORTS];
	int      loop_port;           /* PHY loopback self-test port, -1 none */
	spinlock_t tx_lock;
	volatile uint32_t poll_busy;
} es;

static netdev_t es_dev;

static inline uint32_t rd32(uint32_t a) { return *(volatile uint32_t *)(uintptr_t)a; }
static inline void wr32(uint32_t a, uint32_t v) { *(volatile uint32_t *)(uintptr_t)a = v; }
static inline uint8_t sw_rd8(uint32_t r) { return *(volatile uint8_t *)(uintptr_t)(SW_BASE + r); }
static inline void sw_wr8(uint32_t r, uint8_t v) { *(volatile uint8_t *)(uintptr_t)(SW_BASE + r) = v; }
static inline uint32_t sw_rd32(uint32_t r) { return rd32(SW_BASE + r); }
static inline void sw_wr32(uint32_t r, uint32_t v) { wr32(SW_BASE + r, v); }
static inline void ch_wr(uint32_t ch, uint32_t r, uint32_t v) { wr32(DMAC_BASE + ch * CH_STRIDE + r, v); }
static inline void chs_wr(uint32_t ch, uint32_t r, uint32_t v) { wr32(DMAS_BASE + ch * CH_STRIDE + r, v); }

static void udelay(uint32_t us)
{
	uint32_t t0 = read_c0(9), n = us * (mips_count_hz / 1000000u);
	while (read_c0(9) - t0 < n) ;
}

static void set_bits(uint32_t a, uint32_t m) { wr32(a, rd32(a) | m); }
static void clear_bits(uint32_t a, uint32_t m) { wr32(a, rd32(a) & ~m); }

/* ── PHYs through the switch's MDIO master ──────────────────── */

static int mdio_read(int phy, int reg)
{
	sw_wr32(SW_MDIO_CTRL, 0);
	sw_wr32(SW_MDIO_CTRL, MDIO_RD | (uint32_t)phy << 25 | (uint32_t)reg << 20);
	udelay(50);
	return (int)(sw_rd32(SW_MDIO_DATA) >> 16);   /* the 16-bit data sits in the word's first half */
}

static void mdio_write(int phy, int reg, uint16_t v)
{
	sw_wr32(SW_MDIO_CTRL, 0);
	sw_wr32(SW_MDIO_CTRL, MDIO_WR | (uint32_t)phy << 25 | (uint32_t)reg << 20 | v);
	udelay(50);
}

/* ── power, reset, switch set-up ───────────────────────────── */

static void power_up(void)
{
	set_bits(CLK_CTRL, CLK_ROBOSW | CLK_GMAC | CLK_ROBOSW250);
	set_bits(TIMER_CLK, TCLK_PHYS);
	clear_bits(SOFT_RESET, RST_ENETSW | RST_EPHY);
	udelay(2000);
	set_bits(SOFT_RESET, RST_ENETSW | RST_EPHY);
	udelay(2000);
	clear_bits(EPHY_CTRL, EPHY_POWER_OFF);
	clear_bits(GPHY_CTRL, GPHY_POWER_OFF);
	udelay(2000);
}

static void port_force(int p, uint8_t ov)
{
	sw_wr8(SW_PORT_OVERRIDE(p), ov);
	sw_wr8(SW_PORT_CTRL(p), (ov & OV_LINK) ? 0 : PCTRL_RX_OFF | PCTRL_TX_OFF);
}

static void switch_setup(void)
{
	for (int p = 0; p < NPORTS; p++) port_force(p, OV_ENABLE);   /* down until a PHY says up */
	sw_wr8(SW_GLOBAL_MGMT, sw_rd8(SW_GLOBAL_MGMT) | GMGMT_RST_MIB);
	udelay(1000);
	sw_wr8(SW_GLOBAL_MGMT, sw_rd8(SW_GLOBAL_MGMT) & ~GMGMT_RST_MIB);
	sw_wr8(SW_IMP_OVERRIDE, sw_rd8(SW_IMP_OVERRIDE) | IMP_FORCE | OV_1000 | OV_FDX | OV_LINK);
	sw_wr8(SW_PORT_CTRL(IMP_PORT), 0);
	sw_wr8(SW_MODE, sw_rd8(SW_MODE) | MODE_FWD_EN);
}

/* ── DMA rings ─────────────────────────────────────────────── */

static uint32_t uncached(uint32_t pa) { return (uint32_t)MMIO_TO_VIRT(pa); }

/* one block of pages for DMA, its cached lines written back and dropped:
 * from here on the CPU reaches it only through kseg1 */
static uint32_t dma_block(int order)
{
	void *p = buddy_alloc(order);
	if (!p) return 0;
	uint32_t pa = (uint32_t)(uintptr_t)p;
	arch_clean_dcache((uintptr_t)PHYS_TO_VIRT(pa), (size_t)PAGE_SIZE << order);
	memset((void *)(uintptr_t)uncached(pa), 0, (size_t)PAGE_SIZE << order);
	return pa;
}

static void rx_arm(uint32_t i)
{
	uint32_t ls = BUF_SIZE << 16 | D_OWNER;
	if (i == RX_COUNT - 1) ls |= D_WRAP;
	es.rx[i].addr = es.rxbuf_pa + i * BUF_SIZE;
	__asm__ volatile("sync" ::: "memory");
	es.rx[i].len_stat = ls;
	wr32(DMA_BASE + DMA_BUFALLOC(RX_CH), 1);   /* one more buffer for the flow control count */
}

static int dma_setup(void)
{
	uint32_t rings = dma_block(0);              /* 64 + 32 descriptors fit a page */
	es.rxbuf_pa = dma_block(BUF_ORDER);
	es.txbuf_pa = dma_block(BUF_ORDER - 1);
	if (!rings || !es.rxbuf_pa || !es.txbuf_pa) return -1;
	es.rx_ring_pa = rings;
	es.tx_ring_pa = rings + RX_COUNT * sizeof(desc_t);
	es.rx = (desc_t *)(uintptr_t)uncached(es.rx_ring_pa);
	es.tx = (desc_t *)(uintptr_t)uncached(es.tx_ring_pa);
	es.rxbuf = (uint8_t *)(uintptr_t)uncached(es.rxbuf_pa);
	es.txbuf = (uint8_t *)(uintptr_t)uncached(es.txbuf_pa);

	for (uint32_t c = RX_CH; c <= TX_CH; c++) {
		ch_wr(c, CH_CFG, 0);
		ch_wr(c, CH_IRMASK, 0);
	}
	wr32(DMA_BASE + DMA_BUFALLOC(RX_CH), DMA_BUFALLOC_FORCE);
	for (uint32_t i = 0; i < RX_COUNT; i++) rx_arm(i);
	es.tx[TX_COUNT - 1].len_stat = D_WRAP;

	chs_wr(RX_CH, CHS_RSTART, es.rx_ring_pa);
	chs_wr(TX_CH, CHS_RSTART, es.tx_ring_pa);
	for (uint32_t c = RX_CH; c <= TX_CH; c++) {
		chs_wr(c, CHS_STATE2, 0);
		chs_wr(c, CHS_STATE3, 0);
		chs_wr(c, CHS_STATE4, 0);
		ch_wr(c, CH_MAXBURST, 8);
	}
	wr32(DMA_BASE + DMA_FLOW_LO(RX_CH), RX_COUNT / 3);
	wr32(DMA_BASE + DMA_FLOW_HI(RX_CH), RX_COUNT * 2 / 3);
	__asm__ volatile("sync" ::: "memory");
	wr32(DMA_BASE + DMA_CFG, DMA_CFG_EN);
	ch_wr(RX_CH, CH_CFG, CH_CFG_EN);
	return 0;
}

/* ── data path ─────────────────────────────────────────────── */

static int es_tx(netdev_t *dev, skb_t *skb)
{
	(void)dev;
	uint32_t len = skb->len;
	if (len > BUF_SIZE - 4) { skb_free(skb); return -1; }
	uint64_t f = spin_lock_irq(&es.tx_lock);
	while (es.tx_done != es.tx_next && !(es.tx[es.tx_done].len_stat & D_OWNER))
		es.tx_done = (es.tx_done + 1) % TX_COUNT;
	uint32_t i = es.tx_next;
	if ((i + 1) % TX_COUNT == es.tx_done) {    /* ring full */
		spin_unlock_irq(&es.tx_lock, f);
		skb_free(skb);
		return -1;
	}
	uint8_t *buf = es.txbuf + i * BUF_SIZE;
	memcpy(buf, skb->data, len);
	if (len < ETH_MIN) { memset(buf + len, 0, ETH_MIN - len); len = ETH_MIN; }
	uint32_t ls = len << 16 | D_SOP | D_EOP | D_APPEND_CRC | D_OWNER;
	if (i == TX_COUNT - 1) ls |= D_WRAP;
	es.tx[i].addr = es.txbuf_pa + i * BUF_SIZE;
	__asm__ volatile("sync" ::: "memory");
	es.tx[i].len_stat = ls;
	__asm__ volatile("sync" ::: "memory");
	es.tx_next = (i + 1) % TX_COUNT;
	ch_wr(TX_CH, CH_CFG, CH_CFG_EN);
	spin_unlock_irq(&es.tx_lock, f);
	skb_free(skb);
	return 0;
}

/* next received frame copied out, or -1; *len gets its length without the FCS */
static int rx_take(uint8_t *out, uint32_t cap, uint32_t *len)
{
	uint32_t i = es.rx_next, ls = es.rx[i].len_stat;
	if (ls & D_OWNER) return -1;
	/* The low status bits are error flags on the plain MAC's DMA only; behind
	 * the switch they carry other things and every real frame looked bad (the
	 * PHY loopback frame happened to have them clear). The switch drops bad
	 * frames itself, as Linux's driver trusts it to. Whole frames only. */
	int ok = (ls & (D_SOP | D_EOP)) == (D_SOP | D_EOP) &&
	         D_LEN(ls) > 14 + 4 && D_LEN(ls) - 4 <= cap;
	static int told;
	if (!ok && told < 4) {                      /* what a dropped frame looked like */
		told++;
		kprintf(KERN_INFO "enetsw: rx drop, status %x\n", ls);
	}
	if (ok) {
		*len = D_LEN(ls) - 4;
		memcpy(out, es.rxbuf + i * BUF_SIZE, *len);
	}
	rx_arm(i);
	es.rx_next = (i + 1) % RX_COUNT;
	ch_wr(RX_CH, CH_CFG, CH_CFG_EN);            /* restart if it stopped on a full ring */
	return ok ? 0 : 1;
}

static void es_poll(netdev_t *dev)
{
	if (__atomic_exchange_n(&es.poll_busy, 1, __ATOMIC_ACQUIRE)) return;
	for (int n = 0; n < RX_COUNT; n++) {
		skb_t *s = skb_alloc();
		if (!s) break;
		uint32_t len = 0;
		int r = rx_take(s->data, SKB_DATA_MAX, &len);
		if (r < 0) { skb_free(s); break; }
		if (r > 0) { skb_free(s); netdev_rx_drop(dev); continue; }
		s->len = (uint16_t)len;
		netdev_rx_enqueue(dev, s);
	}
	__atomic_store_n(&es.poll_busy, 0, __ATOMIC_RELEASE);
}

/* the switch does not read its PHYs by itself here: follow each front
 * port's PHY and copy what it negotiated into the port's override */
static int es_link_check(netdev_t *dev)
{
	(void)dev;
	int any = 0;
	for (int p = 0; p < NPORTS; p++) {
		if (p == es.loop_port) { any = 1; continue; }
		int phy = p + 1;
		(void)mdio_read(phy, MII_BMSR);         /* link bit latches low */
		int bmsr = mdio_read(phy, MII_BMSR);
		int up = bmsr != 0xffff && (bmsr & BMSR_LINK);
		if (up && !es.port_up[p]) {
			int common = mdio_read(phy, MII_ADV) & mdio_read(phy, MII_LPA);
			uint8_t ov = OV_ENABLE | OV_LINK;
			if ((mdio_read(phy, MII_GCTRL) & 0x300) && (mdio_read(phy, MII_GSTAT) & 0xc00)) ov |= OV_1000 | OV_FDX;
			else if (common & 0x180) ov |= OV_100 | ((common & 0x100) ? OV_FDX : 0);
			else if (common & 0x40) ov |= OV_FDX;
			port_force(p, ov);
			kprintf(KERN_INFO "enetsw: port %d up, %s Mb/s %s duplex\n", p,
			        (ov & OV_1000) ? "1000" : (ov & OV_100) ? "100" : "10",
			        (ov & OV_FDX) ? "full" : "half");
		} else if (!up && es.port_up[p]) {
			port_force(p, OV_ENABLE);
			kprintf(KERN_INFO "enetsw: port %d down\n", p);
		}
		es.port_up[p] = (uint8_t)up;
		any |= up;
	}
	return any;
}

/* ── PHY loopback self-test (enetsw.loopback=PORT) ─────────── */

static void mib_dump(int port)
{
	uint32_t v[16];
	for (int i = 0; i < 16; i++) v[i] = sw_rd32(SW_MIB(port, i * 4));
	kprintf(KERN_INFO "enetsw: mib port %d: %x %x %x %x %x %x %x %x %x %x %x %x %x %x %x %x\n", port,
	        v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9], v[10], v[11], v[12], v[13], v[14], v[15]);
}

/* A broadcast frame sent from the CPU leaves through the port, comes back
 * through its PHY in loopback, and the switch floods it back to the CPU. */
static void loopback_selftest(int port)
{
	static uint8_t frame[64], back[BUF_SIZE];
	mdio_write(port + 1, MII_BMCR, BMCR_LOOPBACK | BMCR_100 | BMCR_FDX);
	port_force(port, OV_ENABLE | OV_LINK | OV_100 | OV_FDX);
	udelay(20000);
	memset(frame, 0xff, 6);
	memcpy(frame + 6, es_dev.mac, 6);
	frame[12] = 0x88; frame[13] = 0xb5;          /* IEEE local experimental ethertype */
	for (int i = 14; i < 64; i++) frame[i] = (uint8_t)i;
	int got = 0;
	for (int round = 0; round < 3 && !got; round++) {
		skb_t *s = skb_alloc();
		if (!s) break;
		memcpy(s->data, frame, 60);
		s->len = 60;
		es_tx(&es_dev, s);
		for (int t = 0; t < 1000 && !got; t++) {
			uint32_t len = 0;
			int r = rx_take(back, sizeof back, &len);
			if (r == 0 && len >= 60 && !memcmp(back, frame, 60)) got = 1;
			else if (r != 0) udelay(1000);
		}
	}
	kprintf(KERN_INFO "enetsw: loopback self-test on port %d: %s (tx ring %x, rx ring %x)\n",
	        port, got ? "ok" : "FAIL", es.tx[0].len_stat, es.rx[0].len_stat);
	mib_dump(IMP_PORT);
	mib_dump(port);
	mdio_write(port + 1, MII_BMCR, BMCR_ANEN);
	port_force(port, OV_ENABLE);
}

/* ── init ──────────────────────────────────────────────────── */

static int parse_mac(const char *s, uint8_t m[6])
{
	for (int i = 0; i < 6; i++) {
		int v = 0;
		for (int k = 0; k < 2; k++, s++) {
			char c = *s;
			int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 :
			        c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
			if (d < 0) return -1;
			v = v << 4 | d;
		}
		m[i] = (uint8_t)v;
		if (i < 5 && *s++ != ':') return -1;
	}
	return 0;
}

void bcm63xx_enetsw_init(void)
{
	netdev_t *dev = &es_dev;
	char buf[24];
	/* CFE keeps the board's address in flash; the loader passes it on the
	 * command line. Without it, a locally administered one. */
	if (!cmdline_get("enetsw.mac", buf, sizeof buf) || parse_mac(buf, dev->mac) < 0) {
		uint32_t r = read_c0(9);
		uint8_t m[6] = { 0x02, 0x52, 0x4e, (uint8_t)(r >> 16), (uint8_t)(r >> 8), (uint8_t)r };
		memcpy(dev->mac, m, 6);
	}
	es.loop_port = -1;
	if (cmdline_get("enetsw.loopback", buf, sizeof buf) && buf[0] >= '0' && buf[0] < '0' + NPORTS)
		es.loop_port = buf[0] - '0';

	power_up();
	for (int phy = 1; phy <= NPORTS; phy++)
		kprintf(KERN_INFO "enetsw: phy %d id %04x:%04x bmsr %04x\n", phy,
		        mdio_read(phy, MII_PHYID1), mdio_read(phy, MII_PHYID2), mdio_read(phy, MII_BMSR));
	switch_setup();
	es.tx_lock = (spinlock_t)SPINLOCK_INIT;
	if (dma_setup() < 0) {
		kprintf(KERN_ERR "enetsw: out of memory for DMA rings\n");
		return;
	}
	if (es.loop_port >= 0) loopback_selftest(es.loop_port);
	es.loop_port = -1;

	memcpy(dev->name, "eth0", 5);
	dev->ip         = 0;
	dev->tx         = es_tx;
	dev->poll       = es_poll;
	dev->link_check = es_link_check;
	dev->priv       = &es;
	dev->rx_lock    = (spinlock_t)SPINLOCK_INIT;
	net_register(dev);
	kprintf(KERN_INFO "enetsw: BCM63268 switch, 4 ports, mac %02x:%02x:%02x:%02x:%02x:%02x, polled\n",
	        dev->mac[0], dev->mac[1], dev->mac[2], dev->mac[3], dev->mac[4], dev->mac[5]);
}
