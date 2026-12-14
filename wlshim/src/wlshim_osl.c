// SPDX-License-Identifier: ISC
/*
 * wlshim osl: the subset of Broadcom's linux_osl.c / linux_pkt.c (GPL, impl87) that the closed core
 * and the rebuilt hnd code import, re-implemented for 7.4 with bskb packets and non-coherent
 * streaming DMA (the WLAN UBUS master is not coherent on mainline: decode_cfg cache_cfg = 0).
 */
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/delay.h>
#include <linux/random.h>
#include <linux/dma-mapping.h>
#include <linux/mm.h>
#include <linux/jiffies.h>
#include <linux/pci.h>
#include <linux/skbuff.h>
#include <linux/netdevice.h>

#include <typedefs.h>
#include <bcmdefs.h>
#include <osl.h>
#include <bcmutils.h>
#include <pcicfg.h>

#include "wlshim.h"

#define OS_HANDLE_MAGIC		0x1234abcd

struct osl_info {
	osl_pubinfo_t	pub;		/* must stay first: the core reads it inline */
	uint		magic;
	void		*pdev;		/* fake pci_dev handed to siutils as sdh */
	struct device	*dev;		/* the platform device, for DMA */
	uint		bustype;
	uint32		flags;
	atomic_t	malloced;
	atomic_t	pktalloced;
	uint		failed;
};

struct device *wlshim_dmadev;

/* data the core and hnd reference */
uint32 g_assert_type = 1;		/* 1: no panic on ASSERT, just log */

osl_t *osl_attach(void *pdev, uint bustype, bool pkttag)
{
	osl_t *osh = kzalloc(sizeof(*osh), GFP_KERNEL);

	if (!osh)
		return NULL;
	osh->pub.pkttag = pkttag;
	osh->magic = OS_HANDLE_MAGIC;
	osh->pdev = pdev;
	osh->bustype = bustype;
	atomic_set(&osh->malloced, 0);
	atomic_set(&osh->pktalloced, 0);
	return osh;
}

void wlshim_osl_set_dev(void *h, struct device *dev)
{
	osl_t *osh = h;

	osh->dev = dev;
	wlshim_dmadev = dev;
}

void osl_detach(osl_t *osh)
{
	if (!osh)
		return;
	if (atomic_read(&osh->malloced) || atomic_read(&osh->pktalloced))
		wls_err("osl_detach: leak: %d bytes, %d packets\n",
			atomic_read(&osh->malloced), atomic_read(&osh->pktalloced));
	kfree(osh);
}

void osl_flag_set(osl_t *osh, uint32 mask) { osh->flags |= mask; }
void osl_flag_clr(osl_t *osh, uint32 mask) { osh->flags &= ~mask; }
bool osl_is_flag_set(osl_t *osh, uint32 mask) { return osh->flags & mask; }

/* ---- memory ---- */
void *osl_malloc(osl_t *osh, uint size)
{
	void *p = kmalloc(size, (in_atomic() || irqs_disabled()) ? GFP_ATOMIC : GFP_KERNEL);

	if (!p) {
		pr_warn("wlshim: osl_malloc(%u) failed [%pS]\n", size, __builtin_return_address(0));
		if (osh)
			osh->failed++;
		return NULL;
	}
	if (osh)
		atomic_add(size, &osh->malloced);
	return p;
}

void *osl_mallocz(osl_t *osh, uint size)
{
	void *p = osl_malloc(osh, size);

	if (p)
		memset(p, 0, size);
	return p;
}

void osl_mfree(osl_t *osh, void *addr, uint size)
{
	if (!addr)
		return;
	if (osh)
		atomic_sub(size, &osh->malloced);
	kfree(addr);
}

uint osl_malloced(osl_t *osh) { return atomic_read(&osh->malloced); }
uint osl_malloc_failed(osl_t *osh) { return osh->failed; }

/* ---- DMA ---- */
static void wls_dma_free_drain(void);

