/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _PIPA_SMART_REFILL_H
#define _PIPA_SMART_REFILL_H

#include <linux/mm.h>

#define HIGH_ORDER_GFP  (((GFP_HIGHUSER | __GFP_ZERO | __GFP_NOWARN \
				| __GFP_NORETRY) & ~__GFP_RECLAIM) \
				| __GFP_COMP)
#define ORDER_1M (20 - PAGE_SHIFT)
#define ORDER_64K (16 - PAGE_SHIFT)

#ifdef CONFIG_PIPA_DMABUF_SMART_REFILL
struct page *pipa_refill_get(unsigned int order);
#else
static inline struct page *pipa_refill_get(unsigned int order)
{
	return NULL;
}
#endif

#endif
