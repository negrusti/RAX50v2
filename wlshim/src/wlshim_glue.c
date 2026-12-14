// SPDX-License-Identifier: ISC
/*
 * wlshim glue: the functions the closed wl core calls back into the (replaced) wl_linux.c glue.
 * Reference: the blob's own closed glue (bsp419/glue_closed_decomp.c). M1 implements what
 * wlc_attach and the init path need; the rest log once and return the "feature off" value.
 */
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/jiffies.h>
#include <linux/timer.h>
#include "wlshim.h"
#include "wl_entries.h"		/* calls into the ARM blob go through Thumb->ARM entry veneers */

/* closed core API (opaque handles) */
void *wlc_attach(void *wl, u16 vendor, u16 device, unsigned int unit, unsigned int iomode,
		 void *osh, void __iomem *regsva, unsigned int bustype, void *btparam,
		 unsigned int *perr);
unsigned int wlc_detach(void *wlc);
void *wlc_pub(void *wlc);
u32 wlc_intrsoff(void *wlc);
void wlc_intrson(void *wlc);
void wlc_intrsrestore(void *wlc, u32 macintmask);
void wlc_reset(void *wlc);
int wlc_init(void *wlc);
int wlc_up(void *wlc);
unsigned int wlc_down(void *wlc);

/* rebuilt hnd (Thumb, direct calls) */
u32 si_pmu_chipcontrol(void *sih, unsigned int reg, u32 mask, u32 val);
unsigned int si_backplane_access(void *sih, unsigned int addr, unsigned int size, unsigned int *val,
				 bool read);
int bcm_bprintf(void *b, const char *fmt, ...);
void linux_pktfree(void *osh, void *p, bool docb, bool send);

#define STUB0(name)  long name(void); long name(void) { wlshim_stub_hit(#name); return 0; }
#define STUBM1(name) long name(void); long name(void) { wlshim_stub_hit(#name); return -1; }

/* ---- timers (wl_timer_t is opaque to the core) ---- */
struct wl_timer {
	struct timer_list	t;
	struct wlshim_info	*wl;
	void			(*fn)(void *arg);	/* ARM code in the blob: called by pointer */
	void			*arg;
	unsigned int		ms;
	bool			periodic;
	bool			set;
	struct list_head	node;
};

static DEFINE_SPINLOCK(wls_hw_lock);		/* pmu / backplane helpers */

static void wl_timer_fn(struct timer_list *tl)
{
	struct wl_timer *t = timer_container_of(t, tl, t);
	struct wlshim_info *wl = t->wl;

	spin_lock(&wl->lock);			/* softirq context: BHs already off */
	if (t->set && !wl->dying && !wl->halted) {
		if (t->periodic) {
			mod_timer(&t->t, jiffies + 1 + msecs_to_jiffies(t->ms));
			atomic_inc(&wl->callbacks);
		} else {
			t->set = false;
		}
		t->fn(t->arg);
	}
	atomic_dec(&wl->callbacks);
	spin_unlock(&wl->lock);
}

struct wl_timer *wl_init_timer(struct wlshim_info *wl, void (*fn)(void *), void *arg,
			       const char *name)
{
	struct wl_timer *t = kzalloc(sizeof(*t), GFP_ATOMIC);

	if (!t)
		return NULL;
	timer_setup(&t->t, wl_timer_fn, 0);
	t->wl = wl;
	t->fn = fn;
	t->arg = arg;
	list_add(&t->node, &wl->timers);
	return t;
}

void wl_add_timer(struct wlshim_info *wl, struct wl_timer *t, unsigned int ms, int periodic)
{
	t->ms = ms;
	t->periodic = periodic != 0;
	if (t->set || wl->dying)
		return;
	t->set = true;
	atomic_inc(&wl->callbacks);
	mod_timer(&t->t, ms ? jiffies + 1 + msecs_to_jiffies(ms) : jiffies);
}

bool wl_del_timer(struct wlshim_info *wl, struct wl_timer *t)
{
	if (!t->set)
		return true;
	t->set = false;
	if (timer_delete(&t->t))
		atomic_dec(&wl->callbacks);
	return true;
}

/* May run from the timer's own callback (under wl->lock): unlink now, free at detach. */
void wl_free_timer(struct wlshim_info *wl, struct wl_timer *t)
{
	wl_del_timer(wl, t);
	t->fn = NULL;
}

/* Before wlc_detach: no timer callback runs after this returns (wl->dying already set). */
void wlshim_timers_stop(struct wlshim_info *wl)
{
	struct wl_timer *t;

	list_for_each_entry(t, &wl->timers, node)
		timer_delete_sync(&t->t);
}

void wlshim_timers_free(struct wlshim_info *wl)
{
	struct wl_timer *t, *n;

	list_for_each_entry_safe(t, n, &wl->timers, node) {
		timer_delete_sync(&t->t);
		list_del(&t->node);
		kfree(t);
	}
}

/* wl_tmr: { wlc, wl_timer }; the core reads both words. Mirrors the closed version:
 * wlc->osh at +4, wlc->wl at +8. */
struct wl_tmr { void *wlc; struct wl_timer *timer; };

struct wl_tmr *wl_init_tmr(void *wlc, void (*fn)(void *), void *arg, const char *name)
{
	struct wlshim_info *wl = *(struct wlshim_info **)((u8 *)wlc + 8);
	struct wl_tmr *r = kzalloc(sizeof(*r), GFP_ATOMIC);

	if (!r)
		return NULL;
	r->wlc = wlc;
	r->timer = wl_init_timer(wl, fn, arg, name);
	if (!r->timer) {
		kfree(r);
		return NULL;
	}
	return r;
}

