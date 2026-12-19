#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

int cli_app_camera_preview_on(void);
int cli_app_camera_preview_off(void);
bool cli_app_camera_preview_running(void);
int cli_app_camera_detect(void);
int cli_app_camera_ui_start(uint16_t *rgb565, uint16_t w, uint16_t h);
int cli_app_camera_ui_stop(void);
void cli_app_camera_ui_set_strip(const uint8_t *nv12, uint32_t bytes);
void cli_app_camera_ui_freeze(int freeze);
uint32_t cli_app_camera_ui_seq(void);
int cli_app_camera_ui_grab_rgb(uint16_t *dst, uint16_t w, uint16_t h);
void cli_app_camera_ui_set_rec_mark(int on);
void cli_app_camera_ui_set_vrec_hud(int on);
int cli_app_camera_ui_grab_rgb_full(uint16_t *dst, uint16_t w, uint16_t h);

int cli_app_audio_bt_rec(const char *name, uint32_t seconds);
int cli_app_audio_bt_play(const char *name);
bool cli_app_audio_bt_busy(void);
void cli_app_audio_bt_stop(void);
void cli_app_audio_bt_invalidate_mode(void);

int cli_app_storage_ensure_mounted(void);
int cli_app_msc_up(void);
int cli_app_msc_down(void);
bool cli_app_msc_is_up(void);

/* LVGL widgets. Call under lv_vendor_disp_lock(). */
void xzh_factory_ui_init(void);

/* Worker thread: boot MSC, then service touch jobs. Call after lv_vendor_start(). */
void xzh_factory_start(void);

int cli_app_camera_nn_open(uint16_t w, uint16_t h);
int cli_app_camera_nn_close(void);
int cli_app_camera_nn_pop(uint8_t **nv12, uint32_t timeout_ms);
int cli_app_camera_nn_qbuf(void);

int xzh_face_cli_init(void);

#ifdef __cplusplus
}
#endif

