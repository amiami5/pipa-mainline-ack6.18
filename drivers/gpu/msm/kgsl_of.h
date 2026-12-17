/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _KGSL_OF_H
#define _KGSL_OF_H

#include <linux/errno.h>
#include <linux/limits.h>
#include <linux/of.h>

/*
 * E404 reads the bootloader's ddr_device_type from /memory in the flat DT.
 * ACK drivers can read the same property from the live tree, including a
 * memory node with a unit address. Never substitute a guessed DDR generation:
 * callers already fall back to their generic bus/power tables on error.
 */
static inline int kgsl_of_get_ddrtype(void)
{
	struct device_node *node;
	u32 type;
	int ret;

	for_each_node_by_type(node, "memory") {
		if (!of_find_property(node, "ddr_device_type", NULL))
			continue;
		if (of_property_count_u32_elems(node, "ddr_device_type") != 1) {
			of_node_put(node);
			return -EINVAL;
		}
		ret = of_property_read_u32(node, "ddr_device_type", &type);
		of_node_put(node);
		if (ret)
			return ret;
		return type <= INT_MAX ? (int)type : -ERANGE;
	}

	return -ENOENT;
}

#endif
