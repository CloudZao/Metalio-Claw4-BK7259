// Copyright 2020-2021 Beken
//
// NV3051F 720x720 MIPI-DSI panel driver (project-local, no SDK modification).
//
// Ported from the ESP32-P4 reference project:
//   xingzhi-ai-395/main/boards/metalio-claw-4/esp_lcd_nv3051f.c
//     (TRULY 3.95" HE396-040T2BZZ + NV3051F, Positive scan, GAMMA2.2, 20250708)
//
// Board wiring (小智AI语音对话开发板-BK7259-AI-3.95寸-V1.0 schematic):
//   LCD_RST = GPIO5, LCD_BL = GPIO7 (backlight), LCD_TE = GPIO6
//   TP(GT911): RST = GPIO29, INT = GPIO30, I2C(SCL/SDA) = GPIO45/46
//
// Video timing (from the reference DPI config):
//   720x720, HSW=2 HBP=44 HFP=46, VSW=2 VBP=14 VFP=16, 2 lanes, 60fps
//   -> pixel clock = (720+2+44+46) * (720+2+14+16) * 60 ~= 36.6MHz ("36MHz DPI")

#include <components/bk_lcd_panel.h>
#include <driver/mipi_dsi_types.h>
#include <common/avdk_pixel_types.h>

/*
 * lcd_mipi_init_cmd_t delay marker (see bk_lcd_panel_types.h):
 *   {0, (const uint8_t []){ms}, 0xFF}  -> rtos_delay_milliseconds(ms)
 * Sentinel: {0, NULL, 0}
 */