/* Coherent allocations. On this non-coherent SoC dma_alloc_coherent returns uncached memory
 * remapped into the vmalloc area. Broadcom's hnddma still "maps" its rings and flushes or
 * invalidates descriptors as if they were cacheable (their 4.19 kernel hands out cached rings),
 * so those calls are recognised here and turned into no-ops. */
struct wls_coh { struct list_head node; void *va; dma_addr_t pa; uint size; };
static LIST_HEAD(wls_coh_list);		/* the D11 core alone allocates 80+ rings */
static DEFINE_SPINLOCK(wls_coh_lock);

static void wls_coh_add(void *va, dma_addr_t pa, uint size)
{
	struct wls_coh *c = kmalloc(sizeof(*c), GFP_ATOMIC);
	unsigned long f;

	if (!c) {
		pr_warn("wlshim: cannot track coherent region %px\n", va);
		return;
	}
	c->va = va;
	c->pa = pa;
	c->size = size;
	spin_lock_irqsave(&wls_coh_lock, f);
	list_add(&c->node, &wls_coh_list);
	spin_unlock_irqrestore(&wls_coh_lock, f);
}

static void wls_coh_del(void *va)
{
	struct wls_coh *c, *n, *hit = NULL;
	unsigned long f;

	spin_lock_irqsave(&wls_coh_lock, f);
	list_for_each_entry_safe(c, n, &wls_coh_list, node)
		if (c->va == va) {
			list_del(&c->node);
			hit = c;
			break;
		}
	spin_unlock_irqrestore(&wls_coh_lock, f);
	kfree(hit);
}

/* va inside a coherent region? -> its bus address */
static bool wls_coh_va(void *va, dma_addr_t *pa)
{
	struct wls_coh *c;
	unsigned long f;
	bool hit = false;

	spin_lock_irqsave(&wls_coh_lock, f);
	list_for_each_entry(c, &wls_coh_list, node)
		if ((u8 *)va >= (u8 *)c->va && (u8 *)va < (u8 *)c->va + c->size) {
			*pa = c->pa + ((u8 *)va - (u8 *)c->va);
			hit = true;
			break;
		}
	spin_unlock_irqrestore(&wls_coh_lock, f);
	return hit;
}

static bool wls_coh_pa(dma_addr_t pa)
{
	struct wls_coh *c;
	unsigned long f;
	bool hit = false;

	spin_lock_irqsave(&wls_coh_lock, f);
	list_for_each_entry(c, &wls_coh_list, node)
		if (pa >= c->pa && pa < c->pa + c->size) {
			hit = true;
			break;
		}
	spin_unlock_irqrestore(&wls_coh_lock, f);
	return hit;
}

void *osl_dma_alloc_consistent(osl_t *osh, uint size, uint16 align_bits, uint *alloced,
			       dmaaddr_t *pap)
{
	dma_addr_t pa;
	void *va;

	if (align_bits)
		size += 1 << align_bits;	/* caller aligns inside the over-allocation */
	*alloced = size;
	/* GFP_ATOMIC on this non-coherent device draws from the small atomic coherent pool
	 * (256 KiB), which the D11 rings exhaust: use it only when we cannot sleep. */
	if (in_atomic() || irqs_disabled()) {
		va = dma_alloc_coherent(osh->dev, size, &pa, GFP_ATOMIC);
	} else {
		wls_dma_free_drain();
		va = dma_alloc_coherent(osh->dev, size, &pa, GFP_KERNEL);
	}
	*pap = va ? (dmaaddr_t)pa : 0;
	if (va)
		wls_coh_add(va, pa, size);
	if (!va)
		pr_warn("wlshim: dma_alloc_consistent(%u, align 2^%u) failed [%pS]\n", size, align_bits,
			__builtin_return_address(0));
	return va;
}

/* dma_free_coherent may vunmap here (non-coherent SoC), which is not allowed with IRQs off or
 * in atomic context. The core can free rings under the perimeter lock (e.g. on down), so such
 * frees are queued and done by the next sleepable osl_dma_* call or at detach. (No work item:
 * flush_work/cancel_work_sync are GPL-only exports.) */
