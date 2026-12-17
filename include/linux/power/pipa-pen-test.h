/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_PIPA_PEN_TEST_H
#define _LINUX_PIPA_PEN_TEST_H
#include <linux/types.h>

struct gpio_desc;
struct power_supply;
struct regmap;

int pipa_pen_publish(struct power_supply *psy, int soc, int state, const u8 *mac);

int pipa_pen_read_version(struct power_supply *psy, struct gpio_desc *tx,
			  struct gpio_desc *boost, struct regmap *chip,
			  unsigned int *version, unsigned int *crc);
int pipa_pen_run_test(struct power_supply *psy, struct gpio_desc *tx,
		     struct gpio_desc *boost, struct regmap *chip,
		     unsigned int *version, unsigned int *crc,
		     int (*run)(void *data), void *data);
#endif