static const lcd_mipi_init_cmd_t nv3051f_mipi_720x720_init_cmds[] = {
    // ---------- Page 1 ----------
    {0xFF, (const uint8_t []){0x30}, 1},
    {0xFF, (const uint8_t []){0x52}, 1},
    {0xFF, (const uint8_t []){0x01}, 1},
    {0xE3, (const uint8_t []){0x00}, 1},
    {0x20, (const uint8_t []){0x90}, 1},   // MIPI 2 LANE
    {0x28, (const uint8_t []){0x5F}, 1},
    {0x29, (const uint8_t []){0x02}, 1},
    {0x2A, (const uint8_t []){0xCF}, 1},
    {0x30, (const uint8_t []){0x58}, 1},
    {0x37, (const uint8_t []){0x9C}, 1},
    {0x38, (const uint8_t []){0xA7}, 1},
    {0x39, (const uint8_t []){0x43}, 1},   // VCOM
    {0x44, (const uint8_t []){0x00}, 1},
    {0x49, (const uint8_t []){0x3C}, 1},
    {0x59, (const uint8_t []){0xFE}, 1},
    {0x5C, (const uint8_t []){0x00}, 1},
    {0x80, (const uint8_t []){0x20}, 1},   // 2 power
    {0x91, (const uint8_t []){0x77}, 1},
    {0x92, (const uint8_t []){0x77}, 1},
    {0xA0, (const uint8_t []){0x55}, 1},
    {0xA1, (const uint8_t []){0x50}, 1},
    {0xA3, (const uint8_t []){0x58}, 1},
    {0xA4, (const uint8_t []){0x9C}, 1},
    {0xA7, (const uint8_t []){0x02}, 1},
    {0xA8, (const uint8_t []){0x01}, 1},
    {0xA9, (const uint8_t []){0x21}, 1},
    {0xAA, (const uint8_t []){0xFC}, 1},
    {0xAB, (const uint8_t []){0x28}, 1},
    {0xAC, (const uint8_t []){0x06}, 1},
    {0xAD, (const uint8_t []){0x06}, 1},
    {0xAE, (const uint8_t []){0x06}, 1},
    {0xAF, (const uint8_t []){0x03}, 1},
    {0xB0, (const uint8_t []){0x08}, 1},
    {0xB1, (const uint8_t []){0x26}, 1},
    {0xB2, (const uint8_t []){0x28}, 1},
    {0xB3, (const uint8_t []){0x28}, 1},
    {0xB4, (const uint8_t []){0x03}, 1},
    {0xB5, (const uint8_t []){0x08}, 1},
    {0xB6, (const uint8_t []){0x26}, 1},
    {0xB7, (const uint8_t []){0x08}, 1},
    {0xB8, (const uint8_t []){0x26}, 1},
    {0xC0, (const uint8_t []){0x00}, 1},
    {0xC1, (const uint8_t []){0x00}, 1},
    {0xC2, (const uint8_t []){0x00}, 1},
    {0xC3, (const uint8_t []){0x0F}, 1},

    // ---------- Page 2 ----------
    {0xFF, (const uint8_t []){0x30}, 1},
    {0xFF, (const uint8_t []){0x52}, 1},
    {0xFF, (const uint8_t []){0x02}, 1},
    {0xB5, (const uint8_t []){0x37}, 1},
    {0xB1, (const uint8_t []){0x0B}, 1},
    {0xB2, (const uint8_t []){0x0A}, 1},
    {0xB3, (const uint8_t []){0x2F}, 1},
    {0xB4, (const uint8_t []){0x30}, 1},
    {0xB0, (const uint8_t []){0x02}, 1},
    {0xB6, (const uint8_t []){0x15}, 1},
    {0xB7, (const uint8_t []){0x37}, 1},
    {0xB8, (const uint8_t []){0x0B}, 1},
    {0xB9, (const uint8_t []){0x02}, 1},
    {0xBA, (const uint8_t []){0x0F}, 1},
    {0xBB, (const uint8_t []){0x0F}, 1},
    {0xBC, (const uint8_t []){0x10}, 1},
    {0xBD, (const uint8_t []){0x12}, 1},
    {0xBE, (const uint8_t []){0x18}, 1},
    {0xBF, (const uint8_t []){0x0F}, 1},
    {0xC0, (const uint8_t []){0x17}, 1},
    {0xC1, (const uint8_t []){0x05}, 1},
    {0xD5, (const uint8_t []){0x32}, 1},
    {0xD1, (const uint8_t []){0x07}, 1},
    {0xD2, (const uint8_t []){0x06}, 1},
    {0xD3, (const uint8_t []){0x2F}, 1},
    {0xD4, (const uint8_t []){0x30}, 1},
    {0xD0, (const uint8_t []){0x05}, 1},
    {0xD6, (const uint8_t []){0x13}, 1},
    {0xD7, (const uint8_t []){0x37}, 1},
    {0xD8, (const uint8_t []){0x0D}, 1},
    {0xD9, (const uint8_t []){0x04}, 1},
    {0xDA, (const uint8_t []){0x11}, 1},
    {0xDB, (const uint8_t []){0x0F}, 1},
    {0xDC, (const uint8_t []){0x10}, 1},
    {0xDD, (const uint8_t []){0x12}, 1},
    {0xDE, (const uint8_t []){0x1A}, 1},
    {0xDF, (const uint8_t []){0x11}, 1},
    {0xE0, (const uint8_t []){0x19}, 1},
    {0xE1, (const uint8_t []){0x07}, 1},

    // ---------- Page 3 ----------
    {0xFF, (const uint8_t []){0x30}, 1},
    {0xFF, (const uint8_t []){0x52}, 1},
    {0xFF, (const uint8_t []){0x03}, 1},
    {0x08, (const uint8_t []){0x8A}, 1},
    {0x09, (const uint8_t []){0x8B}, 1},
    {0x0A, (const uint8_t []){0x88}, 1},
    {0x0B, (const uint8_t []){0x89}, 1},
    {0x30, (const uint8_t []){0x00}, 1},
    {0x31, (const uint8_t []){0x00}, 1},
    {0x32, (const uint8_t []){0x00}, 1},
    {0x33, (const uint8_t []){0x00}, 1},
    {0x34, (const uint8_t []){0xA1}, 1},
    {0x35, (const uint8_t []){0x07}, 1},
    {0x36, (const uint8_t []){0x60}, 1},
    {0x37, (const uint8_t []){0x03}, 1},
    {0x40, (const uint8_t []){0x86}, 1},
    {0x41, (const uint8_t []){0x87}, 1},
    {0x42, (const uint8_t []){0x84}, 1},
    {0x43, (const uint8_t []){0x85}, 1},
    {0x44, (const uint8_t []){0x22}, 1},
    {0x45, (const uint8_t []){0xCE}, 1},
    {0x46, (const uint8_t []){0xCD}, 1},
    {0x47, (const uint8_t []){0x22}, 1},
    {0x48, (const uint8_t []){0xD0}, 1},
    {0x49, (const uint8_t []){0xCF}, 1},
    {0x50, (const uint8_t []){0x82}, 1},
    {0x51, (const uint8_t []){0x83}, 1},
    {0x52, (const uint8_t []){0x80}, 1},
    {0x53, (const uint8_t []){0x81}, 1},
    {0x54, (const uint8_t []){0x22}, 1},
    {0x55, (const uint8_t []){0xD2}, 1},
    {0x56, (const uint8_t []){0xD1}, 1},
    {0x57, (const uint8_t []){0x22}, 1},
    {0x58, (const uint8_t []){0xD4}, 1},
    {0x59, (const uint8_t []){0xD3}, 1},
    {0x7E, (const uint8_t []){0x3C}, 1},
    {0x7F, (const uint8_t []){0xC0}, 1},
    {0x80, (const uint8_t []){0x0C}, 1},
    {0x81, (const uint8_t []){0x0D}, 1},
    {0x82, (const uint8_t []){0x0F}, 1},
    {0x83, (const uint8_t []){0x0F}, 1},
    {0x84, (const uint8_t []){0x0E}, 1},
    {0x85, (const uint8_t []){0x06}, 1},
    {0x86, (const uint8_t []){0x07}, 1},
    {0x87, (const uint8_t []){0x04}, 1},
    {0x88, (const uint8_t []){0x05}, 1},
    {0x89, (const uint8_t []){0x00}, 1},
    {0x8A, (const uint8_t []){0x01}, 1},
    {0x8B, (const uint8_t []){0x0F}, 1},
    {0x96, (const uint8_t []){0x0C}, 1},
    {0x97, (const uint8_t []){0x0D}, 1},
    {0x98, (const uint8_t []){0x0F}, 1},
    {0x99, (const uint8_t []){0x0F}, 1},
    {0x9A, (const uint8_t []){0x0E}, 1},
    {0x9B, (const uint8_t []){0x06}, 1},
    {0x9C, (const uint8_t []){0x07}, 1},
    {0x9D, (const uint8_t []){0x04}, 1},
    {0x9E, (const uint8_t []){0x05}, 1},
    {0x9F, (const uint8_t []){0x00}, 1},
    {0xA0, (const uint8_t []){0x01}, 1},
    {0xA1, (const uint8_t []){0x0F}, 1},

    // ---------- Page 0 ----------
    {0xFF, (const uint8_t []){0x30}, 1},
    {0xFF, (const uint8_t []){0x52}, 1},
    {0xFF, (const uint8_t []){0x00}, 1},
    {0x36, (const uint8_t []){0x02}, 1},

    // Pixel format: RGB888 (0x77).
    // The BK7259 DSI host packs the video stream as 24bpp regardless of the
    // DPU layer format (reg_DPI_COLOR_CODING=5 is hardcoded in
    // ap/components/avdk_driver/src/dpu/mipi_dsi_hal.c), and the ESP32-P4
    // reference also ran RGB888 DPI. The DPU up-converts the LVGL RGB565
    // layer internally.
    {0x3A, (const uint8_t []){0x77}, 1},

    // Exit sleep then display on (delays from the reference sequence)
    {0x11, NULL, 0},                       // SLPOUT
    {0x00, (const uint8_t []){200}, 0xFF}, // delay 200ms
    {0x29, NULL, 0},                       // DISPON
    {0x00, (const uint8_t []){100}, 0xFF}, // delay 100ms

    {0x00, NULL, 0}  // End marker
};

