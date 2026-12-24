// SPDX-License-Identifier: GPL-2.0
/*
 * mtk_fe_dump - snapshot of the MT7981/MT7986 frame engine, to diagnose the
 * silent RX hang of openwrt/openwrt#26976.
 *
 *   /sys/kernel/debug/mtk_fe_dump/regs
 *       A decoded summary of the RX path, then the register ranges that
 *       MediaTek's own SDK dumps when it detects a DMA hang
 *       (mtk_dump_netsys_info(): FE, PDMA, QDMA, WDMA, PPE, GMAC), in the
 *       same format.
 *
 *   /sys/kernel/debug/mtk_fe_dump/state
 *       Software state of the built-in mtk_eth_soc driver: RX rings, NAPI
 *       contexts and threads, IRQ lines, and the RX descriptors around the
 *       CPU and DMA indexes.
 *
 *   /sys/kernel/debug/mtk_fe_dump/reset  (write "1")
 *       Queues the driver's own FE reset work (mtk_pending_work), which is
 *       what its DMA hang monitor does when it detects a hang. Meant to be
 *       used once a hang has been captured, to learn whether the reset path
 *       recovers it without a reboot.
 *
 *   /sys/kernel/debug/mtk_fe_dump/stall  (write "1" to arm, "0" to disarm)
 *       Once armed, samples the RX path every 100 ms. When CDM1, the block
 *       that hands frames to the CPU, has stopped for 0.5 s, it decodes the
 *       frame it stopped on and keeps a comparison of that frame's PPE entry
 *       in memory and in the PPE cache. Both copies are short-lived: the
 *       hardware ages an idle entry within seconds, and the driver clears
 *       the whole cache when a flow expires, 30 s after its last frame.
 *       Reading the file shows the last stall seen.
 *
 * The module does nothing until one of the files is accessed. It never writes
 * to the driver, apart from that explicit reset request, and writes to the
 * hardware in one case only: reading the PPE cache takes commands, which are
 * sent once per stall, after RX has stopped.
 *
 * The driver's struct offsets come from layout.h, generated for each OpenWrt
 * release by tools/gen-layout.sh from that release's kernel-debug vmlinux.
 * The register map is read at run time from the driver (eth->soc->reg_map).
 * Before anything driver-specific is used, find_eth() checks pointers that
 * must match; if one doesn't, "state" and "reset" refuse and "regs" only
 * dumps the fixed FE, GDM and GMAC blocks.
 */
#include <linux/module.h>
#include <linux/debugfs.h>
#include <linux/seq_file.h>
#include <linux/io.h>
#include <linux/irq.h>
#include <linux/netdevice.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/rtnetlink.h>
#include <linux/sched.h>
#include <linux/delay.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

#include "layout.h"

#define FE_DEV_NAME	"15100000.ethernet"
#define FE_MAP_SIZE	0x10400		/* up to the GMAC block, 0x10000-0x102ff */
#define FE_REG_LIMIT	0x10000		/* driver register map offsets are below */

#define MTK_RESETTING_BIT	1	/* enum { MTK_HW_INIT, MTK_RESETTING } */
#define RX_DMA_DONE		BIT(31)	/* rxd2 */
#define RX_DMA_EN		BIT(2)	/* pdma.glo_cfg */
#define PSE_PORT0_MASK		0x1ff	/* pse_oq_sta: pages for the CPU */

#define STALL_PERIOD		msecs_to_jiffies(100)
#define STALL_SAMPLES		5	/* unchanged samples before acting */

/* Fixed NETSYS v2 hardware registers (not in the driver's register map). */
#define FE_INT_STATUS		0x0008
#define FE_INT_ENABLE		0x000c
#define FE_INT_STATUS2		0x0028
#define FE_CDM1_HDR		0x0200	/* header of the current frame, 2 words */
#define FE_CDM1_FSM		0x0220
#define FE_CDM2_FSM		0x0224
#define FE_GDM1_FSM		0x0228
#define FE_GDM2_FSM		0x022c
#define FE_PSE_FREE		0x0240
#define GDM1_FWD_CFG		0x0500
#define GDM2_FWD_CFG		0x1500
#define MAC_MCR(x)		(0x10100 + (x) * 0x100)
#define MAC_MSR(x)		(0x10108 + (x) * 0x100)
#define MAC_FSM(x)		(0x1010c + (x) * 0x100)

#define FLD(type, p, off)	(*(type *)((u8 *)(p) + (off)))

/* What find_eth() found and validated. */
struct fe {
	struct net_device *nd;	/* eth0, referenced */
	void *eth;		/* struct mtk_eth */
	const void *rm;		/* struct mtk_reg_map */
	u32 desc_size;		/* RX descriptor size */
	u32 done_mask;		/* rx.irq_done_mask */
};

