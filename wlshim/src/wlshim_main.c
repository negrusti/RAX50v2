// SPDX-License-Identifier: ISC
/*
 * wlshim: runs Broadcom's closed 4.19 NIC-mode wl core (BCM63178/6750 integrated WLAN0, D11 rev 130,
 * ACPHY rev 51) on a mainline kernel.
 *
 * The module links the blob, whose license is Proprietary, so it is tagged that way and uses plain
 * EXPORT_SYMBOL interfaces only. It therefore does not bind as a platform driver; it looks up the
 * "brcm,bcm63178-wlan" DT device and uses its resources and DMA setup directly.
 *
 * M1: osl_attach -> wlc_attach, report, wlc_detach on unload. No interrupts, no netdev yet.
 */
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/io.h>
#include <linux/pci.h>
#include <linux/dma-mapping.h>
#include <linux/slab.h>
#include "wlshim.h"
#include "wl_entries.h"

#define BCM_VENDOR		0x14e4
#define EMBEDDED_2x2AX_ID	0xf6ca	/* 63178 integrated 2x2 ax: siutils switches PCI -> SI bus */
#define PCI_BUS			1

void *wlc_attach(void *wl, u16 vendor, u16 device, unsigned int unit, unsigned int iomode,
		 void *osh, void __iomem *regsva, unsigned int bustype, void *btparam,
		 unsigned int *perr);
unsigned int wlc_detach(void *wlc);
void *wlc_pub(void *wlc);

void *osl_attach(void *pdev, unsigned int bustype, bool pkttag);
void osl_detach(void *osh);
void wlshim_compat_init(void);
void wlshim_timers_free(struct wlshim_info *wl);
void wlshim_timers_stop(struct wlshim_info *wl);
void wlshim_dma_free_flush(void);

static char *nvram = "wlshim/RAX50v2.nvm";
module_param(nvram, charp, 0444);
MODULE_PARM_DESC(nvram, "board vars file under /lib/firmware (stock /etc/wlan/nvram/<board>.nvm)");

/* Stock BSP (CONFIG_BCM_GLB_COHERENCY, ubus_master_remap_port(12)) runs the WiFi UBUS master
 * coherent: decode_cfg ctrl bits 5:4 = 2 (cache sel = cfg reg), cache_cfg = 1. Mainline leaves
 * ctrl 4 / cache_cfg 0. The blob is built for coherent DMA (OSL_CACHE_COHERENT); by default the
 * shim does the cache maintenance instead (wlshim_v2p), coherent=1 switches the port like stock. */
static bool coherent;
module_param(coherent, bool, 0444);
MODULE_PARM_DESC(coherent, "set the WiFi UBUS master coherent like the stock BSP (else: software cache maintenance)");
#define WLS_UBUS_WIFI_DCFG	0x83050a00	/* +0 ctrl, +4 cache_cfg */
extern bool wlshim_dma_coherent;
static void __iomem *wls_dcfg;
static u32 wls_dcfg_save[2];

static void wls_ubus_coherent(bool on)
{
	if (on) {
		wls_dcfg = ioremap(WLS_UBUS_WIFI_DCFG, 8);
		if (!wls_dcfg) {
			wls_err("cannot map UBUS WiFi decode_cfg; staying non-coherent\n");
			return;
		}
		wls_dcfg_save[0] = readl(wls_dcfg);
		wls_dcfg_save[1] = readl(wls_dcfg + 4);
		writel(1, wls_dcfg + 4);
		writel((wls_dcfg_save[0] & ~0x30) | 0x20, wls_dcfg);
		wlshim_dma_coherent = true;
		wls_info("UBUS WiFi decode_cfg ctrl %#x cache_cfg %#x -> %#x %#x (coherent DMA)\n",
			 wls_dcfg_save[0], wls_dcfg_save[1], readl(wls_dcfg), readl(wls_dcfg + 4));
	} else if (wls_dcfg) {
		writel(wls_dcfg_save[0], wls_dcfg);
		writel(wls_dcfg_save[1], wls_dcfg + 4);
		iounmap(wls_dcfg);
		wls_dcfg = NULL;
		wlshim_dma_coherent = false;
	}
}

/* wlc_pub_t (closed): sih at +220, as the closed glue reads it (wl_pmu_access) */
#define WLC_PUB_SIH_OFF		220

static struct wlshim_info wls;
static struct pci_dev *wls_fpdev;	/* stand-in for the 4.19 BSP's pseudo-PCIe device */

static struct resource *wls_mem_resource(struct platform_device *pdev)
{
	struct resource *first = NULL;
	unsigned int i;

	for (i = 0; i < pdev->num_resources; i++) {
		struct resource *r = &pdev->resource[i];

		if (resource_type(r) != IORESOURCE_MEM)
			continue;
		if (r->name && !strcmp(r->name, "wlan"))
			return r;
		if (!first)
			first = r;
	}
	return first;
}