struct wls_dma_free {
	struct list_head node;
	struct device	*dev;
	void		*va;
	uint		size;
	dma_addr_t	pa;
};
static LIST_HEAD(wls_dma_free_list);
static DEFINE_SPINLOCK(wls_dma_free_lock);

static void wls_dma_free_drain(void)
{
	struct wls_dma_free *f, *n;
	unsigned long fl;
	LIST_HEAD(todo);

	spin_lock_irqsave(&wls_dma_free_lock, fl);
	list_splice_init(&wls_dma_free_list, &todo);
	spin_unlock_irqrestore(&wls_dma_free_lock, fl);
	list_for_each_entry_safe(f, n, &todo, node) {
		dma_free_coherent(f->dev, f->size, f->va, f->pa);
		kfree(f);
	}
}

void osl_dma_free_consistent(osl_t *osh, void *va, uint size, dmaaddr_t pa)
{
	struct wls_dma_free *f;
	unsigned long fl;

	wls_coh_del(va);
	if (!in_atomic() && !irqs_disabled()) {
		wls_dma_free_drain();
		dma_free_coherent(osh->dev, size, va, (dma_addr_t)pa);
		return;
	}
	f = kmalloc(sizeof(*f), GFP_ATOMIC);
	if (!f) {
		pr_warn("wlshim: leaking %u-byte DMA buffer (atomic free, no memory)\n", size);
		return;
	}
	*f = (struct wls_dma_free){ .dev = osh->dev, .va = va, .size = size, .pa = (dma_addr_t)pa };
	spin_lock_irqsave(&wls_dma_free_lock, fl);
	list_add_tail(&f->node, &wls_dma_free_list);
	spin_unlock_irqrestore(&wls_dma_free_lock, fl);
}

/* module exit: run any deferred frees before the device goes away */
void wlshim_dma_free_flush(void)
{
	wls_dma_free_drain();
}

static unsigned int wls_txmap_log, wls_txunmap_log;

dmaaddr_t osl_dma_map(osl_t *osh, void *va, uint size, int direction, void *p,
		      hnddma_seg_map_t *dmah)
{
	dma_addr_t a;

	if (!virt_addr_valid(va)) {
		if (wls_coh_va(va, &a))
			return (dmaaddr_t)a;	/* uncached coherent memory: nothing to do */
		WARN_ONCE(1, "wlshim: osl_dma_map of non-linear address %px (%u bytes)\n", va, size);
		return 0;
	}
	a = dma_map_single(osh->dev, va, size,
			   direction == DMA_TX ? DMA_TO_DEVICE : DMA_FROM_DEVICE);
	if (dma_mapping_error(osh->dev, a)) {
		wls_err("osl_dma_map failed (%u bytes)\n", size);
		return 0;
	}
	if (direction == DMA_TX && wls_txmap_log < 16) {	/* M2 TX debug */
		wls_txmap_log++;
		pr_info("wlshim: txmap va %px pa %pad len %u p %px [%pS]\n", va, &a, size, p,
			__builtin_return_address(0));
		print_hex_dump(KERN_INFO, "wlshim: txdata ", DUMP_PREFIX_OFFSET, 16, 1, va,
			       min_t(uint, size, 48), false);
	}
	return (dmaaddr_t)a;
}

void osl_dma_unmap(osl_t *osh, dmaaddr_t pa, uint size, int direction)
{
	if (wls_coh_pa((dma_addr_t)pa))
		return;
	if (direction == DMA_TX && wls_txunmap_log < 16) {
		wls_txunmap_log++;
		pr_info("wlshim: txunmap pa %#lx len %u [%pS]\n", (unsigned long)pa, size,
			__builtin_return_address(0));
	}
	dma_unmap_single(osh->dev, (dma_addr_t)pa, size,
			 direction == DMA_TX ? DMA_TO_DEVICE : DMA_FROM_DEVICE);
}

void osl_dma_sync(osl_t *osh, dmaaddr_t pa, uint size, int direction)
{
	if (direction == DMA_TX)
		dma_sync_single_for_device(osh->dev, (dma_addr_t)pa, size, DMA_TO_DEVICE);
	else
		dma_sync_single_for_cpu(osh->dev, (dma_addr_t)pa, size, DMA_FROM_DEVICE);
}

