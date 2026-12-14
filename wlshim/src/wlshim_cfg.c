// SPDX-License-Identifier: ISC
/*
 * wlshim M3a: cfg80211 for the closed wl core, station mode (wpa_supplicant / iw).
 *
 * Fullmac model like brcmfmac: cfg80211 ops become wlc_ioctl calls and iovars; the core's events
 * become cfg80211 notifications. The 4-way handshake runs in wpa_supplicant (EAPOL frames go
 * through wl_sendup and ndo_start_xmit); keys come back through add_key -> WLC_SET_KEY.
 * Our own code: brcmfmac's cfg80211.c was used as a reference for semantics only.
 *
 * Locking: cfg80211 ops run in process context (wiphy lock held) and take the perimeter lock
 * with spin_lock_bh around core calls. The core reports events from inside its own processing,
 * so wl_event only queues them; a tasklet handles them under the perimeter lock and calls the
 * cfg80211 notifiers with GFP_ATOMIC. All kernel interfaces used here are plain EXPORT_SYMBOL.
 */
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/etherdevice.h>
#include <linux/slab.h>
#include <linux/interrupt.h>
#include <net/cfg80211.h>
#include <linux/unaligned.h>

#include <typedefs.h>
#include <bcmdefs.h>
#include <ethernet.h>
#include <bcmevent.h>
#include <wlioctl.h>
#include <bcmwifi_channels.h>

#include "wlshim.h"
#include "wl_entries.h"

#ifndef OFFSETOF		/* used by WL_JOIN_PARAMS_FIXED_SIZE; Broadcom defines it in bcmutils */
#define OFFSETOF(type, member)	offsetof(type, member)
#endif

int wlc_ioctl(void *wlc, int cmd, void *arg, int len, void *wlcif);

#define WLS_CFG_BUF		(48 * 1024)	/* scan results; also assoc IEs / bss_info */
#define WLS_SCAN_TIMEOUT_MS	12000
#define WLS_CONN_TIMEOUT_MS	15000
#define WLS_EVQ_LEN		32
#define WLS_EV_DATA		512	/* (re)assoc request IEs of ASSOC_IND/REASSOC_IND */

struct wls_ev {
	u32 type, status, reason;
	u16 flags, dlen;
	u8 addr[ETH_ALEN];
	u8 data[WLS_EV_DATA];
};

enum wls_conn { WLS_IDLE, WLS_CONNECTING, WLS_CONNECTED };

struct wls_cfg {
	struct wlshim_info *wl;
	struct wiphy *wiphy;
	struct wireless_dev wdev;
	struct cfg80211_scan_request *scan_req;	/* outstanding scan, or NULL */
	struct timer_list scan_to;
	struct timer_list conn_to;		/* CONNECTING -> failure */
	enum wls_conn conn;
	bool ap_on;				/* AP mode configured and BSS started */
	struct net_device *ndev;		/* the radio's netdev, NULL while there is none */
	struct timer_list sta_dbg;		/* M3b debug: sta_info counters after authorize */
	u8 dbg_sta[ETH_ALEN];
	unsigned int dbg_n;
	u8 bssid[ETH_ALEN];
	void *buf;				/* WLS_CFG_BUF, used under the perimeter lock */
	spinlock_t evq_lock;
	struct wls_ev evq[WLS_EVQ_LEN];
	unsigned int evq_head, evq_tail, evq_drops;
	struct tasklet_struct ev_task;
	bool registered;
};

static struct wls_cfg *wls_cfg;	/* one radio */

/* ---- core helpers (perimeter lock held) ---- */

static int wls_ioctl(struct wls_cfg *c, int cmd, void *arg, int len)
{
	return wlc_ioctl(c->wl->wlc, cmd, arg, len, NULL);
}

static int wls_set_int(struct wls_cfg *c, int cmd, int v)
{
	return wls_ioctl(c, cmd, &v, sizeof(v));
}

static int wls_iovar_set(struct wls_cfg *c, const char *name, const void *val, int len)
{
	size_t l = strlen(name) + 1;
	u8 *b = c->buf;

	if (l + len > WLS_CFG_BUF)
		return -E2BIG;
	memcpy(b, name, l);
	memcpy(b + l, val, len);
	return wls_ioctl(c, WLC_SET_VAR, b, l + len);
}

static int wls_iovar_set_int(struct wls_cfg *c, const char *name, int v)
{
	return wls_iovar_set(c, name, &v, sizeof(v));
}

/* result overwrites c->buf from offset 0 */
static int wls_iovar_get(struct wls_cfg *c, const char *name, int len)
{
	size_t l = strlen(name) + 1;

	if (len > WLS_CFG_BUF || l > (size_t)len)
		return -E2BIG;
	memset(c->buf, 0, len);
	memcpy(c->buf, name, l);
	return wls_ioctl(c, WLC_GET_VAR, c->buf, len);
}

/* ---- bands ---- */

#define CHAN2G(_ch) { .band = NL80211_BAND_2GHZ, .center_freq = 2407 + 5 * (_ch), \
		      .hw_value = (_ch), .max_power = 30 }
static struct ieee80211_channel wls_channels_2g[] = {
	CHAN2G(1), CHAN2G(2), CHAN2G(3), CHAN2G(4), CHAN2G(5), CHAN2G(6), CHAN2G(7),
	CHAN2G(8), CHAN2G(9), CHAN2G(10), CHAN2G(11), CHAN2G(12), CHAN2G(13),
};

#define RATE(_r, _f) { .bitrate = (_r), .hw_value = (_r) / 5, .flags = (_f) }
static struct ieee80211_rate wls_rates_2g[] = {
	RATE(10, 0), RATE(20, IEEE80211_RATE_SHORT_PREAMBLE),
	RATE(55, IEEE80211_RATE_SHORT_PREAMBLE), RATE(110, IEEE80211_RATE_SHORT_PREAMBLE),
	RATE(60, 0), RATE(90, 0), RATE(120, 0), RATE(180, 0),
	RATE(240, 0), RATE(360, 0), RATE(480, 0), RATE(540, 0),
};

static struct ieee80211_supported_band wls_band_2g = {
	.band = NL80211_BAND_2GHZ,
	.channels = wls_channels_2g,
	.n_channels = ARRAY_SIZE(wls_channels_2g),
	.bitrates = wls_rates_2g,
	.n_bitrates = ARRAY_SIZE(wls_rates_2g),
};

static const u32 wls_ciphers[] = {
	WLAN_CIPHER_SUITE_WEP40, WLAN_CIPHER_SUITE_WEP104,
	WLAN_CIPHER_SUITE_TKIP, WLAN_CIPHER_SUITE_CCMP,
};

/* HT capabilities from the core: nmode, rx chains, 40 MHz in 2.4 GHz */
static void wls_setup_ht(struct wls_cfg *c)
{
	struct ieee80211_sta_ht_cap *ht = &wls_band_2g.ht_cap;
	int nmode = 0, chains = 2, bw = 1, i;

	spin_lock_bh(&c->wl->lock);
	if (!wls_iovar_get(c, "nmode", 64))
		nmode = *(int *)c->buf;
	if (!wls_iovar_get(c, "rxchain", 64))
		chains = hweight32(*(u32 *)c->buf & 0xf);
	if (!wls_iovar_get(c, "mimo_bw_cap", 64))
		bw = *(int *)c->buf;
	spin_unlock_bh(&c->wl->lock);
	wls_info("cfg: nmode %d rx chains %d mimo_bw_cap %d\n", nmode, chains, bw);
	if (!nmode)
		return;
	chains = clamp(chains, 1, 4);
	ht->ht_supported = true;
	ht->cap = IEEE80211_HT_CAP_SGI_20 | IEEE80211_HT_CAP_DSSSCCK40 |
		  IEEE80211_HT_CAP_MAX_AMSDU;
	if (bw)		/* 1 = 40 MHz in both bands, 2 = 40 MHz in 5 GHz only */
		ht->cap |= bw != 2 ? (IEEE80211_HT_CAP_SUP_WIDTH_20_40 | IEEE80211_HT_CAP_SGI_40) : 0;
	ht->ampdu_factor = IEEE80211_HT_MAX_AMPDU_64K;
	ht->ampdu_density = IEEE80211_HT_MPDU_DENSITY_16;
	for (i = 0; i < chains; i++)
		ht->mcs.rx_mask[i] = 0xff;
	ht->mcs.tx_params = IEEE80211_HT_MCS_TX_DEFINED;
}

/* ---- scan ---- */

