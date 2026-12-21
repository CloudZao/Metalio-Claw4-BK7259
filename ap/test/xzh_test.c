/*
 * Third-page hardware test, aligned with the ESP TestScreen:
 * menu: auto / stress / screen / touch.
 * Motor is GPIO52 -> 2N7002. GPS is not tested.
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>

#include "lvgl.h"
#include "xzh_test.h"
#include "xzh_home.h"
#include "xzh_factory.h"
#include "xzh_font.h"
#include "bt_gpio_ext.h"

#include "os/os.h"
#include "os/mem.h"
#include <components/log.h>
#include <driver/gpio.h>
#include "gpio_driver.h"
#include <modules/wifi.h>
#include "bk_modem_main.h"
#include "bk_modem_at_cmd.h"
#include "sw_i2c.h"

#if CONFIG_XIAOZHI_BQ27220
#include "bq27220_app.h"
#endif

extern bk_err_t bk_wifi_init(void);

#define TAG "xzh_test"
#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)

#define PANEL_W 720
#define PANEL_H 720
#define HEADER_H 96
#define ROW_H 84
#define ROW_GAP 10
#define SIDE 20

#define COL_BG 0x0E1116
#define COL_CARD 0x1B2030
#define COL_DIM 0x9AA3B2
#define COL_OK 0x10B981
#define COL_ERR 0xEF4444
#define COL_MUTE 0x2A2F3A
#define COL_BTN 0x2563EB

#define MOTOR_GPIO GPIO_52
#define MOTOR_RAIL GPIO_47
#define SNS_SCL GPIO_45
#define SNS_SDA GPIO_46
#define SC7A20H_ADDR 0x19
#define QMC6309_ADDR 0x7C
#define QMC_REG_CHIP_ID 0x00
#define QMC_REG_XOUT_L 0x01
#define QMC_REG_STATUS 0x09
#define QMC_REG_CR1 0x0A
#define QMC_REG_CR2 0x0B
#define QMC_CHIP_ID 0x90
#define QMC_STATUS_DRDY 0x01
#define QMC_STATUS_OVL 0x02
#define QMC_CR1_BASE 0xD0
#define QMC_CR2_VAL 0x03
#define QMC_CR2_SOFT_RST 0x80
#define QMC_MODE_SUSPEND 0x00
#define QMC_MODE_NORMAL 0x01
#define QMC_MODE_CONTIN 0x03
#define QMC_CR1_CONTIN (QMC_CR1_BASE | QMC_MODE_CONTIN)
#define PIN_N 14

enum {
    KIND_NONE = 0,
    KIND_MENU,
    KIND_AUTO,
    KIND_STRESS,
    KIND_COLOR,
    KIND_TOUCH,
    KIND_PIN,
};

enum {
    PH_LVGL = 0,
    PH_MOTOR,
    PH_CAM,
};

enum {
    COLOR_SOLID_WHITE = 0,
    COLOR_SOLID_BLACK,
    COLOR_SOLID_RED,
    COLOR_SOLID_GREEN,
    COLOR_SOLID_BLUE,
    COLOR_GRAY_STEPS,
    COLOR_BARS,
    COLOR_RAINBOW,
    COLOR_INTERLACE,
    COLOR_GRAY_GRAD,
    COLOR_COUNT,
};

static lv_obj_t *s_scr;
static lv_timer_t *s_timer;
static int s_kind;

static lv_obj_t *s_confirm;
static void (*s_confirm_cb)(bool pass);

#define WIFI_SSID_N 12

static lv_obj_t *s_motor_icon;
static lv_obj_t *s_audio_icon;
static lv_obj_t *s_audio_btn;
static lv_obj_t *s_audio_lbl;
static lv_obj_t *s_cam_icon;
static lv_obj_t *s_cam_val;
static lv_obj_t *s_cell_icon;
static lv_obj_t *s_cell_val;
static lv_obj_t *s_cell_icon2;
static lv_obj_t *s_cell_val2;
static lv_obj_t *s_wifi_icon;
static lv_obj_t *s_wifi_val;
static lv_obj_t *s_wifi_list;
static lv_obj_t *s_sd_icon;
static lv_obj_t *s_sd_val;
static lv_obj_t *s_bat_icon;
static lv_obj_t *s_bat_val;
static lv_obj_t *s_acc_icon;
static lv_obj_t *s_acc_val;
static lv_obj_t *s_mag_icon;
static lv_obj_t *s_mag_val;

static volatile int s_cam_busy;
static volatile int s_cam_ok;
static volatile int s_cam_seq;
static int s_cam_seen;

static volatile int s_wifi_busy;
static volatile int s_wifi_n;
static volatile int s_wifi_seq;
static int s_wifi_seen;
static bool s_wifi_ready;
static char s_wifi_ssids[WIFI_SSID_N][WIFI_SSID_STR_LEN];
static int s_wifi_rssi[WIFI_SSID_N];

static volatile int s_audio_busy;
static volatile int s_audio_seq;
static volatile int s_audio_want_stop;
static int s_audio_seen;
static int s_audio_state; /* 0 idle 1 rec 2 play */
static int s_audio_sd_fail;

static volatile int s_sd_busy;
static volatile int s_sd_ok;
static volatile int s_sd_seq;
static int s_sd_seen;

static volatile int s_cell_busy;
static volatile int s_cell_ok;
static volatile int s_cell_ok2;
static volatile int s_cell_seq;
static int s_cell_seen;
static char s_cell_msg[24];
static char s_cell_msg2[24];

static volatile int s_cam_prev_busy;

static sw_i2c_handle_t *s_sns_i2c;
static volatile int s_sns_busy;
static volatile int s_sns_seq;
static int s_sns_seen;
static volatile int s_acc_ok;
static volatile int s_mag_ok;
static volatile uint8_t s_mag_addr;
static volatile uint8_t s_acc_who;
static volatile uint8_t s_mag_id;

enum {
    PIN_IN = 0,
    PIN_OUT = 1,
};

/* FPC 17P MCU GPIOs. Skip USB DM2/DP2 and GND. */
static const gpio_id_t s_pin_id[PIN_N] = {
    GPIO_1, GPIO_2, GPIO_6, GPIO_20,
    GPIO_22, GPIO_23, GPIO_24, GPIO_25,
    GPIO_26, GPIO_27, GPIO_32, GPIO_33,
    GPIO_60, GPIO_69,
};

static int s_pin_dir[PIN_N];
static int s_pin_lvl[PIN_N];
static int s_pin_cycle;
static int s_pin_cycle_lvl;
static lv_timer_t *s_pin_timer;
static lv_obj_t *s_pin_in_btn[PIN_N];
static lv_obj_t *s_pin_out_btn[PIN_N];
static lv_obj_t *s_pin_sw[PIN_N];
static lv_obj_t *s_pin_out_lbl[PIN_N];
static lv_obj_t *s_pin_dot[PIN_N];
static lv_obj_t *s_pin_in_lbl[PIN_N];
static lv_obj_t *s_pin_cycle_btn;
static lv_obj_t *s_pin_cycle_lbl;
static int s_pin_scan;

static lv_obj_t *s_color_canvas;
static uint16_t *s_color_buf;
static int s_color_idx;

static lv_obj_t *s_touch_hint;
static lv_obj_t *s_touch_dot;
static lv_obj_t *s_touch_canvas;
static lv_obj_t *s_touch_done;
static uint16_t *s_touch_buf;
static int s_touch_phase;
static int s_touch_hit;
static int16_t s_touch_lx;
static int16_t s_touch_ly;

static lv_obj_t *s_stress_setup;
static lv_obj_t *s_stress_run;
static lv_obj_t *s_stress_lbl;
static lv_obj_t *s_bounce;
static int s_stress_on;
static int s_stress_ph;
static uint32_t s_stress_t0;
static int s_bx;
static int s_by;
static int s_bdx;
static int s_bdy;
static volatile int s_stress_cam_busy;
static volatile int s_stress_cam_done;

static void open_menu(void);
static void open_auto(void);
static void open_stress(void);
static void open_color(void);
static void open_touch(void);
static void pin_stop_cycle(void);
static void pin_widgets_drop(void);

static int audio_link_busy(void)
{
    return s_audio_busy || s_audio_state == 1 || s_audio_state == 2;
}

static void chrome(lv_obj_t *obj)
{
    lv_obj_set_style_border_width(obj, 0, 0);
    lv_obj_set_style_shadow_width(obj, 0, 0);
    lv_obj_set_style_pad_all(obj, 0, 0);
    lv_obj_set_style_radius(obj, 0, 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_TRANSP, 0);
}

static void style_zh(lv_obj_t *lbl, uint32_t color)
{
    lv_obj_set_style_text_font(lbl, xzh_font_zh(), 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(color), 0);
}

static void motor_init(void)
{
    gpio_dev_unmap(MOTOR_RAIL);
    bk_gpio_disable_pull(MOTOR_RAIL);
    bk_gpio_enable_output(MOTOR_RAIL);
    bk_gpio_set_output_high(MOTOR_RAIL);

    gpio_dev_unmap(MOTOR_GPIO);
    bk_gpio_disable_pull(MOTOR_GPIO);
    bk_gpio_enable_output(MOTOR_GPIO);
    bk_gpio_set_output_low(MOTOR_GPIO);
}

static void motor_set(int on)
{
    bk_gpio_set_output_high(MOTOR_RAIL);
    if (on) {
        bk_gpio_set_output_high(MOTOR_GPIO);
    } else {
        bk_gpio_set_output_low(MOTOR_GPIO);
    }
}

