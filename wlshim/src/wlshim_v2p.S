/* SPDX-License-Identifier: ISC */
/*
 * osl_virt_to_phys for the closed core. The blob is built with OSL_CACHE_COHERENT, so hnddma's
 * TX data path (_dma_txfast) and RX refill (dma_rxfill) take VIRT_TO_PHYS of packet buffers
 * instead of DMA_MAP and do no cache maintenance (GPL hnddma_tx.c: "#if OSL_CACHE_COHERENT").
 * The stock BSP runs the WiFi UBUS master coherent; mainline does not. This thunk hands the
 * caller's context to wlshim_v2p() (wlshim_osl.c), which recognises the call site and cleans or
 * flushes the buffer. The blob reaches us through __wlv_osl_virt_to_phys, a tail branch, so lr is
 * the blob's return address. Saved frame: r4, r5, r9, r11, ip (pad), lr.
 */
	.syntax unified
	.section .note.GNU-stack,"",%progbits
	.text
	.thumb
	.align 2
	.global osl_virt_to_phys
	.type osl_virt_to_phys, %function
	.thumb_func
osl_virt_to_phys:
	push	{r4, r5, r9, r11, ip, lr}
	mov	r1, lr
	mov	r2, sp
	bl	wlshim_v2p
	pop	{r4, r5, r9, r11, ip, pc}
	.size	osl_virt_to_phys, . - osl_virt_to_phys
