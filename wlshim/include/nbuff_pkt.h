/* SPDX-License-Identifier: ISC */
/*
 * wlshim: packet primitives for Broadcom's linux_pkt.h when BCM_NBUFF_PKT is set (it is, in the blob's
 * build). Written for the shim: packets are struct bskb (bskb.h, the BCM 4.19 sk_buff layout the
 * closed core accesses inline). From this header on, "struct sk_buff" in a translation unit means
 * struct bskb; kernel headers that need the real sk_buff are included first.
 */
#ifndef _nbuff_pkt_h_
#define _nbuff_pkt_h_

#include <linux/skbuff.h>
#include <linux/netdevice.h>
#include <bskb.h>

#define sk_buff		bskb
#define skb_push	bskb_push
#define skb_pull	bskb_pull
#define skb_put		bskb_put
#define __pskb_trim	bskb___pskb_trim
#define __skb_trim	bskb___trim
#define skb_headroom	bskb_headroom
#define skb_tailroom	bskb_tailroom
#define skb_reserve	bskb_reserve

#ifdef PKTFREE_NEW_API_AVAIL
#define PKTFREE_NEW_API
#endif

#define BSKB(p)			((struct bskb *)(p))

/* osl entry points (wlshim_osl.c) */
extern void *osl_pktdup(osl_t *osh, void *p);
extern void *osl_pktdup_cpy(osl_t *osh, void *p);
extern void *osl_pkt_frmnative(osl_t *osh, void *p);
extern struct bskb *osl_pkt_tonative(osl_t *osh, void *p);

#define PKTGET(osh, len, send)		linux_pktget((osh), (len))
#define PKTDUP(osh, p)			osl_pktdup((osh), (p))
#define PKTDUP_CPY(osh, p)		osl_pktdup_cpy((osh), (p))
#ifdef PKTFREE_NEW_API
#define PKTFREE(osh, p, send)		linux_pktfree((osh), (p), TRUE, (send))
#define PKTFREE_NOCB(osh, p, send)	linux_pktfree((osh), (p), FALSE, (send))
#else
#define PKTFREE(osh, p, send)		linux_pktfree((osh), (p), (send))
#define PKTFREE_NOCB(osh, p, send)	linux_pktfree((osh), (p), (send))
#endif
#define PKTLIST_DUMP(osh, buf)		BCM_REFERENCE(osh)
#define PKTSETPOOL(osh, p, x, y)	BCM_REFERENCE(osh)
#define PKTPOOL(osh, p)			({ BCM_REFERENCE(osh); BCM_REFERENCE(p); FALSE; })

#define PKTDATA(osh, p)			({ BCM_REFERENCE(osh); BSKB(p)->data; })
#define PKTLEN(osh, p)			({ BCM_REFERENCE(osh); BSKB(p)->len; })
#define PKTHEADROOM(osh, p)		({ BCM_REFERENCE(osh); bskb_headroom(BSKB(p)); })
#define PKTTAILROOM(osh, p)		({ BCM_REFERENCE(osh); bskb_tailroom(BSKB(p)); })
#define PKTNEXT(osh, p)			({ BCM_REFERENCE(osh); BSKB(p)->next; })
#define PKTSETNEXT(osh, p, x)		({ BCM_REFERENCE(osh); BSKB(p)->next = BSKB(x); })
#define PKTPUSH(osh, p, n)		({ BCM_REFERENCE(osh); bskb_push(BSKB(p), (n)); })
#define PKTPULL(osh, p, n)		({ BCM_REFERENCE(osh); bskb_pull(BSKB(p), (n)); })
#define PKTSETLEN(osh, p, l)		({ BCM_REFERENCE(osh); bskb___pskb_trim(BSKB(p), (l)); })
#define PKTTAG(p)			((void *)BSKB(p)->cb)
#define PKTLINK(p)			(BSKB(p)->prev)
#define PKTSETLINK(p, x)		(BSKB(p)->prev = BSKB(x))
#define PKTFREELIST(p)			PKTLINK(p)
#define PKTSETFREELIST(p, x)		PKTSETLINK((p), (x))
#define PKTFRMNATIVE(osh, p)		osl_pkt_frmnative((osh), (p))
#define PKTTONATIVE(osh, p)		osl_pkt_tonative((osl_t *)(osh), (p))
/* the core keeps the 802.1d priority in mark[2:0] (PRIO_LOC_NFMARK 0) */
#define PKTPRIO(p)			((uint32)(BSKB(p)->mark >> PRIO_LOC_NFMARK) & 0x7)
#define PKTSETPRIO(p, x)		({ BSKB(p)->mark &= ~(0x7 << PRIO_LOC_NFMARK); \
					   BSKB(p)->mark |= ((x) & 0x7) << PRIO_LOC_NFMARK; })
#define PKTSHARED(p)			(BSKB(p)->cloned)
#define PKTTAINTED(osh, p)		({ BCM_REFERENCE(osh); SKB_BPM_TAINTED(p); })
#define PKTDATAPRISTINE(osh, p)		({ BCM_REFERENCE(osh); SKB_DATA_PRISTINE(p); })
#define PKTDATATAINTED(osh, p)		PKTTAINTED((osh), (p))

