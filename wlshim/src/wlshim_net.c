// SPDX-License-Identifier: ISC
/*
 * wlshim M2b: the "wlan0" network interface (STA, no cfg80211) and the core's data-path glue.
 *
 * Behaviour follows the stock 4.19 glue (bsp419/glue_closed_decomp.c), without AWL/pktfwd/blog:
 *   RX  core -> wl_sendup(wl, wlif, pkt, n): release the phy RX status (pub+466 set:
 *       wlc_sts_xfer_phyrxs_free), copy the bskb into a native sk_buff, eth_type_trans, netif_rx.
 *       wl_awl_upstream_match returns 0, so wlc_rxframe_chainable never chains frames and every
 *       frame takes wlc_recvdata_sendup_msdus -> wlc_sendup_msdus -> wl_sendup. CFP chains
 *       (wl_cfp_sendup) go frame by frame to wl_sendup (stock routes multicast through the core).
 *   TX  ndo_start_xmit -> osl_pkt_frmnative -> wlc_sendpkt(wlc, pkt, NULL = primary bsscfg)
 *       under the perimeter lock, as stock wl_pktc_tx does (prio from DSCP if WME, tag flag 0x100).
 *   wl_txflowcontrol -> netif_stop_queue / netif_wake_queue.
 * Only plain EXPORT_SYMBOL kernel interfaces are used (the module is tagged Proprietary).
 */
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/etherdevice.h>
#include <linux/skbuff.h>
#include <linux/dma-mapping.h>
#include <linux/slab.h>
#include <net/cfg80211.h>
#include <bskb.h>
#include "wlshim.h"
#include "wl_entries.h"		/* calls into the ARM blob go through Thumb->ARM veneers */

/* closed core */
int wlc_sendpkt(void *wlc, void *p, void *wlcif);
void wlc_sts_xfer_phyrxs_free(void *wlc, void *p);
/* osl / hnd (shim, Thumb) */
void *osl_pkt_frmnative(void *osh, struct sk_buff *skb);
struct sk_buff *osl_pkt_tonative(void *osh, struct bskb *b);
void linux_pktfree(void *osh, void *p, bool docb, bool send);
void pktsetprio(void *pkt, bool update_vtag);

/* wlc_pub_t (closed) offsets, read from the stock glue in the same object */
#define PUB_ETHERADDR_OFF	8	/* cur_etheraddr: stock wl_attach copies it to dev_addr */
#define PUB_WME_OFF		56	/* stock wl_pktc_tx: pktsetprio when set and prio 0 */
#define PUB_PHYRXS_OFF		466	/* stock wl_sendup: wlc_sts_xfer_phyrxs_free when set */
#define PKTTAG_FLAGS_TXNATIVE	0x100	/* stock wl_pktc_tx sets it on every host frame */
#define WL_FLAG1_FROM_HOST	0x02	/* stock wl_start: bcm_ext.wlan.wl_flag1 |= 2 */
#define ETHER_TYPE_BRCM		0x886c	/* core events: the shim takes them from wl_event */

#define TX_HEADROOM		256

/* M3a debug: EAPOL (802.1X) frames, logged by length and key-info flags only (no key data) */
static unsigned int wls_eapol_log;
static void wls_eapol_note(const char *dir, const u8 *d, unsigned int len, int res)
{
	u16 ki = len >= 21 ? (d[19] << 8) | d[20] : 0;

	if (wls_eapol_log++ < 32)
		pr_info(WLSHIM_NAME ": eapol %s len %u type %u keyinfo %#06x -> %d\n", dir, len,
			len > 15 ? d[15] : 0, ki, res);
}	/* room for the rev-128 TxH + 802.11/LLC/IV headers */

struct wls_ndev_priv { struct wlshim_info *wl; };

static inline struct wlshim_info *wls_ndev_wl(struct net_device *dev)
{
	return ((struct wls_ndev_priv *)netdev_priv(dev))->wl;
}

/* ---- RX ---- */

/*
 * The blob is built for coherent DMA and never invalidates RX buffers (see TX_HANG_IDA.md). The
 * refill already cleans and invalidates each buffer (wlshim_v2p). Lines that the CPU prefetched
 * while the DMA was in flight may still be stale, so before copying, clean (keeping the core's
 * own writes, e.g. the 802.3 header it built) and then invalidate.
 */
