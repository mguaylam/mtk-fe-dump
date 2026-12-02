// SPDX-License-Identifier: GPL-2.0
/*
 * mtk_fe_dump - read-only snapshot of the MT7986 frame engine, to diagnose
 * the silent RX hang of openwrt/openwrt#26976.
 *
 *   /sys/kernel/debug/mtk_fe_dump/regs
 *       The register ranges that MediaTek's own SDK dumps when it detects a
 *       DMA hang (mtk_dump_netsys_info(): FE, PDMA, QDMA, WDMA, PPE, GMAC),
 *       in the same format, preceded by a decoded summary of the RX path.
 *
 *   /sys/kernel/debug/mtk_fe_dump/state
 *       Software state of the built-in mtk_eth_soc driver: RX rings, NAPI
 *       contexts and threads, IRQ lines, and the RX descriptors around the
 *       CPU and DMA indexes. Only printed when every layout check passes.
 *
 *   /sys/kernel/debug/mtk_fe_dump/reset  (write "1")
 *       Queues the driver's own FE reset work (mtk_pending_work), exactly
 *       what its DMA hang monitor does when it detects a hang. Meant to be
 *       used only once a hang has been captured, to learn whether the reset
 *       path recovers this state without a reboot.
 *
 * Apart from that explicit reset request, nothing is ever written, neither
 * to the hardware nor to the driver, and the module does nothing until one
 * of the files is accessed.
 *
 * The driver's struct layouts are those of OpenWrt 25.12.5 (r33051, Linux
 * 6.12.94, mediatek/filogic), taken from the DWARF of the official
 * kernel-debug vmlinux with "gdb -batch -ex 'ptype /o struct mtk_eth'".
 * They are checked at run time against pointers that must match, so a
 * different kernel makes the "state" file refuse rather than read garbage.
 */
#include <linux/module.h>
#include <linux/debugfs.h>
#include <linux/seq_file.h>
#include <linux/io.h>
#include <linux/irq.h>
#include <linux/netdevice.h>
#include <linux/platform_device.h>
#include <linux/rtnetlink.h>
#include <linux/sched.h>
#include <linux/delay.h>
#include <linux/mm.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

#define FE_DEV_NAME	"15100000.ethernet"
#define FE_MAP_SIZE	0x10400		/* up to the GMAC block, 0x10000-0x102ff */

/* struct mtk_eth (sizeof 0xc00) */
#define ETH_DEV			0x000
#define ETH_BASE		0x010
#define ETH_DUMMY_DEV		0x030
#define ETH_NETDEV		0x038	/* struct net_device *[3] */
#define ETH_MAC			0x050	/* struct mtk_mac *[3] */
#define ETH_IRQ			0x068	/* int[3] */
#define ETH_TX_RING		0x0b8	/* struct mtk_tx_ring */
#define ETH_RX_RING		0x140	/* struct mtk_rx_ring[4] */
#define ETH_RX_RING_QDMA	0x340	/* struct mtk_rx_ring */
#define ETH_TX_NAPI		0x3c0	/* struct napi_struct */
#define ETH_RX_NAPI		0x550	/* struct napi_struct */
#define ETH_PENDING_WORK	0x960	/* struct work_struct */
#define ETH_STATE		0x980
#define ETH_RX_EVENTS		0x994
#define ETH_RX_PACKETS		0x998
#define ETH_RX_BYTES		0x99c
#define ETH_TX_EVENTS		0xa18
#define ETH_TX_PACKETS		0xa1c
#define ETH_TX_BYTES		0xa20
#define ETH_RESET_WDIDX		0xbe0
#define ETH_RESET_WDMA_HANG	0xbe4	/* u8 x3: wdma, qdma, adma hang counts */

#define MTK_RESETTING_BIT	1	/* enum { MTK_HW_INIT, MTK_RESETTING } */

