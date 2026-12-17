/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __PANEL_NOVATEK_NT36532_H__
#define __PANEL_NOVATEK_NT36532_H__
#include <linux/kconfig.h>
struct drm_panel;
#if IS_BUILTIN(CONFIG_TOUCHSCREEN_NT36523_SPI)
bool nvt_pipa_gesture_armed(void);
bool nvt_pipa_gesture_pre_disable(void);
#else
static inline bool nvt_pipa_gesture_armed(void) { return false; }
static inline bool nvt_pipa_gesture_pre_disable(void) { return false; }
#endif
int nt36532_panel_get_display_maker(struct drm_panel *panel);
#endif