static void wls_rx_sync(struct bskb *b)
{
	phys_addr_t pa;

	if (!wlshim_dmadev || !b->len || !virt_addr_valid(b->data))
		return;
	pa = virt_to_phys(b->data);
	dma_sync_single_for_device(wlshim_dmadev, pa, b->len, DMA_TO_DEVICE);
	dma_sync_single_for_cpu(wlshim_dmadev, pa, b->len, DMA_FROM_DEVICE);
}

extern bool wlshim_trace_armed;
static unsigned int wls_rxlog, wls_txlog, wls_l2upd_drops;

static void wls_sendup(struct wlshim_info *wl, void *wlif, struct bskb *b, bool free_sts,
		       const char *via)
{
	struct net_device *dev = wl->ndev;
	struct sk_buff *skb;
	u16 type;

	if (free_sts && *((u8 *)wl->pub + PUB_PHYRXS_OFF))
		wlc_sts_xfer_phyrxs_free(wl->wlc, b);
	if (!dev || !netif_running(dev) || b->len < ETH_HLEN) {
		if (dev)
			dev->stats.rx_dropped++;
		linux_pktfree(wl->osh, b, true, false);
		return;
	}
	wls_rx_sync(b);
	type = (b->data[12] << 8) | b->data[13];
	if (wlshim_trace_armed && type != ETHER_TYPE_BRCM && wls_rxlog++ < 40)	/* M3b debug */
		pr_info(WLSHIM_NAME ": rx %s len %u da %pM sa %pM type %04x wlif %p\n", via,
			b->len, b->data, b->data + 6, type, wlif);
	if (type == ETHER_TYPE_BRCM) {		/* event copy: nobody listens on the netdev */
		linux_pktfree(wl->osh, b, true, false);
		return;
	}
	if (type == ETH_P_PAE)
		wls_eapol_note("rx", b->data, b->len, 0);
	skb = osl_pkt_tonative(wl->osh, b);	/* frees b */
	if (!skb) {
		dev->stats.rx_dropped++;
		return;
	}
	skb->dev = dev;
	skb->protocol = eth_type_trans(skb, dev);
	dev->stats.rx_packets++;
	dev->stats.rx_bytes += skb->len + ETH_HLEN;
	netif_rx(skb);
}

void wl_sendup(struct wlshim_info *wl, void *wlif, struct bskb *b, int numpkt)
{
	WARN_ONCE(numpkt > 1, "wlshim: wl_sendup with a %d-packet chain\n", numpkt);
	wls_sendup(wl, wlif, b, true, "sendup");
}

/* events arrive as packets too; stock forwards them to the netdev (eapd). wl_event has them. */
void wl_sendup_event(struct wlshim_info *wl, void *wlif, struct bskb *b)
{
	wls_sendup(wl, wlif, b, true, "event");
}

/* CFP (cached flow) RX chain: packets linked through next, ethernet frames already. Stock sends
 * multicast through wlc_recvdata_sendup_msdus with a frame-info block built on its stack; that
 * layout is only partly known, so every frame takes wl_sendup here (it also frees the phy RX
 * status), which skips the core's multicast filtering/statistics for CFP frames. */
void wl_cfp_sendup(struct wlshim_info *wl, void *wlif, struct bskb *p, int flowid)
{
	struct bskb *b;

	/* wlc_cfp_scb_chain_sendup already released each packet's phy RX status
	 * (wlc_sts_xfer_phyrxs_release); the 4th argument is the scb flow id, not a count */
	while (p) {
		b = p;
		p = b->next;
		b->next = NULL;
		wls_sendup(wl, wlif, b, false, "cfp");
	}
}

/* 0: no frame is chainable (no AWL/fcache), so the core uses the plain wl_sendup path */
int wl_awl_upstream_match(void *a, void *b) { return 0; }
/* the core flushes the AWL list after each receive batch; nothing is ever queued there */
int wl_awl_upstream_send_all(void *wl) { return 0; }
/* wlc_sendpkt: 0 = no blog flow, go on (-1 would drop) */
int wl_handle_blog_emit(void *wl, void *wlif, void *p, int a) { return 0; }
/* stock duplicates the event into its own event queue (wl_eventq, cfg80211): not used */
int wl_event_sync(void *wl, char *ifname, void *e) { return 0; }

/* IFCTX_NETDEV (3): the core keeps it as an opaque cookie (rx chain info) */
void *wl_get_ifctx(struct wlshim_info *wl, int type, void *wlif)
{
	return type == 3 ? wl->ndev : NULL;
}

/* ---- TX ---- */

