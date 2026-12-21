/*
 * Page-3 系统信息, matched to the ESP32 InfoScreen row list.
 * GPIO47 is not touched.
 */
#include <stdio.h>
#include <string.h>

#include "lvgl.h"
#include "xzh_info.h"
#include "xzh_home.h"
#include "xzh_font.h"

#include "os/os.h"
#include <driver/flash.h>
#include <modules/wifi.h>
#include <modules/ota.h>
#include "sdkconfig.h"

#define INFO_VER "1.0.0"

static lv_obj_t *s_scr;

static void on_back(lv_event_t *e)
{
    (void)e;
    xzh_info_close();
    xzh_home_show();
}

static void fmt_size(char *buf, int n, size_t bytes)
{
    if (bytes >= 1024u * 1024u) {
        snprintf(buf, (size_t)n, "%u MB", (unsigned)(bytes / (1024u * 1024u)));
    } else if (bytes >= 1024u) {
        snprintf(buf, (size_t)n, "%u KB", (unsigned)(bytes / 1024u));
    } else {
        snprintf(buf, (size_t)n, "%u B", (unsigned)bytes);
    }
}

static void add_row(lv_obj_t *parent, const char *label, const char *value)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_t *a;
    lv_obj_t *b;

    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_width(row, LV_PCT(100));
    lv_obj_set_height(row, 72);
    lv_obj_set_style_bg_color(row, lv_color_hex(0x1B2030), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(row, 16, LV_PART_MAIN);
    lv_obj_set_style_border_width(row, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(row, 20, LV_PART_MAIN);
    lv_obj_set_style_pad_ver(row, 10, LV_PART_MAIN);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(row, 4, LV_PART_MAIN);

    a = lv_label_create(row);
    lv_label_set_text(a, label);
    lv_obj_set_style_text_font(a, xzh_font_zh(), LV_PART_MAIN);
    lv_obj_set_style_text_color(a, lv_color_hex(0x9AA3B2), LV_PART_MAIN);

    b = lv_label_create(row);
    lv_label_set_text(b, value);
    lv_obj_set_width(b, LV_PCT(100));
    lv_label_set_long_mode(b, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(b, xzh_font_zh(), LV_PART_MAIN);
    lv_obj_set_style_text_color(b, lv_color_hex(0xE5E7EB), LV_PART_MAIN);
}

void xzh_info_close(void)
{
    if (s_scr != NULL) {
        lv_obj_t *scr = s_scr;

        s_scr = NULL;
        lv_obj_delete(scr);
    }
}

void xzh_info_open(void)
{
    lv_obj_t *back;
    lv_obj_t *lbl;
    lv_obj_t *list;
    uint8_t mac[6] = {0};
    char value[96];
    char size[24];
    unsigned part;

    xzh_info_close();
    s_scr = lv_obj_create(NULL);
    lv_obj_remove_flag(s_scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_scr, lv_color_hex(0x0E1116), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_scr, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_scr, 0, LV_PART_MAIN);

    back = lv_button_create(s_scr);
    lv_obj_set_size(back, 72, 72);
    lv_obj_set_pos(back, 16, 8);
    lv_obj_set_style_bg_opa(back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_shadow_width(back, 0, LV_PART_MAIN);
    lv_obj_add_event_cb(back, on_back, LV_EVENT_CLICKED, NULL);
    lbl = lv_label_create(back);
    lv_label_set_text(lbl, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_24, LV_PART_MAIN);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xFFFFFF), LV_PART_MAIN);
    lv_obj_center(lbl);

    lbl = lv_label_create(s_scr);
    lv_label_set_text(lbl, "系统信息");
    lv_obj_set_style_text_font(lbl, xzh_font_zh(), LV_PART_MAIN);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xFFFFFF), LV_PART_MAIN);
    lv_obj_align(lbl, LV_ALIGN_TOP_MID, 0, 24);

    list = lv_obj_create(s_scr);
    lv_obj_set_size(list, 688, 720 - 90 - 16);
    lv_obj_set_pos(list, 16, 90);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(list, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(list, 0, LV_PART_MAIN);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(list, 8, LV_PART_MAIN);
    lv_obj_set_style_pad_bottom(list, 16, LV_PART_MAIN);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);

    add_row(list, "设备型号", "MetalioClaw4");
    add_row(list, "芯片型号", "BK7259");
#ifdef CONFIG_CPU_CNT
    snprintf(value, sizeof(value), "%u 核", (unsigned)CONFIG_CPU_CNT);
#else
    snprintf(value, sizeof(value), "4 核");
#endif
    add_row(list, "CPU 核心", value);
    add_row(list, "固件版本", INFO_VER);
    snprintf(value, sizeof(value), "%s %s", __DATE__, __TIME__);
    add_row(list, "编译时间", value);

    if (bk_wifi_sta_get_mac(mac) == BK_OK) {
        snprintf(value, sizeof(value), "%02x:%02x:%02x:%02x:%02x:%02x",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    } else {
        snprintf(value, sizeof(value), "未知");
    }
    add_row(list, "MAC 地址", value);
    if (mac[0] || mac[1] || mac[2] || mac[3] || mac[4] || mac[5]) {
        snprintf(value, sizeof(value),
                 "e6a322d5-99af-4af1-b398-%02x%02x%02x%02x%02x%02x",
                 (uint8_t)(mac[0] - 1), mac[1], mac[2], mac[3], mac[4], mac[5]);
    } else {
        snprintf(value, sizeof(value), "未知");
    }
    add_row(list, "设备 UUID", value);

    fmt_size(size, (int)sizeof(size), (size_t)bk_flash_get_current_total_size());
    add_row(list, "Flash 容量", size);
    fmt_size(size, (int)sizeof(size), rtos_get_total_heap_size());
    add_row(list, "SRAM 总大小", size);
    if (rtos_get_psram_total_heap_size() == 0) {
        snprintf(size, sizeof(size), "无");
    } else {
        fmt_size(size, (int)sizeof(size), rtos_get_psram_total_heap_size());
    }
    add_row(list, "PSRAM 总大小", size);

    part = bk_ota_get_current_partition();
    if (part == 0) {
        snprintf(value, sizeof(value), "A");
    } else if (part == 1) {
        snprintf(value, sizeof(value), "B");
    } else {
        snprintf(value, sizeof(value), "未知");
    }
    add_row(list, "OTA 分区", value);

    lv_screen_load(s_scr);
}
