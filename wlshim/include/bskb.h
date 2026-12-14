/* SPDX-License-Identifier: ISC */
/*
 * bskb: the Broadcom 4.19 (CONFIG_BCM_KF_NBUFF, BCM_KF_SKB_EXT, ARM32) sk_buff layout, under a
 * private name. The closed wl core accesses packets inline at these offsets (WL_SHIM_ABI.md 3.1),
 * so every packet that the core sees is a bskb, never a 7.4 struct sk_buff. Only fields the core
 * or the GPL hnd/osl code touch are named; the rest is padding. Offsets are asserted below.
 */
#ifndef _WLSHIM_BSKB_H_
#define _WLSHIM_BSKB_H_

#include <linux/types.h>
#include <linux/build_bug.h>
#include <linux/stddef.h>

struct net_device;
struct sk_buff;

struct bskb_wlan_ext {
	union {
		__u32 wl_cb[6];
		struct {
			unsigned char	pktc_cb[16];
			__u16		pktc_flags;
			__u16		dma_index;
			__u8		wl_flag1;
			__u8		wl_rsvd;
			__u16		wl_flowid;
		};
	} __aligned(8);
};

struct bskb {
	struct bskb		*next;			/* 0x00 */
	struct bskb		*prev;			/* 0x04  PKTLINK */
	struct net_device	*dev;			/* 0x08 */
	void			*sk;			/* 0x0c */
	__u64			tstamp;			/* 0x10 */
	__u32			__unused;		/* 0x18 */
	__u32			recycle_flags;		/* 0x1c */
	void			*fkbInSkb;		/* 0x20 */
	void			*blog_p;		/* 0x24 */
	unsigned char		*data;			/* 0x28 */
	unsigned int		len;			/* 0x2c */
	__u32			mark;			/* 0x30 */
	__u32			priority;		/* 0x34 */
	void			*recycle_hook;		/* 0x38 */
	void			*recycle_context;	/* 0x3c */
	struct {
		struct bskb_wlan_ext wlan;		/* 0x40 */
		__u8 rest[0xa8 - 0x58];
	} bcm_ext;
	/* 0xa8..0xbb: _skb_refdst/destructor/sp/_nfct/nf_bridge in BCM; the core never uses them,
	 * so the shim keeps its own bookkeeping here */
	void			*shim_buf;		/* 0xa8  kmalloc'd data buffer (head) */
	struct sk_buff		*shim_nskb;		/* 0xac  attached native skb (zero-copy) */
	__u32			shim_flags;		/* 0xb0 */
	__u32			shim_rsvd[2];		/* 0xb4 */
	unsigned int		data_len;		/* 0xbc */
	__u16			mac_len;		/* 0xc0 */
	__u16			hdr_len;		/* 0xc2 */
	__u16			queue_mapping;		/* 0xc4 */
	__u8			cloned:1, nohdr:1, fclone:2, peeked:1, head_frag:1,
				xmit_more:1, pfmemalloc:1;	/* 0xc6 */
	__u8			__pad_c7;
	__u8			pkt_type:3, ignore_df:1, nf_trace:1, ip_summed:2, ooo_okay:1; /* 0xc8 */
	__u8			__pad_c9[0x100 - 0xc9];
	char			cb[80] __aligned(8);	/* 0x100 WLPKTTAG */
	unsigned char		*tail;			/* 0x150 */
	unsigned char		*end;			/* 0x154 -> shared info (first word zeroed) */
	unsigned char		*head;			/* 0x158 */
	unsigned int		truesize;		/* 0x15c */
	__u32			users;			/* 0x160 */
	__u32			__pad_164;
};

#define BSKB_ASSERT(f, o) static_assert(offsetof(struct bskb, f) == (o), "bskb." #f)
BSKB_ASSERT(prev, 0x04); BSKB_ASSERT(dev, 0x08); BSKB_ASSERT(recycle_flags, 0x1c);
BSKB_ASSERT(data, 0x28); BSKB_ASSERT(len, 0x2c); BSKB_ASSERT(mark, 0x30);
BSKB_ASSERT(bcm_ext.wlan.pktc_cb, 0x40); BSKB_ASSERT(bcm_ext.wlan.pktc_flags, 0x50);
BSKB_ASSERT(bcm_ext.wlan.dma_index, 0x52); BSKB_ASSERT(bcm_ext.wlan.wl_flag1, 0x54);
BSKB_ASSERT(bcm_ext.wlan.wl_flowid, 0x56); BSKB_ASSERT(shim_buf, 0xa8); BSKB_ASSERT(data_len, 0xbc);
BSKB_ASSERT(mac_len, 0xc0); BSKB_ASSERT(queue_mapping, 0xc4); BSKB_ASSERT(cb, 0x100);
BSKB_ASSERT(tail, 0x150); BSKB_ASSERT(end, 0x154); BSKB_ASSERT(head, 0x158);
BSKB_ASSERT(truesize, 0x15c); BSKB_ASSERT(users, 0x160);
static_assert(sizeof(struct bskb) == 0x168, "bskb size");

/* skb_shared_info stand-in at *end: the core zeroes the first word (dirty_p) */
#define BSKB_SHINFO_SIZE	64

#define skbuff_bcm_ext_wlan_get(_skb, _field)	((_skb)->bcm_ext.wlan._field)
#define IS_SKBUFF_PTR(p)	(1)
#define PRIO_LOC_NFMARK		0
#define SKB_BPM_PRISTINE	(1 << 5)
#define SKB_BPM_TAINTED(skb)	({ ((struct bskb *)(skb))->recycle_flags &= ~SKB_BPM_PRISTINE; \
				   *(void **)((struct bskb *)(skb))->end = NULL; })
#define SKB_DATA_PRISTINE(skb)	({ *(void **)((struct bskb *)(skb))->end = ((struct bskb *)(skb))->head; })

/* bskb primitives (also the targets of the blob's renamed skb_push/pull/put/___pskb_trim) */
struct bskb *bskb_alloc(unsigned int len);		/* data at head + headroom 0 */
void bskb_free(struct bskb *b);
unsigned char *bskb_push(struct bskb *b, unsigned int len);
unsigned char *bskb_pull(struct bskb *b, unsigned int len);
unsigned char *bskb_put(struct bskb *b, unsigned int len);
int bskb___pskb_trim(struct bskb *b, unsigned int len);
struct bskb *bskb_dup(struct bskb *b, bool copy_tag);

static inline unsigned int bskb_headroom(const struct bskb *b) { return b->data - b->head; }
static inline int bskb_tailroom(const struct bskb *b) { return b->end - b->tail; }
static inline void bskb___trim(struct bskb *b, unsigned int len)
{
	b->len = len;
	b->tail = b->data + len;
}
static inline void bskb_reserve(struct bskb *b, int len) { b->data += len; b->tail += len; }

#endif /* _WLSHIM_BSKB_H_ */