static const uint8_t nv3051f_mipi_720x720_read_id_regs[] = {0x04, 0};  // RDDID command (0x04)

// Panel descriptor - referenced by ap_main.c
const bk_display_dsi_panel_t lcd_device_nv3051f_mipi_720x720 = {
    .id = 0x30,
    .name = "nv3051f_mipi_720x720",
    .n_lanes = DSI_ACTIVE_LANES_2,
    .fps = 60,
    .timing = {
        .h_size = PIXEL_720,
        .v_size = PIXEL_720,
        .hsync_pulse_width = 2,
        .vsync_pulse_width = 2,
        .hsync_back_porch = 44,
        .hsync_front_porch = 46,
        .vsync_back_porch = 14,
        .vsync_front_porch = 16,
    },
    .init_cmds = nv3051f_mipi_720x720_init_cmds,
    .read_id_regs = nv3051f_mipi_720x720_read_id_regs,
    .read_id_bytes = 3,
    .reset_active_level = false,
    .reset_timing = {
        .idle_ms = 0,     // 0 -> BK_DISPLAY_RESET_IDLE_MS_DEFAULT (10ms)
        .active_ms = 20,  // reference: 20ms low pulse
        .release_ms = 120,
    },
    .reset = bk_lcd_mipi_default_reset,
    .init  = bk_lcd_mipi_default_init,
};