/*
 * Distance from kfree() to the driver's static functions in the same
 * vmlinux: KASLR moves the whole image, not the distances. Used to check
 * that ETH_PENDING_WORK really is mtk_pending_work before queueing it.
 */
#define DELTA_NAPI_RX		0x494ee4	/* mtk_napi_rx */
#define DELTA_PENDING_WORK	0x777748	/* mtk_pending_work */

/* struct mtk_mac */
#define MAC_ID			0x00
#define MAC_HW			0x60

/* struct mtk_rx_ring (sizeof 0x80) */
#define RXR_SIZE		0x80
#define RXR_DMA			0x00
#define RXR_PHYS		0x10
#define RXR_BUF_SIZE		0x1a
#define RXR_DMA_SIZE		0x1c
#define RXR_CALC_IDX_UPDATE	0x1e
#define RXR_CALC_IDX		0x20
#define RXR_CRX_IDX_REG		0x24

/* struct mtk_tx_ring */
#define TXR_PHYS		0x10
#define TXR_LAST_FREE_PTR	0x28
#define TXR_THRESH		0x2c
#define TXR_FREE_COUNT		0x30
#define TXR_DMA_SIZE		0x34
#define TXR_CPU_IDX		0x48

/* MT7986 register map (mt7986_reg_map in mtk_eth_soc.c) */
#define PDMA_RX_PTR(i)		(0x4100 + (i) * 0x10)
#define PDMA_RX_CNT(i)		(0x4104 + (i) * 0x10)
#define PDMA_RX_CRX(i)		(0x4108 + (i) * 0x10)
#define PDMA_RX_DRX(i)		(0x410c + (i) * 0x10)
#define PDMA_GLO_CFG		0x4204
#define PDMA_DELAY_IRQ		0x420c
#define PDMA_IRQ_STATUS		0x4220
#define PDMA_IRQ_MASK		0x4228
#define PDMA_ADMA_RX_DBG0	0x4238
#define PDMA_ADMA_RX_DBG1	0x423c
#define PDMA_INT_GRP		0x4250
#define QDMA_GLO_CFG		0x4604
#define QDMA_IRQ_STATUS		0x4618
#define QDMA_IRQ_MASK		0x461c
#define QDMA_FSM		0x4634
#define QDMA_CTX		0x4700
#define QDMA_DTX		0x4704
#define QDMA_FWD_CNT		0x4708
#define QDMA_FQ_CNT		0x4728
#define FE_INT_STATUS		0x0008
#define FE_INT_ENABLE		0x000c
#define FE_INT_STATUS2		0x0028
#define FE_PSE_FREE		0x0240
#define FE_CDM1_FSM		0x0220
#define FE_CDM2_FSM		0x0224
#define FE_GDM1_FSM		0x0228
#define FE_GDM2_FSM		0x022c
#define PSE_IQ_STA		0x0180
#define PSE_OQ_STA		0x01a0
#define GDM1_FWD_CFG		0x0500
#define GDM2_FWD_CFG		0x1500
#define MAC_MCR(x)		(0x10100 + (x) * 0x100)
#define MAC_MSR(x)		(0x10108 + (x) * 0x100)
#define MAC_FSM(x)		(0x1010c + (x) * 0x100)

#define RX_DESC_SIZE		16	/* struct mtk_rx_dma: rxd1..rxd4 */
#define RX_DMA_DONE		BIT(31)
#define RX_DONE_INT		BIT(30)	/* MTK_RX_DONE_DLY, rx.irq_done_mask */

#define FLD(type, p, off)	(*(type *)((u8 *)(p) + (off)))

static struct device *fe_dev;
static void __iomem *fe_base;
static struct dentry *dbg_dir;