static void wls_scan_finish(struct wls_cfg *c, bool aborted)
{
	struct cfg80211_scan_info info = { .aborted = aborted };
	struct cfg80211_scan_request *req = c->scan_req;

	if (!req)
		return;
	c->scan_req = NULL;
	timer_delete(&c->scan_to);
	cfg80211_scan_done(req, &info);
}

static void wls_inform_bss(struct wls_cfg *c, wl_bss_info_t *b, gfp_t gfp)
{
	struct ieee80211_channel *chan;
	struct cfg80211_bss *bss;
	u32 ch = b->ctl_ch ? b->ctl_ch : (b->chanspec & 0xff);
	u8 *ies = (u8 *)b + b->ie_offset;

	if (ch < 1 || ch > 14 || b->ie_offset + b->ie_length > b->length)
		return;
	chan = ieee80211_get_channel(c->wiphy, ieee80211_channel_to_frequency(ch, NL80211_BAND_2GHZ));
	if (!chan)
		return;
	bss = cfg80211_inform_bss(c->wiphy, chan, CFG80211_BSS_FTYPE_UNKNOWN, b->BSSID.octet, 0,
				  b->capability, b->beacon_period, ies, b->ie_length,
				  (s32)b->RSSI * 100, gfp);
	cfg80211_put_bss(c->wiphy, bss);
}

/* SCAN_COMPLETE: fetch the results into the BSS cache (tasklet, perimeter lock held) */
static void wls_scan_results(struct wls_cfg *c)
{
	wl_scan_results_t *r = c->buf;
	u8 *p, *end;
	u32 i, n = 0;
	int err;

	memset(r, 0, WL_SCAN_RESULTS_FIXED_SIZE);
	r->buflen = WLS_CFG_BUF;
	err = wls_ioctl(c, WLC_SCAN_RESULTS, r, WLS_CFG_BUF);
	if (!err) {
		p = (u8 *)r->bss_info;
		end = (u8 *)r + min_t(u32, r->buflen, WLS_CFG_BUF);
		for (i = 0; i < r->count && p + sizeof(wl_bss_info_t) <= end; i++) {
			wl_bss_info_t *b = (wl_bss_info_t *)p;

			if (b->length < sizeof(wl_bss_info_t) || p + b->length > end)
				break;
			wls_inform_bss(c, b, GFP_ATOMIC);
			n++;
			p += b->length;
		}
	}
	wls_info("cfg: scan done: %d, %u BSS\n", err, n);
	wls_scan_finish(c, err != 0);
}

static void wls_scan_timeout(struct timer_list *t)
{
	struct wls_cfg *c = timer_container_of(c, t, scan_to);

	spin_lock(&c->wl->lock);		/* softirq */
	if (c->scan_req) {
		wls_err("cfg: scan timed out\n");
		wls_iovar_set_int(c, "scanabort", 1);
		wls_scan_finish(c, true);
	}
	spin_unlock(&c->wl->lock);
}

static int wls_cfg_scan(struct wiphy *wiphy, struct cfg80211_scan_request *req)
{
	struct wls_cfg *c = wls_cfg;
	wl_scan_params_v2_t sp;
	int err;

	if (!c->wl->isup || c->wl->halted)
		return -ENETDOWN;
	memset(&sp, 0, sizeof(sp));
	eth_broadcast_addr(sp.bssid.octet);
	sp.bss_type = DOT11_BSSTYPE_ANY;
	sp.scan_type = req->n_ssids ? 0 : WL_SCANFLAGS_PASSIVE;
	sp.nprobes = sp.active_time = sp.passive_time = sp.home_time = -1;
	sp.version = WL_SCAN_PARAMS_VERSION_V2;
	sp.length = WL_SCAN_PARAMS_FIXED_SIZE_V2;
	if (req->n_ssids && req->ssids[0].ssid_len) {
		sp.ssid.SSID_len = min_t(u32, req->ssids[0].ssid_len, DOT11_MAX_SSID_LEN);
		memcpy(sp.ssid.SSID, req->ssids[0].ssid, sp.ssid.SSID_len);
	}
	spin_lock_bh(&c->wl->lock);
	if (c->scan_req) {
		spin_unlock_bh(&c->wl->lock);
		return -EBUSY;
	}
	err = wls_ioctl(c, WLC_SCAN, &sp, WL_SCAN_PARAMS_FIXED_SIZE_V2);
	if (!err) {
		c->scan_req = req;
		mod_timer(&c->scan_to, jiffies + msecs_to_jiffies(WLS_SCAN_TIMEOUT_MS));
	}
	spin_unlock_bh(&c->wl->lock);
	if (err)
		wls_err("cfg: WLC_SCAN: %d\n", err);
	return err == -16 ? -EBUSY : err ? -EIO : 0;	/* -16: busy joining */
}

static void wls_cfg_abort_scan(struct wiphy *wiphy, struct wireless_dev *wdev)
{
	struct wls_cfg *c = wls_cfg;

	spin_lock_bh(&c->wl->lock);
	if (c->scan_req) {
		wls_iovar_set_int(c, "scanabort", 1);
		wls_scan_finish(c, true);
	}
	spin_unlock_bh(&c->wl->lock);
}

/* ---- connect ---- */

static void wls_conn_timeout(struct timer_list *t)
{
	struct wls_cfg *c = timer_container_of(c, t, conn_to);
	struct net_device *ndev;

	spin_lock(&c->wl->lock);		/* softirq */
	ndev = c->ndev;
	if (c->conn == WLS_CONNECTING && ndev && c->registered) {
		c->conn = WLS_IDLE;
		wls_err("cfg: connect timed out\n");
		cfg80211_connect_result(ndev, NULL, NULL, 0, NULL, 0,
					WLAN_STATUS_UNSPECIFIED_FAILURE, GFP_ATOMIC);
	}
	spin_unlock(&c->wl->lock);
}

static u32 wls_cipher_wsec(u32 cipher)
{
	switch (cipher) {
	case WLAN_CIPHER_SUITE_WEP40:
	case WLAN_CIPHER_SUITE_WEP104:	return WEP_ENABLED;
	case WLAN_CIPHER_SUITE_TKIP:	return TKIP_ENABLED;
	case WLAN_CIPHER_SUITE_CCMP:	return AES_ENABLED;
	case 0:				return 0;
	default:			return ~0u;
	}
}

static int wls_cfg_connect(struct wiphy *wiphy, struct net_device *ndev,
			   struct cfg80211_connect_params *sme)
{
	struct wls_cfg *c = wls_cfg;
	struct cfg80211_crypto_settings *cr = &sme->crypto;
	struct {
		wl_join_params_t jp;
		chanspec_t more;		/* room: chanspec_list[1] is inside jp */
	} j;
	u32 wsec = 0, wpa_auth = WPA_AUTH_DISABLED, w, auth = WL_AUTH_OPEN_SYSTEM;
	int i, len, e[7], err;
	wl_wsec_key_t key;

	if (!c->wl->isup || c->wl->halted)
		return -ENETDOWN;
	if (!sme->ssid || !sme->ssid_len || sme->ssid_len > DOT11_MAX_SSID_LEN)
		return -EINVAL;
	for (i = 0; i < cr->n_ciphers_pairwise; i++) {
		w = wls_cipher_wsec(cr->ciphers_pairwise[i]);
		if (w == ~0u)
			return -EOPNOTSUPP;
		wsec |= w;
	}
	w = wls_cipher_wsec(cr->cipher_group);
	if (w == ~0u)
		return -EOPNOTSUPP;
	wsec |= w;
	if (cr->n_akm_suites) {
		bool psk = cr->akm_suites[0] == WLAN_AKM_SUITE_PSK;

		if (!psk && cr->akm_suites[0] != WLAN_AKM_SUITE_8021X)
			return -EOPNOTSUPP;	/* SAE/FT/OWE: not in M3a */
		if (cr->wpa_versions & NL80211_WPA_VERSION_2)
			wpa_auth = psk ? WPA2_AUTH_PSK : WPA2_AUTH_UNSPECIFIED;
		else if (cr->wpa_versions & NL80211_WPA_VERSION_1)
			wpa_auth = psk ? WPA_AUTH_PSK : WPA_AUTH_UNSPECIFIED;
	}
	if (sme->auth_type == NL80211_AUTHTYPE_SHARED_KEY)
		auth = WL_AUTH_SHARED_KEY;
	else if (sme->auth_type == NL80211_AUTHTYPE_AUTOMATIC && (wsec & WEP_ENABLED))
		auth = WL_AUTH_OPEN_SHARED;
	if (sme->mfp == NL80211_MFP_REQUIRED)
		return -EOPNOTSUPP;