static void set_status(lv_obj_t *icon, bool pass)
{
    lv_obj_t *sym;

    if (icon == NULL) {
        return;
    }
    lv_obj_remove_flag(icon, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_style_bg_color(icon, lv_color_hex(pass ? COL_OK : COL_ERR), 0);
    sym = lv_obj_get_child(icon, 0);
    if (sym != NULL) {
        lv_label_set_text(sym, pass ? LV_SYMBOL_OK : LV_SYMBOL_CLOSE);
    }
}

static void set_val(lv_obj_t *lbl, const char *text, bool err)
{
    if (lbl == NULL || text == NULL) {
        return;
    }
    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_color(lbl, lv_color_hex(err ? COL_ERR : COL_DIM), 0);
}

static void dismiss_confirm(void)
{
    if (s_confirm != NULL) {
        lv_obj_delete(s_confirm);
        s_confirm = NULL;
    }
    s_confirm_cb = NULL;
}

static void on_confirm_btn(lv_event_t *e)
{
    bool pass = (uintptr_t)lv_event_get_user_data(e) != 0;
    void (*cb)(bool) = s_confirm_cb;

    dismiss_confirm();
    if (cb != NULL) {
        cb(pass);
    }
}

static void show_confirm(const char *msg, void (*cb)(bool pass))
{
    lv_obj_t *card;
    lv_obj_t *lbl;
    lv_obj_t *row;
    lv_obj_t *no;
    lv_obj_t *yes;
    lv_obj_t *t;

    if (s_scr == NULL) {
        return;
    }
    dismiss_confirm();
    s_confirm_cb = cb;

    s_confirm = lv_obj_create(s_scr);
    chrome(s_confirm);
    lv_obj_set_size(s_confirm, PANEL_W, PANEL_H);
    lv_obj_set_pos(s_confirm, 0, 0);
    lv_obj_set_style_bg_color(s_confirm, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_confirm, LV_OPA_70, 0);
    lv_obj_remove_flag(s_confirm, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_confirm, LV_OBJ_FLAG_CLICKABLE);

    card = lv_obj_create(s_confirm);
    chrome(card);
    lv_obj_set_size(card, 520, 280);
    lv_obj_center(card);
    lv_obj_set_style_bg_color(card, lv_color_hex(COL_CARD), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 24, 0);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    lbl = lv_label_create(card);
    style_zh(lbl, 0xFFFFFF);
    lv_obj_set_width(lbl, 460);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(lbl, msg);
    lv_obj_align(lbl, LV_ALIGN_TOP_MID, 0, 48);

    row = lv_obj_create(card);
    chrome(row);
    lv_obj_set_size(row, 460, 72);
    lv_obj_align(row, LV_ALIGN_BOTTOM_MID, 0, -24);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_EVENLY,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    no = lv_button_create(row);
    lv_obj_set_size(no, 180, 64);
    lv_obj_set_style_bg_color(no, lv_color_hex(COL_ERR), 0);
    lv_obj_set_style_radius(no, 16, 0);
    lv_obj_add_event_cb(no, on_confirm_btn, LV_EVENT_CLICKED, (void *)(uintptr_t)0);
    t = lv_label_create(no);
    style_zh(t, 0xFFFFFF);
    lv_label_set_text(t, "否");
    lv_obj_center(t);

    yes = lv_button_create(row);
    lv_obj_set_size(yes, 180, 64);
    lv_obj_set_style_bg_color(yes, lv_color_hex(COL_OK), 0);
    lv_obj_set_style_radius(yes, 16, 0);
    lv_obj_add_event_cb(yes, on_confirm_btn, LV_EVENT_CLICKED, (void *)(uintptr_t)1);
    t = lv_label_create(yes);
    style_zh(t, 0xFFFFFF);
    lv_label_set_text(t, "是");
    lv_obj_center(t);
}

static void pin_widgets_drop(void)
{
    int i;

    s_pin_cycle = 0;
    s_pin_cycle_btn = NULL;
    s_pin_cycle_lbl = NULL;
    if (s_pin_timer != NULL) {
        lv_timer_delete(s_pin_timer);
        s_pin_timer = NULL;
    }
    for (i = 0; i < PIN_N; i++) {
        s_pin_in_btn[i] = NULL;
        s_pin_out_btn[i] = NULL;
        s_pin_sw[i] = NULL;
        s_pin_out_lbl[i] = NULL;
        s_pin_dot[i] = NULL;
        s_pin_in_lbl[i] = NULL;
    }
}

static void auto_unload(void)
{
    motor_set(0);
    dismiss_confirm();
    s_wifi_list = NULL;
    s_motor_icon = NULL;
    s_audio_icon = NULL;
    s_audio_btn = NULL;
    s_audio_lbl = NULL;
    s_cam_icon = NULL;
    s_cam_val = NULL;
    s_cell_icon = NULL;
    s_cell_val = NULL;
    s_cell_icon2 = NULL;
    s_cell_val2 = NULL;
    s_wifi_icon = NULL;
    s_wifi_val = NULL;
    s_sd_icon = NULL;
    s_sd_val = NULL;
    s_bat_icon = NULL;
    s_bat_val = NULL;
    s_acc_icon = NULL;
    s_acc_val = NULL;
    s_mag_icon = NULL;
    s_mag_val = NULL;
    pin_widgets_drop();
    if (s_audio_state == 1) {
        cli_app_audio_bt_stop();
    }
}

static void color_unload(void)
{
    s_color_canvas = NULL;
    if (s_color_buf != NULL) {
        psram_free(s_color_buf);
        s_color_buf = NULL;
    }
    s_color_idx = 0;
}

static void touch_unload(void)
{
    s_touch_hint = NULL;
    s_touch_dot = NULL;
    s_touch_canvas = NULL;
    s_touch_done = NULL;
    if (s_touch_buf != NULL) {
        psram_free(s_touch_buf);
        s_touch_buf = NULL;
    }
    s_touch_phase = 0;
    s_touch_hit = 0;
}

static void stress_stop(void)
{
    s_stress_on = 0;
    motor_set(0);
    if (cli_app_camera_preview_running()) {
        (void)cli_app_camera_preview_off();
    }
    s_stress_setup = NULL;
    s_stress_run = NULL;
    s_stress_lbl = NULL;
    s_bounce = NULL;
}

static void page_drop(void)
{
    if (s_timer != NULL) {
        lv_timer_delete(s_timer);
        s_timer = NULL;
    }
    if (s_kind == KIND_AUTO) {
        auto_unload();
    } else if (s_kind == KIND_COLOR) {
        color_unload();
    } else if (s_kind == KIND_TOUCH) {
        touch_unload();
    } else if (s_kind == KIND_STRESS) {
        stress_stop();
    } else if (s_kind == KIND_PIN) {
        pin_widgets_drop();
    }
    s_kind = KIND_NONE;
    dismiss_confirm();
}

static void go(void (*create)(void))
{
    lv_obj_t *old = s_scr;

    page_drop();
    s_scr = NULL;
    create();
    if (old != NULL && old != s_scr) {
        lv_obj_delete(old);
    }
}

static void on_back_home(lv_event_t *e)
{
    lv_obj_t *old;

    (void)e;
    page_drop();
    old = s_scr;
    s_scr = NULL;
    xzh_home_show();
    if (old != NULL) {
        lv_obj_delete(old);
    }
}

static void on_back_menu(lv_event_t *e)
{
    (void)e;
    go(open_menu);
}

static lv_obj_t *make_scr(void)
{
    lv_obj_t *scr = lv_obj_create(NULL);

    chrome(scr);
    lv_obj_set_size(scr, PANEL_W, PANEL_H);
    lv_obj_set_style_bg_color(scr, lv_color_hex(COL_BG), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    s_scr = scr;
    return scr;
}

static lv_obj_t *make_header(lv_obj_t *scr, const char *title, lv_event_cb_t back)
{
    lv_obj_t *h;
    lv_obj_t *btn;
    lv_obj_t *lbl;

    h = lv_obj_create(scr);
    chrome(h);
    lv_obj_set_size(h, PANEL_W, HEADER_H);
    lv_obj_set_pos(h, 0, 0);
    lv_obj_remove_flag(h, LV_OBJ_FLAG_SCROLLABLE);

    btn = lv_button_create(h);
    lv_obj_set_size(btn, 72, 72);
    lv_obj_align(btn, LV_ALIGN_LEFT_MID, 16, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_color(btn, lv_color_white(), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(btn, LV_OPA_20, LV_STATE_PRESSED);
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_add_event_cb(btn, back, LV_EVENT_CLICKED, NULL);
    lbl = lv_label_create(btn);
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(lbl, lv_color_white(), 0);
    lv_label_set_text(lbl, LV_SYMBOL_LEFT);
    lv_obj_center(lbl);

    lbl = lv_label_create(h);
    style_zh(lbl, 0xFFFFFF);
    lv_label_set_text(lbl, title);
    lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 104, 0);
    return h;
}

static lv_obj_t *make_body(lv_obj_t *scr)
{
    lv_obj_t *body = lv_obj_create(scr);

    chrome(body);
    lv_obj_set_size(body, PANEL_W, PANEL_H - HEADER_H);
    lv_obj_set_pos(body, 0, HEADER_H);
    lv_obj_set_style_pad_hor(body, SIDE, 0);
    lv_obj_set_style_pad_ver(body, 12, 0);
    lv_obj_set_style_pad_row(body, ROW_GAP, 0);
    lv_obj_set_flex_flow(body, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(body, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scroll_dir(body, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(body, LV_SCROLLBAR_MODE_AUTO);
    return body;
}

static lv_obj_t *make_menu_row(lv_obj_t *body, const char *title, lv_event_cb_t cb)
{
    lv_obj_t *row = lv_obj_create(body);
    lv_obj_t *lbl;

    chrome(row);
    lv_obj_set_size(row, PANEL_W - 2 * SIDE, ROW_H);
    lv_obj_set_style_bg_color(row, lv_color_hex(COL_CARD), 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(row, 18, 0);
    lv_obj_set_style_pad_hor(row, 24, 0);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(row, cb, LV_EVENT_CLICKED, NULL);

    lbl = lv_label_create(row);
    style_zh(lbl, 0xFFFFFF);
    lv_label_set_text(lbl, title);
    lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 0, 0);

    lbl = lv_label_create(row);
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(COL_DIM), 0);
    lv_label_set_text(lbl, LV_SYMBOL_RIGHT);
    lv_obj_align(lbl, LV_ALIGN_RIGHT_MID, 0, 0);
    return row;
}

static lv_obj_t *make_row(lv_obj_t *body, const char *title, lv_obj_t **icon, lv_obj_t **ctrl)
{
    lv_obj_t *row = lv_obj_create(body);
    lv_obj_t *st;
    lv_obj_t *lbl;
    lv_obj_t *right;

    chrome(row);
    lv_obj_set_size(row, PANEL_W - 2 * SIDE, ROW_H);
    lv_obj_set_style_bg_color(row, lv_color_hex(COL_CARD), 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(row, 18, 0);
    lv_obj_set_style_pad_hor(row, 16, 0);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 10, 0);

    st = lv_obj_create(row);
    chrome(st);
    lv_obj_set_size(st, 36, 36);
    lv_obj_set_style_radius(st, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(st, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(st, lv_color_hex(COL_MUTE), 0);
    lv_obj_add_flag(st, LV_OBJ_FLAG_HIDDEN);
    {
        lv_obj_t *sym = lv_label_create(st);

        lv_obj_set_style_text_font(sym, &lv_font_montserrat_16, 0);
        lv_obj_set_style_text_color(sym, lv_color_white(), 0);
        lv_label_set_text(sym, LV_SYMBOL_OK);
        lv_obj_center(sym);
    }
    *icon = st;

    lbl = lv_label_create(row);
    style_zh(lbl, 0xFFFFFF);
    lv_obj_set_width(lbl, 180);
    lv_label_set_text(lbl, title);

    right = lv_obj_create(row);
    chrome(right);
    lv_obj_set_height(right, ROW_H - 16);
    lv_obj_set_flex_grow(right, 1);
    lv_obj_set_flex_flow(right, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(right, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(right, LV_OBJ_FLAG_SCROLLABLE);
    *ctrl = right;
    return row;
}

static lv_obj_t *make_val(lv_obj_t *ctrl)
{
    lv_obj_t *lbl = lv_label_create(ctrl);

    style_zh(lbl, COL_DIM);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_flex_grow(lbl, 1);
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_RIGHT, 0);
    lv_label_set_text(lbl, "--");
    return lbl;
}

static lv_obj_t *make_pill(lv_obj_t *parent, int w, const char *text)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_t *lbl;

    lv_obj_set_size(btn, w, 52);
    lv_obj_set_style_radius(btn, 14, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(COL_BTN), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lbl = lv_label_create(btn);
    style_zh(lbl, 0xFFFFFF);
    lv_label_set_text(lbl, text);
    lv_obj_center(lbl);
    return btn;
}

static void on_menu_auto(lv_event_t *e)
{
    (void)e;
    go(open_auto);
}

static void on_menu_stress(lv_event_t *e)
{
    (void)e;
    go(open_stress);
}

static void on_menu_color(lv_event_t *e)
{
    (void)e;
    go(open_color);
}

static void on_menu_touch(lv_event_t *e)
{
    (void)e;
    go(open_touch);
}

static void open_menu(void)
{
    lv_obj_t *scr = make_scr();
    lv_obj_t *body;

    s_kind = KIND_MENU;
    make_header(scr, "硬件测试", on_back_home);
    body = make_body(scr);
    make_menu_row(body, "自动测试", on_menu_auto);
    make_menu_row(body, "压力测试", on_menu_stress);
    make_menu_row(body, "屏幕测试", on_menu_color);
    make_menu_row(body, "触摸测试", on_menu_touch);
    lv_screen_load(scr);
}

static void on_motor_confirm(bool pass)
{
    set_status(s_motor_icon, pass);
}

static void on_motor_sw(lv_event_t *e)
{
    lv_obj_t *sw = lv_event_get_target_obj(e);
    int on = lv_obj_has_state(sw, LV_STATE_CHECKED);

    motor_set(on);
    if (on) {
        show_confirm("是否正常震动？", on_motor_confirm);
    } else {
        dismiss_confirm();
    }
}

static void on_audio_confirm(bool pass)
{
    set_status(s_audio_icon, pass);
    s_audio_state = 0;
    if (s_audio_lbl != NULL) {
        lv_label_set_text(s_audio_lbl, "按住录音");
    }
    if (s_audio_btn != NULL) {
        lv_obj_set_style_bg_color(s_audio_btn, lv_color_hex(COL_BTN), 0);
        lv_obj_add_flag(s_audio_btn, LV_OBJ_FLAG_CLICKABLE);
    }
}

static void audio_worker(beken_thread_arg_t arg)
{
    (void)arg;
    if (cli_app_storage_ensure_mounted() != 0 ||
        cli_app_audio_bt_rec("xzh_atest.wav", 5) != 0) {
        s_audio_sd_fail = 1;
        s_audio_state = 0;
        s_audio_seq++;
        s_audio_busy = 0;
        rtos_delete_thread(NULL);
        return;
    }
    if (s_audio_want_stop) {
        cli_app_audio_bt_stop();
    }
    while (cli_app_audio_bt_busy()) {
        if (s_audio_want_stop) {
            cli_app_audio_bt_stop();
        }
        rtos_delay_milliseconds(50);
    }
    s_audio_state = 2;
    s_audio_seq++;
    (void)cli_app_audio_bt_play("xzh_atest.wav");
    while (cli_app_audio_bt_busy()) {
        rtos_delay_milliseconds(100);
    }
    s_audio_state = 3;
    s_audio_seq++;
    s_audio_busy = 0;
    rtos_delete_thread(NULL);
}

static void on_audio_pressed(lv_event_t *e)
{
    beken_thread_t th = NULL;

    (void)e;
    if (s_audio_busy || s_audio_state != 0) {
        return;
    }
    pin_stop_cycle();
    s_audio_want_stop = 0;
    s_audio_sd_fail = 0;
    s_audio_busy = 1;
    s_audio_state = 1;
    s_audio_seq++;
    if (s_audio_lbl != NULL) {
        lv_label_set_text(s_audio_lbl, "录音中");
    }
    if (s_audio_btn != NULL) {
        lv_obj_set_style_bg_color(s_audio_btn, lv_color_hex(0xDC2626), 0);
    }
    if (rtos_create_psram_thread(&th, 5, "xzh_arec", audio_worker, 8192, NULL) != BK_OK) {
        s_audio_busy = 0;
        s_audio_state = 0;
        s_audio_seq++;
        if (s_audio_lbl != NULL) {
            lv_label_set_text(s_audio_lbl, "按住录音");
        }
        if (s_audio_btn != NULL) {
            lv_obj_set_style_bg_color(s_audio_btn, lv_color_hex(COL_BTN), 0);
        }
    }
}

static void on_audio_released(lv_event_t *e)
{
    (void)e;
    s_audio_want_stop = 1;
    if (s_audio_state == 1) {
        cli_app_audio_bt_stop();
    }
}

static void cam_worker(beken_thread_arg_t arg)
{
    (void)arg;
    s_cam_ok = (cli_app_camera_detect() == 0);
    s_cam_seq++;
    s_cam_busy = 0;
    rtos_delete_thread(NULL);
}

static void cam_prev_worker(beken_thread_arg_t arg)
{
    (void)arg;
    (void)cli_app_camera_preview_on();
    s_cam_prev_busy = 0;
    rtos_delete_thread(NULL);
}

static void on_cam_preview(lv_event_t *e)
{
    beken_thread_t th = NULL;

    (void)e;
    if (s_cam_prev_busy || s_cam_busy || cli_app_camera_preview_running()) {
        return;
    }
    s_cam_prev_busy = 1;
    if (rtos_create_psram_thread(&th, 5, "xzh_cprv", cam_prev_worker, 8192, NULL) != BK_OK) {
        s_cam_prev_busy = 0;
    }
}

static void wifi_ensure(void)
{
    if (!s_wifi_ready && bk_wifi_init() == BK_OK) {
        s_wifi_ready = true;
    }
}

static void wifi_worker(beken_thread_arg_t arg)
{
    wifi_scan_result_t res;
    int n = 0;

    (void)arg;
    memset(&res, 0, sizeof(res));
    memset(s_wifi_ssids, 0, sizeof(s_wifi_ssids));
    memset(s_wifi_rssi, 0, sizeof(s_wifi_rssi));
    wifi_ensure();
    if (!s_wifi_ready || bk_wifi_scan_start(NULL) != BK_OK) {
        s_wifi_n = 0;
        s_wifi_seq++;
        s_wifi_busy = 0;
        rtos_delete_thread(NULL);
        return;
    }
    rtos_delay_milliseconds(1500);
    for (int i = 0; i < 15; i++) {
        rtos_delay_milliseconds(300);
        memset(&res, 0, sizeof(res));
        if (bk_wifi_scan_get_result(&res) == BK_OK && res.ap_num > 0) {
            break;
        }
        if (res.aps != NULL) {
            bk_wifi_scan_free_result(&res);
        }
        memset(&res, 0, sizeof(res));
    }
    if (res.aps != NULL) {
        for (int i = 0; i < res.ap_num && n < WIFI_SSID_N; i++) {
            int j;
            bool dup = false;

            res.aps[i].ssid[WIFI_SSID_STR_LEN - 1] = '\0';
            if (res.aps[i].ssid[0] == '\0') {
                continue;
            }
            for (j = 0; j < n; j++) {
                if (strcmp(s_wifi_ssids[j], res.aps[i].ssid) == 0) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                snprintf(s_wifi_ssids[n], WIFI_SSID_STR_LEN, "%s", res.aps[i].ssid);
                s_wifi_rssi[n] = res.aps[i].rssi;
                n++;
            }
        }
        bk_wifi_scan_free_result(&res);
    }
    s_wifi_n = n;
    s_wifi_seq++;
    s_wifi_busy = 0;
    rtos_delete_thread(NULL);
}

static void dismiss_wifi_list(void)
{
    if (s_wifi_list != NULL) {
        lv_obj_delete(s_wifi_list);
        s_wifi_list = NULL;
    }
}

static void on_wifi_list_close(lv_event_t *e)
{
    (void)e;
    dismiss_wifi_list();
}

static void show_wifi_list(void)
{
    lv_obj_t *card;
    lv_obj_t *lbl;
    lv_obj_t *area;
    lv_obj_t *btn;
    int i;
    char buf[40];

    if (s_scr == NULL) {
        return;
    }
    dismiss_wifi_list();

    s_wifi_list = lv_obj_create(s_scr);
    chrome(s_wifi_list);
    lv_obj_set_size(s_wifi_list, PANEL_W, PANEL_H);
    lv_obj_set_pos(s_wifi_list, 0, 0);
    lv_obj_set_style_bg_color(s_wifi_list, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_wifi_list, LV_OPA_80, 0);
    lv_obj_remove_flag(s_wifi_list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_wifi_list, LV_OBJ_FLAG_CLICKABLE);

    card = lv_obj_create(s_wifi_list);
    chrome(card);
    lv_obj_set_size(card, 640, 560);
    lv_obj_center(card);
    lv_obj_set_style_bg_color(card, lv_color_hex(COL_CARD), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 20, 0);
    lv_obj_set_style_pad_all(card, 20, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(card, 10, 0);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    lbl = lv_label_create(card);
    style_zh(lbl, 0xFFFFFF);
    lv_label_set_text(lbl, "附近 WiFi");
    lv_obj_set_width(lbl, lv_pct(100));

    lbl = lv_label_create(card);
    style_zh(lbl, COL_DIM);
    if (s_wifi_n > 0) {
        snprintf(buf, sizeof(buf), "共 %d 个网络", s_wifi_n);
        lv_label_set_text(lbl, buf);
    } else {
        lv_label_set_text(lbl, s_wifi_busy ? "扫描中" : "扫描失败");
    }
    lv_obj_set_width(lbl, lv_pct(100));

    area = lv_obj_create(card);
    chrome(area);
    lv_obj_set_width(area, lv_pct(100));
    lv_obj_set_flex_grow(area, 1);
    lv_obj_set_style_bg_color(area, lv_color_hex(0x12151C), 0);
    lv_obj_set_style_bg_opa(area, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(area, 14, 0);
    lv_obj_set_style_pad_all(area, 8, 0);
    lv_obj_set_style_pad_row(area, 6, 0);
    lv_obj_set_flex_flow(area, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(area, LV_DIR_VER);

    for (i = 0; i < s_wifi_n; i++) {
        lv_obj_t *item = lv_obj_create(area);
        lv_obj_t *ssid;
        lv_obj_t *meta;

        chrome(item);
        lv_obj_set_width(item, lv_pct(100));
        lv_obj_set_height(item, 52);
        lv_obj_set_style_bg_color(item, lv_color_hex(0x202736), 0);
        lv_obj_set_style_bg_opa(item, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(item, 12, 0);
        lv_obj_set_style_pad_hor(item, 12, 0);
        lv_obj_remove_flag(item, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_flex_flow(item, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(item, LV_FLEX_ALIGN_SPACE_BETWEEN,
                              LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

        ssid = lv_label_create(item);
        style_zh(ssid, 0xFFFFFF);
        lv_obj_set_flex_grow(ssid, 1);
        lv_label_set_long_mode(ssid, LV_LABEL_LONG_DOT);
        lv_label_set_text(ssid, s_wifi_ssids[i]);

        meta = lv_label_create(item);
        style_zh(meta, COL_DIM);
        snprintf(buf, sizeof(buf), "%d dBm", s_wifi_rssi[i]);
        lv_label_set_text(meta, buf);
    }

    btn = make_pill(card, 160, "关闭");
    lv_obj_set_style_bg_color(btn, lv_color_hex(COL_MUTE), 0);
    lv_obj_add_event_cb(btn, on_wifi_list_close, LV_EVENT_CLICKED, NULL);
}

static void on_wifi_list(lv_event_t *e)
{
    (void)e;
    show_wifi_list();
}

static void make_cell_card(lv_obj_t *body)
{
    lv_obj_t *card = lv_obj_create(body);
    lv_obj_t *row;
    lv_obj_t *st;
    lv_obj_t *lbl;

    chrome(card);
    lv_obj_set_size(card, PANEL_W - 2 * SIDE, ROW_H * 2 + 12);
    lv_obj_set_style_bg_color(card, lv_color_hex(COL_CARD), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 18, 0);
    lv_obj_set_style_pad_hor(card, 16, 0);
    lv_obj_set_style_pad_ver(card, 8, 0);
    lv_obj_set_style_pad_row(card, 4, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    row = lv_obj_create(card);
    chrome(row);
    lv_obj_set_size(row, PANEL_W - 2 * SIDE - 32, ROW_H - 8);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 10, 0);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    st = lv_obj_create(row);
    chrome(st);
    lv_obj_set_size(st, 36, 36);
    lv_obj_set_style_radius(st, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(st, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(st, lv_color_hex(COL_MUTE), 0);
    lv_obj_add_flag(st, LV_OBJ_FLAG_HIDDEN);
    {
        lv_obj_t *sym = lv_label_create(st);

        lv_obj_set_style_text_font(sym, &lv_font_montserrat_16, 0);
        lv_obj_set_style_text_color(sym, lv_color_white(), 0);
        lv_label_set_text(sym, LV_SYMBOL_OK);
        lv_obj_center(sym);
    }
    s_cell_icon = st;
    lbl = lv_label_create(row);
    style_zh(lbl, 0xFFFFFF);
    lv_obj_set_width(lbl, 200);
    lv_label_set_text(lbl, "4G 内置卡");
    s_cell_val = make_val(row);
    lv_label_set_text(s_cell_val, "检测中");

    row = lv_obj_create(card);
    chrome(row);
    lv_obj_set_size(row, PANEL_W - 2 * SIDE - 32, ROW_H - 8);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 10, 0);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    st = lv_obj_create(row);
    chrome(st);
    lv_obj_set_size(st, 36, 36);
    lv_obj_set_style_radius(st, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(st, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(st, lv_color_hex(COL_MUTE), 0);
    lv_obj_add_flag(st, LV_OBJ_FLAG_HIDDEN);
    {
        lv_obj_t *sym = lv_label_create(st);

        lv_obj_set_style_text_font(sym, &lv_font_montserrat_16, 0);
        lv_obj_set_style_text_color(sym, lv_color_white(), 0);
        lv_label_set_text(sym, LV_SYMBOL_OK);
        lv_obj_center(sym);
    }
    s_cell_icon2 = st;
    lbl = lv_label_create(row);
    style_zh(lbl, 0xFFFFFF);
    lv_obj_set_width(lbl, 200);
    lv_label_set_text(lbl, "4G 外置卡");
    s_cell_val2 = make_val(row);
    lv_label_set_text(s_cell_val2, "等待测试");
}

static void cell_copy_msg(char *dst, size_t dst_sz, const char *msg)
{
    strncpy(dst, msg, dst_sz - 1);
    dst[dst_sz - 1] = '\0';
}

static void cell_set_int(int ok, const char *msg)
{
    s_cell_ok = ok;
    cell_copy_msg(s_cell_msg, sizeof(s_cell_msg), msg);
}

static void cell_set_ext(int ok, const char *msg)
{
    s_cell_ok2 = ok;
    cell_copy_msg(s_cell_msg2, sizeof(s_cell_msg2), msg);
}

static void cell_publish(void)
{
    s_cell_seq++;
}

static void sd_worker(beken_thread_arg_t arg)
{
    (void)arg;
    s_sd_ok = (cli_app_storage_ensure_mounted() == 0);
    s_sd_seq++;
    s_sd_busy = 0;
    rtos_delete_thread(NULL);
}

/* Same order as cli/modem_cli.c: flow pins before reset. GPIO47 stays high. */
static void cell_power_on(void)
{
    gpio_config_t cfg;

    gpio_dev_unmap(GPIO_40);
    cfg.func_mode = GPIO_SECOND_FUNC_DISABLE;
    cfg.io_mode = GPIO_INPUT_ENABLE;
    cfg.pull_mode = GPIO_PULL_UP_EN;
    bk_gpio_set_config(GPIO_40, &cfg);

    gpio_dev_unmap(GPIO_41);
    cfg.func_mode = GPIO_SECOND_FUNC_DISABLE;
    cfg.io_mode = GPIO_OUTPUT_ENABLE;
    cfg.pull_mode = GPIO_PULL_DISABLE;
    bk_gpio_set_config(GPIO_41, &cfg);
    bk_gpio_set_output_high(GPIO_41);

    gpio_dev_unmap(GPIO_42);
    gpio_dev_unmap(GPIO_43);
    gpio_dev_map(GPIO_42, GPIO_DEV_UART1_RXD);
    gpio_dev_map(GPIO_43, GPIO_DEV_UART1_TXD);
    bk_gpio_pull_up(GPIO_42);
    bk_gpio_pull_up(GPIO_43);

    gpio_dev_unmap(GPIO_21);
    bk_gpio_disable_pull(GPIO_21);
    bk_gpio_enable_output(GPIO_21);
    bk_gpio_set_output_low(GPIO_21);

    gpio_dev_unmap(GPIO_47);
    bk_gpio_disable_pull(GPIO_47);
    bk_gpio_enable_output(GPIO_47);
    bk_gpio_set_output_high(GPIO_47);
    rtos_delay_milliseconds(50);
    rtos_delay_milliseconds(100);
    bk_gpio_set_output_high(GPIO_21);
}

static int cell_modem_up(void)
{
    uint8_t st = bk_modem_get_state();

    return (st == PPP_START || st == MODEM_CONNED);
}

static int cell_ensure_modem(void)
{
    if (cell_modem_up()) {
        return 0;
    }

    cell_power_on();
    rtos_delay_milliseconds(2000);
    bk_modem_deinit();
    rtos_delay_milliseconds(100);
    /* Proven path: ap_cmd modem init (PPP). Do not use UART_NIC here. */
    if (bk_modem_init(PPP_MODE, UART_IF) != BK_OK) {
        return -1;
    }
    return 0;
}

static int cell_wait_cpin(int sec)
{
    int i;

    for (i = 0; i < sec; i++) {
        if (bk_modem_at_cpin() == BK_OK) {
            return 0;
        }
        rtos_delay_milliseconds(1000);
    }
    return -1;
}

static int cell_wait_cereg(int sec)
{
    int i;

    for (i = 0; i < sec; i++) {
        if (bk_modem_at_get_ps_reg() == BK_OK) {
            return 0;
        }
        rtos_delay_milliseconds(1000);
    }
    return -1;
}

static void cell_enter_at(void)
{
    /* Guard time, then +++ out of PPP data, then ATH. */
    rtos_delay_milliseconds(1000);
    (void)bk_modem_at_enter_cmd_mode();
    rtos_delay_milliseconds(1000);
    (void)bk_modem_at_disconnect();
    rtos_delay_milliseconds(300);
    (void)bk_modem_at_ready();
}

static void cell_worker(beken_thread_arg_t arg)
{
    int i;
    int int_ok = 0;

    (void)arg;
    cell_set_int(0, "未连接");
    cell_set_ext(0, "等待测试");
    cell_publish();

    /* AT timer exists only after bk_modem_init. Do not send AT before that. */
    if (cell_ensure_modem() != 0) {
        cell_set_int(0, "打开失败");
        cell_set_ext(0, "打开失败");
        goto done;
    }

    for (i = 0; i < 45; i++) {
        if (cell_modem_up()) {
            int_ok = 1;
            break;
        }
        rtos_delay_milliseconds(1000);
    }
    cell_set_int(int_ok, int_ok ? "已连接" : "未连接");
    cell_set_ext(0, "检测中");
    cell_publish();

    /* Pause DCE so MODEM_CHECK cannot force SimSlot 1 during the external test. */
    bk_modem_at_factory_hold(1);
    /* PPP data mode holds UART. Drop it before SimSlot 0 AT. */
    cell_enter_at();
    if (bk_modem_at_select_sim(0) != BK_OK) {
        cell_set_ext(0, "切卡失败");
        goto restore;
    }

    if (cell_wait_cpin(15) != 0) {
        cell_set_ext(0, "未检测到");
        goto restore;
    }
    if (cell_wait_cereg(20) != 0) {
        cell_set_ext(0, "未连接");
        goto restore;
    }
    cell_set_ext(1, "已连接");

restore:
    (void)bk_modem_at_select_sim(1);
    bk_modem_at_factory_hold(0);

done:
    cell_publish();
    s_cell_busy = 0;
    rtos_delete_thread(NULL);
}

static void sd_apply(void)
{
    if (s_sd_val == NULL) {
        return;
    }
    if (s_sd_ok) {
        set_val(s_sd_val, "已挂载", false);
        set_status(s_sd_icon, true);
    } else {
        set_val(s_sd_val, "未挂载", true);
        set_status(s_sd_icon, false);
    }
}

static bk_err_t sns_wr(uint8_t addr, uint8_t reg, uint8_t val)
{
    uint8_t frame[2] = {reg, val};

    if (s_sns_i2c == NULL) {
        return BK_FAIL;
    }
    return sw_i2c_master_write(s_sns_i2c, addr, frame, 2, 100);
}

static bk_err_t sns_rd(uint8_t addr, uint8_t reg, uint8_t *buf, uint8_t len)
{
    i2c_mem_param_t p;

    if (s_sns_i2c == NULL || buf == NULL || len == 0) {
        return BK_FAIL;
    }
    memset(&p, 0, sizeof(p));
    p.dev_addr = addr;
    p.mem_addr = reg;
    p.mem_addr_size = I2C_MEM_ADDR_SIZE_8BIT;
    p.data = buf;
    p.data_size = len;
    p.timeout_ms = 100;
    return sw_i2c_memory_read(s_sns_i2c, &p);
}

static int qmc_set_mode(uint8_t addr, uint8_t mode)
{
    if (sns_wr(addr, QMC_REG_CR1, (uint8_t)(QMC_CR1_BASE | (mode & 0x03))) != BK_OK) {
        return 0;
    }
    if (sns_wr(addr, QMC_REG_CR2, QMC_CR2_VAL) != BK_OK) {
        return 0;
    }
    rtos_delay_milliseconds(20);
    return 1;
}

static int qmc_setup(uint8_t addr, uint8_t *chip_id)
{
    uint8_t id = 0;
    uint8_t cr1 = 0;
    uint8_t cr2 = 0;

    if (sns_rd(addr, QMC_REG_CHIP_ID, &id, 1) != BK_OK || id != QMC_CHIP_ID) {
        LOGI("QMC6309 @0x%02x CHIP_ID=0x%02x\r\n", addr, id);
        return 0;
    }
    *chip_id = id;
    if (sns_wr(addr, QMC_REG_CR2, QMC_CR2_SOFT_RST) != BK_OK) {
        return 0;
    }
    rtos_delay_milliseconds(25);
    if (sns_wr(addr, QMC_REG_CR2, 0x00) != BK_OK) {
        return 0;
    }
    rtos_delay_milliseconds(25);
    if (!qmc_set_mode(addr, QMC_MODE_SUSPEND) ||
        !qmc_set_mode(addr, QMC_MODE_NORMAL) ||
        !qmc_set_mode(addr, QMC_MODE_SUSPEND) ||
        !qmc_set_mode(addr, QMC_MODE_CONTIN)) {
        LOGE("QMC6309 mode sequence write failed\r\n");
        return 0;
    }
    rtos_delay_milliseconds(50);
    if (sns_rd(addr, QMC_REG_CR1, &cr1, 1) != BK_OK ||
        sns_rd(addr, QMC_REG_CR2, &cr2, 1) != BK_OK) {
        LOGE("QMC6309 CR1/CR2 readback failed\r\n");
        return 0;
    }
    LOGI("QMC6309 configured: CR1=0x%02x CR2=0x%02x\r\n", cr1, cr2);
    if (cr1 != QMC_CR1_CONTIN || (cr2 & QMC_CR2_VAL) != QMC_CR2_VAL) {
        LOGE("QMC6309 not in continuous mode\r\n");
        return 0;
    }
    return 1;
}

static void sensor_worker(beken_thread_arg_t arg)
{
    sw_i2c_config_t cfg;
    uint8_t who = 0;
    uint8_t id = 0;

    (void)arg;
    if (s_sns_i2c == NULL) {
        cfg.sda_pin = SNS_SDA;
        cfg.scl_pin = SNS_SCL;
        s_sns_i2c = sw_i2c_init(&cfg);
    }
    s_acc_ok = 0;
    s_mag_ok = 0;
    s_mag_addr = 0;
    if (s_sns_i2c != NULL) {
        if (sns_rd(SC7A20H_ADDR, 0x0F, &who, 1) == BK_OK && who != 0) {
            s_acc_who = who;
            (void)sns_wr(SC7A20H_ADDR, 0x20, 0x57);
            (void)sns_wr(SC7A20H_ADDR, 0x23, 0x88);
            s_acc_ok = 1;
            LOGI("SC7A20H WHO_AM_I=0x%02x\r\n", who);
        } else {
            LOGI("SC7A20H WHO_AM_I=0x%02x\r\n", who);
        }
        if (qmc_setup(QMC6309_ADDR, &id)) {
            s_mag_addr = QMC6309_ADDR;
            s_mag_id = id;
            s_mag_ok = 1;
            LOGI("QMC6309 online, ID=0x%02x\r\n", s_mag_id);
        }
    }
    s_sns_seq++;
    s_sns_busy = 0;
    rtos_delete_thread(NULL);
}

static void acc_poll(void)
{
    uint8_t buf[6];
    char text[64];
    int16_t rx, ry, rz;

    if (s_acc_val == NULL) {
        return;
    }
    if (!s_acc_ok) {
        set_val(s_acc_val, "I2C未检测到", true);
        set_status(s_acc_icon, false);
        return;
    }
    if (sns_rd(SC7A20H_ADDR, (uint8_t)(0x28 | 0x80), buf, 6) != BK_OK) {
        set_val(s_acc_val, "读取失败", true);
        set_status(s_acc_icon, false);
        return;
    }
    rx = (int16_t)((buf[1] << 8) | buf[0]);
    ry = (int16_t)((buf[3] << 8) | buf[2]);
    rz = (int16_t)((buf[5] << 8) | buf[4]);
    snprintf(text, sizeof(text), "X:%dmg Y:%dmg Z:%dmg", rx >> 4, ry >> 4, rz >> 4);
    set_val(s_acc_val, text, false);
    set_status(s_acc_icon, true);
}

static void mag_poll(void)
{
    uint8_t buf[6];
    uint8_t st = 0;
    char text[64];
    int16_t mx, my, mz;
    int fresh;

    if (s_mag_val == NULL) {
        return;
    }
    if (!s_mag_ok || s_mag_addr == 0) {
        set_val(s_mag_val, "I2C未检测到", true);
        set_status(s_mag_icon, false);
        return;
    }
    if (sns_rd(s_mag_addr, QMC_REG_STATUS, &st, 1) != BK_OK) {
        set_val(s_mag_val, "读取失败", true);
        set_status(s_mag_icon, false);
        return;
    }
    if (sns_rd(s_mag_addr, QMC_REG_XOUT_L, buf, 6) != BK_OK) {
        set_val(s_mag_val, "读取失败", true);
        set_status(s_mag_icon, false);
        return;
    }
    mx = (int16_t)((buf[1] << 8) | buf[0]);
    my = (int16_t)((buf[3] << 8) | buf[2]);
    mz = (int16_t)((buf[5] << 8) | buf[4]);
    if (st & QMC_STATUS_OVL) {
        LOGI("QMC6309 OVL STATUS=0x%02x raw=%d,%d,%d\r\n", st, mx, my, mz);
    }
    fresh = (st & QMC_STATUS_DRDY) != 0;
    if (!fresh) {
        static int s_mag_drdy_warned;

        if (!s_mag_drdy_warned) {
            LOGI("QMC6309 no DRDY STATUS=0x%02x\r\n", st);
            s_mag_drdy_warned = 1;
        }
    }
    snprintf(text, sizeof(text), "X:%d Y:%d Z:%d", mx, my, mz);
    set_val(s_mag_val, text, !fresh);
    set_status(s_mag_icon, fresh);
}

static void pin_apply(int i)
{
    gpio_id_t id;
    gpio_config_t cfg;

    if (i < 0 || i >= PIN_N) {
        return;
    }
    id = s_pin_id[i];
    gpio_dev_unmap(id);
    memset(&cfg, 0, sizeof(cfg));
    cfg.func_mode = GPIO_SECOND_FUNC_DISABLE;
    if (s_pin_dir[i] == PIN_OUT) {
        cfg.io_mode = GPIO_OUTPUT_ENABLE;
        cfg.pull_mode = GPIO_PULL_DISABLE;
        bk_gpio_set_config(id, &cfg);
        if (s_pin_lvl[i]) {
            bk_gpio_set_output_high(id);
        } else {
            bk_gpio_set_output_low(id);
        }
    } else {
        cfg.io_mode = GPIO_INPUT_ENABLE;
        cfg.pull_mode = GPIO_PULL_DISABLE;
        bk_gpio_set_config(id, &cfg);
    }
}

static void pin_set_level_text(lv_obj_t *lbl, int high)
{
    if (lbl == NULL) {
        return;
    }
    lv_label_set_text(lbl, high ? "高" : "低");
    lv_obj_set_style_text_color(lbl, lv_color_hex(high ? COL_OK : 0x6B7280), 0);
}

static void pin_refresh(int i)
{
    int out = (s_pin_dir[i] == PIN_OUT);

    if (s_pin_in_btn[i] != NULL) {
        lv_obj_set_style_bg_color(s_pin_in_btn[i],
                                  lv_color_hex(out ? COL_MUTE : COL_BTN), 0);
    }
    if (s_pin_out_btn[i] != NULL) {
        lv_obj_set_style_bg_color(s_pin_out_btn[i],
                                  lv_color_hex(out ? COL_BTN : COL_MUTE), 0);
    }
    if (out) {
        if (s_pin_sw[i] != NULL) {
            lv_obj_remove_flag(s_pin_sw[i], LV_OBJ_FLAG_HIDDEN);
            if (s_pin_lvl[i]) {
                lv_obj_add_state(s_pin_sw[i], LV_STATE_CHECKED);
            } else {
                lv_obj_remove_state(s_pin_sw[i], LV_STATE_CHECKED);
            }
        }
        if (s_pin_out_lbl[i] != NULL) {
            lv_obj_remove_flag(s_pin_out_lbl[i], LV_OBJ_FLAG_HIDDEN);
            pin_set_level_text(s_pin_out_lbl[i], s_pin_lvl[i]);
        }
        if (s_pin_dot[i] != NULL) {
            lv_obj_add_flag(s_pin_dot[i], LV_OBJ_FLAG_HIDDEN);
        }
        if (s_pin_in_lbl[i] != NULL) {
            lv_obj_add_flag(s_pin_in_lbl[i], LV_OBJ_FLAG_HIDDEN);
        }
    } else {
        if (s_pin_sw[i] != NULL) {
            lv_obj_add_flag(s_pin_sw[i], LV_OBJ_FLAG_HIDDEN);
        }
        if (s_pin_out_lbl[i] != NULL) {
            lv_obj_add_flag(s_pin_out_lbl[i], LV_OBJ_FLAG_HIDDEN);
        }
        if (s_pin_dot[i] != NULL) {
            lv_obj_remove_flag(s_pin_dot[i], LV_OBJ_FLAG_HIDDEN);
        }
        if (s_pin_in_lbl[i] != NULL) {
            lv_obj_remove_flag(s_pin_in_lbl[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void pin_read_one(int i)
{
    int lvl;

    if (i < 0 || i >= PIN_N || s_pin_dir[i] != PIN_IN) {
        return;
    }
    lvl = bk_gpio_get_input(s_pin_id[i]) ? 1 : 0;
    s_pin_lvl[i] = lvl;
    if (s_pin_dot[i] != NULL) {
        lv_obj_set_style_bg_color(s_pin_dot[i],
                                  lv_color_hex(lvl ? COL_OK : 0x6B7280), 0);
    }
    pin_set_level_text(s_pin_in_lbl[i], lvl);
}

static void pin_refresh_inputs(void)
{
    int n;

    if (audio_link_busy()) {
        return;
    }
    for (n = 0; n < PIN_N; n++) {
        int i = s_pin_scan;

        s_pin_scan = (s_pin_scan + 1) % PIN_N;
        if (s_pin_dir[i] == PIN_IN) {
            pin_read_one(i);
            return;
        }
    }
}

static void pin_stop_cycle(void)
{
    s_pin_cycle = 0;
    if (s_pin_cycle_btn != NULL) {
        lv_obj_set_style_bg_color(s_pin_cycle_btn, lv_color_hex(COL_MUTE), 0);
        lv_obj_set_style_border_width(s_pin_cycle_btn, 0, 0);
    }
    if (s_pin_cycle_lbl != NULL) {
        lv_label_set_text(s_pin_cycle_lbl, "全部输出 周期方波");
    }
}

static void pin_timer(lv_timer_t *t)
{
    (void)t;
    if (audio_link_busy()) {
        return;
    }
    if (s_pin_cycle) {
        int i;

        s_pin_cycle_lvl = !s_pin_cycle_lvl;
        for (i = 0; i < PIN_N; i++) {
            if (s_pin_dir[i] != PIN_OUT) {
                continue;
            }
            s_pin_lvl[i] = s_pin_cycle_lvl;
            pin_apply(i);
            pin_refresh(i);
        }
    }
    pin_refresh_inputs();
}

static void on_pin_dir(lv_event_t *e)
{
    intptr_t packed = (intptr_t)lv_event_get_user_data(e);
    int i = (int)(packed >> 1);
    int dir = (int)(packed & 1);

    if (i < 0 || i >= PIN_N || audio_link_busy()) {
        return;
    }
    if (s_pin_cycle) {
        pin_stop_cycle();
    }
    s_pin_dir[i] = dir;
    s_pin_lvl[i] = 0;
    pin_apply(i);
    pin_refresh(i);
    if (dir == PIN_IN) {
        pin_read_one(i);
    }
}

static void on_pin_sw(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    lv_obj_t *sw = lv_event_get_target_obj(e);

    if (i < 0 || i >= PIN_N || audio_link_busy()) {
        return;
    }
    if (s_pin_cycle) {
        pin_stop_cycle();
    }
    s_pin_lvl[i] = lv_obj_has_state(sw, LV_STATE_CHECKED) ? 1 : 0;
    pin_apply(i);
    pin_refresh(i);
}

static void on_pin_cycle(lv_event_t *e)
{
    int i;

    (void)e;
    if (audio_link_busy()) {
        return;
    }
    if (s_pin_cycle) {
        pin_stop_cycle();
        return;
    }
    for (i = 0; i < PIN_N; i++) {
        s_pin_dir[i] = PIN_OUT;
        s_pin_lvl[i] = 0;
        pin_apply(i);
        pin_refresh(i);
    }
    s_pin_cycle_lvl = 0;
    s_pin_cycle = 1;
    if (s_pin_cycle_btn != NULL) {
        lv_obj_set_style_bg_color(s_pin_cycle_btn, lv_color_hex(COL_BTN), 0);
        lv_obj_set_style_border_color(s_pin_cycle_btn, lv_color_hex(0x60A5FA), 0);
        lv_obj_set_style_border_width(s_pin_cycle_btn, 2, 0);
    }
    if (s_pin_cycle_lbl != NULL) {
        lv_label_set_text(s_pin_cycle_lbl, "方波运行中 点击停止");
    }
}

static lv_obj_t *make_dir_btn(lv_obj_t *parent, const char *text, int i, int dir)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_t *lbl;

    lv_obj_set_size(btn, 84, 44);
    lv_obj_set_style_radius(btn, 12, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(COL_MUTE), 0);
    lv_obj_add_event_cb(btn, on_pin_dir, LV_EVENT_CLICKED,
                        (void *)(intptr_t)((i << 1) | dir));
    lbl = lv_label_create(btn);
    style_zh(lbl, 0xFFFFFF);
    lv_label_set_text(lbl, text);
    lv_obj_center(lbl);
    return btn;
}

static void make_pin_row(lv_obj_t *parent, int i, int row_w)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_t *lbl;
    lv_obj_t *ctrl;
    char name[12];

    chrome(row);
    lv_obj_set_size(row, row_w, ROW_H);
    lv_obj_set_style_bg_color(row, lv_color_hex(0x12151C), 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(row, 14, 0);
    lv_obj_set_style_pad_hor(row, 12, 0);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 10, 0);

    snprintf(name, sizeof(name), "GPIO%d", (int)s_pin_id[i]);
    lbl = lv_label_create(row);
    style_zh(lbl, 0xFFFFFF);
    lv_obj_set_width(lbl, 120);
    lv_label_set_text(lbl, name);

    s_pin_in_btn[i] = make_dir_btn(row, "输入", i, PIN_IN);
    s_pin_out_btn[i] = make_dir_btn(row, "输出", i, PIN_OUT);

    ctrl = lv_obj_create(row);
    chrome(ctrl);
    lv_obj_set_height(ctrl, ROW_H - 16);
    lv_obj_set_flex_grow(ctrl, 1);
    lv_obj_set_flex_flow(ctrl, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(ctrl, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(ctrl, 8, 0);
    lv_obj_remove_flag(ctrl, LV_OBJ_FLAG_SCROLLABLE);

    s_pin_out_lbl[i] = lv_label_create(ctrl);
    style_zh(s_pin_out_lbl[i], 0x6B7280);
    lv_label_set_text(s_pin_out_lbl[i], "低");

    s_pin_sw[i] = lv_switch_create(ctrl);
    lv_obj_set_size(s_pin_sw[i], 80, 40);
    lv_obj_set_style_bg_color(s_pin_sw[i], lv_color_hex(COL_MUTE), 0);
    lv_obj_set_style_bg_color(s_pin_sw[i], lv_color_hex(COL_OK),
                              LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_add_event_cb(s_pin_sw[i], on_pin_sw, LV_EVENT_VALUE_CHANGED,
                        (void *)(intptr_t)i);

    s_pin_dot[i] = lv_obj_create(ctrl);
    chrome(s_pin_dot[i]);
    lv_obj_set_size(s_pin_dot[i], 22, 22);
    lv_obj_set_style_radius(s_pin_dot[i], LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(s_pin_dot[i], LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_pin_dot[i], lv_color_hex(0x6B7280), 0);

    s_pin_in_lbl[i] = lv_label_create(ctrl);
    style_zh(s_pin_in_lbl[i], 0x6B7280);
    lv_label_set_text(s_pin_in_lbl[i], "低");

    s_pin_dir[i] = PIN_IN;
    s_pin_lvl[i] = 0;
    pin_apply(i);
    pin_refresh(i);
}

static void make_pin_card(lv_obj_t *body)
{
    lv_obj_t *card = lv_obj_create(body);
    lv_obj_t *title_row;
    lv_obj_t *title;
    lv_obj_t *hint;
    lv_obj_t *cycle;
    int inner = PANEL_W - 2 * SIDE - 32;
    int i;

    chrome(card);
    lv_obj_set_width(card, PANEL_W - 2 * SIDE);
    lv_obj_set_height(card, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(card, lv_color_hex(COL_CARD), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 18, 0);
    lv_obj_set_style_pad_all(card, 16, 0);
    lv_obj_set_style_pad_row(card, ROW_GAP, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_START);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    title_row = lv_obj_create(card);
    chrome(title_row);
    lv_obj_set_size(title_row, inner, 48);
    lv_obj_remove_flag(title_row, LV_OBJ_FLAG_SCROLLABLE);

    title = lv_label_create(title_row);
    style_zh(title, 0xFFFFFF);
    lv_label_set_text(title, "引脚测试");
    lv_obj_align(title, LV_ALIGN_LEFT_MID, 0, 0);

    hint = lv_label_create(title_row);
    style_zh(hint, COL_DIM);
    lv_label_set_text(hint, "主控 GPIO");
    lv_obj_align(hint, LV_ALIGN_RIGHT_MID, 0, 0);

    s_pin_cycle = 0;
    for (i = 0; i < PIN_N; i++) {
        make_pin_row(card, i, inner);
    }

    cycle = lv_button_create(card);
    s_pin_cycle_btn = cycle;
    lv_obj_set_size(cycle, inner, 72);
    lv_obj_set_style_radius(cycle, 18, 0);
    lv_obj_set_style_bg_color(cycle, lv_color_hex(COL_MUTE), 0);
    lv_obj_set_style_shadow_width(cycle, 0, 0);
    lv_obj_add_event_cb(cycle, on_pin_cycle, LV_EVENT_CLICKED, NULL);
    s_pin_cycle_lbl = lv_label_create(cycle);
    style_zh(s_pin_cycle_lbl, 0xFFFFFF);
    lv_label_set_text(s_pin_cycle_lbl, "全部输出 周期方波");
    lv_obj_center(s_pin_cycle_lbl);

    if (s_pin_timer == NULL) {
        s_pin_timer = lv_timer_create(pin_timer, 500, NULL);
    }
}

static void bat_poll(void)
{
#if CONFIG_XIAOZHI_BQ27220
    bq27220_sample_t s;
    char buf[40];
    const char *st;

    if (s_bat_val == NULL) {
        return;
    }
    if (bq27220_read_sample(&s) != BK_OK) {
        if (bq27220_get_latest(&s) != BK_OK) {
            set_val(s_bat_val, "未检测到", true);
            set_status(s_bat_icon, false);
            return;
        }
    }
    if (s.voltage_mv == 0) {
        set_val(s_bat_val, "未检测到", true);
        set_status(s_bat_icon, false);
        return;
    }
    if (bq27220_is_charging(&s)) {
        st = "充电中";
    } else if (s.avg_current_ma < -20) {
        st = "放电中";
    } else {
        st = "空闲";
    }
    snprintf(buf, sizeof(buf), "%umV %s", (unsigned)s.voltage_mv, st);
    set_val(s_bat_val, buf, false);
    set_status(s_bat_icon, true);
#endif
}

static void cell_poll(void)
{
    if (s_cell_seq == s_cell_seen) {
        return;
    }
    s_cell_seen = s_cell_seq;
    if (s_cell_val != NULL) {
        set_val(s_cell_val, s_cell_msg, !s_cell_ok);
        set_status(s_cell_icon, s_cell_ok);
    }
    if (s_cell_val2 != NULL) {
        set_val(s_cell_val2, s_cell_msg2, !s_cell_ok2);
        set_status(s_cell_icon2, s_cell_ok2);
    }
}

static void auto_timer(lv_timer_t *t)
{
    (void)t;
    if (s_cam_seq != s_cam_seen && s_cam_val != NULL) {
        s_cam_seen = s_cam_seq;
        if (s_cam_ok) {
            set_val(s_cam_val, "ID 0x2710", false);
            set_status(s_cam_icon, true);
        } else {
            set_val(s_cam_val, "未检测到", true);
            set_status(s_cam_icon, false);
        }
    }
    if (s_wifi_seq != s_wifi_seen && s_wifi_val != NULL) {
        char buf[24];

        s_wifi_seen = s_wifi_seq;
        if (s_wifi_n > 0) {
            snprintf(buf, sizeof(buf), "发现 %d 个", s_wifi_n);
            set_val(s_wifi_val, buf, false);
            set_status(s_wifi_icon, true);
        } else {
            set_val(s_wifi_val, "扫描失败", true);
            set_status(s_wifi_icon, false);
        }
        if (s_wifi_list != NULL) {
            show_wifi_list();
        }
    }
    if (s_audio_seq != s_audio_seen) {
        s_audio_seen = s_audio_seq;
        if (s_audio_lbl != NULL) {
            if (s_audio_state == 1) {
                lv_label_set_text(s_audio_lbl, "录音中");
            } else if (s_audio_state == 2) {
                lv_label_set_text(s_audio_lbl, "播放中");
            } else if (s_audio_state == 3) {
                lv_label_set_text(s_audio_lbl, "按住录音");
                show_confirm("录音、喇叭是否正常？", on_audio_confirm);
            } else if (s_audio_state == 0 && !s_audio_busy) {
                lv_label_set_text(s_audio_lbl,
                                  s_audio_sd_fail ? "读取失败" : "按住录音");
                set_status(s_audio_icon, false);
            }
        }
        if (s_audio_btn != NULL) {
            uint32_t c = COL_BTN;

            if (s_audio_state == 1) {
                c = 0xDC2626;
            } else if (s_audio_state == 2) {
                c = 0x4B5563;
                lv_obj_remove_flag(s_audio_btn, LV_OBJ_FLAG_CLICKABLE);
            } else {
                lv_obj_add_flag(s_audio_btn, LV_OBJ_FLAG_CLICKABLE);
            }
            lv_obj_set_style_bg_color(s_audio_btn, lv_color_hex(c), 0);
        }
    }
    if (s_sns_seq != s_sns_seen) {
        s_sns_seen = s_sns_seq;
        if (s_acc_val != NULL && !s_acc_ok) {
            set_val(s_acc_val, "I2C未检测到", true);
            set_status(s_acc_icon, false);
        }
        if (s_mag_val != NULL && !s_mag_ok) {
            set_val(s_mag_val, "I2C未检测到", true);
            set_status(s_mag_icon, false);
        }
    }
    if (s_sns_seq != 0 && !s_sns_busy) {
        acc_poll();
        mag_poll();
    }
    if (s_sd_seq != s_sd_seen) {
        s_sd_seen = s_sd_seq;
        sd_apply();
    }
    cell_poll();
    bat_poll();
}

static void open_auto(void)
{
    lv_obj_t *scr = make_scr();
    lv_obj_t *body;
    lv_obj_t *ctrl;
    lv_obj_t *sw;
    beken_thread_t th = NULL;

    s_kind = KIND_AUTO;
    motor_init();
    make_header(scr, "自动测试", on_back_menu);
    body = make_body(scr);

    make_row(body, "震动马达", &s_motor_icon, &ctrl);
    sw = lv_switch_create(ctrl);
    lv_obj_set_size(sw, 88, 44);
    lv_obj_set_style_bg_color(sw, lv_color_hex(COL_MUTE), 0);
    lv_obj_set_style_bg_color(sw, lv_color_hex(COL_OK), LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_add_event_cb(sw, on_motor_sw, LV_EVENT_VALUE_CHANGED, NULL);

    make_row(body, "音频", &s_audio_icon, &ctrl);
    s_audio_btn = make_pill(ctrl, 180, "按住录音");
    s_audio_lbl = lv_obj_get_child(s_audio_btn, 0);
    lv_obj_add_event_cb(s_audio_btn, on_audio_pressed, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_audio_btn, on_audio_released, LV_EVENT_RELEASED, NULL);
    s_audio_state = 0;
    s_audio_busy = 0;
    s_audio_want_stop = 0;

    make_row(body, "摄像头", &s_cam_icon, &ctrl);
    s_cam_val = make_val(ctrl);
    lv_obj_set_width(s_cam_val, LV_SIZE_CONTENT);
    lv_label_set_text(s_cam_val, "检测中");
    {
        lv_obj_t *prev = make_pill(ctrl, 120, "预览");

        lv_obj_add_event_cb(prev, on_cam_preview, LV_EVENT_CLICKED, NULL);
    }

    make_cell_card(body);

    make_row(body, "WiFi", &s_wifi_icon, &ctrl);
    s_wifi_val = make_val(ctrl);
    lv_obj_set_width(s_wifi_val, LV_SIZE_CONTENT);
    lv_label_set_text(s_wifi_val, "扫描中");
    {
        lv_obj_t *list = make_pill(ctrl, 120, "列表");

        lv_obj_add_event_cb(list, on_wifi_list, LV_EVENT_CLICKED, NULL);
    }

    make_row(body, "SC7A20HTR", &s_acc_icon, &ctrl);
    s_acc_val = make_val(ctrl);
    lv_label_set_text(s_acc_val, "初始化中");

    make_row(body, "QMC6309", &s_mag_icon, &ctrl);
    s_mag_val = make_val(ctrl);
    lv_label_set_text(s_mag_val, "初始化中");

    make_row(body, "SD卡", &s_sd_icon, &ctrl);
    s_sd_val = make_val(ctrl);
    lv_label_set_text(s_sd_val, "检测中");

    make_row(body, "BQ27220", &s_bat_icon, &ctrl);
    s_bat_val = make_val(ctrl);

    make_pin_card(body);

    s_cam_seen = -1;
    s_wifi_seen = -1;
    s_sns_seen = -1;
    s_sd_seen = -1;
    s_cell_seen = -1;
    s_audio_seen = s_audio_seq;
    s_audio_sd_fail = 0;
    if (!s_cam_busy) {
        s_cam_busy = 1;
        if (rtos_create_psram_thread(&th, 5, "xzh_cdet", cam_worker, 8192, NULL) != BK_OK) {
            s_cam_busy = 0;
            s_cam_ok = 0;
            s_cam_seq++;
        }
    }
    if (!s_wifi_busy) {
        s_wifi_busy = 1;
        if (rtos_create_psram_thread(&th, 5, "xzh_wscan", wifi_worker, 8192, NULL) != BK_OK) {
            s_wifi_busy = 0;
            s_wifi_n = 0;
            s_wifi_seq++;
        }
    }
    if (!s_sns_busy) {
        s_sns_busy = 1;
        if (rtos_create_psram_thread(&th, 5, "xzh_sns", sensor_worker, 8192, NULL) != BK_OK) {
            s_sns_busy = 0;
            s_sns_seq++;
        }
    }
    if (!s_sd_busy) {
        s_sd_busy = 1;
        if (rtos_create_psram_thread(&th, 5, "xzh_sd", sd_worker, 4096, NULL) != BK_OK) {
            s_sd_busy = 0;
            s_sd_ok = 0;
            s_sd_seq++;
        }
    }
    if (!s_cell_busy) {
        s_cell_busy = 1;
        cell_set_int(0, "检测中");
        cell_set_ext(0, "等待测试");
        if (rtos_create_psram_thread(&th, 5, "xzh_cell", cell_worker, 8192, NULL) != BK_OK) {
            s_cell_busy = 0;
            cell_set_int(0, "未连接");
            cell_set_ext(0, "未连接");
            cell_publish();
        }
    }
    s_timer = lv_timer_create(auto_timer, 400, NULL);
    lv_screen_load(scr);
}

static uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

static void hsv(int h, uint8_t *r, uint8_t *g, uint8_t *b)
{
    int s = h % 360;
    int sec = s / 60;
    int f = s % 60;
    int q = 255 - (255 * f) / 60;
    int t = (255 * f) / 60;

    switch (sec) {
    case 0: *r = 255; *g = (uint8_t)t; *b = 0; break;
    case 1: *r = (uint8_t)q; *g = 255; *b = 0; break;
    case 2: *r = 0; *g = 255; *b = (uint8_t)t; break;
    case 3: *r = 0; *g = (uint8_t)q; *b = 255; break;
    case 4: *r = (uint8_t)t; *g = 0; *b = 255; break;
    default: *r = 255; *g = 0; *b = (uint8_t)q; break;
    }
}

static void color_fill(uint32_t hex)
{
    if (s_color_canvas != NULL) {
        lv_canvas_fill_bg(s_color_canvas, lv_color_hex(hex), LV_OPA_COVER);
    } else if (s_scr != NULL) {
        lv_obj_set_style_bg_color(s_scr, lv_color_hex(hex), 0);
    }
}

static void color_bands(const uint32_t *c, int n)
{
    int i;

    if (s_color_canvas == NULL) {
        return;
    }
    for (i = 0; i < n; i++) {
        lv_layer_t layer;
        lv_draw_rect_dsc_t d;
        lv_area_t a;
        int x1 = (PANEL_W * i) / n;
        int x2 = (PANEL_W * (i + 1)) / n - 1;

        lv_canvas_init_layer(s_color_canvas, &layer);
        lv_draw_rect_dsc_init(&d);
        d.bg_color = lv_color_hex(c[i]);
        d.bg_opa = LV_OPA_COVER;
        d.border_width = 0;
        a.x1 = x1;
        a.y1 = 0;
        a.x2 = x2;
        a.y2 = PANEL_H - 1;
        lv_draw_rect(&layer, &d, &a);
        lv_canvas_finish_layer(s_color_canvas, &layer);
    }
}

static void color_apply(int idx)
{
    static const uint32_t bars[] = {
        0xFFFFFF, 0xFFFF00, 0x00FFFF, 0x00FF00,
        0xFF00FF, 0xFF0000, 0x0000FF, 0x000000,
    };
    uint32_t steps[16];
    int i;

    switch (idx) {
    case COLOR_SOLID_WHITE: color_fill(0xFFFFFF); break;
    case COLOR_SOLID_BLACK: color_fill(0x000000); break;
    case COLOR_SOLID_RED: color_fill(0xFF0000); break;
    case COLOR_SOLID_GREEN: color_fill(0x00FF00); break;
    case COLOR_SOLID_BLUE: color_fill(0x0000FF); break;
    case COLOR_GRAY_STEPS:
        for (i = 0; i < 16; i++) {
            uint8_t g = (uint8_t)((i * 255) / 15);

            steps[i] = ((uint32_t)g << 16) | ((uint32_t)g << 8) | g;
        }
        color_bands(steps, 16);
        break;
    case COLOR_BARS:
        color_bands(bars, 8);
        break;
    case COLOR_RAINBOW:
        if (s_color_buf != NULL) {
            for (int x = 0; x < PANEL_W; x++) {
                uint8_t r, g, b;
                uint16_t c;

                hsv((x * 360) / PANEL_W, &r, &g, &b);
                c = rgb565(r, g, b);
                for (int y = 0; y < PANEL_H; y++) {
                    s_color_buf[y * PANEL_W + x] = c;
                }
            }
            lv_obj_invalidate(s_color_canvas);
        }
        break;
    case COLOR_INTERLACE:
        color_fill(0x000000);
        if (s_color_canvas != NULL) {
            lv_layer_t layer;
            lv_draw_rect_dsc_t d;

            lv_canvas_init_layer(s_color_canvas, &layer);
            lv_draw_rect_dsc_init(&d);
            d.border_width = 0;
            d.bg_opa = LV_OPA_COVER;
            for (int y = 0; y < PANEL_H; y += 2) {
                lv_area_t a = {0, y, PANEL_W - 1, y};

                d.bg_color = lv_color_hex(((y / 2) % 2) ? 0xFFFFFF : 0x000000);
                lv_draw_rect(&layer, &d, &a);
            }
            for (int x = 0; x < PANEL_W; x += 2) {
                lv_area_t a = {x, 0, x, PANEL_H - 1};

                d.bg_color = lv_color_hex(((x / 2) % 2) ? 0xFFFFFF : 0x000000);
                lv_draw_rect(&layer, &d, &a);
            }
            lv_canvas_finish_layer(s_color_canvas, &layer);
        }
        break;
    case COLOR_GRAY_GRAD:
        if (s_color_buf != NULL) {
            for (int x = 0; x < PANEL_W; x++) {
                uint8_t g = (uint8_t)((x * 255) / (PANEL_W - 1));
                uint16_t c = rgb565(g, g, g);

                for (int y = 0; y < PANEL_H; y++) {
                    s_color_buf[y * PANEL_W + x] = c;
                }
            }
            lv_obj_invalidate(s_color_canvas);
        }
        break;
    default:
        break;
    }
}

static void on_color_tap(lv_event_t *e)
{
    (void)e;
    if (s_color_idx + 1 >= COLOR_COUNT) {
        go(open_menu);
        return;
    }
    s_color_idx++;
    color_apply(s_color_idx);
}

static void open_color(void)
{
    lv_obj_t *scr = make_scr();

    s_kind = KIND_COLOR;
    s_color_idx = 0;
    lv_obj_add_flag(scr, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(scr, on_color_tap, LV_EVENT_CLICKED, NULL);

    s_color_buf = psram_malloc((size_t)PANEL_W * PANEL_H * 2);
    if (s_color_buf != NULL) {
        memset(s_color_buf, 0, (size_t)PANEL_W * PANEL_H * 2);
        s_color_canvas = lv_canvas_create(scr);
        lv_canvas_set_buffer(s_color_canvas, s_color_buf, PANEL_W, PANEL_H,
                             LV_COLOR_FORMAT_RGB565);
        lv_obj_set_size(s_color_canvas, PANEL_W, PANEL_H);
        lv_obj_remove_flag(s_color_canvas, LV_OBJ_FLAG_CLICKABLE);
    }
    color_apply(0);
    lv_screen_load(scr);
}

static void touch_hint(void)
{
    char buf[32];

    if (s_touch_hint == NULL) {
        return;
    }
    snprintf(buf, sizeof(buf), "点击圆点 (%d/5)", s_touch_hit);
    lv_label_set_text(s_touch_hint, buf);
}

static void place_dot(void)
{
    int x = (int)lv_rand(48, PANEL_W - 96 - 48);
    int y = (int)lv_rand(48, PANEL_H - 96 - 48);

    if (s_touch_dot == NULL) {
        return;
    }
    lv_obj_set_pos(s_touch_dot, x, y);
    lv_obj_remove_flag(s_touch_dot, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_touch_dot);
    if (s_touch_hint != NULL) {
        lv_obj_move_foreground(s_touch_hint);
    }
}

static void paint_dot(int x, int y)
{
    lv_layer_t layer;
    lv_draw_rect_dsc_t d;
    lv_area_t a;

    if (s_touch_canvas == NULL) {
        return;
    }
    lv_canvas_init_layer(s_touch_canvas, &layer);
    lv_draw_rect_dsc_init(&d);
    d.bg_color = lv_color_hex(0x22C55E);
    d.bg_opa = LV_OPA_COVER;
    d.radius = LV_RADIUS_CIRCLE;
    d.border_width = 0;
    a.x1 = x - 28;
    a.y1 = y - 28;
    a.x2 = x + 28;
    a.y2 = y + 28;
    lv_draw_rect(&layer, &d, &a);
    lv_canvas_finish_layer(s_touch_canvas, &layer);
}

static void on_dot(lv_event_t *e)
{
    (void)e;
    if (s_touch_phase != 0) {
        return;
    }
    s_touch_hit++;
    touch_hint();
    if (s_touch_hit >= 5) {
        s_touch_phase = 1;
        lv_obj_add_flag(s_touch_dot, LV_OBJ_FLAG_HIDDEN);
        if (s_touch_hint != NULL) {
            lv_label_set_text(s_touch_hint, "请涂满全屏，检查触摸盲区");
        }
        if (s_touch_done != NULL) {
            lv_obj_remove_flag(s_touch_done, LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_foreground(s_touch_done);
        }
        return;
    }
    place_dot();
}

static void on_paint(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *indev = lv_indev_active();
    lv_point_t pt;

    if (s_touch_phase != 1 || indev == NULL) {
        return;
    }
    lv_indev_get_point(indev, &pt);
    if (code == LV_EVENT_PRESSED) {
        s_touch_lx = (int16_t)pt.x;
        s_touch_ly = (int16_t)pt.y;
        paint_dot(pt.x, pt.y);
    } else if (code == LV_EVENT_PRESSING) {
        if (s_touch_lx >= 0) {
            int dx = pt.x - s_touch_lx;
            int dy = pt.y - s_touch_ly;
            int adx = dx < 0 ? -dx : dx;
            int ady = dy < 0 ? -dy : dy;
            int n = (adx > ady ? adx : ady) / 14;
            int i;

            if (n < 1) {
                n = 1;
            }
            for (i = 0; i <= n; i++) {
                paint_dot(s_touch_lx + dx * i / n, s_touch_ly + dy * i / n);
            }
        } else {
            paint_dot(pt.x, pt.y);
        }
        s_touch_lx = (int16_t)pt.x;
        s_touch_ly = (int16_t)pt.y;
    } else {
        s_touch_lx = -1;
        s_touch_ly = -1;
    }
}

static void on_touch_done(lv_event_t *e)
{
    (void)e;
    go(open_menu);
}

static void open_touch(void)
{
    lv_obj_t *scr = make_scr();
    lv_obj_t *done_lbl;

    s_kind = KIND_TOUCH;
    s_touch_phase = 0;
    s_touch_hit = 0;
    s_touch_lx = -1;
    s_touch_ly = -1;
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x111827), 0);
    lv_obj_add_flag(scr, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(scr, on_paint, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(scr, on_paint, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(scr, on_paint, LV_EVENT_RELEASED, NULL);

    s_touch_buf = psram_malloc((size_t)PANEL_W * PANEL_H * 2);
    if (s_touch_buf != NULL) {
        memset(s_touch_buf, 0, (size_t)PANEL_W * PANEL_H * 2);
        s_touch_canvas = lv_canvas_create(scr);
        lv_canvas_set_buffer(s_touch_canvas, s_touch_buf, PANEL_W, PANEL_H,
                             LV_COLOR_FORMAT_RGB565);
        lv_obj_set_size(s_touch_canvas, PANEL_W, PANEL_H);
        lv_canvas_fill_bg(s_touch_canvas, lv_color_hex(0x111827), LV_OPA_COVER);
        lv_obj_remove_flag(s_touch_canvas, LV_OBJ_FLAG_CLICKABLE);
    }

    s_touch_hint = lv_label_create(scr);
    style_zh(s_touch_hint, 0xE5E7EB);
    lv_obj_align(s_touch_hint, LV_ALIGN_TOP_MID, 0, 28);
    lv_obj_remove_flag(s_touch_hint, LV_OBJ_FLAG_CLICKABLE);
    touch_hint();

    s_touch_dot = lv_obj_create(scr);
    chrome(s_touch_dot);
    lv_obj_set_size(s_touch_dot, 96, 96);
    lv_obj_set_style_radius(s_touch_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_touch_dot, lv_color_hex(0xF59E0B), 0);
    lv_obj_set_style_bg_opa(s_touch_dot, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_touch_dot, 4, 0);
    lv_obj_set_style_border_color(s_touch_dot, lv_color_white(), 0);
    lv_obj_add_flag(s_touch_dot, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_touch_dot, on_dot, LV_EVENT_CLICKED, NULL);
    place_dot();

    s_touch_done = lv_button_create(scr);
    lv_obj_set_size(s_touch_done, 160, 64);
    lv_obj_align(s_touch_done, LV_ALIGN_BOTTOM_MID, 0, -28);
    lv_obj_set_style_radius(s_touch_done, 18, 0);
    lv_obj_set_style_bg_color(s_touch_done, lv_color_hex(COL_BTN), 0);
    lv_obj_add_flag(s_touch_done, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(s_touch_done, on_touch_done, LV_EVENT_CLICKED, NULL);
    done_lbl = lv_label_create(s_touch_done);
    style_zh(done_lbl, 0xFFFFFF);
    lv_label_set_text(done_lbl, "完成");
    lv_obj_center(done_lbl);

    lv_screen_load(scr);
}

static void stress_cam_worker(beken_thread_arg_t arg)
{
    int i;

    (void)arg;
    if (cli_app_camera_preview_on() != 0) {
        s_stress_cam_done = 1;
        s_stress_cam_busy = 0;
        rtos_delete_thread(NULL);
        return;
    }
    for (i = 0; i < 300 && cli_app_camera_preview_running() && s_stress_on; i++) {
        rtos_delay_milliseconds(100);
    }
    (void)cli_app_camera_preview_off();
    s_stress_cam_done = 1;
    s_stress_cam_busy = 0;
    rtos_delete_thread(NULL);
}

static void stress_enter(int ph)
{
    beken_thread_t th = NULL;

    s_stress_ph = ph;
    s_stress_t0 = lv_tick_get();
    motor_set(0);
    if (ph == PH_LVGL) {
        if (s_stress_run != NULL) {
            lv_obj_remove_flag(s_stress_run, LV_OBJ_FLAG_HIDDEN);
        }
        if (s_bounce != NULL) {
            lv_obj_remove_flag(s_bounce, LV_OBJ_FLAG_HIDDEN);
        }
    } else if (ph == PH_MOTOR) {
        if (s_bounce != NULL) {
            lv_obj_add_flag(s_bounce, LV_OBJ_FLAG_HIDDEN);
        }
        motor_set(1);
    } else if (ph == PH_CAM) {
        if (s_bounce != NULL) {
            lv_obj_add_flag(s_bounce, LV_OBJ_FLAG_HIDDEN);
        }
        if (!s_stress_cam_busy) {
            s_stress_cam_busy = 1;
            s_stress_cam_done = 0;
            if (rtos_create_psram_thread(&th, 5, "xzh_scam",
                                         stress_cam_worker, 8192, NULL) != BK_OK) {
                s_stress_cam_busy = 0;
                s_stress_cam_done = 1;
            }
        }
    }
}

static void stress_timer(lv_timer_t *t)
{
    uint32_t dt;
    uint32_t need;
    char buf[48];
    const char *name;

    (void)t;
    if (!s_stress_on) {
        return;
    }
    dt = lv_tick_elaps(s_stress_t0);
    if (s_stress_ph == PH_LVGL) {
        need = 5 * 60 * 1000;
        name = "界面";
        if (s_bounce != NULL) {
            s_bx += s_bdx;
            s_by += s_bdy;
            if (s_bx < 20 || s_bx > PANEL_W - 140) {
                s_bdx = -s_bdx;
            }
            if (s_by < HEADER_H + 20 || s_by > PANEL_H - 140) {
                s_bdy = -s_bdy;
            }
            lv_obj_set_pos(s_bounce, s_bx, s_by);
        }
        if (dt >= need) {
            stress_enter(PH_MOTOR);
            return;
        }
    } else if (s_stress_ph == PH_MOTOR) {
        need = 30 * 1000;
        name = "马达";
        if (dt >= need) {
            motor_set(0);
            stress_enter(PH_CAM);
            return;
        }
    } else {
        need = 30 * 1000;
        name = "相机";
        if (s_stress_cam_done) {
            s_stress_cam_done = 0;
            stress_enter(PH_LVGL);
            return;
        }
        /* LVGL is stopped during preview; this path runs after it returns. */
        if (dt >= need && !cli_app_camera_preview_running()) {
            stress_enter(PH_LVGL);
            return;
        }
        return;
    }
    if (s_stress_lbl != NULL) {
        snprintf(buf, sizeof(buf), "%s %u s", name,
                 (unsigned)((need - dt) / 1000));
        lv_label_set_text(s_stress_lbl, buf);
    }
}

static void on_stress_start(lv_event_t *e)
{
    (void)e;
    if (s_stress_on) {
        return;
    }
    motor_init();
    s_stress_on = 1;
    if (s_stress_setup != NULL) {
        lv_obj_add_flag(s_stress_setup, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_stress_run != NULL) {
        lv_obj_remove_flag(s_stress_run, LV_OBJ_FLAG_HIDDEN);
    }
    s_bx = 80;
    s_by = 160;
    s_bdx = 6;
    s_bdy = 5;
    stress_enter(PH_LVGL);
}

static void on_stress_back(lv_event_t *e)
{
    s_stress_on = 0;
    motor_set(0);
    on_back_menu(e);
}

static void open_stress(void)
{
    lv_obj_t *scr = make_scr();
    lv_obj_t *card;
    lv_obj_t *lbl;
    lv_obj_t *start;
    lv_obj_t *t;

    s_kind = KIND_STRESS;
    s_stress_on = 0;
    make_header(scr, "压力测试", on_stress_back);

    s_stress_setup = lv_obj_create(scr);
    chrome(s_stress_setup);
    lv_obj_set_size(s_stress_setup, PANEL_W, PANEL_H - HEADER_H);
    lv_obj_set_pos(s_stress_setup, 0, HEADER_H);
    lv_obj_remove_flag(s_stress_setup, LV_OBJ_FLAG_SCROLLABLE);

    card = lv_obj_create(s_stress_setup);
    chrome(card);
    lv_obj_set_size(card, PANEL_W - 2 * SIDE, 180);
    lv_obj_align(card, LV_ALIGN_TOP_MID, 0, 24);
    lv_obj_set_style_bg_color(card, lv_color_hex(COL_CARD), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 24, 0);

    lbl = lv_label_create(card);
    style_zh(lbl, COL_DIM);
    lv_obj_set_width(lbl, PANEL_W - 2 * SIDE - 40);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(lbl, "6 分钟循环：界面 5 分钟，马达 30 秒，相机 30 秒");
    lv_obj_center(lbl);

    start = lv_button_create(s_stress_setup);
    lv_obj_set_size(start, 320, 72);
    lv_obj_align(start, LV_ALIGN_BOTTOM_MID, 0, -48);
    lv_obj_set_style_radius(start, 20, 0);
    lv_obj_set_style_bg_color(start, lv_color_hex(0x3B82F6), 0);
    lv_obj_add_event_cb(start, on_stress_start, LV_EVENT_CLICKED, NULL);
    t = lv_label_create(start);
    style_zh(t, 0xFFFFFF);
    lv_label_set_text(t, "开始压力测试");
    lv_obj_center(t);

    s_stress_run = lv_obj_create(scr);
    chrome(s_stress_run);
    lv_obj_set_size(s_stress_run, PANEL_W, PANEL_H);
    lv_obj_set_pos(s_stress_run, 0, 0);
    lv_obj_set_style_bg_opa(s_stress_run, LV_OPA_TRANSP, 0);
    lv_obj_add_flag(s_stress_run, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(s_stress_run, LV_OBJ_FLAG_CLICKABLE);

    s_bounce = lv_obj_create(s_stress_run);
    chrome(s_bounce);
    lv_obj_set_size(s_bounce, 120, 120);
    lv_obj_set_style_bg_color(s_bounce, lv_color_hex(0x3B82F6), 0);
    lv_obj_set_style_bg_opa(s_bounce, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_bounce, LV_RADIUS_CIRCLE, 0);

    s_stress_lbl = lv_label_create(s_stress_run);
    style_zh(s_stress_lbl, 0xFFFFFF);
    lv_obj_align(s_stress_lbl, LV_ALIGN_TOP_MID, 0, HEADER_H + 8);

    s_timer = lv_timer_create(stress_timer, 30, NULL);
    lv_screen_load(scr);
}

static void open_pin_page(void)
{
    lv_obj_t *scr = make_scr();
    lv_obj_t *body;
    lv_obj_t *footer;
    lv_obj_t *cycle;
    int i;
    int row_w = PANEL_W - 2 * SIDE;

    s_kind = KIND_PIN;
    make_header(scr, "引脚测试", on_back_home);
    body = make_body(scr);
    /* Fixed row height. A content-sized card as the only flex child
     * collapses to 0 and the page looks empty. */
    lv_obj_set_height(body, PANEL_H - HEADER_H - 96);

    s_pin_cycle = 0;
    for (i = 0; i < PIN_N; i++) {
        make_pin_row(body, i, row_w);
    }

    footer = lv_obj_create(scr);
    chrome(footer);
    lv_obj_set_size(footer, PANEL_W, 96);
    lv_obj_set_pos(footer, 0, PANEL_H - 96);
    lv_obj_remove_flag(footer, LV_OBJ_FLAG_SCROLLABLE);

    cycle = lv_button_create(footer);
    s_pin_cycle_btn = cycle;
    lv_obj_set_size(cycle, row_w, 72);
    lv_obj_align(cycle, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_radius(cycle, 18, 0);
    lv_obj_set_style_bg_color(cycle, lv_color_hex(COL_MUTE), 0);
    lv_obj_set_style_shadow_width(cycle, 0, 0);
    lv_obj_add_event_cb(cycle, on_pin_cycle, LV_EVENT_CLICKED, NULL);
    s_pin_cycle_lbl = lv_label_create(cycle);
    style_zh(s_pin_cycle_lbl, 0xFFFFFF);
    lv_label_set_text(s_pin_cycle_lbl, "全部输出 周期方波");
    lv_obj_center(s_pin_cycle_lbl);

    if (s_pin_timer == NULL) {
        s_pin_timer = lv_timer_create(pin_timer, 500, NULL);
    }
    lv_obj_update_layout(scr);
    lv_screen_load(scr);
}

void xzh_pin_close(void)
{
    lv_obj_t *old;

    if (s_kind != KIND_PIN) {
        return;
    }
    page_drop();
    old = s_scr;
    s_scr = NULL;
    if (old != NULL) {
        lv_obj_delete(old);
    }
}

void xzh_pin_open(void)
{
    go(open_pin_page);
}

void xzh_test_open(void)
{
    go(open_menu);
}
