// SPDX-License-Identifier: ISC
/*
 * bskb: packets in the Broadcom 4.19 sk_buff layout (bskb.h). The closed core only ever sees these.
 * Data buffers are separate kmalloc() allocations (ARCH_DMA_MINALIGN aligned on ARM, so streaming
 * DMA never shares a cache line with the header), with a zeroed skb_shared_info stand-in at end.
 */
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/skbuff.h>
#include <linux/netdevice.h>
#include <bskb.h>
#include "wlshim.h"

#define BSKB_HEADROOM	64	/* NET_SKB_PAD on ARM, what __dev_alloc_skb() reserved in 4.19 */

static struct bskb *bskb_alloc_room(unsigned int headroom, unsigned int len, gfp_t gfp)
{
	unsigned int size = ALIGN(headroom + len, SMP_CACHE_BYTES);
	struct bskb *b = kzalloc(sizeof(*b), gfp);
	u8 *buf;

	if (!b)
		return NULL;
	buf = kmalloc(size + BSKB_SHINFO_SIZE, gfp);
	if (!buf) {
		kfree(b);
		return NULL;
	}
	memset(buf + size, 0, BSKB_SHINFO_SIZE);
	b->shim_buf = buf;
	b->head = buf;
	b->data = b->tail = buf + headroom;
	b->end = buf + size;
	b->truesize = size + sizeof(*b);
	b->users = 1;
	return b;
}

static inline gfp_t bskb_gfp(void)
{
	return (in_atomic() || irqs_disabled()) ? GFP_ATOMIC : GFP_KERNEL;
}

struct bskb *bskb_alloc(unsigned int len)
{
	return bskb_alloc_room(BSKB_HEADROOM, len, bskb_gfp());
}

void bskb_free(struct bskb *b)
{
	if (!b)
		return;
	if (b->shim_nskb)
		dev_kfree_skb_any(b->shim_nskb);
	kfree(b->shim_buf);
	kfree(b);
}

unsigned char *bskb_push(struct bskb *b, unsigned int len)
{
	b->data -= len;
	b->len += len;
	if (WARN_ONCE(b->data < b->head, "bskb_push under head (%u)\n", len))
		b->data = b->head;
	return b->data;
}

unsigned char *bskb_pull(struct bskb *b, unsigned int len)
{
	if (len > b->len)
		return NULL;
	b->len -= len;
	return b->data += len;
}

unsigned char *bskb_put(struct bskb *b, unsigned int len)
{
	unsigned char *t = b->tail;

	b->tail += len;
	b->len += len;
	WARN_ONCE(b->tail > b->end, "bskb_put over end (%u)\n", len);
	return t;
}

int bskb___pskb_trim(struct bskb *b, unsigned int len)
{
	bskb___trim(b, len);
	return 0;
}

/* osl_pktdup: a private copy (4.19 used skb_clone + cleared the packet tag) */
struct bskb *bskb_dup(struct bskb *o, bool clear_tag)
{
	struct bskb *b = bskb_alloc_room(bskb_headroom(o), o->len + bskb_tailroom(o), GFP_ATOMIC);

	if (!b)
		return NULL;
	memcpy(b->data, o->data, o->len);
	b->len = o->len;
	b->tail = b->data + o->len;
	b->dev = o->dev;
	b->mark = o->mark;
	b->priority = o->priority;
	b->bcm_ext.wlan = o->bcm_ext.wlan;
	if (!clear_tag)
		memcpy(b->cb, o->cb, sizeof(b->cb));
	return b;
}

/* PKTFRMNATIVE / PKTTONATIVE: the only places a kernel sk_buff meets the core. M1 copies. */
void osl_pkt_account(void *osh, int cnt, bool add);