static u32 rd(u32 off)
{
	return readl(fe_base + off);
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

static int regs_show(struct seq_file *s, void *unused)
{
	int i;

	seq_printf(s, "mtk_fe_dump regs, jiffies=%lu\n", jiffies);

	seq_puts(s, "\n== RX path summary ==\n");
	for (i = 0; i < 4; i++)
		seq_printf(s, "PDMA RX%d  base=%08x max=%u crx=%u drx=%u\n", i,
			   rd(PDMA_RX_PTR(i)), rd(PDMA_RX_CNT(i)),
			   rd(PDMA_RX_CRX(i)), rd(PDMA_RX_DRX(i)));
	seq_printf(s, "PDMA glo_cfg=%08x delay_irq=%08x int_grp=%08x\n",
		   rd(PDMA_GLO_CFG), rd(PDMA_DELAY_IRQ), rd(PDMA_INT_GRP));
	seq_printf(s, "PDMA irq_status=%08x irq_mask=%08x (rx_done bit30: status=%d mask=%d)\n",
		   rd(PDMA_IRQ_STATUS), rd(PDMA_IRQ_MASK),
		   !!(rd(PDMA_IRQ_STATUS) & RX_DONE_INT),
		   !!(rd(PDMA_IRQ_MASK) & RX_DONE_INT));
	seq_printf(s, "ADMA rx_dbg0=%08x rx_dbg1=%08x\n",
		   rd(PDMA_ADMA_RX_DBG0), rd(PDMA_ADMA_RX_DBG1));
	seq_printf(s, "QDMA glo_cfg=%08x irq_status=%08x irq_mask=%08x fsm=%08x ctx=%u dtx=%u fq_cnt=%08x\n",
		   rd(QDMA_GLO_CFG), rd(QDMA_IRQ_STATUS), rd(QDMA_IRQ_MASK),
		   rd(QDMA_FSM), rd(QDMA_CTX), rd(QDMA_DTX), rd(QDMA_FQ_CNT));
	seq_printf(s, "FE int_status=%08x int_enable=%08x int_status2=%08x pse_free=%08x\n",
		   rd(FE_INT_STATUS), rd(FE_INT_ENABLE), rd(FE_INT_STATUS2),
		   rd(FE_PSE_FREE));
	seq_printf(s, "FE cdm1_fsm=%08x cdm2_fsm=%08x gdm1_fsm=%08x gdm2_fsm=%08x\n",
		   rd(FE_CDM1_FSM), rd(FE_CDM2_FSM), rd(FE_GDM1_FSM),
		   rd(FE_GDM2_FSM));
	for (i = 0; i < 8; i++)
		seq_printf(s, "PSE iq_sta%d=%08x oq_sta%d=%08x\n", i + 1,
			   rd(PSE_IQ_STA + i * 4), i + 1, rd(PSE_OQ_STA + i * 4));
	seq_printf(s, "GDM1 fwd_cfg=%08x GDM2 fwd_cfg=%08x\n",
		   rd(GDM1_FWD_CFG), rd(GDM2_FWD_CFG));
	for (i = 0; i < 2; i++)
		seq_printf(s, "GMAC%d mcr=%08x msr=%08x fsm=%08x\n", i,
			   rd(MAC_MCR(i)), rd(MAC_MSR(i)), rd(MAC_FSM(i)));

	dump_range(s, "FE", 0x0, 0x500);
	dump_range(s, "GDM1", 0x500, 0x10);
	dump_range(s, "GDM2", 0x1500, 0x10);
	dump_range(s, "ADMA", 0x4000, 0x300);
	dump_range(s, "QDMA", 0x4400, 0x400);
	dump_range(s, "WDMA", 0x4800, 0x600);
	dump_range(s, "PPE", 0x2200, 0x200);
	dump_range(s, "GMAC", 0x10000, 0x300);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(regs);

/*
 * Find struct mtk_eth through eth0 and check that the layout above is the
 * one of the running kernel. Returns NULL with *why set otherwise. On
 * success, *ndp holds a reference to eth0 that the caller must drop.
 */
static void *find_eth(struct net_device **ndp, const char **why)
{
	struct napi_struct *rx_napi;
	struct net_device *nd;
	void *mac, *eth;
	int id;

	nd = dev_get_by_name(&init_net, "eth0");
	if (!nd) {
		*why = "eth0 not found";
		return NULL;
	}
	*why = "eth0 is not a " FE_DEV_NAME " port";
	if (nd->dev.parent != fe_dev)
		goto bad;
	mac = netdev_priv(nd);
	id = FLD(int, mac, MAC_ID);
	eth = FLD(void *, mac, MAC_HW);
	*why = "layout check failed: mac id / hw pointer";
	if (id < 0 || id > 2 || !virt_addr_valid(eth))
		goto bad;
	*why = "layout check failed: mtk_eth dev/netdev/mac mismatch";
	if (FLD(struct device *, eth, ETH_DEV) != fe_dev ||
	    FLD(struct net_device *, eth, ETH_NETDEV + id * 8) != nd ||
	    FLD(void *, eth, ETH_MAC + id * 8) != mac)
		goto bad;
	rx_napi = (struct napi_struct *)((u8 *)eth + ETH_RX_NAPI);
	*why = "layout check failed: rx_napi/rx_ring mismatch";
	if (rx_napi->dev != FLD(struct net_device *, eth, ETH_DUMMY_DEV) ||
	    FLD(u32, eth, ETH_RX_RING + RXR_CRX_IDX_REG) != PDMA_RX_CRX(0))
		goto bad;
	*why = NULL;
	*ndp = nd;
	return eth;
bad:
	dev_put(nd);
	return NULL;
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

static void show_desc(struct seq_file *s, void *dma, u32 idx, const char *tag)
{
	u32 *d = (u32 *)((u8 *)dma + idx * RX_DESC_SIZE);

	seq_printf(s, "  [%4u]%-9s rxd1=%08x rxd2=%08x rxd3=%08x rxd4=%08x%s\n",
		   idx, tag, READ_ONCE(d[0]), READ_ONCE(d[1]), READ_ONCE(d[2]),
		   READ_ONCE(d[3]), READ_ONCE(d[1]) & RX_DMA_DONE ? " DONE" : "");
}

static void show_rx_ring(struct seq_file *s, void *eth, int i)
{
	void *r = (u8 *)eth + ETH_RX_RING + i * RXR_SIZE;
	void *dma = FLD(void *, r, RXR_DMA);
	u32 size = FLD(u16, r, RXR_DMA_SIZE);
	u32 calc = FLD(u16, r, RXR_CALC_IDX);
	u32 crx = rd(PDMA_RX_CRX(i)), drx = rd(PDMA_RX_DRX(i));
	u32 j, done = 0, pending = 0, first_done = U32_MAX;
	int k;

	if (!dma || !size)
		return;
	seq_printf(s, "rx_ring[%d]: phys=%pad dma_size=%u buf_size=%u calc_idx=%u calc_idx_update=%d crx_idx_reg=%#x | hw crx=%u drx=%u base=%08x\n",
		   i, (dma_addr_t *)((u8 *)r + RXR_PHYS), size,
		   FLD(u16, r, RXR_BUF_SIZE), calc,
		   FLD(bool, r, RXR_CALC_IDX_UPDATE),
		   FLD(u32, r, RXR_CRX_IDX_REG), crx, drx, rd(PDMA_RX_PTR(i)));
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
		u32 *d = (u32 *)((u8 *)dma + j * RX_DESC_SIZE);

		if (READ_ONCE(d[1]) & RX_DMA_DONE) {
			done++;
			if (first_done == U32_MAX)
				first_done = j;
		}
	}
	for (j = 1; j < size; j++) {
		u32 *d = (u32 *)((u8 *)dma + ((calc + j) % size) * RX_DESC_SIZE);

		if (!(READ_ONCE(d[1]) & RX_DMA_DONE))
			break;
		pending++;
	}
	seq_printf(s, "  done=%u/%u pending_after_calc=%u first_done_idx=%d\n",
		   done, size, pending, first_done == U32_MAX ? -1 : (int)first_done);

	seq_puts(s, "  around calc_idx:\n");
	for (k = -2; k <= 6; k++)
		show_desc(s, dma, (calc + size + k) % size,
			  k == 0 ? " calc" : k == 1 ? " next" : "");
	seq_puts(s, "  around hw drx:\n");
	for (k = -3; k <= 2; k++)
		show_desc(s, dma, (drx + size + k) % size, k == 0 ? " drx" : "");
}

static int state_show(struct seq_file *s, void *unused)
{
	struct net_device *nd;
	void *eth, *tx;
	bool locked = false;
	int i, tries;

	const char *why;

	seq_printf(s, "mtk_fe_dump state, jiffies=%lu\n", jiffies);
	eth = find_eth(&nd, &why);
	if (!eth) {
		seq_printf(s, "%s\n", why);
		return 0;
	}

	/* rtnl keeps the rings from being freed by mtk_stop() under us. */
	for (tries = 0; tries < 40 && !locked; tries++) {
		locked = rtnl_trylock();
		if (!locked)
			msleep(50);
	}
	if (!locked)
		seq_puts(s, "WARNING: rtnl busy for 2 s, reading without it\n");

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
		   FLD(u8, eth, ETH_RESET_WDMA_HANG + 1),
		   FLD(u8, eth, ETH_RESET_WDMA_HANG + 2));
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
		show_rx_ring(s, eth, i);
	seq_printf(s, "rx_ring_qdma: dma=%px dma_size=%u calc_idx=%u\n",
		   FLD(void *, eth, ETH_RX_RING_QDMA + RXR_DMA),
		   FLD(u16, eth, ETH_RX_RING_QDMA + RXR_DMA_SIZE),
		   FLD(u16, eth, ETH_RX_RING_QDMA + RXR_CALC_IDX));

	if (locked)
		rtnl_unlock();
	dev_put(nd);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(state);

static ssize_t reset_write(struct file *file, const char __user *buf,
			   size_t count, loff_t *ppos)
{
	struct net_device *nd;
	const char *why;
	char c;
	void *eth;

	if (count < 1 || get_user(c, buf))
		return -EFAULT;
	if (c != '1')
		return -EINVAL;
	eth = find_eth(&nd, &why);
	if (!eth) {
		pr_err("mtk_fe_dump: reset refused: %s\n", why);
		return -ENODEV;
	}
	if (!reset_work_ok(eth)) {
		pr_err("mtk_fe_dump: reset refused: function check mismatch\n");
		dev_put(nd);
		return -ENODEV;
	}
	if (test_bit(MTK_RESETTING_BIT, (unsigned long *)((u8 *)eth + ETH_STATE))) {
		pr_warn("mtk_fe_dump: reset already in progress\n");
		dev_put(nd);
		return -EBUSY;
	}
	pr_warn("mtk_fe_dump: queueing the driver FE reset (mtk_pending_work) on request\n");
	schedule_work((struct work_struct *)((u8 *)eth + ETH_PENDING_WORK));
	dev_put(nd);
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

	/* The offsets above assume this napi_struct (0x550 - 0x3c0). */
	BUILD_BUG_ON(sizeof(struct napi_struct) != 0x190);

	fe_dev = bus_find_device_by_name(&platform_bus_type, NULL, FE_DEV_NAME);
	if (!fe_dev)
		return -ENODEV;
	/* Register map and descriptors below are those of MT7981/MT7986 only. */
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
	return 0;
}

static void __exit mtk_fe_dump_exit(void)
{
	debugfs_remove(dbg_dir);
	iounmap(fe_base);
	put_device(fe_dev);
}

module_init(mtk_fe_dump_init);
module_exit(mtk_fe_dump_exit);
MODULE_DESCRIPTION("MT7986 frame engine snapshot and reset trigger (RX hang debugging)");
MODULE_LICENSE("GPL");
