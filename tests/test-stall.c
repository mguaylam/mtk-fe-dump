// SPDX-License-Identifier: GPL-2.0
/*
 * Run stall.h against a simulated PPE: stall criterion, cache commands, and
 * what is left in the registers. Needs no router.
 *   cc -Wall -Wextra -Werror -o /tmp/test-stall tests/test-stall.c && /tmp/test-stall
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint32_t u32;
#define BIT(n)		(1U << (n))
#define READ_ONCE(x)	(*(const volatile __typeof__(x) *)&(x))

#define BASE 0x2000
static u32 regs[0x1000], lines[128][32];
static int clear_seen, stuck_req, stuck_read, udelays;

static void udelay(int us) { udelays += us; }
static u32 rd(u32 off) { return regs[off / 4]; }

static void wr(u32 off, u32 val)
{
	u32 rw = regs[(BASE + 0x328) / 4], tag, i;

	regs[off / 4] = val;
	if (off != BASE + 0x320)
		return;
	if (val & BIT(9))
		clear_seen++;
	if (!(val & BIT(8)) || stuck_req)
		return;
	/* As seen on the MT7986: reads don't complete with the cache on. */
	if (((val >> 12) & 3) == 2 &&
	    (stuck_read || (val & BIT(0)) || (regs[(BASE + 0x21c) / 4] & (3 << 16))))
		return;
	switch ((val >> 12) & 3) {
	case 0:
		tag = regs[(BASE + 0x324) / 4] & 0xffff;
		regs[(BASE + 0x324) / 4] = tag;
		for (i = 0; i < 128; i++)
			if ((lines[i][0x1f] >> 16) && (lines[i][0x1f] & 0xffff) == tag)
				regs[(BASE + 0x324) / 4] = BIT(31) | i << 16 | tag;
		break;
	case 2:
		regs[(BASE + 0x330) / 4] = lines[rw & 0x7f][(rw >> 16) & 0x1f];
		break;
	}
	regs[off / 4] &= ~BIT(8);
}

#include "../stall.h"

static int ko;
#define CHECK(name, cond) do { bool ok_ = (cond); \
	printf("  %s  %s\n", ok_ ? "OK" : "KO", name); ko += !ok_; } while (0)

int main(void)
{
	/* First hang captured on issue #26976, and the same router healthy. */
	struct stall_sample hung = { 0x62, 0x5, { 0x0b0e2020, 0x1750b700 }, 0x347, 0x348, true };
	struct stall_sample ok1 = { 0, 0, { 0x0b0b8fc0, 0x00d09000 }, 0x3d5, 0x3d6, true };
	struct stall_sample v;
	struct ppe_snap p;
	u32 entry[FOE_WORDS], i;

	printf("== stall criterion\n");
	CHECK("captured hang", stall_same(&hung, &hung));
	CHECK("idle and healthy", !stall_same(&ok1, &ok1));
	v = hung; v.drx++;
	CHECK("ring index moved", !stall_same(&hung, &v));
	v = hung; v.hdr[0]++;
	CHECK("another frame", !stall_same(&hung, &v));
	v = hung; v.crx = v.drx;
	CHECK("ring full: the driver is late", !stall_same(&v, &v));
	v = hung; v.dma_on = false;
	CHECK("RX DMA off", !stall_same(&v, &v));

	for (i = 0; i < FOE_WORDS; i++)
		entry[i] = 0x1000 + i;
	entry[0] = 0x20000000;		/* BIND, IPv4 NAPT */
	memcpy(lines[5], entry, sizeof(entry));
	lines[5][0x1f] = 1 << 16 | 0x2020;
	lines[0][0x1f] = 3 << 16 | 0x7fff;
	regs[(BASE + 0x320) / 4] = 0x3;
	regs[(BASE + 0x21c) / 4] = 0x00114fbc | 2 << 16;

	printf("== entry cached, identical\n");
	memset(&p, 0, sizeof(p));
	ppe_snapshot(&p, BASE, entry, 0x2020);
	CHECK("found on line 5", p.hit && p.line == 5 && !p.moved && !p.timeout);
	CHECK("same content", p.read && !memcmp(p.cache, p.ram, sizeof(entry)));
	CHECK("line 0 locked", p.line0_read && p.line0 == (3 << 16 | 0x7fff));
	CHECK("cache back on", rd(BASE + 0x320) == 0x3);
	CHECK("table scan back on", rd(BASE + 0x21c) == (0x00114fbc | 2 << 16));
	CHECK("no address left in RDATA", rd(BASE + 0x330) == p.line0);

	printf("== multicast bit set in the cache only\n");
	lines[5][4] ^= BIT(13);
	memset(&p, 0, sizeof(p));
	ppe_snapshot(&p, BASE, entry, 0x2020);
	CHECK("difference seen, in ib2", (p.cache[foe_ib2(p.cache[0])] ^ p.ram[4]) == BIT(13));

	CHECK("word indexes by type", foe_ib2(0) == 4 && foe_dmac(0) == 12 &&
	      foe_ib2(2 << 23) == 5 && foe_dmac(2 << 23) == 7 &&
	      foe_ib2(5 << 23) == 14 && foe_dmac(5 << 23) == 16);

	printf("== not in the cache / no entry\n");
	memset(&p, 0, sizeof(p));
	ppe_snapshot(&p, BASE, entry, 0x2021);
	CHECK("miss", p.searched && !p.hit && p.in_range && !p.timeout);
	memset(&p, 0, sizeof(p));
	ppe_snapshot(&p, BASE, NULL, FOE_NONE);
	CHECK("out of range", !p.hit && !p.in_range && p.line0);

	printf("== driver clearing the cache at the same time\n");
	regs[(BASE + 0x320) / 4] = 0x3 | BIT(9);
	clear_seen = 0;
	memset(&p, 0, sizeof(p));
	ppe_snapshot(&p, BASE, entry, 0x2020);
	CHECK("CLEAR never written back", !clear_seen && !(rd(BASE + 0x320) & BIT(9)));

	printf("== search works, reads time out\n");
	stuck_read = 1; udelays = 0;
	memset(&p, 0, sizeof(p));
	ppe_snapshot(&p, BASE, entry, 0x2020);
	CHECK("nothing reported as read", p.searched && p.hit && p.timeout &&
	      !p.read && !p.line0_read);
	CHECK("registers restored", rd(BASE + 0x320) == 0x3 &&
	      rd(BASE + 0x21c) == (0x00114fbc | 2 << 16));
	stuck_read = 0;

	printf("== cache not answering\n");
	stuck_req = 1; udelays = 0;
	memset(&p, 0, sizeof(p));
	ppe_snapshot(&p, BASE, entry, 0x2020);
	CHECK("gives up after 1 ms", p.timeout && !p.searched && udelays <= 1000);

	printf("\n%s\n", ko ? "FAILED" : "all passed");
	return ko != 0;
}