#define PKTSETFWDERBUF(osh, p)		({ BCM_REFERENCE(osh); BCM_REFERENCE(p); })
#define PKTCLRFWDERBUF(osh, p)		({ BCM_REFERENCE(osh); BCM_REFERENCE(p); })
#define PKTISFWDERBUF(osh, p)		({ BCM_REFERENCE(osh); BCM_REFERENCE(p); FALSE; })
#define PKTORPHAN(p)			({ BCM_REFERENCE(p); 0; })

#ifdef PKTC
/* packet chaining state lives in bcm_ext.wlan (pktc_flags, pktc_cb), as in the core */
#define CHAINED				(1 << 3)
#define PKTSETCHAINED(osh, p)		(BSKB(p)->bcm_ext.wlan.pktc_flags |= CHAINED)
#define PKTCLRCHAINED(osh, p)		(BSKB(p)->bcm_ext.wlan.pktc_flags &= ~CHAINED)
#define PKTISCHAINED(p)			(BSKB(p)->bcm_ext.wlan.pktc_flags & CHAINED)

struct chain_node {
	struct bskb	*link;
	unsigned int	flags:3, pkts:9, bytes:20;
};
#define CHAIN_NODE(p)			((struct chain_node *)BSKB(p)->bcm_ext.wlan.pktc_cb)
#define PKTCSETATTR(p, f, n, b)		({ CHAIN_NODE(p)->flags = (f); CHAIN_NODE(p)->pkts = (n); \
					   CHAIN_NODE(p)->bytes = (b); })
#define PKTCCLRATTR(p)			({ CHAIN_NODE(p)->flags = CHAIN_NODE(p)->pkts = \
					   CHAIN_NODE(p)->bytes = 0; })
#define PKTCGETATTR(p)			(CHAIN_NODE(p)->flags << 29 | CHAIN_NODE(p)->pkts << 20 | \
					 CHAIN_NODE(p)->bytes)
#define PKTCCNT(p)			(CHAIN_NODE(p)->pkts)
#define PKTCLEN(p)			(CHAIN_NODE(p)->bytes)
#define PKTCGETFLAGS(p)			(CHAIN_NODE(p)->flags)
#define PKTCSETFLAGS(p, f)		(CHAIN_NODE(p)->flags = (f))
#define PKTCCLRFLAGS(p)			(CHAIN_NODE(p)->flags = 0)
#define PKTCFLAGS(p)			(CHAIN_NODE(p)->flags)
#define PKTCSETCNT(p, c)		(CHAIN_NODE(p)->pkts = (c))
#define PKTCINCRCNT(p)			(CHAIN_NODE(p)->pkts++)
#define PKTCADDCNT(p, c)		(CHAIN_NODE(p)->pkts += (c))
#define PKTCSETLEN(p, l)		(CHAIN_NODE(p)->bytes = (l))
#define PKTCADDLEN(p, l)		(CHAIN_NODE(p)->bytes += (l))
#define PKTCSETFLAG(p, fb)		(CHAIN_NODE(p)->flags |= (fb))
#define PKTCCLRFLAG(p, fb)		(CHAIN_NODE(p)->flags &= ~(fb))
#define PKTCLINK(p)			(CHAIN_NODE(p)->link)
#define PKTSETCLINK(p, x)		(CHAIN_NODE(p)->link = BSKB(x))
#define FOREACH_CHAINED_PKT(p, n) \
	for (; (p) != NULL; (p) = (n)) \
		if ((n) = (PKTISCHAINED(p) ? PKTCLINK(p) : NULL), PKTSETCLINK((p), NULL), 1)
#define PKTCFREE(osh, p, send) \
	do { \
		void *_n; \
		FOREACH_CHAINED_PKT((p), _n) { \
			PKTCLRCHAINED((osh), (p)); \
			PKTCCLRFLAGS(p); \
			PKTFREE((osh), (p), (send)); \
		} \
	} while (0)
#define PKTCENQTAIL(h, t, p) \
	do { \
		if ((t) == NULL) { \
			(h) = (t) = (p); \
		} else { \
			PKTSETCLINK((t), (p)); \
			(t) = (p); \
		} \
	} while (0)
#endif /* PKTC */

#ifdef PKTC_TBL
#define PKTCENQCHAINTAIL(h, t, h1, t1) \
	do { \
		if (!(h1) || !(t1)) \
			break; \
		if ((t) == NULL) { \
			(h) = (h1); \
			(t) = (t1); \
		} else { \
			PKTSETCLINK((t), (h1)); \
			(t) = (t1); \
		} \
	} while (0)
#endif /* PKTC_TBL */

/* wl_flag1 bits used by the core */
#define SKB_BLOG_TOHANDLE_PKT		(1 << 1)
#define SKB_WMF_HANDLED_PKT		(1 << 2)
#define SKB_RX_PKT			(1 << 3)
#define SKB_INTRABSS_FWD_PKT		(1 << 4)
#define PKTISRX(p)			(BSKB(p)->bcm_ext.wlan.wl_flag1 & SKB_RX_PKT)
#define PKTSETRX(p)			(BSKB(p)->bcm_ext.wlan.wl_flag1 |= SKB_RX_PKT)
#define PKTCLRRX(p)			(BSKB(p)->bcm_ext.wlan.wl_flag1 &= ~SKB_RX_PKT)

#endif /* _nbuff_pkt_h_ */
