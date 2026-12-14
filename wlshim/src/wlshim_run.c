// SPDX-License-Identifier: ISC
/*
 * wlshim M2a: interrupt, wlc_up/wlc_down, ISR + DPC (tasklet), core events, and a test scan
 * whose results are printed to the kernel log.
 *
 * The flow mirrors the stock glue's tasklet mode (behaviour read from the binary):
 *   ISR (isr_lock, IRQs off): wlc_isr(wlc, &wantdpc) | wlc_sts_xfer_isr(); if work and
 *     wantdpc: wlc_isr_intrsoff(wlc) and schedule the DPC unless it is already rescheduling.
 *   DPC (perimeter lock, BHs off): bail out if !pub->up; after a reschedule refresh the
 *     interrupt state (wlc_intrsupd); resched = wlc_worklet(wlc, TRUE, &n); reschedule or
 *     re-enable interrupts (wl_intrson).
 * wlc_csimon_isr (CSI monitor on the M2M engine) is not wired: the feature is not used.
 *
 * Like stock wl_attach (SI path), the same ISR serves two lines: the D11 MAC (SPI 46) and the
 * M2M/BME engine (SPI 45), which delivers TX status (sts_xfer). Without the second one TX
 * frames never retire and the next FIFO suspend hangs the MAC.
 * The IRQ numbers come from module parameters: the DT mapping helpers are GPL-only exports,
 * so the virqs must be mapped by someone else first (see STATUS.md).
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/interrupt.h>
#include <linux/timer.h>
#include <linux/string.h>
#include <linux/fs.h>
#include <linux/property.h>
#include <linux/of.h>
#include <linux/ctype.h>

#include <typedefs.h>
#include <bcmdefs.h>
#include <ethernet.h>
#include <bcmevent.h>
#include <wlioctl.h>

#include "wlshim.h"

#include "wl_entries.h"	/* closed core entry points: Thumb->ARM veneers (renames below) */
int wlc_up(void *wlc);
int wlc_down(void *wlc);
bool wlc_isr(void *wlc, bool *wantdpc);
bool wlc_sts_xfer_isr(void *wlc, bool *wantdpc);
void wlc_isr_intrsoff(void *wlc);
void wlc_intrsupd(void *wlc);
bool wlc_worklet(void *wlc, bool bounded, void *dpc_info);
int wlc_ioctl(void *wlc, int cmd, void *arg, int len, void *wlcif);
void wl_intrson(struct wlshim_info *wl);

#define WLC_PUB_UP_OFF	28	/* pub->up: checked in the linked blob's wlc_up */

static int irq;
module_param(irq, int, 0444);
MODULE_PARM_DESC(irq, "virq of the WLAN0 D11 MAC interrupt; 0 = from the DT (\"d11mac\"); up=0 to stay attached only");
static int irq_sts;
module_param(irq_sts, int, 0444);
MODULE_PARM_DESC(irq_sts, "virq of the WLAN0 M2M/BME (TX status) interrupt; 0 = from the DT (\"m2mdma\")");
static bool wls_up = true;
module_param_named(up, wls_up, bool, 0444);
MODULE_PARM_DESC(up, "bring the core up (wlc_up) after attach");
static bool scan;
module_param(scan, bool, 0444);
MODULE_PARM_DESC(scan, "run one scan after up and print the results");
static bool passive = true;
module_param(passive, bool, 0444);
MODULE_PARM_DESC(passive, "passive scan (no probe-request TX)");
static char *dumps = "";		/* this release blob registers almost no dumps */
module_param(dumps, charp, 0444);
MODULE_PARM_DESC(dumps, "core dump iovars printed after up and dump_ms after the scan starts");
static int dump_ms = 50;
module_param(dump_ms, int, 0444);
MODULE_PARM_DESC(dump_ms, "delay of the post-scan dump (0 = none)");
static bool evlog = true;
module_param(evlog, bool, 0644);
MODULE_PARM_DESC(evlog, "log core events");

static unsigned long wls_isr_count, wls_dpc_count;