static int __init wlshim_init(void)
{
	struct wlshim_info *wl = &wls;
	struct platform_device *pdev;
	struct device_node *np;
	struct resource *res;
	unsigned int err = 0;
	struct device *dev;
	u32 chipid;
	int ret;

	wlshim_compat_init();

	np = of_find_compatible_node(NULL, NULL, "brcm,bcm63178-wlan");
	if (!np)
		return -ENODEV;
	pdev = of_find_device_by_node(np);	/* reference kept for the module's lifetime */
	if (!pdev)
		return -ENODEV;
	if (pdev->dev.driver) {
		wls_err("%s is bound to %s; unload that first\n", dev_name(&pdev->dev),
			pdev->dev.driver->name);
		return -EBUSY;
	}
	dev = &pdev->dev;
	res = wls_mem_resource(pdev);
	if (!res)
		return -ENODEV;

	wl->dev = dev;
	wl->irq = -1;			/* M1: no interrupts */
	spin_lock_init(&wl->lock);
	spin_lock_init(&wl->isr_lock);
	atomic_set(&wl->callbacks, 0);
	INIT_LIST_HEAD(&wl->timers);
	snprintf(wl->ifname, sizeof(wl->ifname), "wl%u", wl->unit);

	ret = dma_set_mask(dev, DMA_BIT_MASK(32));
	if (!ret)
		ret = dma_set_coherent_mask(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	wl->regs = ioremap(res->start, resource_size(res));
	if (!wl->regs)
		return -ENOMEM;
	chipid = readl(wl->regs);
	wls_info("WLAN0 %pR chipid 0x%08x (chip %u rev %u)\n", res, chipid, chipid & 0xffff,
		 (chipid >> 16) & 0xf);

	ret = wlshim_nvram_load(dev, nvram);
	if (ret)
		goto err_map;

	/* siutils reads the backplane base with pci_resource_start(sdh, 0) on EMBEDDED_2x2AX */
	wls_fpdev = kzalloc(sizeof(*wls_fpdev), GFP_KERNEL);
	if (!wls_fpdev) {
		ret = -ENOMEM;
		goto err_nv;
	}
	wls_fpdev->vendor = BCM_VENDOR;
	wls_fpdev->device = EMBEDDED_2x2AX_ID;
	wls_fpdev->resource[0].start = res->start;
	wls_fpdev->resource[0].end = res->end;
	wls_fpdev->resource[0].flags = IORESOURCE_MEM;

	wl->osh = osl_attach(wls_fpdev, PCI_BUS, true);
	if (!wl->osh) {
		ret = -ENOMEM;
		goto err_pd;
	}
	wlshim_osl_set_dev(wl->osh, dev);
	if (coherent)
		wls_ubus_coherent(true);

	wls_info("wlc_attach...\n");
	wl->wlc = wlc_attach(wl, BCM_VENDOR, EMBEDDED_2x2AX_ID, wl->unit, 0 /* DMA, no CT */,
			     wl->osh, wl->regs, PCI_BUS, wls_fpdev, &err);
	if (!wl->wlc) {
		wls_err("wlc_attach failed: err %u\n", err);
		ret = -ENODEV;
		goto err_osl;
	}
	wl->pub = wlc_pub(wl->wlc);
	wl->sih = *(void **)((u8 *)wl->pub + WLC_PUB_SIH_OFF);
	wls_info("wlc_attach ok: wlc %p pub %p sih %p\n", wl->wlc, wl->pub, wl->sih);
	wlshim_run_start(wl);		/* M2: irq, up, scan; failures are logged, attach stays */
	return 0;

err_osl:
	wlshim_timers_free(wl);
	wlshim_dma_free_flush();
	osl_detach(wl->osh);
	wls_ubus_coherent(false);
err_pd:
	kfree(wls_fpdev);
err_nv:
	wlshim_nvram_free();
err_map:
	iounmap(wl->regs);
	return ret;
}

static void __exit wlshim_exit(void)
{
	struct wlshim_info *wl = &wls;

	wlshim_run_stop(wl);		/* down, free_irq, kill DPC: before the timers stop */

	/* wlc_detach frees coherent DMA memory (vunmap on this non-coherent SoC), so it must run
	 * in process context with IRQs on, like the stock wl_free: quiesce the timers instead of
	 * holding the perimeter lock. The IRQ is already freed (wlshim_run_stop). */
	spin_lock_bh(&wl->lock);
	wl->dying = true;
	spin_unlock_bh(&wl->lock);
	wlshim_timers_stop(wl);
	wlc_detach(wl->wlc);
	wlshim_timers_free(wl);
	wlshim_dma_free_flush();
	osl_detach(wl->osh);
	wlshim_net_free(wl);
	wls_ubus_coherent(false);
	kfree(wls_fpdev);
	wlshim_nvram_free();
	iounmap(wl->regs);
	wls_info("detached\n");
}

module_init(wlshim_init);
module_exit(wlshim_exit);
MODULE_DESCRIPTION("Shim for the Broadcom wl NIC core on BCM63178/6750 WLAN0");
/* contains Broadcom's closed wl core (its .modinfo says Proprietary); the rest is ISC */
MODULE_LICENSE("Proprietary");