	memset(&j, 0, sizeof(j));
	j.jp.ssid.SSID_len = sme->ssid_len;
	memcpy(j.jp.ssid.SSID, sme->ssid, sme->ssid_len);
	if (sme->bssid)
		memcpy(j.jp.params.bssid.octet, sme->bssid, ETH_ALEN);
	else
		eth_broadcast_addr(j.jp.params.bssid.octet);
	len = WL_JOIN_PARAMS_FIXED_SIZE;
	if (sme->channel && sme->channel->hw_value >= 1 && sme->channel->hw_value <= 14) {
		j.jp.params.chanspec_num = 1;
		j.jp.params.chanspec_list[0] = CH20MHZ_CHSPEC(sme->channel->hw_value,
							      WL_CHANSPEC_BAND_2G);
		len += sizeof(chanspec_t);
	}

	spin_lock_bh(&c->wl->lock);
	c->conn = WLS_CONNECTING;
	eth_zero_addr(c->bssid);
	e[0] = wls_set_int(c, WLC_SET_INFRA, 1);
	e[1] = wls_set_int(c, WLC_SET_AUTH, auth);
	e[2] = wls_set_int(c, WLC_SET_WSEC, wsec);
	e[3] = wls_set_int(c, WLC_SET_WPA_AUTH, wpa_auth);
	e[4] = wls_iovar_set_int(c, "sup_wpa", 0);	/* wpa_supplicant runs the 4-way */
	e[5] = 0;
	if (sme->key_len && (wsec & WEP_ENABLED)) {	/* static WEP */
		memset(&key, 0, sizeof(key));
		key.index = sme->key_idx;
		key.len = min_t(u32, sme->key_len, sizeof(key.data));
		memcpy(key.data, sme->key, key.len);
		key.algo = key.len == WLAN_KEY_LEN_WEP104 ? CRYPTO_ALGO_WEP128 : CRYPTO_ALGO_WEP1;
		key.flags = WL_PRIMARY_KEY;
		e[5] = wls_ioctl(c, WLC_SET_KEY, &key, sizeof(key));
		memzero_explicit(&key, sizeof(key));
	}
	err = wls_ioctl(c, WLC_SET_SSID, &j, len);
	e[6] = err;
	if (err)
		c->conn = WLS_IDLE;
	else
		mod_timer(&c->conn_to, jiffies + msecs_to_jiffies(WLS_CONN_TIMEOUT_MS));
	spin_unlock_bh(&c->wl->lock);
	wls_info("cfg: connect \"%.*s\" wsec %#x wpa_auth %#x auth %u: %d %d %d %d %d %d -> %d\n",
		 (int)sme->ssid_len, sme->ssid, wsec, wpa_auth, auth,
		 e[0], e[1], e[2], e[3], e[4], e[5], e[6]);
	return err ? -EIO : 0;
}

static int wls_cfg_disconnect(struct wiphy *wiphy, struct net_device *ndev, u16 reason)
{
	struct wls_cfg *c = wls_cfg;
	scb_val_t sv;
	enum wls_conn was;
	int err;

	memset(&sv, 0, sizeof(sv));
	sv.val = reason;
	spin_lock_bh(&c->wl->lock);
	memcpy(sv.ea.octet, c->bssid, ETH_ALEN);
	was = c->conn;
	c->conn = WLS_IDLE;
	timer_delete(&c->conn_to);
	err = c->wl->isup ? wls_ioctl(c, WLC_DISASSOC, &sv, sizeof(sv)) : 0;
	spin_unlock_bh(&c->wl->lock);
	wls_info("cfg: disconnect reason %u: %d\n", reason, err);
	if (was == WLS_CONNECTED)
		cfg80211_disconnected(ndev, reason, NULL, 0, true, GFP_KERNEL);
	else if (was == WLS_CONNECTING)
		cfg80211_connect_result(ndev, NULL, NULL, 0, NULL, 0,
					WLAN_STATUS_UNSPECIFIED_FAILURE, GFP_KERNEL);
	return 0;
}

/* ---- keys ---- */

static int wls_cfg_add_key(struct wiphy *wiphy, struct wireless_dev *wdev, int link_id,
			   u8 idx, enum nl80211_key_type type, const u8 *mac, struct key_params *p)
{
	bool pairwise = type == NL80211_KEYTYPE_PAIRWISE;
	struct wls_cfg *c = wls_cfg;
	wl_wsec_key_t k;
	u8 tmp[8];
	int err;

	if (idx > 3 || p->key_len > sizeof(k.data) || type > NL80211_KEYTYPE_PAIRWISE)
		return -EINVAL;
	memset(&k, 0, sizeof(k));
	k.index = idx;
	k.len = p->key_len;
	memcpy(k.data, p->key, p->key_len);
	switch (p->cipher) {
	case WLAN_CIPHER_SUITE_WEP40:	k.algo = CRYPTO_ALGO_WEP1; break;
	case WLAN_CIPHER_SUITE_WEP104:	k.algo = CRYPTO_ALGO_WEP128; break;
	case WLAN_CIPHER_SUITE_TKIP:
		k.algo = CRYPTO_ALGO_TKIP;
		/* station: the core expects the RX and TX MIC keys the other way round */
		if (wdev->iftype == NL80211_IFTYPE_STATION) {
			memcpy(tmp, &k.data[24], 8);
			memcpy(&k.data[24], &k.data[16], 8);
			memcpy(&k.data[16], tmp, 8);
			memzero_explicit(tmp, sizeof(tmp));
		}
		break;
	case WLAN_CIPHER_SUITE_CCMP:	k.algo = CRYPTO_ALGO_AES_CCM; break;
	default:
		memzero_explicit(&k, sizeof(k));
		return -EOPNOTSUPP;
	}
	if (pairwise && mac && !is_multicast_ether_addr(mac)) {
		memcpy(k.ea.octet, mac, ETH_ALEN);
		/* station: as tested in M3a; AP: per-station key without the bsscfg-primary flag
		 * (brcmfmac's keyext path), so the GTK stays the default TX key */
		k.flags = wdev->iftype == NL80211_IFTYPE_AP ? 0 : WL_PRIMARY_KEY;
	}
	spin_lock_bh(&c->wl->lock);
	err = wls_ioctl(c, WLC_SET_KEY, &k, sizeof(k));
	spin_unlock_bh(&c->wl->lock);
	memzero_explicit(&k, sizeof(k));
	wls_info("cfg: add_key idx %u %s cipher %08x: %d\n", idx, pairwise ? "pairwise" : "group",
		 p->cipher, err);	/* never the key */
	return err ? -EIO : 0;
}

static int wls_cfg_del_key(struct wiphy *wiphy, struct wireless_dev *wdev, int link_id,
			   u8 idx, enum nl80211_key_type type, const u8 *mac)
{
	bool pairwise = type == NL80211_KEYTYPE_PAIRWISE;
	struct wls_cfg *c = wls_cfg;
	wl_wsec_key_t k;
	int err;

	if (idx > 3)
		return -EINVAL;
	memset(&k, 0, sizeof(k));
	k.index = idx;
	k.algo = CRYPTO_ALGO_OFF;
	if (pairwise && mac)
		memcpy(k.ea.octet, mac, ETH_ALEN);
	spin_lock_bh(&c->wl->lock);
	err = c->wl->isup ? wls_ioctl(c, WLC_SET_KEY, &k, sizeof(k)) : 0;
	spin_unlock_bh(&c->wl->lock);
	wls_info("cfg: del_key idx %u %s: %d\n", idx, pairwise ? "pairwise" : "group", err);
	return err ? -EIO : 0;
}

static int wls_cfg_set_default_key(struct wiphy *wiphy, struct net_device *ndev, int link_id,
				   u8 idx, bool unicast, bool multicast)
{
	struct wls_cfg *c = wls_cfg;
	int err;

	spin_lock_bh(&c->wl->lock);
	err = wls_set_int(c, WLC_SET_KEY_PRIMARY, idx);
	spin_unlock_bh(&c->wl->lock);
	wls_info("cfg: set_default_key idx %u uc %d mc %d: %d\n", idx, unicast, multicast, err);
	return err ? -EIO : 0;
}

/* ---- station info ---- */

static void wls_ap_down(struct wls_cfg *c);

