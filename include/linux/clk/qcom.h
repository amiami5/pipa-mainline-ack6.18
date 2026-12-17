/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __PIPA_CLK_QCOM_H
#define __PIPA_CLK_QCOM_H
#include <linux/clk.h>
enum branch_mem_flags {
	CLKFLAG_RETAIN_PERIPH,
	CLKFLAG_NORETAIN_PERIPH,
	CLKFLAG_RETAIN_MEM,
	CLKFLAG_NORETAIN_MEM,
	CLKFLAG_PERIPH_OFF_SET,
	CLKFLAG_PERIPH_OFF_CLEAR,
};
int clk_set_flags(struct clk *clk, unsigned long flags);
#endif