static struct device *fe_dev;
static void __iomem *fe_base;
static struct dentry *dbg_dir;

static u32 rd(u32 off)
{
	return readl(fe_base + off);
}

static void wr(u32 off, u32 val)
{
	writel(val, fe_base + off);
}

#include "stall.h"

static u32 rm(const struct fe *fe, u32 field)
{
	return FLD(u32, fe->rm, field);
}

/* The NAPI contexts hang off a dummy netdev: a pointer since 6.9. */
static struct net_device *dummy_dev(void *eth)
{
#ifdef ETH_DUMMY_DEV_EMBEDDED
	return (struct net_device *)((u8 *)eth + ETH_DUMMY_DEV);
#else
	return FLD(struct net_device *, eth, ETH_DUMMY_DEV);
#endif
}

static bool reg_ok(u32 off)
{
	return off < FE_REG_LIMIT && !(off & 3);
}

/*
 * Find struct mtk_eth through eth0 and check that layout.h matches the
 * running kernel. Returns false with *why set otherwise; on success,
 * fe->nd holds a reference that put_fe() drops.
 */
static bool find_eth(struct fe *fe, const char **why)
{
	static const u32 used[] = {
		RM_TX_IRQ_MASK, RM_TX_IRQ_STATUS, RM_PDMA_RX_PTR, RM_PDMA_RX_CNT,
		RM_PDMA_PCRX_PTR, RM_PDMA_GLO_CFG, RM_PDMA_DELAY_IRQ,
		RM_PDMA_IRQ_STATUS, RM_PDMA_IRQ_MASK, RM_PDMA_ADMA_RX_DBG0,
		RM_PDMA_INT_GRP, RM_QDMA_QTX_CFG, RM_QDMA_GLO_CFG,
		RM_QDMA_CTX_PTR, RM_QDMA_DTX_PTR, RM_QDMA_FQ_COUNT, RM_PPE_BASE,
		RM_WDMA_BASE, RM_PSE_IQ_STA, RM_PSE_OQ_STA,
	};
	struct napi_struct *rx_napi;
	const void *soc;
	void *mac, *eth;
	int id, i;

	memset(fe, 0, sizeof(*fe));
	fe->nd = dev_get_by_name(&init_net, "eth0");
	if (!fe->nd) {
		*why = "eth0 not found";
		return false;
	}
	*why = "eth0 is not a " FE_DEV_NAME " port";
	if (fe->nd->dev.parent != fe_dev)
		goto bad;
	mac = netdev_priv(fe->nd);
	id = FLD(int, mac, MAC_ID);
	eth = FLD(void *, mac, MAC_HW);
	*why = "layout check failed: mac id / hw pointer";
	if (id < 0 || id > 2 || !virt_addr_valid(eth))
		goto bad;
	*why = "layout check failed: mtk_eth dev/netdev/mac mismatch";
	if (FLD(struct device *, eth, ETH_DEV) != fe_dev ||
	    FLD(struct net_device *, eth, ETH_NETDEV + id * 8) != fe->nd ||
	    FLD(void *, eth, ETH_MAC + id * 8) != mac)
		goto bad;
	*why = "layout check failed: eth->soc is not this device's match data";
	soc = FLD(const void *, eth, ETH_SOC);
	if (!soc || soc != of_device_get_match_data(fe_dev))
		goto bad;
	fe->rm = FLD(const void *, soc, SOC_REG_MAP);
#ifdef SOC_RX_DESC_SHIFT
	fe->desc_size = 1U << (FLD(u32, soc, SOC_RX_DESC_SHIFT) & 31);
#else
	fe->desc_size = FLD(u32, soc, SOC_RX_DESC_SIZE);
#endif
	fe->done_mask = FLD(u32, soc, SOC_RX_IRQ_DONE_MASK);
	*why = "layout check failed: register map / descriptor size";
	if (!fe->rm || (fe->desc_size != 16 && fe->desc_size != 32) ||
	    !fe->done_mask)
		goto bad;
	for (i = 0; i < ARRAY_SIZE(used); i++)
		if (!reg_ok(rm(fe, used[i])))
			goto bad;
	rx_napi = (struct napi_struct *)((u8 *)eth + ETH_RX_NAPI);
	*why = "layout check failed: rx_napi / rx_ring mismatch";
	if (rx_napi->dev != dummy_dev(eth) ||
	    FLD(u32, eth, ETH_RX_RING + RXR_CRX_IDX_REG) != rm(fe, RM_PDMA_PCRX_PTR))
		goto bad;
	fe->eth = eth;
	*why = NULL;
	return true;
bad:
	dev_put(fe->nd);
	fe->nd = NULL;
	return false;
}

static void put_fe(struct fe *fe)
{
	dev_put(fe->nd);
}

