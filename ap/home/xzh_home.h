#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* Decode launcher icons off the LVGL thread. SD must already be mounted.
 * Safe to call before lv_vendor_start(); does not create widgets. */
void xzh_home_prepare(void);

/* Home launcher. Call under lv_vendor_disp_lock(), after the SD card is mounted. */
void xzh_home_ui_init(void);

/* Load the home screen again. Call on the LVGL thread.
 * Rebuilds launcher widgets if the page atlas was parked. */
void xzh_home_show(void);

/* Drop the 3-page RGB565 atlas (~3.1 MB PSRAM). Call on the LVGL thread
 * before a large PSRAM consumer (camera canvas). xzh_home_show() rebuilds. */
void xzh_home_release_atlas(void);

/* Recreate launcher widgets after locale change. Call on the LVGL thread. */
void xzh_home_reload(void);

/* Activation code from the voice protocol. Empty or NULL shows the dashes.
 * Safe to call before the UI exists and from a thread other than LVGL. */
void xzh_home_set_activation_code(const char *code);

#ifdef __cplusplus
}
#endif