/* AP: per-station counters from the core's sta_info (hostapd polls inactivity) */
static int wls_ap_get_station(struct wls_cfg *c, const u8 *mac, struct station_info *si)
{
	sta_info_t *sta;
	int err, i, n = 0, sum = 0;

	spin_lock_bh(&c->wl->lock);
	memset(c->buf, 0, sizeof(sta_info_t) + 16);
	strcpy(c->buf, "sta_info");
	memcpy((u8 *)c->buf + sizeof("sta_info"), mac, ETH_ALEN);
	err = c->ap_on ? wls_ioctl(c, WLC_GET_VAR, c->buf, sizeof(sta_info_t) + 16) : -1;
	if (!err) {
		sta = c->buf;
		si->inactive_time = sta->idle * 1000;
		si->connected_time = sta->in;
		si->rx_packets = sta->rx_tot_pkts;
		si->tx_packets = sta->tx_tot_pkts;
		si->tx_failed = sta->tx_failures;
		si->filled |= BIT_ULL(NL80211_STA_INFO_INACTIVE_TIME) |
			      BIT_ULL(NL80211_STA_INFO_CONNECTED_TIME) |
			      BIT_ULL(NL80211_STA_INFO_RX_PACKETS) |
			      BIT_ULL(NL80211_STA_INFO_TX_PACKETS) |
			      BIT_ULL(NL80211_STA_INFO_TX_FAILED);
		for (i = 0; i < WL_STA_ANT_MAX; i++)
			if (sta->rssi[i]) {
				sum += sta->rssi[i];
				n++;
			}
		if (n) {
			si->signal = sum / n;
			si->filled |= BIT_ULL(NL80211_STA_INFO_SIGNAL);
		}
		/* last rates in kbit/s; rate_info.legacy is in 100 kbit/s (no MCS from sta_info) */
		if (sta->tx_rate) {
			si->txrate.legacy = min_t(u32, sta->tx_rate / 100, U16_MAX);
			si->filled |= BIT_ULL(NL80211_STA_INFO_TX_BITRATE);
		}
		if (sta->rx_rate) {
			si->rxrate.legacy = min_t(u32, sta->rx_rate / 100, U16_MAX);
			si->filled |= BIT_ULL(NL80211_STA_INFO_RX_BITRATE);
		}
	}
	spin_unlock_bh(&c->wl->lock);
	return err ? -ENOENT : 0;
}

#define WLS_ASSOCLIST_MAX 128

/* AP: iw station dump / hostapd all_sta. The list is re-read each call (idx 0 refreshes it). */
static int wls_cfg_dump_station(struct wiphy *wiphy, struct wireless_dev *wdev, int idx, u8 *mac,
				struct station_info *si)
{
	struct wls_cfg *c = wls_cfg;
	static u8 list[16 * ETH_ALEN];
	static unsigned int cnt;
	maclist_t *ml;
	int err;

	if (wdev->iftype != NL80211_IFTYPE_AP || !c->ap_on)
		return -ENOENT;
	if (idx == 0) {
		spin_lock_bh(&c->wl->lock);
		ml = c->buf;
		ml->count = WLS_ASSOCLIST_MAX;
		/* wlc_ap_ioctl wants room for 128 entries (len >= 0x304) or returns BCME_BUFTOOSHORT */
		err = wls_ioctl(c, WLC_GET_ASSOCLIST, ml, sizeof(uint) + WLS_ASSOCLIST_MAX * ETH_ALEN);
		if (err)
			wls_info("cfg: assoclist: %d\n", err);
		cnt = err ? 0 : min_t(uint, ml->count, 16);
		memcpy(list, ml->ea, cnt * ETH_ALEN);
		spin_unlock_bh(&c->wl->lock);
	}
	if (idx < 0 || idx >= cnt)
		return -ENOENT;
	memcpy(mac, list + idx * ETH_ALEN, ETH_ALEN);
	return wls_ap_get_station(c, mac, si);
}

static int wls_cfg_get_station(struct wiphy *wiphy, struct wireless_dev *wdev, const u8 *mac,
			       struct station_info *si)
{
	struct wls_cfg *c = wls_cfg;
	scb_val_t sv;
	int rate = 0, e1, e2;

	if (wdev->iftype == NL80211_IFTYPE_AP)
		return wls_ap_get_station(c, mac, si);
	if (c->conn != WLS_CONNECTED || !ether_addr_equal(mac, c->bssid))
		return -ENOENT;
	memset(&sv, 0, sizeof(sv));
	memcpy(sv.ea.octet, mac, ETH_ALEN);
	spin_lock_bh(&c->wl->lock);
	e1 = wls_ioctl(c, WLC_GET_RSSI, &sv, sizeof(sv));
	e2 = wls_ioctl(c, WLC_GET_RATE, &rate, sizeof(rate));
	spin_unlock_bh(&c->wl->lock);
	if (!e1 && sv.val) {
		si->signal = sv.val;
		si->filled |= BIT_ULL(NL80211_STA_INFO_SIGNAL);
	}
	if (!e2 && rate > 0) {
		si->txrate.legacy = rate * 5;		/* 500 kbit/s -> 100 kbit/s */
		si->filled |= BIT_ULL(NL80211_STA_INFO_TX_BITRATE);
	}
	return 0;
}

/* operating channel (iwinfo/LuCI): while the AP is up or the station is connected */
static int wls_cfg_get_channel(struct wiphy *wiphy, struct wireless_dev *wdev,
			       unsigned int link_id, struct cfg80211_chan_def *chandef)
{
	struct wls_cfg *c = wls_cfg;
	struct ieee80211_channel *ch;
	enum nl80211_channel_type t;
	u32 cs = 0;
	int err, n;

	spin_lock_bh(&c->wl->lock);
	err = (c->ap_on || c->conn == WLS_CONNECTED) ? wls_iovar_get(c, "chanspec", 32) : -ENODATA;
	if (!err)
		cs = *(u32 *)c->buf & 0xffff;
	spin_unlock_bh(&c->wl->lock);
	if (err)
		return -ENODATA;
	n = cs & WL_CHANSPEC_CHAN_MASK;
	if ((cs & WL_CHANSPEC_BW_MASK) == WL_CHANSPEC_BW_40) {	/* n is the 40 MHz centre */
		if ((cs & WL_CHANSPEC_CTL_SB_MASK) == WL_CHANSPEC_CTL_SB_UPPER) {
			n += 2;
			t = NL80211_CHAN_HT40MINUS;
		} else {
			n -= 2;
			t = NL80211_CHAN_HT40PLUS;
		}
	} else {
		t = wls_band_2g.ht_cap.ht_supported ? NL80211_CHAN_HT20 : NL80211_CHAN_NO_HT;
	}
	ch = ieee80211_get_channel(wiphy, ieee80211_channel_to_frequency(n, NL80211_BAND_2GHZ));
	if (!ch)
		return -ENODATA;
	cfg80211_chandef_create(chandef, ch, t);
	return 0;
}

/* the core's configured limit in quarter dBm (as brcmfmac reports it) */
static int wls_cfg_get_tx_power(struct wiphy *wiphy, struct wireless_dev *wdev, int radio_idx,
				unsigned int link_id, int *dbm)
{
	struct wls_cfg *c = wls_cfg;
	int err;

	spin_lock_bh(&c->wl->lock);
	err = wls_iovar_get(c, "qtxpower", 32);
	if (!err)
		*dbm = (*(u32 *)c->buf & ~WL_TXPWR_OVERRIDE) / 4;
	spin_unlock_bh(&c->wl->lock);
	return err ? -EIO : 0;
}

/* NL80211_CMD_NEW_INTERFACE (OpenWrt wdev_create, iw interface add). One BSS: the radio has at
 * most one netdev, created here or at load; a second one is -EBUSY. RTNL + wiphy lock held. */
static struct wireless_dev *wls_cfg_add_iface(struct wiphy *wiphy, const char *name,
					      unsigned char assign, enum nl80211_iftype type,
					      struct vif_params *params)
{
	struct wls_cfg *c = wls_cfg;
	struct net_device *dev;
	u8 mac[ETH_ALEN];

	if (type != NL80211_IFTYPE_STATION && type != NL80211_IFTYPE_AP)
		return ERR_PTR(-EOPNOTSUPP);
	if (c->ndev)
		return ERR_PTR(-EBUSY);
	if (!c->wl->isup || c->wl->halted)
		return ERR_PTR(-ENETDOWN);
	/* a refused address is not fatal: the netdev gets the core's own (cur) */
	wlshim_cfg_set_mac(c->wl, params && is_valid_ether_addr(params->macaddr) ?
			   params->macaddr : NULL, mac);
	spin_lock_bh(&c->wl->lock);
	c->conn = WLS_IDLE;
	spin_unlock_bh(&c->wl->lock);
	dev = wlshim_net_create(c->wl, name, assign, mac, wlshim_cfg_new_wdev(c->wl, type), true);
	if (IS_ERR(dev)) {
		wls_err("cfg: add_iface %s: %ld\n", name, PTR_ERR(dev));
		return ERR_CAST(dev);
	}
	wls_info("cfg: add_iface %s type %s\n", dev->name,
		 type == NL80211_IFTYPE_AP ? "AP" : "station");
	return &c->wdev;
}

