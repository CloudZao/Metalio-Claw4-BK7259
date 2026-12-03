#pragma once

#include <stdbool.h>
#include <stdint.h>

int cli_app_camera_preview_on(void);
int cli_app_camera_preview_off(void);
bool cli_app_camera_preview_running(void);

int cli_app_audio_bt_rec(const char *name, uint32_t seconds);
int cli_app_audio_bt_play(const char *name);
bool cli_app_audio_bt_busy(void);

int cli_app_storage_ensure_mounted(void);
int cli_app_msc_up(void);
int cli_app_msc_down(void);
bool cli_app_msc_is_up(void);

/* LVGL widgets. Call under lv_vendor_disp_lock(). */
void xzh_factory_ui_init(void);

/* Worker thread: boot MSC, then service touch jobs. Call after lv_vendor_start(). */
void xzh_factory_start(void);
