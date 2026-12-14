// SPDX-License-Identifier: ISC
/* Call tracing for blob-internal functions listed in gen/trace.txt (see tools/prep_blob.sh). Each
 * wrapper forwards sixteen argument words (r0-r3 + twelve stack words: enough for every traced
 * function, extra words are ignored by the callee) and logs the first four and the return value. */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include "wlshim.h"

bool wlshim_trace_armed;	/* set by the AP code once a station is authorized (apdebug=1) */
bool wlshim_apdebug;
module_param_named(apdebug, wlshim_apdebug, bool, 0644);
MODULE_PARM_DESC(apdebug, "AP debug: per-station counters and RX/TX frame log after authorize");

static void __maybe_unused wltr_log(const char *f, long a, long b, long c, long d, long r, void *ra)
{
	static const char *names[16];
	static unsigned int cnt[16];
	unsigned int i;

	if (!wlshim_trace_armed)
		return;
	for (i = 0; i < ARRAY_SIZE(names) && names[i] && names[i] != f; i++)
		;
	if (i == ARRAY_SIZE(names))
		return;
	names[i] = f;
	if (cnt[i]++ >= 40)
		return;
	/* wlc_module_register(wlc, iovars, name, ...): print the module name */
	if (!strcmp(f, "wlc_module_register") && c)
		pr_info("wltr %s(%s) = %ld\n", f, (const char *)c, r);
	else
		pr_info("wltr %s(%lx, %lx, %lx, %lx) = %ld [%pS]\n", f, a, b, c, d, r,
			ra);
}

#define WLTR_A long a, long b, long c, long d, long e, long g, long h, long i, \
	long j, long k, long l, long m, long n, long o, long p, long q
#define WLTR(f) \
	long __wltt_##f(WLTR_A); \
	long wlshim_tr_##f(WLTR_A); \
	long wlshim_tr_##f(WLTR_A) \
	{ \
		long r = __wltt_##f(a, b, c, d, e, g, h, i, j, k, l, m, n, o, p, q); \
		wltr_log(#f, a, b, c, d, r, __builtin_return_address(0)); \
		return r; \
	}
#include "wl_trace.h"