/* The core calls the ARMv7 two-argument forms (checked at the call sites in the blob). DRAM is
 * direct-mapped at 0 on the 63178, so the physical address is the bus address. */
void osl_cache_flush(void *va, uint size)
{
	if (size && wlshim_dmadev && virt_addr_valid(va))	/* coherent rings: uncached */
		dma_sync_single_for_device(wlshim_dmadev, virt_to_phys(va), size, DMA_TO_DEVICE);
}

void osl_cache_inv(void *va, uint size)
{
	if (size && wlshim_dmadev && virt_addr_valid(va))
		dma_sync_single_for_cpu(wlshim_dmadev, virt_to_phys(va), size, DMA_FROM_DEVICE);
}

/*
 * osl_virt_to_phys (thunk in wlshim_v2p.S) -> here. The blob assumes coherent DMA here
 * (OSL_CACHE_COHERENT): _dma_txfast posts TX buffers and dma_rxfill posts RX buffers with
 * VIRT_TO_PHYS and no cache maintenance, so on this non-coherent master the MAC fetched TX
 * frames (d11 TxH + 802.11 frame) from stale DRAM: first TX hung the MAC (TX_HANG_IDA.md).
 * The call site is recognised by the two instructions at its return address (this blob build).
 */
#define V2P_TXFAST_RA0	0xe1570009	/* _dma_txfast+0x94: cmp r7, r9   (r9 = pkt, r11 = len) */
#define V2P_TXFAST_RA1	0xe1a02000	/*                   mov r2, r0 */
#define V2P_RXFILL_RA0	0xe5941004	/* dma_rxfill:       ldr r1, [r4, #4]   (r5 = pkt) */
#define V2P_RXFILL_RA1	0xe3110801	/*                   tst r1, #0x10000 */
#define V2P_CSIMON_RA0	0xe59428a4	/* wlc_csimon_record_copy: ldr r2, [r4, #0x8a4] */
enum { V2P_R4, V2P_R5, V2P_R9, V2P_R11 };	/* frame saved by the thunk */

bool wlshim_dma_coherent;	/* WiFi UBUS master made coherent (coherent=1): no maintenance */
static unsigned int wls_v2p_tx, wls_v2p_rx;

void *wlshim_v2p(void *va, unsigned long ra, const unsigned long *regs);
void *wlshim_v2p(void *va, unsigned long ra, const unsigned long *regs)
{
	const u32 *insn = (const u32 *)ra;
	phys_addr_t pa = virt_to_phys(va);
	struct sk_buff *b;
	uint len;

	if (wlshim_dma_coherent || !wlshim_dmadev || (ra & 3) || !virt_addr_valid(va))
		return (void *)(uintptr)pa;
	if (insn[0] == V2P_TXFAST_RA0 && insn[1] == V2P_TXFAST_RA1) {
		b = (struct sk_buff *)regs[V2P_R9];
		len = regs[V2P_R11];
		WARN_ONCE(b->data != va || b->len != len,
			  "wlshim: _dma_txfast frame mismatch: va %px/%px len %u/%u\n",
			  va, b->data, len, b->len);
		dma_sync_single_for_device(wlshim_dmadev, pa, len, DMA_TO_DEVICE);
		if (wls_v2p_tx++ < 4)
			pr_info("wlshim: tx clean va %px pa %pa len %u\n", va, &pa, len);
	} else if (insn[0] == V2P_RXFILL_RA0 && insn[1] == V2P_RXFILL_RA1) {
		/* the core zeroed the first word: write it back, then drop the lines so the CPU
		 * does not later read its own stale copy of what the MAC writes */
		b = (struct sk_buff *)regs[V2P_R5];
		len = b->end - (unsigned char *)va;
		dma_sync_single_for_device(wlshim_dmadev, pa, len, DMA_TO_DEVICE);
		dma_sync_single_for_cpu(wlshim_dmadev, pa, len, DMA_FROM_DEVICE);
		wls_v2p_rx++;
	} else if (insn[0] != V2P_CSIMON_RA0) {
		WARN_ONCE(1, "wlshim: osl_virt_to_phys from unknown call site %pS\n", (void *)ra);
	}
	return (void *)(uintptr)pa;
}

