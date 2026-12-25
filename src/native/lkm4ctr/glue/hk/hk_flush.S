// SPDX-License-Identifier: GPL-2.0-only
/*
 * Full-range ARM64 instruction/data cache maintenance (PoU),
 * modeled on KernelPatch's ctr_el0 cache maintenance sequence.
 */

.section .text

/*
 * void hk_flush_icache_range(unsigned long start, unsigned long end)
 *   x0 = start (inclusive)
 *   x1 = end   (exclusive)
 */
.global hk_flush_icache_range
.type hk_flush_icache_range, %function
hk_flush_icache_range:
	hint	#34			/* bti c */
	cmp	x0, x1
	b.hs	4f

	mrs	x3, ctr_el0
	/* D-cache min line size: 4 << ((ctr_el0 >> 16) & 0xf) */
	ubfx	x4, x3, #16, #4
	mov	x2, #4
	lsl	x2, x2, x4
	sub	x4, x2, #1
	bic	x4, x0, x4
1:
	dc	cvau, x4
	add	x4, x4, x2
	cmp	x4, x1
	b.lo	1b
	dsb	ish

	/* I-cache min line size: 4 << (ctr_el0 & 0xf) */
	and	x4, x3, #0xf
	mov	x2, #4
	lsl	x2, x2, x4
	sub	x4, x2, #1
	bic	x4, x0, x4
2:
	ic	ivau, x4
	add	x4, x4, x2
	cmp	x4, x1
	b.lo	2b
	dsb	ish
	isb
4:
	ret
.size hk_flush_icache_range, . - hk_flush_icache_range

/*
 * void hk_flush_icache(unsigned long addr)
 *   Compatibility single-word wrapper.
 */
.global hk_flush_icache
.type hk_flush_icache, %function
hk_flush_icache:
	hint	#34			/* bti c */
	add	x1, x0, #4
	b	hk_flush_icache_range
.size hk_flush_icache, . - hk_flush_icache