void wl_txflowcontrol(struct wlshim_info *wl, void *wlif, bool state)
{
	struct net_device *dev = wl->ndev;

	if (!dev || wlif)			/* only the primary interface exists */
		return;
	if (state)
		netif_stop_queue(dev);
	else
		netif_wake_queue(dev);
}

static netdev_tx_t wls_start_xmit(struct sk_buff *skb, struct net_device *dev)
{
	struct wlshim_info *wl = wls_ndev_wl(dev);
	unsigned int len = skb->len;
	bool eapol = skb->protocol == htons(ETH_P_PAE) ||
		     (len >= ETH_HLEN && ((struct ethhdr *)skb->data)->h_proto == htons(ETH_P_PAE));
	u8 eh[24] = { 0 };
	struct bskb *b;
	int res;

	if (!wl->isup || wl->halted || wl->dying) {
		dev->stats.tx_dropped++;
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}
	/* The 802.11 Layer 2 Update frame (broadcast, 802.3 length 6, XID) that the core sends up on
	 * each association. A bridge with hairpin/multicast-to-unicast on this port (netifd) reflects
	 * it back; wlc_sendpkt then sees a host frame from an associated station's address, assumes
	 * the station roamed behind the DS and disassociates it (DISASSOC_IND reason 8 + scbfree). */
	if (len >= ETH_HLEN && skb_headlen(skb) >= ETH_HLEN) {
		const struct ethhdr *eh0 = (const struct ethhdr *)skb->data;

		if (eh0->h_proto == htons(6) && is_multicast_ether_addr(eh0->h_dest) &&
		    !ether_addr_equal(eh0->h_source, dev->dev_addr)) {
			if (wls_l2upd_drops++ < 8)
				wls_info("tx: dropping reflected L2 update from %pM\n", eh0->h_source);
			dev_kfree_skb_any(skb);
			return NETDEV_TX_OK;
		}
	}
	if (skb_headroom(skb) < TX_HEADROOM &&
	    pskb_expand_head(skb, TX_HEADROOM - skb_headroom(skb), 0, GFP_ATOMIC)) {
		dev->stats.tx_dropped++;
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}
	if (eapol || wlshim_trace_armed)
		skb_copy_bits(skb, 0, eh, min_t(unsigned int, len, sizeof(eh)));
	spin_lock_bh(&wl->lock);
	b = osl_pkt_frmnative(wl->osh, skb);	/* copies, frees skb */
	if (b) {
		b->bcm_ext.wlan.wl_flag1 |= WL_FLAG1_FROM_HOST;
		if (*(u32 *)((u8 *)wl->pub + PUB_WME_OFF) && !(b->mark & 7))
			pktsetprio(b, false);
		*(u32 *)b->cb |= PKTTAG_FLAGS_TXNATIVE;
		res = wlc_sendpkt(wl->wlc, b, NULL);
		if (eapol)
			wls_eapol_note("tx", eh, len, res);
		else if (wlshim_trace_armed && wls_txlog < 40) {	/* M3b debug */
			wls_txlog++;
			pr_info(WLSHIM_NAME ": tx len %u da %pM type %02x%02x -> %d\n", len, eh,
				eh[12], eh[13], res);
		}
		dev->stats.tx_packets++;
		dev->stats.tx_bytes += len;
	} else {
		dev->stats.tx_dropped++;
	}
	spin_unlock_bh(&wl->lock);
	return NETDEV_TX_OK;
}

static int wls_open(struct net_device *dev)
{
	struct wlshim_info *wl = wls_ndev_wl(dev);

	if (!wl->isup || wl->halted)
		return -ENETDOWN;
	netif_start_queue(dev);
	return 0;
}

static int wls_stop(struct net_device *dev)
{
	wlshim_cfg_stop(wls_ndev_wl(dev));	/* finish a pending scan before NETDEV_DOWN */
	netif_stop_queue(dev);
	return 0;
}

static void wls_set_rx_mode(struct net_device *dev)
{
	/* M2b: the core's default filter (unicast + broadcast + its multicast list) */
}

/* hostapd sets bssid= through this (usually the same address). Down only: the core takes a new
 * address with a down/up cycle (wlshim_cfg_set_mac), not under a running BSS. */
static int wls_set_mac_address(struct net_device *dev, void *p)
{
	const u8 *mac = ((struct sockaddr *)p)->sa_data;
	int err;

	if (!is_valid_ether_addr(mac))
		return -EADDRNOTAVAIL;
	if (ether_addr_equal(dev->dev_addr, mac))
		return 0;
	if (netif_running(dev))
		return -EBUSY;
	err = wlshim_cfg_set_mac(wls_ndev_wl(dev), mac, NULL);
	if (err)
		return err;
	eth_hw_addr_set(dev, mac);
	return 0;
}

