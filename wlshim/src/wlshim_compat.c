// SPDX-License-Identifier: ISC
/*
 * wlshim compat: what the 4.19 BCA kernel gave the blob and 7.4 does not (strncpy, an exported
 * jiffies_to_msecs, printk, the global stack guard), the traps behind dead-glue veneers, stubs for
 * BCA-only kernel services (blog, emf, igs, LEDs, board params), and the nvram store.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/jiffies.h>
#include <linux/printk.h>
#include <linux/random.h>
#include <linux/firmware.h>
#include <linux/slab.h>
#include "wlshim.h"

/* ---- libc / kernel API gaps ---- */
char *wlshim_strncpy(char *dst, const char *src, __kernel_size_t n)
{
	char *d = dst;

	while (n && (*d = *src++))
		d++, n--;
	while (n--)			/* strncpy pads with NULs */
		*d++ = 0;
	return dst;
}

unsigned int wlshim_jiffies_to_msecs(const unsigned long j)
{
	return jiffies_to_msecs(j);
}

/* 4.19 exported printk(); 7.4 exports _printk(). Keep the KERN_<level> prefixes the core uses. */
int wlshim_printk(const char *fmt, ...)
{
	va_list ap;
	int r;

	va_start(ap, fmt);
	r = vprintk(fmt, ap);
	va_end(ap);
	return r;
}

/* The blob was built with -fstack-protector against a global guard. */
unsigned long wlshim_stack_chk_guard = 0xdeadbeef;

void wlshim_stack_chk_fail(void)
{
	panic(WLSHIM_NAME ": stack corrupted in the wl blob: %pB\n", __builtin_return_address(0));
}

void wlshim_compat_init(void)
{
	/* must be set before the first blob function with a canary runs */
	wlshim_stack_chk_guard = get_random_u32() & ~0xffUL;
}

/* Target of every veneer for a kernel import that only dead 4.19 glue uses (prep_blob.py). */
long wlshim_unreachable(const char *name)
{
	pr_err_ratelimited(WLSHIM_NAME ": dead glue import %s called from %pB\n", name,
			   __builtin_return_address(0));
	return 0;
}

void wlshim_stub_hit(const char *name)
{
	pr_info_ratelimited(WLSHIM_NAME ": stub %s\n", name);
}

/* csimon (CSI monitor) netlink: off */
void *wlshim_alloc_skb_nl(unsigned int size, int flags, int fclone, int node)
{
	return NULL;
}

/* ---- BCA kernel services (no equivalent on mainline): log and return 0 / NULL ---- */
#define WLS_STUB(name) long name(void); long name(void) { wlshim_stub_hit(#name); return 0; }
WLS_STUB(blog_copy)
WLS_STUB(blog_skb)
WLS_STUB(emfc_cfg_request_process)
WLS_STUB(emfc_exit)
WLS_STUB(emfc_init)
WLS_STUB(emfc_input)
WLS_STUB(emfc_ipv6_input)
WLS_STUB(igsc_exit)
WLS_STUB(igsc_init)
WLS_STUB(igsc_interface_rtport_del)
WLS_STUB(igsc_sdb_interface_del)
WLS_STUB(kerSysGetWifiLed)
WLS_STUB(kerSysWifiLed)
WLS_STUB(kerSysGetWlanSromParamsLen)	/* 0: no board calibration blob in flash params */
WLS_STUB(kerSysGetWlanSromParams)

/* bcmsromio.c builds /etc/wlan/bcm<chip><board>_map.bin from the board id; we have none */
int BpGetBoardId(char *id)
{
	id[0] = 0;
	return -1;
}

/* ---- nvram: NUL-separated name=value list from the stock /etc/wlan/nvram/<board>.nvm ---- */
static char *nv_buf;
static size_t nv_len;

int wlshim_nvram_load(struct device *dev, const char *fw)
{
	const struct firmware *f;
	/* no device: with one, the firmware loader adds a devres cache entry to the platform
	 * device that we never bind, and that entry then blocks any later driver probe */
	int ret = request_firmware(&f, fw, NULL);

	if (ret) {
		wls_err("nvram %s: %d\n", fw, ret);
		return ret;
	}
	nv_buf = kmalloc(f->size + 2, GFP_KERNEL);
	if (nv_buf) {
		memcpy(nv_buf, f->data, f->size);
		nv_buf[f->size] = nv_buf[f->size + 1] = 0;
		nv_len = f->size + 1;
		/* newline- or space-separated text works too */
		for (ret = 0; ret < f->size; ret++)
			if (nv_buf[ret] == '\n' || nv_buf[ret] == '\r')
				nv_buf[ret] = 0;
	}
	release_firmware(f);
	wls_info("nvram %s: %zu bytes\n", fw, nv_len);
	return nv_buf ? 0 : -ENOMEM;
}

void wlshim_nvram_free(void)
{
	kfree(nv_buf);
	nv_buf = NULL;
	nv_len = 0;
}

char *nvram_get(const char *name)
{
	size_t n = strlen(name);
	char *p, *e;

	if (!nv_buf)
		return NULL;
	for (p = nv_buf, e = nv_buf + nv_len; p < e; p += strlen(p) + 1)
		if (!strncmp(p, name, n) && p[n] == '=')
			return p + n + 1;
	return NULL;
}

int nvram_getall(char *buf, int count)
{
	char *p, *e, *o = buf;

	if (count < 2)
		return -EOVERFLOW;
	if (nv_buf)
		for (p = nv_buf, e = nv_buf + nv_len; p < e; p += strlen(p) + 1) {
			size_t l = strlen(p) + 1;

			if (l == 1)
				continue;
			if (o + l + 1 > buf + count)
				return -EOVERFLOW;
			memcpy(o, p, l);
			o += l;
		}
	*o = 0;
	return 0;
}

int nvram_init(void *sih)
{
	return 0;
}

/* BCA bcmsromio.c: copy from a software SROM map (none on the RAX50v2; kept for the core) */
int read_sromfile(void *swmap, void *buf, unsigned int offset, unsigned int nbytes)
{
	memcpy(buf, (char *)swmap + offset, nbytes);
	return 0;
}

/* BCA_SROMMAP srom overrides from board params / a custom file: none here */
int sprom_update_params(void *sih, unsigned short *buf)
{
	return -1;
}