/* NL80211_CMD_DEL_INTERFACE: cfg80211 has closed the netdev (stop_ap/disconnect ran) and holds
 * RTNL + wiphy lock. The wdev stays valid (embedded): nl80211 still reads wdev->netdev after this. */
static int wls_cfg_del_iface(struct wiphy *wiphy, struct wireless_dev *wdev)
{
	struct wls_cfg *c = wls_cfg;

	if (wdev != &c->wdev || !c->ndev)
		return -EINVAL;
	wlshim_cfg_stop(c->wl);
	spin_lock_bh(&c->wl->lock);
	if (c->ap_on)
		wls_ap_down(c);
	if (c->conn != WLS_IDLE)
		wls_ioctl(c, WLC_DISASSOC, NULL, 0);
	c->conn = WLS_IDLE;
	timer_delete(&c->conn_to);
	spin_unlock_bh(&c->wl->lock);
	wls_info("cfg: del_iface %s\n", c->ndev->name);
	wlshim_net_destroy(c->wl, true);
	return 0;
}

static int wls_cfg_change_iface(struct wiphy *wiphy, struct net_device *ndev,
				enum nl80211_iftype type, struct vif_params *params)
{
	struct wls_cfg *c = wls_cfg;

	if (type != NL80211_IFTYPE_STATION && type != NL80211_IFTYPE_AP)
		return -EOPNOTSUPP;
	spin_lock_bh(&c->wl->lock);
	if (type == NL80211_IFTYPE_STATION && c->ap_on)
		wls_ap_down(c);
	c->conn = WLS_IDLE;
	ndev->ieee80211_ptr->iftype = type;
	spin_unlock_bh(&c->wl->lock);
	wls_info("cfg: iftype %s\n", type == NL80211_IFTYPE_AP ? "AP" : "station");
	return 0;
}

static int wls_cfg_set_power_mgmt(struct wiphy *wiphy, struct net_device *ndev, bool enabled,
				  int timeout)
{
	struct wls_cfg *c = wls_cfg;
	int err;

	spin_lock_bh(&c->wl->lock);
	err = wls_set_int(c, WLC_SET_PM, enabled ? 2 : 0);	/* PM_FAST / PM_OFF */
	spin_unlock_bh(&c->wl->lock);
	return err ? -EIO : 0;
}

/* ---- AP (hostapd: the core is the AP SME, hostapd runs the 4-way over EAPOL) ---- */

/* perimeter lock held: back to station mode */
/* "bss" iovar {bsscfg index, enable}: brcmfmac disables the BSS this way before reconfiguring or
 * stopping it. Without it the core keeps the primary BSS enabled across WLC_DOWN/WLC_UP and
 * re-ups it with its old state at the next WLC_UP. */
static int wls_bss_enable(struct wls_cfg *c, int on)
{
	s32 v[2] = { 0, on };

	return wls_iovar_set(c, "bss", v, sizeof(v));
}

static int wls_bss_state(struct wls_cfg *c)
{
	size_t l = sizeof("bss");
	int err;

	memset(c->buf, 0, 64);
	memcpy(c->buf, "bss", l);
	*(s32 *)((u8 *)c->buf + l) = 0;		/* bsscfg index */
	err = wls_ioctl(c, WLC_GET_VAR, c->buf, 64);
	return err ? err : *(s32 *)c->buf;
}

static void wls_ap_down(struct wls_cfg *c)
{
	int e0, e1, e2, e3;

	e0 = wls_bss_enable(c, 0);
	e1 = wls_set_int(c, WLC_DOWN, 0);
	e2 = wls_set_int(c, WLC_SET_AP, 0);
	e3 = wls_set_int(c, WLC_UP, 0);
	c->ap_on = false;
	wls_info("cfg: ap down: bss0 %d down %d ap0 %d up %d\n", e0, e1, e2, e3);
}

/* RSN capabilities from hostapd's RSN element, so the core's beacon RSN element (which the
 * station compares with the one in message 3) matches hostapd's */
static int wls_rsn_caps(const u8 *ies, size_t len)
{
	const u8 *ie = cfg80211_find_ie(WLAN_EID_RSN, ies, len);
	const u8 *p, *end;
	unsigned int n;

	if (!ie)
		return -1;
	p = ie + 2 + 2 + 4;			/* id, len, version, group cipher */
	end = ie + 2 + ie[1];
	if (p + 2 > end)
		return -1;
	n = get_unaligned_le16(p);		/* pairwise suites */
	p += 2 + 4 * n;
	if (p + 2 > end)
		return -1;
	n = get_unaligned_le16(p);		/* AKM suites */
	p += 2 + 4 * n;
	if (p + 2 > end)
		return -1;
	return get_unaligned_le16(p);
}

static int wls_cfg_start_ap(struct wiphy *wiphy, struct net_device *ndev,
			    struct cfg80211_ap_settings *s)
{
	struct wls_cfg *c = wls_cfg;
	struct cfg80211_crypto_settings *cr = &s->crypto;
	u32 wsec = 0, wpa_auth = WPA_AUTH_DISABLED, w;
	int ch = s->chandef.chan ? s->chandef.chan->hw_value : 0;
	int caps = wls_rsn_caps(s->beacon.tail, s->beacon.tail_len);
	int i, e[16] = { 0 }, err, pre, mid, rb[5];
	wlc_ssid_t ssid;

	if (!c->wl->isup || c->wl->halted)
		return -ENETDOWN;
	if (ch < 1 || ch > 13 || !s->ssid_len || s->ssid_len > DOT11_MAX_SSID_LEN)
		return -EINVAL;
	if (s->chandef.width != NL80211_CHAN_WIDTH_20_NOHT &&
	    s->chandef.width != NL80211_CHAN_WIDTH_20)
		wls_info("cfg: ap: channel width %d not supported, using 20 MHz\n", s->chandef.width);
	for (i = 0; i < cr->n_ciphers_pairwise; i++) {
		w = wls_cipher_wsec(cr->ciphers_pairwise[i]);
		if (w == ~0u)
			return -EOPNOTSUPP;
		wsec |= w;
	}
	w = wls_cipher_wsec(cr->cipher_group);
	if (w == ~0u)
		return -EOPNOTSUPP;
	wsec |= w;
	if (cr->n_akm_suites) {
		bool psk = cr->akm_suites[0] == WLAN_AKM_SUITE_PSK;

		if (!psk && cr->akm_suites[0] != WLAN_AKM_SUITE_8021X)
			return -EOPNOTSUPP;
		if (cr->wpa_versions & NL80211_WPA_VERSION_2)
			wpa_auth |= psk ? WPA2_AUTH_PSK : WPA2_AUTH_UNSPECIFIED;
		if (cr->wpa_versions & NL80211_WPA_VERSION_1)
			wpa_auth |= psk ? WPA_AUTH_PSK : WPA_AUTH_UNSPECIFIED;
	}
	memset(&ssid, 0, sizeof(ssid));
	ssid.SSID_len = s->ssid_len;
	memcpy(ssid.SSID, s->ssid, s->ssid_len);