void *osl_pkt_frmnative(void *osh, struct sk_buff *skb)
{
	struct bskb *b = bskb_alloc_room(max_t(int, skb_headroom(skb), BSKB_HEADROOM), skb->len,
					 GFP_ATOMIC);

	if (b) {
		skb_copy_bits(skb, 0, b->data, skb->len);
		b->len = skb->len;
		b->tail = b->data + skb->len;
		b->priority = skb->priority;
		b->mark = skb->priority & 0x7;
		osl_pkt_account(osh, 1, true);
	}
	dev_kfree_skb_any(skb);
	return b;
}

struct sk_buff *osl_pkt_tonative(void *osh, struct bskb *b)
{
	struct sk_buff *skb = __netdev_alloc_skb(NULL, b->len + NET_IP_ALIGN, GFP_ATOMIC);

	if (skb) {
		skb_reserve(skb, NET_IP_ALIGN);
		skb_put_data(skb, b->data, b->len);
		skb->priority = b->mark & 0x7;
		skb->dev = b->dev;
	}
	bskb_free(b);
	osl_pkt_account(osh, 1, false);
	return skb;
}

/*
 * gbpm_g: the BCM buffer pool manager hook table. dma_rxfill calls slot 9
 * (alloc_buf_skb_attach, void *(*)(u32 len)) for every RX buffer. Every other slot traps with its
 * index, so a missed hook shows up in the log instead of jumping to NULL.
 */
#define GBPM_SLOTS 64
static void *bskb_alloc_rx(u32 len)
{
	return bskb_alloc_room(BSKB_HEADROOM, len, GFP_ATOMIC);
}

#define GBPM_TRAP(n) static long gbpm_trap_##n(void) \
	{ pr_err_ratelimited(WLSHIM_NAME ": gbpm_g[%d] called\n", n); return 0; }
#define T10(a) GBPM_TRAP(a##0) GBPM_TRAP(a##1) GBPM_TRAP(a##2) GBPM_TRAP(a##3) GBPM_TRAP(a##4) \
	       GBPM_TRAP(a##5) GBPM_TRAP(a##6) GBPM_TRAP(a##7) GBPM_TRAP(a##8) GBPM_TRAP(a##9)
GBPM_TRAP(0) GBPM_TRAP(1) GBPM_TRAP(2) GBPM_TRAP(3) GBPM_TRAP(4) GBPM_TRAP(5) GBPM_TRAP(6)
GBPM_TRAP(7) GBPM_TRAP(8) GBPM_TRAP(10) GBPM_TRAP(11) GBPM_TRAP(12) GBPM_TRAP(13)
GBPM_TRAP(14) GBPM_TRAP(15) GBPM_TRAP(16) GBPM_TRAP(17) GBPM_TRAP(18) GBPM_TRAP(19)
T10(2) T10(3) T10(4) T10(5)
GBPM_TRAP(60) GBPM_TRAP(61) GBPM_TRAP(62) GBPM_TRAP(63)
#define S10(a) gbpm_trap_##a##0, gbpm_trap_##a##1, gbpm_trap_##a##2, gbpm_trap_##a##3, \
	       gbpm_trap_##a##4, gbpm_trap_##a##5, gbpm_trap_##a##6, gbpm_trap_##a##7, \
	       gbpm_trap_##a##8, gbpm_trap_##a##9
void *wlshim_gbpm_g[] = {	/* static_assert below keeps the count exact */
	gbpm_trap_0, gbpm_trap_1, gbpm_trap_2, gbpm_trap_3, gbpm_trap_4, gbpm_trap_5, gbpm_trap_6,
	gbpm_trap_7, gbpm_trap_8, bskb_alloc_rx, gbpm_trap_10, gbpm_trap_11, gbpm_trap_12,
	gbpm_trap_13, gbpm_trap_14, gbpm_trap_15, gbpm_trap_16, gbpm_trap_17, gbpm_trap_18,
	gbpm_trap_19, S10(2), S10(3), S10(4), S10(5),
	gbpm_trap_60, gbpm_trap_61, gbpm_trap_62, gbpm_trap_63,
};
static_assert(ARRAY_SIZE(wlshim_gbpm_g) == GBPM_SLOTS);