/* ---- interrupts ---- */
u32 wl_intrsoff(struct wlshim_info *wl)
{
	unsigned long f;
	u32 r = 0;

	spin_lock_irqsave(&wl->isr_lock, f);
	if (wl->wlc)
		r = wlc_intrsoff(wl->wlc);
	spin_unlock_irqrestore(&wl->isr_lock, f);
	return r;
}

void wl_intrson(struct wlshim_info *wl)
{
	unsigned long f;

	spin_lock_irqsave(&wl->isr_lock, f);
	if (wl->wlc)
		wlc_intrson(wl->wlc);
	spin_unlock_irqrestore(&wl->isr_lock, f);
}

void wl_intrsrestore(struct wlshim_info *wl, u32 mask)
{
	unsigned long f;

	spin_lock_irqsave(&wl->isr_lock, f);
	if (wl->wlc)
		wlc_intrsrestore(wl->wlc, mask);
	spin_unlock_irqrestore(&wl->isr_lock, f);
}

/* ---- lifecycle ---- */
int wl_reset(struct wlshim_info *wl)
{
	u32 m = wl_intrsoff(wl);

	wlc_reset(wl->wlc);
	wl_intrsrestore(wl, m);
	return 0;
}

void wl_init(struct wlshim_info *wl)
{
	wl_reset(wl);
	wlc_init(wl->wlc);
}

int wl_up(struct wlshim_info *wl)
{
	return wlc_up(wl->wlc);
}

void wl_down(struct wlshim_info *wl)
{
	if (wl->wlc)
		wlc_down(wl->wlc);
}

void wl_fatal_error(struct wlshim_info *wl, int rc)
{
	wls_err("fatal error %d reported by the core (#%u)\n", rc, ++wl->fatal);
	/* the core reinitializes after each one; a stuck MAC turns that into a storm */
	if (wl->fatal >= 3 && !wl->halted) {
		wl->halted = true;
		if (wl->irq_on)
			disable_irq_nosync(wl->irq);
		if (wl->irq_sts_on)
			disable_irq_nosync(wl->irq_sts);
		wls_err("halting after %u fatal errors: irq masked, DPC and timers stopped\n", wl->fatal);
	}
}

int wl_dump_ver(struct wlshim_info *wl, void *b)
{
	return bcm_bprintf(b, "wl%d: wlshim (17.10.188.6401 r808804 blob)\n", wl->unit);
}

char *wl_ifname(struct wlshim_info *wl, void *wlif)
{
	return wl->ifname;		/* M1: no secondary interfaces */
}

/* ---- hardware helpers ---- */
u32 wl_pmu_access(struct wlshim_info *wl, unsigned int reg, u32 mask, u32 val)
{
	unsigned long f;
	u32 r;

	if (!wl->sih)
		return 0;
	spin_lock_irqsave(&wls_hw_lock, f);
	r = si_pmu_chipcontrol(wl->sih, reg, mask, val);
	spin_unlock_irqrestore(&wls_hw_lock, f);
	return r;
}

u32 wl_backplane_read(struct wlshim_info *wl, unsigned int addr)
{
	unsigned int v = 0;
	unsigned long f;

	if (!wl->sih)
		return 0;
	spin_lock_irqsave(&wls_hw_lock, f);
	si_backplane_access(wl->sih, addr, 4, &v, true);
	spin_unlock_irqrestore(&wls_hw_lock, f);
	return v;
}

void wl_backplane_write(struct wlshim_info *wl, unsigned int addr, u32 val)
{
	unsigned int v = val;
	unsigned long f;

	if (!wl->sih)
		return;
	spin_lock_irqsave(&wls_hw_lock, f);
	si_backplane_access(wl->sih, addr, 4, &v, false);
	spin_unlock_irqrestore(&wls_hw_lock, f);
}

/* no PCIe BARs on the integrated core */
void *wl_pcie_bar1(struct wlshim_info *wl, unsigned int *size) { *size = 0; return NULL; }
void *wl_pcie_bar2(struct wlshim_info *wl, unsigned int *size) { *size = 0; return NULL; }
STUBM1(wl_osl_pcie_rc)

int wl_alloc_dma_resources(void) { return 1; }
int wl_max_if_reached(void) { return 0; }

/* data path (wl_sendup, wl_cfp_sendup, wl_txflowcontrol, ...): wlshim_net.c */

/* wl_event: src/wlshim_run.c */
STUB0(wl_monitor)
STUB0(wl_set_monitor)
STUB0(wl_add_if)		/* NULL: no extra interfaces in M1 */
STUB0(wl_del_if)
STUB0(wl_bsscfg_get_netdev)
STUB0(wlc_get_wlif_wdsindex)
STUB0(wl_sched_macdbg_dump)
STUB0(wl_set_extended_ops_support)
STUB0(wl_cfg80211_trace_set)
STUB0(wl_cfg80211_register_notifier)
STUB0(wl_cfg80211_unregister_notifier)
STUBM1(wl_handle_blog_sinit)	/* -1: no blog flow cache (closed: blog disabled path) */
STUB0(wl_pktfwd_sys_init)
STUB0(wl_pktfwd_sys_fini)
STUB0(wl_pktfwd_request)
STUB0(wl_pktfwd_lut_del)
STUB0(wl_pktfwd_update_link_credits)
STUB0(wl_gas_free)
STUB0(wl_gas_get_etheraddr)
STUB0(wl_gas_get_gasEventCallback)
STUB0(wl_gas_malloc)
STUB0(wl_gas_start_eventq)
STUB0(wl_gas_stop_eventq)
STUB0(wl_gas_tx_actframe)