/* ---- time ---- */
void osl_delay(uint usec)
{
	while (usec) {
		uint d = min(usec, 1000u);

		udelay(d);
		usec -= d;
	}
}

void osl_sleep(uint ms)
{
	if (ms < 20)
		usleep_range(ms * 1000, ms * 1000 + 100);
	else
		msleep(ms);
}

uint32 osl_sysuptime(void) { return jiffies_to_msecs(jiffies); }
uint64 osl_sysuptime_us(void) { return (uint64)jiffies_to_usecs(1) * get_jiffies_64(); }
uint32 osl_rand(void) { return get_random_u32(); }

/* ---- PCI config space: the integrated WLAN0 is SI-bus, siutils switches to SI_BUS ("PCI but
 * it's a lie") on EMBEDDED_2x2AX_ID. Answer what it asks before that. */
uint32 osl_pci_read_config(osl_t *osh, uint offset, uint size)
{
	switch (offset) {
	case PCI_CFG_VID:
		return 0xf6ca14e4;
	case PCI_SPROM_CONTROL:
		return 0xffffffff;		/* "si core mimicking a pci core" */
	default:
		return 0;
	}
}

void osl_pci_write_config(osl_t *osh, uint offset, uint size, uint val) { }
uint osl_pci_bus(osl_t *osh) { return 0; }
uint osl_pci_slot(osl_t *osh) { return 0; }
uint osl_pcie_domain(osl_t *osh) { return 0; }
uint osl_pcie_bus(osl_t *osh) { return 0; }
struct pci_dev *osl_pci_device(osl_t *osh) { return osh->pdev; }
void osl_pcmcia_read_attr(osl_t *osh, uint offset, void *buf, int size) { }
void osl_pcmcia_write_attr(osl_t *osh, uint offset, void *buf, int size) { }

/* NIC MAC address fixup hook: keep what nvram says */
void osl_adjust_mac(unsigned int instance_id, char *mac) { }

int osl_skb_audit(unsigned long pkttag_struct_size)
{
	/* the core's WLPKTTAG must fit the 80-byte cb */
	return pkttag_struct_size > sizeof(((struct sk_buff *)0)->cb) ? -1 : 0;
}

/* ---- packets (struct sk_buff reads as struct bskb from osl.h on) ---- */
void *linux_pktget(osl_t *osh, uint len)
{
	struct sk_buff *b = bskb_alloc(len);

	if (!b)
		return NULL;
	b->tail += len;
	b->len += len;
	atomic_inc(&osh->pktalloced);
	return b;
}

void linux_pktfree(osl_t *osh, void *p, bool docb, bool send)
{
	struct sk_buff *b = p, *n;

	if (!osh || !b)
		return;
	if (docb) {
		if (send && osh->pub.tx_fn)
			osh->pub.tx_fn(osh->pub.tx_ctx, b, 0);
		else if (!send && osh->pub.rx_fn)
			osh->pub.rx_fn(osh->pub.rx_ctx, b);
	}
	while (b) {			/* PKTNEXT chains multi-buffer packets */
		n = b->next;
		b->next = NULL;
		bskb_free(b);
		atomic_dec(&osh->pktalloced);
		b = n;
	}
}

void *osl_pktdup(osl_t *osh, void *p)
{
	struct sk_buff *b = bskb_dup(p, true);

	if (b)
		atomic_inc(&osh->pktalloced);
	return b;
}

void *osl_pktdup_cpy(osl_t *osh, void *p)
{
	return osl_pktdup(osh, p);
}

void osl_pkt_account(osl_t *osh, int cnt, bool add)
{
	if (add)
		atomic_add(cnt, &osh->pktalloced);
	else
		atomic_sub(cnt, &osh->pktalloced);
}

uint osl_pktalloced(osl_t *osh) { return atomic_read(&osh->pktalloced); }
