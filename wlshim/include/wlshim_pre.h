/* forced-included before every source of the shim module */
#ifndef _WLSHIM_PRE_H_
#define _WLSHIM_PRE_H_
#define WLSHIM 1
#include <linux/string.h>
/* 7.4 dropped strncpy; the blob and the GPL hnd code still use it */
char *wlshim_strncpy(char *dst, const char *src, __kernel_size_t n);
#define strncpy wlshim_strncpy
#endif