	wls_info("cfg: start_ap begin \"%.*s\"\n", (int)s->ssid_len, s->ssid);
	spin_lock_bh(&c->wl->lock);
	pre = wls_bss_state(c);
	e[13] = wls_bss_enable(c, 0);	/* the BSS may still be enabled from earlier: see wls_bss_enable */
	e[0] = wls_set_int(c, WLC_DOWN, 0);
	e[1] = wls_set_int(c, WLC_SET_AP, 1);
	e[2] = wls_set_int(c, WLC_SET_INFRA, 1);
	e[3] = wls_iovar_set_int(c, "chanspec", CH20MHZ_CHSPEC(ch, WL_CHANSPEC_BAND_2G));
	if (s->beacon_interval)
		e[4] = wls_set_int(c, WLC_SET_BCNPRD, s->beacon_interval);
	if (s->dtim_period)
		e[5] = wls_set_int(c, WLC_SET_DTIMPRD, s->dtim_period);
	e[6] = wls_set_int(c, WLC_SET_CLOSED, s->hidden_ssid != NL80211_HIDDEN_SSID_NOT_IN_USE);
	e[7] = wls_set_int(c, WLC_SET_AUTH, s->auth_type == NL80211_AUTHTYPE_SHARED_KEY ?
			   WL_AUTH_SHARED_KEY : WL_AUTH_OPEN_SYSTEM);
	e[8] = wls_set_int(c, WLC_SET_WSEC, wsec);
	e[9] = wls_set_int(c, WLC_SET_WPA_AUTH, wpa_auth);
	if (caps >= 0)
		e[10] = wls_iovar_set_int(c, "wpa_cap", caps);
	e[11] = wls_iovar_set_int(c, "wsec_restrict", wpa_auth ? 1 : 0);
	e[12] = wls_iovar_set_int(c, "eap_restrict", wpa_auth ? 1 : 0);
	e[14] = wls_set_int(c, WLC_UP, 0);	/* sup_wpa is STA-only (BCME_NOTSTA): not set */
	mid = wls_bss_state(c);
	err = wls_ioctl(c, WLC_SET_SSID, &ssid, sizeof(ssid));
	e[15] = err;
	c->ap_on = !err;
	if (err)
		wls_ap_down(c);
	/* what the core runs with: compare against the requested values above */
	rb[0] = wls_bss_state(c);
	rb[1] = wls_iovar_get(c, "chanspec", 32) ? -1 : (int)(*(u32 *)c->buf & 0xffff);
	rb[2] = -1;
	wls_ioctl(c, WLC_GET_WSEC, &rb[2], sizeof(rb[2]));
	rb[3] = -1;
	wls_ioctl(c, WLC_GET_WPA_AUTH, &rb[3], sizeof(rb[3]));
	rb[4] = -1;
	wls_ioctl(c, WLC_GET_AP, &rb[4], sizeof(rb[4]));
	spin_unlock_bh(&c->wl->lock);
	wls_info("cfg: start_ap state: bss before %d after-up %d after-ssid %d chanspec %#x wsec %#x "
		 "wpa_auth %#x ap %d\n", pre, mid, rb[0], rb[1], rb[2], rb[3], rb[4]);
	wls_info("cfg: start_ap \"%.*s\" ch %d bcn %d dtim %d hidden %d wsec %#x wpa_auth %#x rsncap %#x: "
		 "%d %d %d %d %d %d %d %d %d %d %d %d %d %d %d -> %d\n",
		 (int)s->ssid_len, s->ssid, ch, s->beacon_interval, s->dtim_period, s->hidden_ssid,
		 wsec, wpa_auth, caps, e[0], e[1], e[2], e[3], e[4], e[5], e[6], e[7], e[8], e[9],
		 e[10], e[11], e[12], e[13], e[14], e[15]);
	if (err)
		return -EIO;
	netif_carrier_on(ndev);
	return 0;
}

static int wls_cfg_change_beacon(struct wiphy *wiphy, struct net_device *ndev,
				 struct cfg80211_ap_update *info)
{
	return 0;	/* the core builds its own beacon; hostapd's extra IEs are not used yet */
}

static int wls_cfg_stop_ap(struct wiphy *wiphy, struct net_device *ndev, unsigned int link_id)
{
	struct wls_cfg *c = wls_cfg;

	netif_carrier_off(ndev);
	spin_lock_bh(&c->wl->lock);
	if (c->ap_on && c->wl->isup)
		wls_ap_down(c);
	c->ap_on = false;
	spin_unlock_bh(&c->wl->lock);
	return 0;
}

/* M3b debug: the core's view of the last authorized station, at +1, +2, +4, +8, +15 s */
static void wls_sta_dbg_fn(struct timer_list *t)
{
	static const unsigned int next_s[] = { 1, 1, 1, 1, 2, 4, 7, 0 };
	struct wls_cfg *c = timer_container_of(c, t, sta_dbg);
	sta_info_t *sta;
	int err = -1;

	spin_lock(&c->wl->lock);		/* softirq */
	if (c->ap_on && c->wl->isup && !c->wl->dying) {
		memset(c->buf, 0, sizeof(sta_info_t) + 16);
		strcpy(c->buf, "sta_info");
		memcpy((u8 *)c->buf + sizeof("sta_info"), c->dbg_sta, ETH_ALEN);
		err = wls_ioctl(c, WLC_GET_VAR, c->buf, sizeof(sta_info_t) + 16);
		sta = c->buf;
		if (!err)
			wls_info("cfg: ap dbg %pM: flags %#x idle %u rx tot %u ucast %u mcast %u "
				 "decrypt ok %u fail %u | tx tot %u ucast %u fail %u | rx rate %u tx rate %u\n",
				 c->dbg_sta, sta->flags, sta->idle, sta->rx_tot_pkts, sta->rx_ucast_pkts,
				 sta->rx_mcast_pkts, sta->rx_decrypt_succeeds, sta->rx_decrypt_failures,
				 sta->tx_tot_pkts, sta->tx_pkts, sta->tx_failures, sta->rx_rate,
				 sta->tx_rate);
		else
			wls_info("cfg: ap dbg %pM: sta_info %d\n", c->dbg_sta, err);
		if (!err && c->dbg_n < ARRAY_SIZE(next_s) && next_s[c->dbg_n])
			mod_timer(&c->sta_dbg, jiffies + next_s[c->dbg_n++] * HZ);
	}
	spin_unlock(&c->wl->lock);
}

static int wls_cfg_change_station(struct wiphy *wiphy, struct wireless_dev *wdev,
				  const u8 *mac, struct station_parameters *p)
{
	struct wls_cfg *c = wls_cfg;
	struct ether_addr ea;
	bool auth;
	int err;

	if (!(p->sta_flags_mask & BIT(NL80211_STA_FLAG_AUTHORIZED)))
		return 0;
	auth = p->sta_flags_set & BIT(NL80211_STA_FLAG_AUTHORIZED);
	memcpy(ea.octet, mac, ETH_ALEN);
	spin_lock_bh(&c->wl->lock);
	err = c->ap_on ? wls_ioctl(c, auth ? WLC_SCB_AUTHORIZE : WLC_SCB_DEAUTHORIZE, &ea,
				   sizeof(ea)) : -1;
	if (!err && auth) {
		extern bool wlshim_trace_armed;
		extern bool wlshim_apdebug;

		if (wlshim_apdebug) {
			wlshim_trace_armed = true;
			memcpy(c->dbg_sta, mac, ETH_ALEN);
			c->dbg_n = 0;
			mod_timer(&c->sta_dbg, jiffies + HZ);
		}
	}
	spin_unlock_bh(&c->wl->lock);
	wls_info("cfg: ap: %pM %sauthorized: %d\n", mac, auth ? "" : "de", err);
	return err ? -EIO : 0;
}

static int wls_cfg_del_station(struct wiphy *wiphy, struct wireless_dev *wdev,
			       struct station_del_parameters *p)
{
	struct wls_cfg *c = wls_cfg;
	scb_val_t sv;
	int err = 0;

	memset(&sv, 0, sizeof(sv));
	sv.val = p->reason_code ? p->reason_code : WLAN_REASON_DEAUTH_LEAVING;
	if (p->mac)
		memcpy(sv.ea.octet, p->mac, ETH_ALEN);
	else
		eth_broadcast_addr(sv.ea.octet);
	spin_lock_bh(&c->wl->lock);
	if (c->ap_on)
		err = wls_ioctl(c, WLC_SCB_DEAUTHENTICATE_FOR_REASON, &sv, sizeof(sv));
	spin_unlock_bh(&c->wl->lock);
	return 0;	/* a station already gone is not an error for hostapd */
}

static const struct cfg80211_ops wls_cfg_ops = {
	.scan			= wls_cfg_scan,
	.abort_scan		= wls_cfg_abort_scan,
	.connect		= wls_cfg_connect,
	.disconnect		= wls_cfg_disconnect,
	.add_key		= wls_cfg_add_key,
	.del_key		= wls_cfg_del_key,
	.set_default_key	= wls_cfg_set_default_key,
	.get_station		= wls_cfg_get_station,
	.add_virtual_intf	= wls_cfg_add_iface,
	.get_channel		= wls_cfg_get_channel,
	.get_tx_power		= wls_cfg_get_tx_power,
	.del_virtual_intf	= wls_cfg_del_iface,
	.dump_station		= wls_cfg_dump_station,
	.change_virtual_intf	= wls_cfg_change_iface,
	.set_power_mgmt		= wls_cfg_set_power_mgmt,
	.start_ap		= wls_cfg_start_ap,
	.change_beacon		= wls_cfg_change_beacon,
	.stop_ap		= wls_cfg_stop_ap,
	.change_station		= wls_cfg_change_station,
	.del_station		= wls_cfg_del_station,
};

