/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Stall detection and PPE entry snapshot, kept apart from the module so that
 * tests/test-stall.c can run it against a simulated chip. The includer
 * provides rd(), wr(), udelay() and READ_ONCE().
 *
 * Register layout: mtk_ppe_regs.h in Linux. Cache read commands:
 * hnat_dump_cache_entry() and what it calls in MediaTek's mtk_hnat driver
 * (github.com/mediatek/mtk-openwrt-feeds).
 */

/* Offsets from a PPE's base (reg_map->ppe_base + index * 0x400). */
#define PPE_STRIDE		0x400
#define PPE_TB_CFG		0x21c
#define PPE_TB_CFG_ENTRY_NUM	0x7		/* 1024 << n entries */
#define PPE_TB_CFG_SCAN_MODE	(0x3 << 16)
#define PPE_TB_BASE		0x220
#define PPE_CACHE_CTL		0x320
#define PPE_CACHE_CTL_EN	BIT(0)
#define PPE_CACHE_CTL_REQ	BIT(8)
#define PPE_CACHE_CTL_CLEAR	BIT(9)
#define PPE_CACHE_CTL_CMD	(0x3 << 12)
#define PPE_CACHE_CMD_SEARCH	(0x0 << 12)
#define PPE_CACHE_CMD_READ	(0x2 << 12)
#define PPE_CACHE_CTL_DATA_SEL	(0x3 << 18)
#define PPE_CACHE_TAG_SRH	0x324
#define PPE_CACHE_TAG_SRH_HIT	BIT(31)
#define PPE_CACHE_RW		0x328		/* offset 23:16, line 15:0 */
#define PPE_CACHE_RW_TAG	0x1f		/* offset of the tag/state word */
#define PPE_CACHE_RDATA		0x330
#define PPE_CACHE_DBG		0x390

#define FOE_WORDS		24		/* 96-byte NETSYS v2 entries */
#define FOE_NONE		0x3fff

/* What is compared between two samples to tell a stopped CDM1. */
struct stall_sample {
	u32 oq;			/* pages queued for the CPU */
	u32 fsm;		/* CDM1 state machine, bits 31:16 */
	u32 hdr[2];		/* header of the frame CDM1 is handling */
	u32 crx, drx;
	bool dma_on;
};

struct ppe_snap {
	bool valid;		/* the driver's table was found and checked */
	bool in_range;		/* the entry exists in this table */
	bool timeout;		/* a cache command didn't complete */
	bool searched;		/* the search completed: "hit" means something */
	bool hit;		/* the cache holds the entry */
	bool read;		/* "tag" and "cache" were read */
	bool line0_read;	/* "line0" was read */
	bool moved;		/* the line changed while it was being read */
	u32 ctl, dbg;
	u32 line, tag;		/* tag word: state 17:16, entry 15:0 */
	u32 line0;		/* tag word of line 0, reserved by MediaTek */
	u32 ram[FOE_WORDS], ram2[FOE_WORDS], cache[FOE_WORDS];
};

/*
 * Frames are queued for the CPU and the ring has room, yet neither the ring
 * index nor the frame at the head moved. A full ring (crx == drx) is the
 * driver being late, not a stall.
 */
static bool stall_same(const struct stall_sample *a, const struct stall_sample *b)
{
	return b->dma_on && b->oq && b->fsm && b->crx != b->drx &&
	       a->drx == b->drx && a->hdr[0] == b->hdr[0] &&
	       a->hdr[1] == b->hdr[1];
}

/*
 * One cache command. CLEAR is always written as 0: if the driver is clearing
 * the cache right now, writing back a CLEAR that was read as 1 would leave it
 * set for good.
 */
static bool ppe_cache_cmd(u32 base, u32 ctl, u32 cmd)
{
	int i;

	ctl &= ~(PPE_CACHE_CTL_REQ | PPE_CACHE_CTL_CLEAR | PPE_CACHE_CTL_CMD |
		 PPE_CACHE_CTL_DATA_SEL);
	wr(base + PPE_CACHE_CTL, ctl | cmd);
	wr(base + PPE_CACHE_CTL, ctl | cmd | PPE_CACHE_CTL_REQ);
	for (i = 0; i < 1000; i++) {
		if (!(rd(base + PPE_CACHE_CTL) & PPE_CACHE_CTL_REQ))
			return true;
		udelay(1);
	}
	return false;
}