static const struct net_device_ops wls_netdev_ops = {
	.ndo_set_mac_address	= wls_set_mac_address,
	.ndo_open		= wls_open,
	.ndo_stop		= wls_stop,
	.ndo_start_xmit		= wls_start_xmit,
	.ndo_set_rx_mode	= wls_set_rx_mode,
	.ndo_validate_addr	= eth_validate_addr,
};

/* association state from wl_event (WLC_E_LINK) */
void wlshim_net_link(struct wlshim_info *wl, bool up)
{
	if (!wl->ndev)
		return;
	if (up)
		netif_carrier_on(wl->ndev);
	else
		netif_carrier_off(wl->ndev);
}

/* after wlc_up; mac = the core's cur_etheraddr (pub) unless the caller passes one */
/* The radio's only netdev. Created at load (wlan%d, station) and by cfg80211 add_virtual_intf
 * (NL80211_CMD_NEW_INTERFACE, rtnl: RTNL and wiphy lock held); destroyed by del_virtual_intf and
 * at unload. needs_free_netdev: unregister frees it once its last reference is gone. */
struct net_device *wlshim_net_create(struct wlshim_info *wl, const char *name, unsigned char assign,
				     const u8 *mac, struct wireless_dev *wdev, bool rtnl)
{
	struct net_device *dev;
	int err;

	if (wl->ndev)
		return ERR_PTR(-EBUSY);
	dev = alloc_netdev(sizeof(struct wls_ndev_priv), name, assign, ether_setup);
	if (!dev)
		return ERR_PTR(-ENOMEM);
	((struct wls_ndev_priv *)netdev_priv(dev))->wl = wl;
	dev->netdev_ops = &wls_netdev_ops;
	dev->needed_headroom = TX_HEADROOM;
	dev->needs_free_netdev = true;
	eth_hw_addr_set(dev, mac);
	netif_carrier_off(dev);
	if (wdev) {
		dev->ieee80211_ptr = wdev;
		wdev->netdev = dev;
		SET_NETDEV_DEV(dev, wiphy_dev(wdev->wiphy));
	} else {
		SET_NETDEV_DEV(dev, wl->dev);
	}
	err = rtnl ? cfg80211_register_netdevice(dev) : register_netdev(dev);
	if (err) {
		if (wdev)
			wdev->netdev = NULL;
		free_netdev(dev);
		return ERR_PTR(err);
	}
	spin_lock_bh(&wl->lock);
	wl->ndev = dev;
	wlshim_cfg_set_ndev(wl, dev);
	spin_unlock_bh(&wl->lock);
	wls_info("%s: %pM\n", dev->name, dev->dev_addr);
	return dev;
}

/* the core may still call back afterwards: it then sees wl->ndev == NULL */
void wlshim_net_destroy(struct wlshim_info *wl, bool rtnl)
{
	struct net_device *dev = wl->ndev;

	if (!dev)
		return;
	spin_lock_bh(&wl->lock);
	wl->ndev = NULL;
	wlshim_cfg_set_ndev(wl, NULL);
	spin_unlock_bh(&wl->lock);
	wls_info("%s: removed\n", dev->name);
	if (rtnl)
		cfg80211_unregister_netdevice(dev);
	else
		unregister_netdev(dev);
}

int wlshim_net_attach(struct wlshim_info *wl, const u8 *mac)
{
	struct net_device *dev;
	int err;

	if (!mac)
		mac = (u8 *)wl->pub + PUB_ETHERADDR_OFF;
	err = wlshim_cfg_attach(wl, mac);
	if (err)
		wls_err("cfg80211: %d, continuing without it\n", err);
	dev = wlshim_net_create(wl, "wlan%d", NET_NAME_ENUM, mac,
				wlshim_cfg_new_wdev(wl, NL80211_IFTYPE_STATION), false);
	if (IS_ERR(dev)) {
		wlshim_cfg_detach(wl);
		wlshim_cfg_free(wl);
		return PTR_ERR(dev);
	}
	return 0;
}

void wlshim_net_detach(struct wlshim_info *wl)
{
	wlshim_net_destroy(wl, false);
	wlshim_cfg_detach(wl);		/* wiphy_unregister: its only wdev is gone now */
}

void wlshim_net_free(struct wlshim_info *wl)
{
	wlshim_cfg_free(wl);
}