/* ---- events (tasklet, perimeter lock held) ---- */

/* the BSS must be in cfg80211's cache before connect_result: inform it from WLC_GET_BSS_INFO */
static void wls_connected(struct wls_cfg *c, const u8 *bssid)
{
	struct net_device *ndev = c->ndev;
	u8 *req = NULL, *resp = NULL;
	u32 req_len = 0, resp_len = 0;

	*(u32 *)c->buf = WLS_CFG_BUF;
	if (!wls_ioctl(c, WLC_GET_BSS_INFO, c->buf, WLS_CFG_BUF)) {
		wl_bss_info_t *b = (wl_bss_info_t *)((u8 *)c->buf + 4);

		if (b->length >= sizeof(*b) && b->length <= WLS_CFG_BUF - 4) {
			bssid = b->BSSID.octet;
			memcpy(c->bssid, bssid, ETH_ALEN);
			wls_inform_bss(c, b, GFP_ATOMIC);
		}
	}
	memcpy(c->bssid, bssid, ETH_ALEN);
	if (!wls_iovar_get(c, "assoc_info", sizeof(wl_assoc_info_t) + 64)) {
		wl_assoc_info_t *ai = c->buf;

		req_len = min_t(u32, ai->req_len, 1024);
		resp_len = min_t(u32, ai->resp_len, 1024);
	}
	if (req_len && !wls_iovar_get(c, "assoc_req_ies", max_t(u32, req_len, 32)))
		req = kmemdup(c->buf, req_len, GFP_ATOMIC);
	if (resp_len && !wls_iovar_get(c, "assoc_resp_ies", max_t(u32, resp_len, 32)))
		resp = kmemdup(c->buf, resp_len, GFP_ATOMIC);
	c->conn = WLS_CONNECTED;
	timer_delete(&c->conn_to);
	wls_info("cfg: connected to %pM (assoc ies req %u resp %u)\n", c->bssid,
		 req ? req_len : 0, resp ? resp_len : 0);
	cfg80211_connect_result(ndev, c->bssid, req, req ? req_len : 0, resp, resp ? resp_len : 0,
				WLAN_STATUS_SUCCESS, GFP_ATOMIC);
	kfree(req);
	kfree(resp);
}

/* the IEs of a (re)assoc request: the event data may start with the fixed fields
 * (capability, listen interval[, current AP]); the IEs start with the SSID element */
static unsigned int wls_ies_off(const struct wls_ev *ev)
{
	static const unsigned int offs[] = { 0, 4, 10 };
	unsigned int i, o;

	for (i = 0; i < ARRAY_SIZE(offs); i++) {
		o = offs[i];
		if (o + 2 <= ev->dlen && ev->data[o] == WLAN_EID_SSID &&
		    ev->data[o + 1] <= IEEE80211_MAX_SSID_LEN && o + 2 + ev->data[o + 1] <= ev->dlen)
			return o;
	}
	return 0;
}

/* assoc request elements (public data): "id:len" list, plus the RSN, RM, ext-caps and HT-caps
 * elements in hex, to compare what a station asked for between runs */
static void wls_log_ies(const u8 *mac, const u8 *ies, unsigned int len)
{
	const struct element *el;
	char s[200];
	int n = 0;

	for_each_element(el, ies, len)
		if (n < (int)sizeof(s) - 12)
			n += scnprintf(s + n, sizeof(s) - n, " %u:%u", el->id, el->datalen);
	wls_info("cfg: ap: %pM assoc IEs (%u bytes):%s\n", mac, len, s);
	for_each_element(el, ies, len)
		if (el->id == WLAN_EID_RSN || el->id == WLAN_EID_RRM_ENABLED_CAPABILITIES ||
		    el->id == WLAN_EID_EXT_CAPABILITY || el->id == WLAN_EID_HT_CAPABILITY ||
		    el->id == WLAN_EID_SUPP_RATES || el->id == WLAN_EID_EXT_SUPP_RATES ||
		    el->id == WLAN_EID_PWR_CAPABILITY || el->id == WLAN_EID_SUPPORTED_CHANNELS)
			wls_info("cfg: ap:   ie %u: %*phN\n", el->id, min_t(int, el->datalen, 64),
				 el->data);
}

extern bool wlshim_trace_armed, wlshim_apdebug;

static void wls_ap_event(struct wls_cfg *c, const struct wls_ev *ev)
{
	struct station_info *si;
	static unsigned int logged;
	unsigned int off;

	switch (ev->type) {
	case WLC_E_ASSOC_IND:
	case WLC_E_REASSOC_IND:
		if (ev->status != WLC_E_STATUS_SUCCESS)
			return;
		off = wls_ies_off(ev);
		if (logged++ < 64) {
			wls_info("cfg: ap: %sassoc %pM, %u bytes of data, IEs at +%u\n",
				 ev->type == WLC_E_REASSOC_IND ? "re" : "", ev->addr, ev->dlen, off);
			wls_log_ies(ev->addr, ev->data + off, ev->dlen - off);
		}
		si = kzalloc(sizeof(*si), GFP_ATOMIC);
		if (!si)
			return;
		if (wlshim_apdebug) {	/* counters from association on: is msg 1 acked, does msg 2 arrive */
			wlshim_trace_armed = true;
			memcpy(c->dbg_sta, ev->addr, ETH_ALEN);
			c->dbg_n = 0;
			mod_timer(&c->sta_dbg, jiffies + HZ / 4);
		}
		si->assoc_req_ies = ev->data + off;
		si->assoc_req_ies_len = ev->dlen - off;
		cfg80211_new_sta(&c->wdev, ev->addr, si, GFP_ATOMIC);
		kfree(si);
		break;
	case WLC_E_DEAUTH: case WLC_E_DEAUTH_IND: case WLC_E_DISASSOC: case WLC_E_DISASSOC_IND:
		if (logged++ < 64)
			wls_info("cfg: ap: %pM left (event %u reason %u)\n", ev->addr, ev->type,
				 ev->reason);
		cfg80211_del_sta(&c->wdev, ev->addr, GFP_ATOMIC);
		break;
	}
}

static void wls_handle_event(struct wls_cfg *c, const struct wls_ev *ev)
{
	struct net_device *ndev = c->ndev;
	bool linkup = ev->type == WLC_E_LINK && (ev->flags & WLC_EVENT_MSG_LINK);
	bool linkdown = (ev->type == WLC_E_LINK && !(ev->flags & WLC_EVENT_MSG_LINK)) ||
			ev->type == WLC_E_DEAUTH || ev->type == WLC_E_DEAUTH_IND ||
			ev->type == WLC_E_DISASSOC_IND;
	bool joinfail = ev->type == WLC_E_SET_SSID && ev->status != WLC_E_STATUS_SUCCESS;

	if (ev->type == WLC_E_SCAN_COMPLETE) {
		if (c->scan_req)
			wls_scan_results(c);
		return;
	}
	if (!ndev)
		return;
	if (c->wdev.iftype == NL80211_IFTYPE_AP) {
		if (c->ap_on)
			wls_ap_event(c, ev);
		return;
	}
	if (linkup && c->conn == WLS_CONNECTING) {
		wls_connected(c, ev->addr);
	} else if (c->conn == WLS_CONNECTING && joinfail) {
		c->conn = WLS_IDLE;
		timer_delete(&c->conn_to);
		wls_info("cfg: connect failed: event %u status %u reason %u\n",
			 ev->type, ev->status, ev->reason);
		cfg80211_connect_result(ndev, NULL, NULL, 0, NULL, 0,
					WLAN_STATUS_UNSPECIFIED_FAILURE, GFP_ATOMIC);
	} else if (c->conn == WLS_CONNECTED && linkdown) {
		c->conn = WLS_IDLE;
		wls_info("cfg: disconnected: event %u reason %u\n", ev->type, ev->reason);
		cfg80211_disconnected(ndev, ev->reason ? ev->reason : WLAN_REASON_UNSPECIFIED,
				      NULL, 0, false, GFP_ATOMIC);
	}
}