static long delta_from_kfree(const void *fn)
{
	return (long)((unsigned long)fn - (unsigned long)&kfree);
}

static bool reset_work_ok(void *eth)
{
	struct napi_struct *rx_napi = (struct napi_struct *)((u8 *)eth + ETH_RX_NAPI);
	struct work_struct *w = (struct work_struct *)((u8 *)eth + ETH_PENDING_WORK);

	return delta_from_kfree(rx_napi->poll) == DELTA_NAPI_RX &&
	       delta_from_kfree(w->func) == DELTA_PENDING_WORK;
}

/* Same ranges and format as mtk_dump_netsys_info() in MediaTek's SDK. */
static void dump_range(struct seq_file *s, const char *name, u32 start, u32 len)
{
	u32 cur;

	seq_printf(s, "\n============ %s ============\n", name);
	for (cur = start; cur < start + len; cur += 0x10)
		seq_printf(s, "0x%x: %08x %08x %08x %08x\n", cur, rd(cur),
			   rd(cur + 0x4), rd(cur + 0x8), rd(cur + 0xc));
}

static void rx_summary(struct seq_file *s, const struct fe *fe)
{
	u32 st = rd(rm(fe, RM_PDMA_IRQ_STATUS)), mask = rd(rm(fe, RM_PDMA_IRQ_MASK));
	u32 dbg0 = rm(fe, RM_PDMA_ADMA_RX_DBG0), qtx = rm(fe, RM_QDMA_QTX_CFG);
	u32 iq = rm(fe, RM_PSE_IQ_STA), oq = rm(fe, RM_PSE_OQ_STA);
	int i;

	seq_puts(s, "\n== RX path summary ==\n");
	for (i = 0; i < 4; i++)
		seq_printf(s, "PDMA RX%d  base=%08x max=%u crx=%u drx=%u\n", i,
			   rd(rm(fe, RM_PDMA_RX_PTR) + i * 0x10),
			   rd(rm(fe, RM_PDMA_RX_CNT) + i * 0x10),
			   rd(rm(fe, RM_PDMA_PCRX_PTR) + i * 0x10),
			   rd(rm(fe, RM_PDMA_PCRX_PTR) + 4 + i * 0x10));
	seq_printf(s, "PDMA glo_cfg=%08x delay_irq=%08x int_grp=%08x\n",
		   rd(rm(fe, RM_PDMA_GLO_CFG)), rd(rm(fe, RM_PDMA_DELAY_IRQ)),
		   rd(rm(fe, RM_PDMA_INT_GRP)));
	seq_printf(s, "PDMA irq_status=%08x irq_mask=%08x (rx_done %#x: status=%d mask=%d)\n",
		   st, mask, fe->done_mask, !!(st & fe->done_mask),
		   !!(mask & fe->done_mask));
	seq_printf(s, "ADMA rx_dbg0=%08x rx_dbg1=%08x\n", rd(dbg0), rd(dbg0 + 4));
	seq_printf(s, "QDMA glo_cfg=%08x irq_status=%08x irq_mask=%08x fsm=%08x ctx=%u dtx=%u fq_cnt=%08x\n",
		   rd(rm(fe, RM_QDMA_GLO_CFG)), rd(rm(fe, RM_TX_IRQ_STATUS)),
		   rd(rm(fe, RM_TX_IRQ_MASK)), rd(qtx + 0x234),
		   rd(rm(fe, RM_QDMA_CTX_PTR)), rd(rm(fe, RM_QDMA_DTX_PTR)),
		   rd(rm(fe, RM_QDMA_FQ_COUNT)));
	seq_printf(s, "FE int_status=%08x int_enable=%08x int_status2=%08x pse_free=%08x\n",
		   rd(FE_INT_STATUS), rd(FE_INT_ENABLE), rd(FE_INT_STATUS2),
		   rd(FE_PSE_FREE));
	seq_printf(s, "FE cdm1_fsm=%08x cdm2_fsm=%08x gdm1_fsm=%08x gdm2_fsm=%08x\n",
		   rd(FE_CDM1_FSM), rd(FE_CDM2_FSM), rd(FE_GDM1_FSM),
		   rd(FE_GDM2_FSM));
	for (i = 0; i < 8; i++)
		seq_printf(s, "PSE iq_sta%d=%08x oq_sta%d=%08x\n", i + 1,
			   rd(iq + i * 4), i + 1, rd(oq + i * 4));
	seq_printf(s, "GDM1 fwd_cfg=%08x GDM2 fwd_cfg=%08x\n",
		   rd(GDM1_FWD_CFG), rd(GDM2_FWD_CFG));
	for (i = 0; i < 2; i++)
		seq_printf(s, "GMAC%d mcr=%08x msr=%08x fsm=%08x\n", i,
			   rd(MAC_MCR(i)), rd(MAC_MSR(i)), rd(MAC_FSM(i)));
}

