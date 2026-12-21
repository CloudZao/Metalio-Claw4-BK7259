#pragma once

#include <components/bk_lcd_panel.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief NV3051F 720x720 MIPI-DSI panel descriptor (project-local).
 *
 * Ported from the ESP32-P4 reference project (metalio-claw-4):
 *   xingzhi-ai-395/main/boards/metalio-claw-4/esp_lcd_nv3051f.c
 * Panel: TRULY HE396-040T2BZZ, 3.95" 720x720 round, 2 data lanes.
 */
extern const bk_display_dsi_panel_t lcd_device_nv3051f_mipi_720x720;

#ifdef __cplusplus
}
#endif
