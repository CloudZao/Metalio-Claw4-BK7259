#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* GPIO7 PWM at 100% so the panel is visible during boot. */
void xzh_set_bl_init(void);
/* Load saved brightness / volume and start the idle timer.
 * Call once on the LVGL thread after the display is up.
 * Brightness PWM is applied separately, after the first home frame. */
void xzh_set_boot(void);
void xzh_set_apply_bri(void);
void xzh_set_bl_off(void);
void xzh_set_open(void);
void xzh_set_close(void);

#ifdef __cplusplus
}
#endif