static void wls_ev_task(struct tasklet_struct *t)
{
	struct wls_cfg *c = from_tasklet(c, t, ev_task);
	struct wls_ev ev;
	unsigned long fl;

	spin_lock(&c->wl->lock);		/* softirq: BHs already off */
	for (;;) {
		spin_lock_irqsave(&c->evq_lock, fl);
		if (c->evq_tail == c->evq_head) {
			spin_unlock_irqrestore(&c->evq_lock, fl);
			break;
		}
		ev = c->evq[c->evq_tail % WLS_EVQ_LEN];
		c->evq_tail++;
		spin_unlock_irqrestore(&c->evq_lock, fl);
		if (c->wl->isup && !c->wl->dying && !c->wl->halted)
			wls_handle_event(c, &ev);
	}
	spin_unlock(&c->wl->lock);
}

/* wl_event: e is the core's wlc_event_t; the wl_event_msg_t starts at +16 (host order) */
void wlshim_cfg_event(struct wlshim_info *wl, void *e)
{
	struct wls_cfg *c = wls_cfg;
	u8 *m = (u8 *)e + 16;
	struct wls_ev *ev;
	unsigned long fl;
	u32 type = *(u32 *)(m + 4);

	if (!c || !c->registered || m[47] != 0)		/* bsscfg index 0 only */
		return;
	switch (type) {
	case WLC_E_SET_SSID: case WLC_E_LINK: case WLC_E_DEAUTH: case WLC_E_DEAUTH_IND:
	case WLC_E_DISASSOC_IND: case WLC_E_SCAN_COMPLETE:
	case WLC_E_ASSOC_IND: case WLC_E_REASSOC_IND: case WLC_E_DISASSOC:
		break;
	default:
		return;
	}
	spin_lock_irqsave(&c->evq_lock, fl);
	if (c->evq_head - c->evq_tail >= WLS_EVQ_LEN) {
		c->evq_drops++;
		spin_unlock_irqrestore(&c->evq_lock, fl);
		return;
	}
	ev = &c->evq[c->evq_head % WLS_EVQ_LEN];
	ev->type = type;
	ev->flags = *(u16 *)(m + 2);
	ev->status = *(u32 *)(m + 8);
	ev->reason = *(u32 *)(m + 12);
	memcpy(ev->addr, m + 24, ETH_ALEN);
	ev->dlen = 0;
	if (type == WLC_E_ASSOC_IND || type == WLC_E_REASSOC_IND) {
		const u8 *d = *(const u8 **)((u8 *)e + 12);	/* wlc_event_t data (stock wl_event) */
		u32 dl = *(u32 *)(m + 20);			/* wl_event_msg_t datalen */

		if (d && dl) {
			ev->dlen = min_t(u32, dl, WLS_EV_DATA);
			memcpy(ev->data, d, ev->dlen);
		}
	}
	c->evq_head++;
	spin_unlock_irqrestore(&c->evq_lock, fl);
	tasklet_schedule(&c->ev_task);
}

/* ---- life cycle ---- */

/* registers the wiphy; netdevs come from wlshim_net_create with wlshim_cfg_new_wdev */
int wlshim_cfg_attach(struct wlshim_info *wl, const u8 *mac)
{
	struct wiphy *wiphy;
	struct wls_cfg *c;
	int err;

	wiphy = wiphy_new(&wls_cfg_ops, sizeof(*c));
	if (!wiphy)
		return -ENOMEM;
	c = wiphy_priv(wiphy);
	c->wl = wl;
	c->wiphy = wiphy;
	c->buf = kzalloc(WLS_CFG_BUF, GFP_KERNEL);
	if (!c->buf) {
		wiphy_free(wiphy);
		return -ENOMEM;
	}
	spin_lock_init(&c->evq_lock);
	tasklet_setup(&c->ev_task, wls_ev_task);
	timer_setup(&c->scan_to, wls_scan_timeout, 0);
	timer_setup(&c->conn_to, wls_conn_timeout, 0);
	timer_setup(&c->sta_dbg, wls_sta_dbg_fn, 0);
	wls_cfg = c;
	wls_setup_ht(c);

	set_wiphy_dev(wiphy, wl->dev);
	memcpy(wiphy->perm_addr, mac, ETH_ALEN);
	wiphy->interface_modes = BIT(NL80211_IFTYPE_STATION) | BIT(NL80211_IFTYPE_AP);
	wiphy->flags |= WIPHY_FLAG_HAVE_AP_SME;	/* the core handles auth/assoc; hostapd the 4-way */
	wiphy->bands[NL80211_BAND_2GHZ] = &wls_band_2g;
	wiphy->signal_type = CFG80211_SIGNAL_TYPE_MBM;
	wiphy->cipher_suites = wls_ciphers;
	wiphy->n_cipher_suites = ARRAY_SIZE(wls_ciphers);
	wiphy->max_scan_ssids = 1;
	wiphy->max_scan_ie_len = 0;
	wiphy->flags &= ~WIPHY_FLAG_PS_ON_BY_DEFAULT;
	err = wiphy_register(wiphy);
	if (err) {
		wls_err("cfg: wiphy_register: %d\n", err);
		wls_cfg = NULL;
		kfree(c->buf);
		wiphy_free(wiphy);
		return err;
	}
	c->registered = true;
	wls_info("cfg: %s registered\n", wiphy_name(wiphy));
	return 0;
}

/* ndo_stop: no scan or connection may stay outstanding */
/* the wdev for a new netdev (the previous one, if any, is unregistered by now) */
struct wireless_dev *wlshim_cfg_new_wdev(struct wlshim_info *wl, int iftype)
{
	struct wls_cfg *c = wls_cfg;

	if (!c || !c->registered)
		return NULL;
	memset(&c->wdev, 0, sizeof(c->wdev));
	c->wdev.wiphy = c->wiphy;
	c->wdev.iftype = iftype;
	return &c->wdev;
}

/* The core filters on its own address (cur_etheraddr): NEW_INTERFACE's MAC and ndo_set_mac_address
 * go through here. mac NULL or equal to the core's: nothing to do. Otherwise down, set, up (the
 * netdev is down or being created; an AP/STA on it was stopped by cfg80211). cur (optional) gets
 * the address the core uses afterwards. */
int wlshim_cfg_set_mac(struct wlshim_info *wl, const u8 *mac, u8 *cur)
{
	struct wls_cfg *c = wls_cfg;
	u8 now[ETH_ALEN];
	int e0, e1 = 0, e2;

	if (!c)
		return -EOPNOTSUPP;
	spin_lock_bh(&wl->lock);
	if (!wls_iovar_get(c, "cur_etheraddr", 32))
		memcpy(now, c->buf, ETH_ALEN);
	else
		memcpy(now, c->wiphy->perm_addr, ETH_ALEN);
	if (mac && !ether_addr_equal(mac, now)) {
		e0 = wls_set_int(c, WLC_DOWN, 0);
		e1 = wls_iovar_set(c, "cur_etheraddr", mac, ETH_ALEN);
		e2 = wls_set_int(c, WLC_UP, 0);
		if (!e1)
			memcpy(now, mac, ETH_ALEN);
		wls_info("cfg: set mac %pM: down %d set %d up %d\n", mac, e0, e1, e2);
	}
	spin_unlock_bh(&wl->lock);
	if (cur)
		memcpy(cur, now, ETH_ALEN);
	return e1 ? -EADDRNOTAVAIL : 0;
}

/* under wl->lock */
void wlshim_cfg_set_ndev(struct wlshim_info *wl, struct net_device *dev)
{
	if (wls_cfg)
		wls_cfg->ndev = dev;
}

void wlshim_cfg_stop(struct wlshim_info *wl)
{
	struct wls_cfg *c = wls_cfg;

	if (!c)
		return;
	spin_lock_bh(&wl->lock);
	if (c->scan_req) {
		if (wl->isup)
			wls_iovar_set_int(c, "scanabort", 1);
		wls_scan_finish(c, true);
	}
	spin_unlock_bh(&wl->lock);
}

/* after unregister_netdev, before wlc_down: no more events reach cfg80211 */
void wlshim_cfg_detach(struct wlshim_info *wl)
{
	struct wls_cfg *c = wls_cfg;

	if (!c)
		return;
	spin_lock_bh(&wl->lock);
	c->registered = false;
	c->ndev = NULL;
	spin_unlock_bh(&wl->lock);
	tasklet_kill(&c->ev_task);
	timer_delete_sync(&c->scan_to);
	timer_delete_sync(&c->conn_to);
	timer_delete_sync(&c->sta_dbg);
	wiphy_unregister(c->wiphy);
	if (c->evq_drops)
		wls_err("cfg: %u events dropped\n", c->evq_drops);
}

void wlshim_cfg_free(struct wlshim_info *wl)
{
	struct wls_cfg *c = wls_cfg;

	if (!c)
		return;
	wls_cfg = NULL;
	kfree(c->buf);
	wiphy_free(c->wiphy);
}