static int regs_show(struct seq_file *s, void *unused)
{
	const char *why;
	struct fe fe;
	bool ok;

	seq_printf(s, "mtk_fe_dump regs, jiffies=%lu\n", jiffies);
	ok = find_eth(&fe, &why);
	if (ok)
		rx_summary(s, &fe);
	else
		seq_printf(s, "%s: only the fixed FE, GDM and GMAC blocks are dumped\n", why);

	dump_range(s, "FE", 0x0, 0x500);
	dump_range(s, "GDM1", 0x500, 0x10);
	dump_range(s, "GDM2", 0x1500, 0x10);
	if (ok) {
		/* The RX ring registers sit 0x100 into the PDMA block. */
		dump_range(s, "ADMA", rm(&fe, RM_PDMA_RX_PTR) - 0x100, 0x300);
		dump_range(s, "QDMA", rm(&fe, RM_QDMA_QTX_CFG), 0x400);
		dump_range(s, "WDMA", rm(&fe, RM_WDMA_BASE), 0x600);
		dump_range(s, "PPE", rm(&fe, RM_PPE_BASE) + 0x200, 0x200);
		put_fe(&fe);
	}
	dump_range(s, "GMAC", 0x10000, 0x300);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(regs);

static void show_napi(struct seq_file *s, const char *name, struct napi_struct *n)
{
	static const char * const bits[] = {
		"SCHED", "MISSED", "DISABLE", "NPSVC", "LISTED", "NO_BUSY_POLL",
		"IN_BUSY_POLL", "PREFER_BUSY_POLL", "THREADED", "SCHED_THREADED",
	};
	unsigned long st = READ_ONCE(n->state);
	struct task_struct *t = READ_ONCE(n->thread);
	int i;

	seq_printf(s, "%s: state=%#lx [", name, st);
	for (i = 0; i < ARRAY_SIZE(bits); i++)
		if (st & BIT(i))
			seq_printf(s, " %s", bits[i]);
	seq_printf(s, " ] weight=%d list_owner=%d napi_id=%u poll_list_empty=%d rx_count=%d gro_bitmask=%#lx\n",
		   n->weight, n->list_owner, n->napi_id,
		   list_empty(&n->poll_list), n->rx_count, n->gro_bitmask);
	if (t)
		seq_printf(s, "  thread pid=%d comm=%s state=%c on_cpu=%d cpu=%u nvcsw=%lu nivcsw=%lu\n",
			   task_pid_nr(t), t->comm, task_state_to_char(t),
			   READ_ONCE(t->on_cpu), task_cpu(t), t->nvcsw, t->nivcsw);
	else
		seq_puts(s, "  no thread (softirq mode)\n");
}

static void show_irq(struct seq_file *s, int i, int irq)
{
	struct irq_data *d = irq_get_irq_data(irq);

	if (!d) {
		seq_printf(s, "irq[%d]=%d: no irq_data\n", i, irq);
		return;
	}
	seq_printf(s, "irq[%d]=%d hwirq=%lu disabled=%d masked=%d inprogress=%d\n",
		   i, irq, d->hwirq, irqd_irq_disabled(d), irqd_irq_masked(d),
		   irqd_irq_inprogress(d));
}

static void show_desc(struct seq_file *s, const struct fe *fe, void *dma,
		      u32 idx, const char *tag)
{
	u32 *d = (u32 *)((u8 *)dma + idx * fe->desc_size);

	seq_printf(s, "  [%4u]%-9s rxd1=%08x rxd2=%08x rxd3=%08x rxd4=%08x%s\n",
		   idx, tag, READ_ONCE(d[0]), READ_ONCE(d[1]), READ_ONCE(d[2]),
		   READ_ONCE(d[3]), READ_ONCE(d[1]) & RX_DMA_DONE ? " DONE" : "");
}

static void show_rx_ring(struct seq_file *s, const struct fe *fe, int i)
{
	void *r = (u8 *)fe->eth + ETH_RX_RING + i * RXR_SIZE;
	void *dma = FLD(void *, r, RXR_DMA);
	u32 size = FLD(u16, r, RXR_DMA_SIZE);
	u32 calc = FLD(u16, r, RXR_CALC_IDX);
	u32 crx = rd(rm(fe, RM_PDMA_PCRX_PTR) + i * 0x10);
	u32 drx = rd(rm(fe, RM_PDMA_PCRX_PTR) + 4 + i * 0x10);
	u32 j, done = 0, pending = 0, first_done = U32_MAX;
	int k;

	if (!dma || !size)
		return;
	seq_printf(s, "rx_ring[%d]: phys=%pad dma_size=%u buf_size=%u calc_idx=%u calc_idx_update=%d crx_idx_reg=%#x desc_size=%u | hw crx=%u drx=%u base=%08x\n",
		   i, (dma_addr_t *)((u8 *)r + RXR_PHYS), size,
		   FLD(u16, r, RXR_BUF_SIZE), calc,
		   FLD(bool, r, RXR_CALC_IDX_UPDATE),
		   FLD(u32, r, RXR_CRX_IDX_REG), fe->desc_size, crx, drx,
		   rd(rm(fe, RM_PDMA_RX_PTR) + i * 0x10));
	if (calc >= size || drx >= size || crx >= size) {
		seq_puts(s, "  index out of range, descriptors not read\n");
		return;
	}

	/*
	 * mtk_poll_rx() handles calc_idx + 1 next and stops at the first
	 * descriptor without RX_DMA_DONE. "pending" is what it would process
	 * now; "done" counts every completed descriptor in the ring.
	 */
	for (j = 0; j < size; j++) {
		u32 *d = (u32 *)((u8 *)dma + j * fe->desc_size);

		if (READ_ONCE(d[1]) & RX_DMA_DONE) {
			done++;
			if (first_done == U32_MAX)
				first_done = j;
		}
	}
	for (j = 1; j < size; j++) {
		u32 *d = (u32 *)((u8 *)dma + ((calc + j) % size) * fe->desc_size);

		if (!(READ_ONCE(d[1]) & RX_DMA_DONE))
			break;
		pending++;
	}
	seq_printf(s, "  done=%u/%u pending_after_calc=%u first_done_idx=%d\n",
		   done, size, pending, first_done == U32_MAX ? -1 : (int)first_done);

	seq_puts(s, "  around calc_idx:\n");
	for (k = -2; k <= 6; k++)
		show_desc(s, fe, dma, (calc + size + k) % size,
			  k == 0 ? " calc" : k == 1 ? " next" : "");
	seq_puts(s, "  around hw drx:\n");
	for (k = -3; k <= 2; k++)
		show_desc(s, fe, dma, (drx + size + k) % size, k == 0 ? " drx" : "");
}

static int state_show(struct seq_file *s, void *unused)
{
	bool locked = false;
	const char *why;
	struct fe fe;
	void *eth, *tx;
	int i, tries;

	seq_printf(s, "mtk_fe_dump state, jiffies=%lu\n", jiffies);
	if (!find_eth(&fe, &why)) {
		seq_printf(s, "%s\n", why);
		return 0;
	}
	eth = fe.eth;

	/* rtnl keeps the rings from being freed by mtk_stop() under us. */
	for (tries = 0; tries < 40 && !locked; tries++) {
		locked = rtnl_trylock();
		if (!locked)
			msleep(50);
	}
	if (!locked)
		seq_puts(s, "WARNING: rtnl busy for 2 s, reading without it\n");

	/* Anchor to translate raw stack addresses (tools/symbolize.sh). */
	seq_printf(s, "kaslr anchor: kfree=%px\n", &kfree);
	seq_printf(s, "mtk_eth=%px base=%px state=%#lx\n", eth,
		   FLD(void *, eth, ETH_BASE), FLD(unsigned long, eth, ETH_STATE));
	seq_printf(s, "function check: rx_napi.poll kfree+%#lx (expect %#x), pending_work.func kfree+%#lx (expect %#x): %s\n",
		   delta_from_kfree(((struct napi_struct *)((u8 *)eth + ETH_RX_NAPI))->poll),
		   DELTA_NAPI_RX,
		   delta_from_kfree(((struct work_struct *)((u8 *)eth + ETH_PENDING_WORK))->func),
		   DELTA_PENDING_WORK, reset_work_ok(eth) ? "OK, reset available" : "MISMATCH, reset disabled");
	seq_printf(s, "rx_events=%u rx_packets=%u rx_bytes=%u | tx_events=%u tx_packets=%u tx_bytes=%u\n",
		   FLD(u32, eth, ETH_RX_EVENTS), FLD(u32, eth, ETH_RX_PACKETS),
		   FLD(u32, eth, ETH_RX_BYTES), FLD(u32, eth, ETH_TX_EVENTS),
		   FLD(u32, eth, ETH_TX_PACKETS), FLD(u32, eth, ETH_TX_BYTES));
	seq_printf(s, "reset monitor: wdidx=%u hang counts wdma=%u qdma=%u adma=%u\n",
		   FLD(u32, eth, ETH_RESET_WDIDX), FLD(u8, eth, ETH_RESET_WDMA_HANG),
		   FLD(u8, eth, ETH_RESET_QDMA_HANG),
		   FLD(u8, eth, ETH_RESET_ADMA_HANG));
	for (i = 0; i < 3; i++) {
		struct net_device *n = FLD(struct net_device *, eth, ETH_NETDEV + i * 8);

		if (n)
			seq_printf(s, "netdev[%d]=%s flags=%#x operstate=%u\n", i,
				   n->name, n->flags, READ_ONCE(n->operstate));
	}
	for (i = 0; i < 3; i++)
		show_irq(s, i, FLD(int, eth, ETH_IRQ + i * 4));

	show_napi(s, "rx_napi", (struct napi_struct *)((u8 *)eth + ETH_RX_NAPI));
	show_napi(s, "tx_napi", (struct napi_struct *)((u8 *)eth + ETH_TX_NAPI));

	tx = (u8 *)eth + ETH_TX_RING;
	seq_printf(s, "tx_ring: phys=%pad dma_size=%d free_count=%d thresh=%u last_free_ptr=%#x cpu_idx=%d\n",
		   (dma_addr_t *)((u8 *)tx + TXR_PHYS), FLD(int, tx, TXR_DMA_SIZE),
		   atomic_read((atomic_t *)((u8 *)tx + TXR_FREE_COUNT)),
		   FLD(u16, tx, TXR_THRESH), FLD(u32, tx, TXR_LAST_FREE_PTR),
		   FLD(int, tx, TXR_CPU_IDX));

	for (i = 0; i < 4; i++)
		show_rx_ring(s, &fe, i);
	seq_printf(s, "rx_ring_qdma: dma=%px dma_size=%u calc_idx=%u\n",
		   FLD(void *, eth, ETH_RX_RING_QDMA + RXR_DMA),
		   FLD(u16, eth, ETH_RX_RING_QDMA + RXR_DMA_SIZE),
		   FLD(u16, eth, ETH_RX_RING_QDMA + RXR_CALC_IDX));

	if (locked)
		rtnl_unlock();
	put_fe(&fe);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(state);

/* The last stall, kept until the next one. */
static struct {
	bool armed;
	bool now;		/* stalled at the last sample */
	unsigned int count, same;
	unsigned long at;	/* jiffies of the snapshot */
	struct stall_sample last, seen;
	const char *why;	/* no snapshot: the layout check that failed */
	struct ppe_snap ppe[2];
} stall;
static DEFINE_MUTEX(stall_lock);

static void stall_sample(const struct fe *fe, struct stall_sample *v)
{
	v->oq = rd(rm(fe, RM_PSE_OQ_STA)) & PSE_PORT0_MASK;
	v->fsm = rd(FE_CDM1_FSM) >> 16;
	v->hdr[0] = rd(FE_CDM1_HDR);
	v->hdr[1] = rd(FE_CDM1_HDR + 4);
	v->crx = rd(rm(fe, RM_PDMA_PCRX_PTR));
	v->drx = rd(rm(fe, RM_PDMA_PCRX_PTR) + 4);
	v->dma_on = rd(rm(fe, RM_PDMA_GLO_CFG)) & RX_DMA_EN;
}

/* The frame may have gone through either PPE: look in both. */
static void stall_snapshot(const struct fe *fe, u32 hash)
{
	const void *soc = FLD(const void *, fe->eth, ETH_SOC);
	u32 base, entries;
	void *ppe, *table;
	int i;

	memset(stall.ppe, 0, sizeof(stall.ppe));
	stall.why = "layout check failed: PPE entry size";
	if (FLD(u16, soc, SOC_FOE_ENTRY_SIZE) != FOE_WORDS * 4)
		return;
	stall.why = NULL;
	for (i = 0; i < ARRAY_SIZE(stall.ppe); i++) {
		base = rm(fe, RM_PPE_BASE) + i * PPE_STRIDE;
		ppe = FLD(void *, fe->eth, ETH_PPE + i * 8);
		if (!ppe || !virt_addr_valid(ppe) ||
		    FLD(void *, ppe, PPE_ETH) != fe->eth ||
		    FLD(void __iomem *, ppe, PPE_BASE) !=
		    FLD(void __iomem *, fe->eth, ETH_BASE) + base ||
		    lower_32_bits(FLD(dma_addr_t, ppe, PPE_FOE_PHYS)) !=
		    rd(base + PPE_TB_BASE))
			continue;
		table = FLD(void *, ppe, PPE_FOE_TABLE);
		if (!table)
			continue;
		entries = 1024 << (rd(base + PPE_TB_CFG) & PPE_TB_CFG_ENTRY_NUM);
		stall.ppe[i].valid = true;
		ppe_snapshot(&stall.ppe[i], base, hash < entries && hash != FOE_NONE ?
			     (const u32 *)table + hash * FOE_WORDS : NULL, hash);
	}
}

static void stall_work_fn(struct work_struct *work);
static DECLARE_DELAYED_WORK(stall_work, stall_work_fn);

static void stall_work_fn(struct work_struct *work)
{
	struct stall_sample v = {};
	const char *why;
	struct fe fe;

	mutex_lock(&stall_lock);
	if (!stall.armed)
		goto unlock;
	if (find_eth(&fe, &why)) {
		if (!test_bit(MTK_RESETTING_BIT,
			      (unsigned long *)((u8 *)fe.eth + ETH_STATE)))
			stall_sample(&fe, &v);
		if (stall_same(&stall.last, &v))
			stall.same++;
		else
			stall.same = 0;
		stall.last = v;
		stall.now = stall.same >= STALL_SAMPLES;
		if (stall.same == STALL_SAMPLES) {
			stall_snapshot(&fe, v.hdr[0] & 0x3fff);
			stall.seen = v;
			stall.at = jiffies;
			stall.count++;
			pr_warn("mtk_fe_dump: RX stalled, PPE entry saved\n");
		}
		put_fe(&fe);
	}
	schedule_delayed_work(&stall_work, STALL_PERIOD);
unlock:
	mutex_unlock(&stall_lock);
}

static void show_entry(struct seq_file *s, const char *name, const u32 *e)
{
	static const char * const states[] = { "INVALID", "UNBIND", "BIND", "FIN" };
	u32 ib2 = e[foe_ib2(e[0])];

	seq_printf(s, "  %-7s ib1=%08x (%s, type %u) ib2=%08x (port %u, multicast %u) dest MAC multicast=%u\n",
		   name, e[0], states[(e[0] >> 28) & 3], foe_type(e[0]), ib2,
		   (ib2 >> 9) & 0xf, (ib2 >> 13) & 1, (e[foe_dmac(e[0])] >> 24) & 1);
}

/* Which words differ, not what they hold: some are IP and MAC addresses. */
static void show_diff(struct seq_file *s, const char *what, const u32 *a, const u32 *b)
{
	int i, n = 0;

	seq_printf(s, "  %s:", what);
	for (i = 0; i < FOE_WORDS; i++)
		if (a[i] != b[i]) {
			seq_printf(s, " word %d (%u bits)", i, hweight32(a[i] ^ b[i]));
			n++;
		}
	seq_puts(s, n ? "\n" : " identical\n");
}

static int stall_show(struct seq_file *s, void *unused)
{
	static const char * const lines[] = { "INVALID", "VALID", "DIRTY", "LOCK" };
	const struct ppe_snap *p;
	u32 a, b;
	int i;

	mutex_lock(&stall_lock);
	seq_printf(s, "mtk_fe_dump stall, jiffies=%lu\n", jiffies);
	seq_printf(s, "armed=%d stalled=%d count=%u\n", stall.armed, stall.now, stall.count);
	if (!stall.count)
		goto out;
	a = stall.seen.hdr[0];
	b = stall.seen.hdr[1];
	seq_printf(s, "last stall: saved at jiffies=%lu, %u ms ago\n", stall.at,
		   jiffies_to_msecs(jiffies - stall.at));
	seq_printf(s, "cdm1: oq=%u fsm=%#x crx=%u drx=%u frame=%08x %08x: entry=%#x reason=%#x sport=%u fport=%u\n",
		   stall.seen.oq, stall.seen.fsm, stall.seen.crx, stall.seen.drx,
		   a, b, a & 0x3fff, (a >> 14) & 0x1f, (a >> 19) & 0xf, (b >> 7) & 0xf);
	if (stall.why)
		seq_printf(s, "%s\n", stall.why);
	for (i = 0; i < ARRAY_SIZE(stall.ppe); i++) {
		p = &stall.ppe[i];
		if (!p->valid) {
			seq_printf(s, "ppe%d: table not found\n", i);
			continue;
		}
		seq_printf(s, "ppe%d: cache_ctl=%08x cache_dbg=%08x line 0: ",
			   i, p->ctl, p->dbg);
		if (p->line0_read)
			seq_printf(s, "%s entry=%#x", lines[(p->line0 >> 16) & 3],
				   p->line0 & 0xffff);
		else
			seq_puts(s, "not read");
		seq_puts(s, p->timeout ? " TIMEOUT\n" : "\n");
		if (!p->in_range) {
			seq_puts(s, "  the frame has no entry in this table\n");
			continue;
		}
		show_entry(s, "memory", p->ram);
		show_diff(s, "memory, before and after the cache was read", p->ram, p->ram2);
		if (!p->searched) {
			seq_puts(s, "  cache not searched: the command timed out\n");
			continue;
		}
		if (!p->hit) {
			seq_puts(s, "  not in the cache\n");
			continue;
		}
		if (!p->read) {
			seq_printf(s, "  in cache line %u, content not read: the command timed out\n",
				   p->line);
			continue;
		}
		seq_printf(s, "  cache line %u: %s%s\n", p->line, lines[(p->tag >> 16) & 3],
			   p->moved ? ", CHANGED while it was read" : "");
		show_entry(s, "cache", p->cache);
		show_diff(s, "cache against memory", p->cache, p->ram);
	}
out:
	mutex_unlock(&stall_lock);
	return 0;
}

static int stall_open(struct inode *inode, struct file *file)
{
	return single_open(file, stall_show, inode->i_private);
}

static ssize_t stall_write(struct file *file, const char __user *buf,
			   size_t count, loff_t *ppos)
{
	char c;

	if (count < 1 || get_user(c, buf))
		return -EFAULT;
	if (c != '0' && c != '1')
		return -EINVAL;
	mutex_lock(&stall_lock);
	stall.armed = c == '1';
	stall.now = false;
	stall.same = 0;
	if (stall.armed)
		schedule_delayed_work(&stall_work, STALL_PERIOD);
	mutex_unlock(&stall_lock);
	return count;
}

static const struct file_operations stall_fops = {
	.owner	 = THIS_MODULE,
	.open	 = stall_open,
	.read	 = seq_read,
	.write	 = stall_write,
	.llseek	 = seq_lseek,
	.release = single_release,
};

static ssize_t reset_write(struct file *file, const char __user *buf,
			   size_t count, loff_t *ppos)
{
	const char *why;
	struct fe fe;
	char c;

	if (count < 1 || get_user(c, buf))
		return -EFAULT;
	if (c != '1')
		return -EINVAL;
	if (!find_eth(&fe, &why)) {
		pr_err("mtk_fe_dump: reset refused: %s\n", why);
		return -ENODEV;
	}
	if (!reset_work_ok(fe.eth)) {
		pr_err("mtk_fe_dump: reset refused: function check mismatch\n");
		put_fe(&fe);
		return -ENODEV;
	}
	if (test_bit(MTK_RESETTING_BIT, (unsigned long *)((u8 *)fe.eth + ETH_STATE))) {
		pr_warn("mtk_fe_dump: reset already in progress\n");
		put_fe(&fe);
		return -EBUSY;
	}
	pr_warn("mtk_fe_dump: queueing the driver FE reset (mtk_pending_work) on request\n");
	schedule_work((struct work_struct *)((u8 *)fe.eth + ETH_PENDING_WORK));
	put_fe(&fe);
	return count;
}

static const struct file_operations reset_fops = {
	.owner	= THIS_MODULE,
	.write	= reset_write,
	.llseek	= noop_llseek,
};

static int __init mtk_fe_dump_init(void)
{
	struct resource *res;

	/* tx_napi and rx_napi are adjacent in struct mtk_eth. */
	BUILD_BUG_ON(sizeof(struct napi_struct) != ETH_RX_NAPI - ETH_TX_NAPI);

	fe_dev = bus_find_device_by_name(&platform_bus_type, NULL, FE_DEV_NAME);
	if (!fe_dev)
		return -ENODEV;
	/* The fixed registers above are those of MT7981/MT7986 only. */
	if (!of_device_is_compatible(fe_dev->of_node, "mediatek,mt7986-eth") &&
	    !of_device_is_compatible(fe_dev->of_node, "mediatek,mt7981-eth")) {
		pr_err("mtk_fe_dump: " FE_DEV_NAME " is not an MT7981/MT7986 frame engine\n");
		put_device(fe_dev);
		return -ENODEV;
	}
	res = platform_get_resource(to_platform_device(fe_dev), IORESOURCE_MEM, 0);
	if (!res || resource_size(res) < FE_MAP_SIZE) {
		put_device(fe_dev);
		return -ENODEV;
	}
	fe_base = ioremap(res->start, FE_MAP_SIZE);
	if (!fe_base) {
		put_device(fe_dev);
		return -ENOMEM;
	}
	dbg_dir = debugfs_create_dir("mtk_fe_dump", NULL);
	debugfs_create_file("regs", 0400, dbg_dir, NULL, &regs_fops);
	debugfs_create_file("state", 0400, dbg_dir, NULL, &state_fops);
	debugfs_create_file("reset", 0200, dbg_dir, NULL, &reset_fops);
	debugfs_create_file("stall", 0600, dbg_dir, NULL, &stall_fops);
	return 0;
}

static void __exit mtk_fe_dump_exit(void)
{
	debugfs_remove(dbg_dir);
	/* No more writers: the work can't be armed again. */
	mutex_lock(&stall_lock);
	stall.armed = false;
	mutex_unlock(&stall_lock);
	cancel_delayed_work_sync(&stall_work);
	iounmap(fe_base);
	put_device(fe_dev);
}

module_init(mtk_fe_dump_init);
module_exit(mtk_fe_dump_exit);
MODULE_DESCRIPTION("MT7981/MT7986 frame engine snapshot and reset trigger (RX hang debugging)");
MODULE_LICENSE("GPL");
