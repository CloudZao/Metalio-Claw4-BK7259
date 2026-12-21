#pragma once

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Load TTF from /sd0/font into PSRAM. Safe after LVGL is up; home
 * widgets keep the bitmap fallback until this finishes. */
void xzh_font_load(void);

/* 1 when sonti/Semibold is live, 0 when still on the bitmap subset. */
int xzh_font_using_ttf(void);

/* Body text: sonti 20, else Semibold 20, else the bitmap subset. */
const lv_font_t *xzh_font_zh(void);

/* Titles: MiSans Semibold 20, else sonti 20, else the bitmap subset. */
const lv_font_t *xzh_font_zh_bold(void);

#ifdef __cplusplus
}
#endif