static bool ppe_cache_word(u32 base, u32 ctl, u32 line, u32 off, u32 *val)
{
	wr(base + PPE_CACHE_RW, off << 16 | line);
	if (!ppe_cache_cmd(base, ctl, PPE_CACHE_CMD_READ))
		return false;
	*val = rd(base + PPE_CACHE_RDATA);
	return true;
}

/*
 * Copy entry @hash from memory (@entry, NULL if out of range) and the cache.
 * As in MediaTek's driver, the table scan and the cache are off meanwhile:
 * with the cache on, searches completed but reads timed out, in both hangs
 * captured that way (MT7986).
 */
static void ppe_snapshot(struct ppe_snap *p, u32 base, const u32 *entry, u32 hash)
{
	u32 tb_cfg = rd(base + PPE_TB_CFG);
	u32 ctl, srh, tag2;
	int i;

	p->ctl = rd(base + PPE_CACHE_CTL);
	p->dbg = rd(base + PPE_CACHE_DBG);
	p->in_range = entry;
	/* Memory first: the hardware ages an idle entry within seconds. */
	for (i = 0; entry && i < FOE_WORDS; i++)
		p->ram[i] = READ_ONCE(entry[i]);

	wr(base + PPE_TB_CFG, tb_cfg & ~PPE_TB_CFG_SCAN_MODE);
	ctl = p->ctl & ~(PPE_CACHE_CTL_EN | PPE_CACHE_CTL_REQ | PPE_CACHE_CTL_CLEAR);
	wr(base + PPE_CACHE_CTL, ctl);

	if (entry) {
		wr(base + PPE_CACHE_TAG_SRH, hash);
		if (!ppe_cache_cmd(base, ctl, PPE_CACHE_CMD_SEARCH))
			goto timeout;
		srh = rd(base + PPE_CACHE_TAG_SRH);
		p->searched = true;
		p->hit = srh & PPE_CACHE_TAG_SRH_HIT;
		p->line = (srh >> 16) & 0x7f;
	}
	if (p->hit) {
		if (!ppe_cache_word(base, ctl, p->line, PPE_CACHE_RW_TAG, &p->tag))
			goto timeout;
		for (i = 0; i < FOE_WORDS; i++)
			if (!ppe_cache_word(base, ctl, p->line, i, &p->cache[i]))
				goto timeout;
		if (!ppe_cache_word(base, ctl, p->line, PPE_CACHE_RW_TAG, &tag2))
			goto timeout;
		p->moved = tag2 != p->tag || (p->tag & 0xffff) != hash;
		p->read = true;
	}
	/*
	 * Last, so that RDATA, which "regs" dumps, is left holding a tag and
	 * not a piece of the entry's addresses.
	 */
	if (!ppe_cache_word(base, ctl, 0, PPE_CACHE_RW_TAG, &p->line0))
		goto timeout;
	p->line0_read = true;
	goto out;
timeout:
	p->timeout = true;
out:
	wr(base + PPE_CACHE_CTL, p->ctl & ~(PPE_CACHE_CTL_REQ | PPE_CACHE_CTL_CLEAR));
	wr(base + PPE_TB_CFG, tb_cfg);
	for (i = 0; entry && i < FOE_WORDS; i++)
		p->ram2[i] = READ_ONCE(entry[i]);
}

/* Word index of ib2 and of the destination MAC's first bytes, by packet type. */
static u32 foe_type(u32 ib1)
{
	return (ib1 >> 23) & 0x1f;
}

static int foe_ib2(u32 ib1)
{
	u32 type = foe_type(ib1);

	return type <= 1 ? 4 : type == 2 ? 5 : 14;	/* IPv4, bridge, others */
}

static int foe_dmac(u32 ib1)
{
	u32 type = foe_type(ib1);

	return type <= 1 ? 12 : type == 2 ? 7 : 16;
}