/*
 * M2b: join an AP: ssid= at load, or later: echo SSID > /sys/module/wlshim/parameters/ssid.
 * Open unless pskfile= names a file holding the WPA2 passphrase (8..63 chars, or 64 hex digits):
 * then WPA2-PSK/CCMP with the core's internal supplicant (sup_wpa). The passphrase never goes
 * through a module parameter, is never printed (only its length) and is wiped after use.
 */
static char wls_ssid[33];
static char *pskfile = "";
module_param(pskfile, charp, 0444);
MODULE_PARM_DESC(pskfile, "file with the WPA2-PSK passphrase (e.g. /tmp/x.psk); empty = open AP");
static struct wlshim_info *wls_wl;

/* process context only. Returns 0 and fills pmk, or -errno (nothing secret logged). */
static int wls_read_psk(wsec_pmk_t *pmk)
{
	struct file *f;
	loff_t pos = 0;
	char *buf;
	ssize_t n;
	int i, err = 0;

	buf = kzalloc(128, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	f = filp_open(pskfile, O_RDONLY, 0);
	if (IS_ERR(f)) {
		kfree(buf);
		return PTR_ERR(f);
	}
	n = kernel_read(f, buf, 127, &pos);
	filp_close(f, NULL);
	if (n < 0) {
		err = n;
		goto out;
	}
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
		n--;
	for (i = 0; i < n; i++)
		if (buf[i] < 0x20 || buf[i] > 0x7e)
			err = -EINVAL;
	if (n == WSEC_MAX_PSK_LEN) {			/* 64 hex digits: the PMK itself */
		for (i = 0; i < n; i++)
			if (!isxdigit(buf[i]))
				err = -EINVAL;
		pmk->flags = 0;
	} else if (n >= WSEC_MIN_PSK_LEN && n < WSEC_MAX_PSK_LEN) {
		pmk->flags = WSEC_PASSPHRASE;
	} else {
		err = -EINVAL;
	}
	if (!err) {
		pmk->key_len = n;
		memcpy(pmk->key, buf, n);
	}
	wls_info("pskfile %s: %zd chars%s\n", pskfile, n, err ? " (rejected: 8..63 printable or 64 hex)" : "");
out:
	memzero_explicit(buf, 128);
	kfree(buf);
	return err;
}

static int wls_setvar_int(struct wlshim_info *wl, const char *name, int val)
{
	char b[32];
	size_t l = strlen(name) + 1;

	memcpy(b, name, l);
	memcpy(b + l, &val, sizeof(val));
	return wlc_ioctl(wl->wlc, WLC_SET_VAR, b, l + sizeof(val), NULL);
}

static void wls_join(struct wlshim_info *wl)
{
	wlc_ssid_t s;
	wsec_pmk_t pmk;
	bool psk = pskfile && pskfile[0];
	int v, e1, e2, e3, e4, e5 = 0, e6 = 0, err;

	memset(&s, 0, sizeof(s));
	memset(&pmk, 0, sizeof(pmk));
	s.SSID_len = strlen(wls_ssid);
	memcpy(s.SSID, wls_ssid, s.SSID_len);
	if (psk) {
		err = wls_read_psk(&pmk);
		if (err) {
			memzero_explicit(&pmk, sizeof(pmk));
			wls_err("join \"%s\": no usable passphrase (%d), not joining\n", wls_ssid, err);
			return;
		}
	}
	spin_lock_bh(&wl->lock);
	v = 1; e1 = wlc_ioctl(wl->wlc, WLC_SET_INFRA, &v, sizeof(v), NULL);
	v = 0; e2 = wlc_ioctl(wl->wlc, WLC_SET_AUTH, &v, sizeof(v), NULL);
	v = psk ? AES_ENABLED : 0;
	e3 = wlc_ioctl(wl->wlc, WLC_SET_WSEC, &v, sizeof(v), NULL);
	v = psk ? WPA2_AUTH_PSK : WPA_AUTH_DISABLED;
	e4 = wlc_ioctl(wl->wlc, WLC_SET_WPA_AUTH, &v, sizeof(v), NULL);
	if (psk) {
		e5 = wls_setvar_int(wl, "sup_wpa", 1);
		e6 = wlc_ioctl(wl->wlc, WLC_SET_WSEC_PMK, &pmk, sizeof(pmk), NULL);
	}
	memzero_explicit(&pmk, sizeof(pmk));
	err = wlc_ioctl(wl->wlc, WLC_SET_SSID, &s, sizeof(s), NULL);
	spin_unlock_bh(&wl->lock);
	wls_info("join \"%s\" %s: infra %d auth %d wsec %d wpa_auth %d sup_wpa %d pmk %d -> WLC_SET_SSID %d\n",
		 wls_ssid, psk ? "WPA2-PSK" : "open", e1, e2, e3, e4, e5, e6, err);
}
static int wls_ssid_set(const char *val, const struct kernel_param *kp)
{
	size_t n = strcspn(val, "\n");

	if (n > 32)
		return -EINVAL;
	memcpy(wls_ssid, val, n);
	wls_ssid[n] = 0;
	if (wls_wl && wls_wl->isup && !wls_wl->halted && n)
		wls_join(wls_wl);
	return 0;
}
static int wls_ssid_get(char *buf, const struct kernel_param *kp)
{
	return scnprintf(buf, PAGE_SIZE, "%s\n", wls_ssid);
}
static const struct kernel_param_ops wls_ssid_ops = { .set = wls_ssid_set, .get = wls_ssid_get };
module_param_cb(ssid, &wls_ssid_ops, NULL, 0644);
MODULE_PARM_DESC(ssid, "AP to join (writing it later joins it); WPA2-PSK if pskfile= is set");

static bool wls_pub_up(struct wlshim_info *wl)
{
	return *((u8 *)wl->pub + WLC_PUB_UP_OFF) != 0;
}

/* M2 TX debug: per line (0 = D11, 1 = sts) results of the two core ISR halves */
static unsigned long wls_isr_stat[2][4];	/* calls, wlc_isr, sts_xfer_isr, wantdpc */
static unsigned int wls_isr_log;

static irqreturn_t wlshim_isr(int irqn, void *data)
{
	struct wlshim_info *wl = data;
	bool want = false, ours, a, b;
	int line = irqn == wl->irq ? 0 : 1;
	unsigned long f;

	spin_lock_irqsave(&wl->isr_lock, f);
	a = wlc_isr(wl->wlc, &want);
	b = wlc_sts_xfer_isr(wl->wlc, &want);
	ours = a || b;
	wls_isr_stat[line][0]++;
	wls_isr_stat[line][1] += a;
	wls_isr_stat[line][2] += b;
	wls_isr_stat[line][3] += want;
	if (wls_isr_log < 20) {
		wls_isr_log++;
		pr_info("wlshim: isr %s: wlc_isr %d sts_xfer %d want %d\n", line ? "sts" : "d11", a, b,
			want);
	}
	if (ours) {
		wls_isr_count++;
		if (want) {
			wlc_isr_intrsoff(wl->wlc);
			if (!wl->resched)
				tasklet_schedule(&wl->dpc);
		}
	}
	spin_unlock_irqrestore(&wl->isr_lock, f);
	return ours ? IRQ_HANDLED : IRQ_NONE;
}

static void wlshim_dpc(struct tasklet_struct *t)
{
	struct wlshim_info *wl = from_tasklet(wl, t, dpc);
	unsigned long f;
	u32 n = 0;

	spin_lock_bh(&wl->lock);
	wls_dpc_count++;
	if (!wls_pub_up(wl) || wl->dying || wl->halted) {
		wl->resched = false;
		goto out;
	}
	if (wl->resched) {
		spin_lock_irqsave(&wl->isr_lock, f);
		wlc_intrsupd(wl->wlc);
		spin_unlock_irqrestore(&wl->isr_lock, f);
	}
	wl->resched = wlc_worklet(wl->wlc, true, &n);
	if (!wls_pub_up(wl)) {
		wl->resched = false;
		goto out;
	}
	if (wl->resched)
		tasklet_schedule(&wl->dpc);
	else
		wl_intrson(wl);
out:
	spin_unlock_bh(&wl->lock);
}

/* ---- core text dumps (the 'wl dump <name>' iovar): perimeter lock held ---- */
#define WLS_DUMP_BUF	(24 * 1024)
static char *wls_dump_buf;
static struct timer_list wls_dump_tmr;

static void wls_dump_one(struct wlshim_info *wl, const char *name, const char *tag)
{
	char *b = wls_dump_buf, *p, *nl;
	int n, err;

	n = scnprintf(b, WLS_DUMP_BUF, "dump") + 1;
	n += scnprintf(b + n, WLS_DUMP_BUF - n, "%s", name) + 1;
	memset(b + n, 0, WLS_DUMP_BUF - n);
	err = wlc_ioctl(wl->wlc, WLC_GET_VAR, b, WLS_DUMP_BUF, NULL);
	wls_info("---- dump %s [%s]: %d ----\n", name, tag, err);
	if (err)
		return;
	b[WLS_DUMP_BUF - 1] = 0;
	for (p = b; *p; p = nl + 1) {
		nl = strchr(p, '\n');
		if (nl)
			*nl = 0;
		if (*p)
			pr_info("wlsd %s\n", p);
		if (!nl)
			break;
	}
}

static void wls_dump_all(struct wlshim_info *wl, const char *tag)
{
	char names[96], *s = names, *n;

	if (!wls_dump_buf || !dumps || !*dumps)
		return;
	strscpy(names, dumps, sizeof(names));
	while ((n = strsep(&s, ",")) != NULL)
		if (*n)
			wls_dump_one(wl, n, tag);
}

static struct wlshim_info *wls_dump_wl;
static void wls_dump_tmr_fn(struct timer_list *t)
{
	struct wlshim_info *wl = wls_dump_wl;

	spin_lock(&wl->lock);		/* softirq: BHs already off */
	if (wl->isup && !wl->dying && !wl->halted)
		wls_dump_all(wl, "scan");
	spin_unlock(&wl->lock);
}

/* ---- scan test ---- */
#define WLS_SCAN_BUF	(48 * 1024)

static void wls_scan_dump(struct wlshim_info *wl)
{
	wl_scan_results_t *r = wl->scan_buf;
	u8 *p, *end;
	u32 i;
	int err;

	memset(r, 0, WL_SCAN_RESULTS_FIXED_SIZE);
	r->buflen = wl->scan_len;
	err = wlc_ioctl(wl->wlc, WLC_SCAN_RESULTS, r, wl->scan_len, NULL);
	if (err) {
		wls_err("WLC_SCAN_RESULTS: err %d\n", err);
		return;
	}
	wls_info("scan results: %u BSS (version %u, %u bytes)\n", r->count, r->version, r->buflen);
	p = (u8 *)r->bss_info;
	end = (u8 *)r + min_t(u32, r->buflen, wl->scan_len);
	for (i = 0; i < r->count && p + sizeof(wl_bss_info_t) <= end; i++) {
		wl_bss_info_t *b = (wl_bss_info_t *)p;
		char ssid[33];

		memcpy(ssid, b->SSID, min_t(u8, b->SSID_len, 32));
		ssid[min_t(u8, b->SSID_len, 32)] = 0;
		wls_info("  %pM ch %3u rssi %4d noise %4d cap %04x \"%s\"\n", &b->BSSID,
			 b->chanspec & 0xff, b->RSSI, b->phy_noise, b->capability, ssid);
		if (b->length < sizeof(wl_bss_info_t) || b->length > 4096)
			break;
		p += b->length;
	}
}

static void wls_scan_tmr_fn(struct timer_list *t)
{
	struct wlshim_info *wl = timer_container_of(wl, t, scan_tmr);

	spin_lock(&wl->lock);		/* softirq: BHs already off */
	if (wl->isup && !wl->dying)
		wls_scan_dump(wl);
	spin_unlock(&wl->lock);
}

static int wls_scan_start(struct wlshim_info *wl)
{
	wl_scan_params_v2_t sp;
	int err;

	memset(&sp, 0, sizeof(sp));
	memset(&sp.bssid, 0xff, sizeof(sp.bssid));
	sp.bss_type = DOT11_BSSTYPE_ANY;
	sp.scan_type = passive ? WL_SCANFLAGS_PASSIVE : 0;
	sp.nprobes = sp.active_time = sp.passive_time = sp.home_time = -1;
	sp.version = WL_SCAN_PARAMS_VERSION_V2;
	sp.length = WL_SCAN_PARAMS_FIXED_SIZE_V2;
	err = wlc_ioctl(wl->wlc, WLC_SCAN, &sp, WL_SCAN_PARAMS_FIXED_SIZE_V2, NULL);
	if (err) {
		wls_info("WLC_SCAN (v2 params): err %d, retrying with v1 params\n", err);
		err = wlc_ioctl(wl->wlc, WLC_SCAN, &sp, WL_SCAN_PARAMS_FIXED_SIZE_V1, NULL);
	}
	return err;
}

/* core -> glue: one event (wlc_event_t; the wl_event_msg_t starts at +16, in host order) */
void wl_event(struct wlshim_info *wl, char *ifname, void *e)
{
	u32 *m = (u32 *)((u8 *)e + 16);
	u32 type = m[1], status = m[2], reason = m[3];

	if (evlog) {
		switch (type) {		/* join/key events always, the rest rate-limited */
		case WLC_E_SET_SSID: case WLC_E_AUTH: case WLC_E_DEAUTH: case WLC_E_DEAUTH_IND:
		case WLC_E_ASSOC: case WLC_E_REASSOC: case WLC_E_DISASSOC: case WLC_E_DISASSOC_IND:
		case WLC_E_LINK: case WLC_E_EAPOL_MSG: case WLC_E_PSK_SUP:
			pr_info(WLSHIM_NAME ": event %u status %u reason %u flags %#x\n", type, status,
				reason, *(u16 *)((u8 *)e + 18));
			break;
		case WLC_E_TXFAIL: case 124:	/* CCA_CHAN_QUAL: too frequent to log */
			break;
		default:
			pr_info_ratelimited(WLSHIM_NAME ": event %u status %u reason %u\n", type,
					    status, reason);
		}
	}
	if (type == WLC_E_LINK)
		wlshim_net_link(wl, *(u16 *)((u8 *)e + 18) & WLC_EVENT_MSG_LINK);
	wlshim_cfg_event(wl, e);
	if (type == WLC_E_SCAN_COMPLETE && wl->scan_pending) {
		wl->scan_pending = false;
		mod_timer(&wl->scan_tmr, jiffies + 1);	/* fetch results outside the event path */
	}
}

void wlshim_run_start(struct wlshim_info *wl)
{
	int err;

	tasklet_setup(&wl->dpc, wlshim_dpc);
	timer_setup(&wl->scan_tmr, wls_scan_tmr_fn, 0);
	timer_setup(&wls_dump_tmr, wls_dump_tmr_fn, 0);
	wls_dump_wl = wl;
	wls_dump_buf = kmalloc(WLS_DUMP_BUF, GFP_KERNEL);
	if (!wls_up)
		return;
	/* virqs from the DT node by name (fwnode_irq_get_byname is a plain export; it creates the
	 * mapping if nothing has yet); irq=/irq_sts= override */
	if (irq <= 0 && wl->dev->of_node) {
		irq = fwnode_irq_get_byname(of_fwnode_handle(wl->dev->of_node), "d11mac");
		wls_info("DT irq \"d11mac\": %d\n", irq);
	}
	if (irq_sts <= 0 && wl->dev->of_node) {
		irq_sts = fwnode_irq_get_byname(of_fwnode_handle(wl->dev->of_node), "m2mdma");
		wls_info("DT irq \"m2mdma\": %d\n", irq_sts);
	}
	if (irq <= 0) {
		wls_info("no D11 irq: staying attached, not bringing the core up\n");
		return;
	}
	err = request_irq(irq, wlshim_isr, 0, WLSHIM_NAME, wl);
	if (err) {
		wls_err("request_irq(%d): %d\n", irq, err);
		return;
	}
	wl->irq = irq;
	wl->irq_on = true;
	if (irq_sts > 0) {
		err = request_irq(irq_sts, wlshim_isr, 0, WLSHIM_NAME "-sts", wl);
		if (err) {
			wls_err("request_irq(sts %d): %d\n", irq_sts, err);
			return;
		}
		wl->irq_sts = irq_sts;
		wl->irq_sts_on = true;
	} else {
		wls_info("no irq_sts= given: TX status will not be delivered (scan passively)\n");
	}

	spin_lock_bh(&wl->lock);
	err = wlc_up(wl->wlc);
	wl->isup = !err && wls_pub_up(wl);
	spin_unlock_bh(&wl->lock);
	wls_info("wlc_up: %d (pub->up %d), sih bustype %u\n", err, wls_pub_up(wl),
		 ((u32 *)wl->sih)[1]);
	if (wl->isup) {
		spin_lock_bh(&wl->lock);
		wls_dump_all(wl, "up");
		spin_unlock_bh(&wl->lock);
	}
	if (wl->isup) {
		wls_wl = wl;
		err = wlshim_net_attach(wl, NULL);
		if (err)
			wls_err("netdev: %d\n", err);
		if (wls_ssid[0]) {
			wls_join(wl);
			return;
		}
	}
	if (!wl->isup || !scan)
		return;

	wl->scan_len = WLS_SCAN_BUF;
	wl->scan_buf = kzalloc(wl->scan_len, GFP_KERNEL);
	if (!wl->scan_buf)
		return;
	spin_lock_bh(&wl->lock);
	wl->scan_pending = true;
	err = wls_scan_start(wl);
	if (err)
		wl->scan_pending = false;
	else if (dump_ms > 0)
		mod_timer(&wls_dump_tmr, jiffies + msecs_to_jiffies(dump_ms));
	spin_unlock_bh(&wl->lock);
	wls_info("scan started (%s): %d\n", passive ? "passive" : "active", err);
}

void wlshim_run_stop(struct wlshim_info *wl)
{
	int err;

	wls_wl = NULL;
	wlshim_net_detach(wl);

	spin_lock_bh(&wl->lock);
	wl->scan_pending = false;
	if (wl->isup) {
		err = wlc_down(wl->wlc);
		wl->isup = false;
		spin_unlock_bh(&wl->lock);
		wls_info("wlc_down: %d\n", err);
	} else {
		spin_unlock_bh(&wl->lock);
	}
	timer_delete_sync(&wl->scan_tmr);
	timer_delete_sync(&wls_dump_tmr);
	kfree(wls_dump_buf);
	wls_dump_buf = NULL;
	if (wl->irq_sts_on) {
		free_irq(wl->irq_sts, wl);
		wl->irq_sts_on = false;
	}
	if (wl->irq_on) {
		free_irq(wl->irq, wl);
		wl->irq_on = false;
	}
	tasklet_kill(&wl->dpc);
	kfree(wl->scan_buf);
	wl->scan_buf = NULL;
	wls_info("irqs %lu, dpc runs %lu\n", wls_isr_count, wls_dpc_count);
	wls_info("isr d11: calls %lu wlc_isr %lu sts %lu want %lu | sts: calls %lu wlc_isr %lu sts %lu want %lu\n",
		 wls_isr_stat[0][0], wls_isr_stat[0][1], wls_isr_stat[0][2], wls_isr_stat[0][3],
		 wls_isr_stat[1][0], wls_isr_stat[1][1], wls_isr_stat[1][2], wls_isr_stat[1][3]);
}
