#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* Play /sd0/xignzhi_assets/boot_animation.mp4 once on the DPU.
 * Call after the display is open and the card is mounted, before
 * lv_vendor_start(). LVGL must not be flushing. Returns 0 if at least
 * one frame was shown. */
int xzh_boot_play(void);

#ifdef __cplusplus
}
#endif
