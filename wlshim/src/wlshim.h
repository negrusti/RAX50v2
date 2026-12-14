/* SPDX-License-Identifier: ISC */
/* wlshim: private definitions shared by the shim's own sources (no Broadcom headers here) */
#ifndef _WLSHIM_H_
#define _WLSHIM_H_

#include <linux/types.h>
#include <linux/spinlock.h>
#include <linux/timer.h>
#include <linux/device.h>
#include <linux/atomic.h>
#include <linux/interrupt.h>

/* M2 run control (wlshim_run.c) */
struct wlshim_info;
void wlshim_run_start(struct wlshim_info *wl);
void wlshim_run_stop(struct wlshim_info *wl);

#define WLSHIM_NAME	"wlshim"
#define wls_info(fmt, ...)	pr_info(WLSHIM_NAME ": " fmt, ##__VA_ARGS__)
#define wls_err(fmt, ...)	pr_err(WLSHIM_NAME ": " fmt, ##__VA_ARGS__)

/* The wl_info handle the closed core passes back to every glue call. The core treats it as
 * opaque (WL_SHIM_ABI.md 3.3), so the layout is ours. */
struct wlshim_info {
	unsigned int	unit;
	void		*pub;		/* wlc_pub_t * (closed) */
	void		*wlc;		/* wlc_info_t * (closed) */
	void		*osh;		/* osl_t * */
	void		*sih;		/* si_t *, from pub after attach */
	struct device	*dev;
	void __iomem	*regs;
	int		irq;
	spinlock_t	lock;		/* perimeter lock (WL_LOCK) */
	spinlock_t	isr_lock;	/* intrsoff/on */
	atomic_t	callbacks;	/* armed timers */
	bool		dying;		/* detach in progress: timers neither run nor re-arm */
	/* M2: interrupt, up/down, DPC */
	bool		irq_on;		/* request_irq done */
	int		irq_sts;	/* M2M/BME (sts_xfer: TX status) interrupt, GIC SPI 45 */
	bool		irq_sts_on;
	bool		isup;		/* wlc_up succeeded */
	bool		resched;	/* DPC asked to run again (stock wl->resched) */
	unsigned int	fatal;		/* wl_fatal_error count */
	bool		halted;		/* too many fatal errors: irq masked, DPC/timers idle */
	struct tasklet_struct dpc;
	/* scan test */
	void		*scan_buf;
	unsigned int	scan_len;
	bool		scan_pending;
	struct timer_list scan_tmr;
	struct list_head timers;
	char		ifname[16];
	/* M2b: network interface (wlshim_net.c) */
	struct net_device *ndev;
};

/* M2b network interface (wlshim_net.c) */
int wlshim_net_attach(struct wlshim_info *wl, const u8 *mac);
void wlshim_net_detach(struct wlshim_info *wl);
struct wireless_dev;
struct net_device *wlshim_net_create(struct wlshim_info *wl, const char *name, unsigned char assign,
				     const u8 *mac, struct wireless_dev *wdev, bool rtnl);
void wlshim_net_destroy(struct wlshim_info *wl, bool rtnl);
void wlshim_net_free(struct wlshim_info *wl);
void wlshim_net_link(struct wlshim_info *wl, bool up);

/* M3a cfg80211 (wlshim_cfg.c) */
struct net_device;
int wlshim_cfg_attach(struct wlshim_info *wl, const u8 *mac);
struct wireless_dev *wlshim_cfg_new_wdev(struct wlshim_info *wl, int iftype);
void wlshim_cfg_set_ndev(struct wlshim_info *wl, struct net_device *dev);
int wlshim_cfg_set_mac(struct wlshim_info *wl, const u8 *mac, u8 *cur);
void wlshim_cfg_stop(struct wlshim_info *wl);
void wlshim_cfg_detach(struct wlshim_info *wl);
void wlshim_cfg_free(struct wlshim_info *wl);
void wlshim_cfg_event(struct wlshim_info *wl, void *e);

/* osl hooks owned by the shim */
void wlshim_osl_set_dev(void *osh, struct device *dev);
extern struct device *wlshim_dmadev;

/* nvram (board vars from /lib/firmware/wlshim/<board>.nvm) */
int wlshim_nvram_load(struct device *dev, const char *fw);
void wlshim_nvram_free(void);

/* log one line the first time a stub is reached */
void wlshim_stub_hit(const char *name);

#endif /* _WLSHIM_H_ */
