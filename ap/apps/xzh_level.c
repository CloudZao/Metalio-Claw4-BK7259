/*
 * Page-2 水平仪, matched to the ESP32 LevelScreen.
 *
 * SC7A20H sits on the same software I2C as the factory sensor test
 * (GPIO45 SCL / GPIO46 SDA, address 0x19). ±2g high-resolution, 1 mg/LSB.
 * GPIO47 is not touched.
 */
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <stdint.h>

#include "lvgl.h"
#include "xzh_level.h"
#include "xzh_home.h"
#include "xzh_font.h"

#include "os/os.h"
#include <components/log.h>
#include "sw_i2c.h"
#if CONFIG_EASY_FLASH
#include "bk_ef.h"
#endif

#define TAG "xzh_lv"
#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)

#define PANEL_W 720
#define PANEL_H 720
#define HEADER_H 90
#define FOOTER_Y 540

#define CENTER_X (PANEL_W / 2)
#define CENTER_Y ((HEADER_H + FOOTER_Y) / 2)
#define OUTER_R 210
#define MID_R 110
#define TARGET_R 30
#define BUBBLE_R 26
#define BUBBLE_MAX (OUTER_R - BUBBLE_R - 6)
#define OFF_X (CENTER_X - PANEL_W / 2)
#define OFF_Y (CENTER_Y - PANEL_H / 2)

#define COL_BG     0x0E1116
#define COL_RING   0x3DDCFF
#define COL_TARGET 0xF87171
#define COL_TEXT   0xFFFFFF
#define COL_SUB    0xC7CDD9
#define COL_MUTED  0x9AA3B2
#define COL_OK     0x22C55E
#define COL_WARN   0xFBBF24
#define COL_BAD    0xF87171
#define COL_BTN    0x22C1E8
#define COL_BTN2   0x2A2F3A
#define COL_CARD   0x1B2030

#define ACC_ADDR 0x19
#define REG_WHO  0x0F
#define REG_CTL1 0x20
#define REG_CTL4 0x23
#define REG_OUT  0x28
#define CTL1_VAL 0x57
#define CTL4_VAL 0x88
#define GRAV_MG  1000
#define LEVEL_DEG 0.5f
#define SMOOTH   0.25f
#define CAL_N    32
#define CAL_MAGIC 0x4C564C31u
#define CAL_KEY  "xzh_level"

#define CAL_IDLE 0
#define CAL_ASK  1
#define CAL_RUN  2
#define CAL_DONE 3

typedef struct {
    uint32_t magic;
    int32_t ox;
    int32_t oy;
    int32_t oz;
} cal_nv_t;

static lv_obj_t *s_scr;
static lv_obj_t *s_who;
static lv_obj_t *s_bubble;
static lv_obj_t *s_status;
static lv_obj_t *s_angle;
static lv_obj_t *s_xyz;
static lv_obj_t *s_mask;
static lv_obj_t *s_dlg_title;
static lv_obj_t *s_dlg_text;
static lv_obj_t *s_dlg_ok;
static lv_timer_t *s_timer;
static lv_timer_t *s_dlg_timer;

static sw_i2c_handle_t *s_i2c;
static int s_online;
static uint8_t s_whoami;
static int s_ox, s_oy, s_oz;
static int s_cal_loaded;
static int s_cal_state;
static int s_cal_n;
static int s_sum_x, s_sum_y, s_sum_z;
static float s_bx, s_by;
static int s_note;

static void style_zh(lv_obj_t *obj, uint32_t color)
{
    lv_obj_set_style_text_font(obj, xzh_font_zh(), 0);
    lv_obj_set_style_text_color(obj, lv_color_hex(color), 0);
}

static void chrome(lv_obj_t *obj)
{
    lv_obj_remove_style_all(obj);
    lv_obj_set_style_border_width(obj, 0, 0);
    lv_obj_set_style_pad_all(obj, 0, 0);
    lv_obj_set_style_shadow_width(obj, 0, 0);
}

static bk_err_t acc_wr(uint8_t reg, uint8_t val)
{
    uint8_t frame[2] = {reg, val};

    if (s_i2c == NULL) {
        return BK_FAIL;
    }
    return sw_i2c_master_write(s_i2c, ACC_ADDR, frame, 2, 100);
}

static bk_err_t acc_rd(uint8_t reg, uint8_t *buf, uint8_t len)
{
    i2c_mem_param_t p;

    if (s_i2c == NULL || buf == NULL) {
        return BK_FAIL;
    }
    memset(&p, 0, sizeof(p));
    p.dev_addr = ACC_ADDR;
    p.mem_addr = reg;
    p.mem_addr_size = I2C_MEM_ADDR_SIZE_8BIT;
    p.data = buf;
    p.data_size = len;
    p.timeout_ms = 100;
    return sw_i2c_memory_read(s_i2c, &p);
}

static void acc_init(void)
{
    sw_i2c_config_t cfg;
    uint8_t who = 0;

    if (s_i2c == NULL) {
        cfg.scl_pin = GPIO_45;
        cfg.sda_pin = GPIO_46;
        s_i2c = sw_i2c_init(&cfg);
    }
    s_online = 0;
    s_whoami = 0;
    if (s_i2c == NULL || acc_rd(REG_WHO, &who, 1) != BK_OK || who == 0) {
        LOGE("SC7A20H absent\r\n");
        return;
    }
    s_whoami = who;
    if (acc_wr(REG_CTL1, CTL1_VAL) != BK_OK || acc_wr(REG_CTL4, CTL4_VAL) != BK_OK) {
        LOGE("SC7A20H config failed\r\n");
        return;
    }
    s_online = 1;
    LOGI("SC7A20H WHO_AM_I=0x%02x\r\n", who);
}

static int acc_read(int *x, int *y, int *z)
{
    uint8_t buf[6];
    int16_t rx, ry, rz;

    if (!s_online || acc_rd((uint8_t)(REG_OUT | 0x80), buf, 6) != BK_OK) {
        return 0;
    }
    rx = (int16_t)((buf[1] << 8) | buf[0]);
    ry = (int16_t)((buf[3] << 8) | buf[2]);
    rz = (int16_t)((buf[5] << 8) | buf[4]);
    *x = rx >> 4;
    *y = ry >> 4;
    *z = rz >> 4;
    return 1;
}

static void cal_load(void)
{
    cal_nv_t nv;

    if (s_cal_loaded) {
        return;
    }
    s_ox = s_oy = s_oz = 0;
    s_cal_loaded = 1;
#if CONFIG_EASY_FLASH
    memset(&nv, 0, sizeof(nv));
    if (bk_get_env_enhance(CAL_KEY, &nv, sizeof(nv)) >= (int)sizeof(nv) &&
        nv.magic == CAL_MAGIC) {
        s_ox = nv.ox;
        s_oy = nv.oy;
        s_oz = nv.oz;
    }
#else
    (void)nv;
#endif
    LOGI("cal %d %d %d\r\n", s_ox, s_oy, s_oz);
}

static void cal_save(int ox, int oy, int oz)
{
    s_ox = ox;
    s_oy = oy;
    s_oz = oz;
    s_cal_loaded = 1;
#if CONFIG_EASY_FLASH
    {
        cal_nv_t nv;

        memset(&nv, 0, sizeof(nv));
        nv.magic = CAL_MAGIC;
        nv.ox = ox;
        nv.oy = oy;
        nv.oz = oz;
        if (bk_set_env_enhance(CAL_KEY, &nv, sizeof(nv)) != EF_NO_ERR) {
            LOGE("save cal fail\r\n");
        }
    }
#endif
    LOGI("save cal %d %d %d\r\n", ox, oy, oz);
}

static void paint_sample(int ax, int ay, int az, int live)
{
    float axg = (float)ax / GRAV_MG;
    float ayg = (float)ay / GRAV_MG;
    float azg = (float)az / GRAV_MG;
    float pitch = atan2f(axg, sqrtf(ayg * ayg + azg * azg)) * (180.0f / 3.14159265f);
    float roll = atan2f(ayg, sqrtf(axg * axg + azg * azg)) * (180.0f / 3.14159265f);
    float tx = -axg * BUBBLE_MAX;
    float ty = ayg * BUBBLE_MAX;
    float r = sqrtf(tx * tx + ty * ty);
    int level;
    char buf[72];

    if (r > BUBBLE_MAX && r > 0.0f) {
        tx *= BUBBLE_MAX / r;
        ty *= BUBBLE_MAX / r;
    }
    s_bx += (tx - s_bx) * SMOOTH;
    s_by += (ty - s_by) * SMOOTH;
    if (s_bubble != NULL) {
        lv_obj_align(s_bubble, LV_ALIGN_CENTER, (int)s_bx + OFF_X, (int)s_by + OFF_Y);
        level = live && fabsf(pitch) < LEVEL_DEG && fabsf(roll) < LEVEL_DEG;
        lv_obj_set_style_bg_color(s_bubble, lv_color_hex(level ? COL_OK : COL_RING), 0);
    }
    if (s_status != NULL && s_note <= 0) {
        if (!live) {
            lv_label_set_text(s_status, "未检测到传感器");
            lv_obj_set_style_text_color(s_status, lv_color_hex(COL_BAD), 0);
        } else if (fabsf(pitch) < LEVEL_DEG && fabsf(roll) < LEVEL_DEG) {
            lv_label_set_text(s_status, "水平");
            lv_obj_set_style_text_color(s_status, lv_color_hex(COL_OK), 0);
        } else {
            snprintf(buf, sizeof(buf), "未水平 %.1f°",
                     sqrtf(pitch * pitch + roll * roll));
            lv_label_set_text(s_status, buf);
            lv_obj_set_style_text_color(s_status, lv_color_hex(COL_WARN), 0);
        }
    } else if (s_note > 0) {
        s_note--;
    }
    if (s_angle != NULL) {
        snprintf(buf, sizeof(buf), "Pitch: %+.1f°  Roll: %+.1f°", pitch, roll);
        lv_label_set_text(s_angle, buf);
    }
    if (s_xyz != NULL) {
        snprintf(buf, sizeof(buf), "X: %d Y: %d Z: %d (mg)", ax, ay, az);
        lv_label_set_text(s_xyz, buf);
    }
}

static void dlg_close(void);

static void on_dlg_done(lv_timer_t *t)
{
    (void)t;
    s_dlg_timer = NULL;
    dlg_close();
}

static void dlg_close(void)
{
    if (s_dlg_timer != NULL) {
        lv_timer_delete(s_dlg_timer);
        s_dlg_timer = NULL;
    }
    if (s_mask != NULL) {
        lv_obj_delete(s_mask);
        s_mask = NULL;
        s_dlg_title = NULL;
        s_dlg_text = NULL;
        s_dlg_ok = NULL;
    }
    s_cal_state = CAL_IDLE;
    s_cal_n = 0;
    s_sum_x = s_sum_y = s_sum_z = 0;
}

static void on_tick(lv_timer_t *t)
{
    int rx = 0, ry = 0, rz = GRAV_MG;
    int ok;
    char buf[72];

    (void)t;
    if (s_scr == NULL) {
        return;
    }
    ok = acc_read(&rx, &ry, &rz);
    if (s_cal_state == CAL_RUN && ok) {
        s_sum_x += rx;
        s_sum_y += ry;
        s_sum_z += rz;
        s_cal_n++;
        if (s_dlg_text != NULL) {
            snprintf(buf, sizeof(buf), "校准中... %d / %d", s_cal_n, CAL_N);
            lv_label_set_text(s_dlg_text, buf);
        }
        if (s_cal_n >= CAL_N) {
            int ox = s_sum_x / s_cal_n;
            int oy = s_sum_y / s_cal_n;
            int oz = s_sum_z / s_cal_n - GRAV_MG;

            cal_save(ox, oy, oz);
            s_cal_state = CAL_DONE;
            if (s_dlg_title != NULL) {
                lv_label_set_text(s_dlg_title, "完成");
            }
            if (s_dlg_text != NULL) {
                snprintf(buf, sizeof(buf), "校准完成\nox=%d  oy=%d  oz=%d", ox, oy, oz);
                lv_label_set_text(s_dlg_text, buf);
            }
            if (s_dlg_timer == NULL) {
                s_dlg_timer = lv_timer_create(on_dlg_done, 1200, NULL);
                lv_timer_set_repeat_count(s_dlg_timer, 1);
            }
        }
    }
    if (ok) {
        paint_sample(rx - s_ox, ry - s_oy, rz - s_oz, 1);
    } else {
        paint_sample(0, 0, GRAV_MG, 0);
    }
}

static void on_dlg_ok(lv_event_t *e)
{
    (void)e;
    if (s_cal_state == CAL_ASK) {
        if (!s_online) {
            if (s_dlg_text != NULL) {
                lv_label_set_text(s_dlg_text, "未检测到传感器，无法校准");
            }
            if (s_dlg_timer == NULL) {
                s_dlg_timer = lv_timer_create(on_dlg_done, 1200, NULL);
                lv_timer_set_repeat_count(s_dlg_timer, 1);
            }
            return;
        }
        s_cal_state = CAL_RUN;
        s_cal_n = 0;
        s_sum_x = s_sum_y = s_sum_z = 0;
        if (s_dlg_title != NULL) {
            lv_label_set_text(s_dlg_title, "校准中");
        }
        if (s_dlg_text != NULL) {
            lv_label_set_text(s_dlg_text, "校准中... 0 / 32");
        }
        if (s_dlg_ok != NULL) {
            lv_obj_add_flag(s_dlg_ok, LV_OBJ_FLAG_HIDDEN);
        }
    } else if (s_cal_state == CAL_DONE) {
        dlg_close();
    }
}

static void on_dlg_cancel(lv_event_t *e)
{
    (void)e;
    dlg_close();
}

static void show_cal(void)
{
    lv_obj_t *card;
    lv_obj_t *btn;
    lv_obj_t *lbl;

    if (s_scr == NULL || s_mask != NULL) {
        return;
    }
    s_cal_state = CAL_ASK;
    s_mask = lv_obj_create(s_scr);
    chrome(s_mask);
    lv_obj_set_size(s_mask, PANEL_W, PANEL_H);
    lv_obj_set_style_bg_color(s_mask, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_mask, LV_OPA_70, 0);
    lv_obj_add_flag(s_mask, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_mask, LV_OBJ_FLAG_SCROLLABLE);

    card = lv_obj_create(s_mask);
    chrome(card);
    lv_obj_set_size(card, 580, 320);
    lv_obj_align(card, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(card, lv_color_hex(COL_CARD), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 32, 0);
    lv_obj_set_style_border_width(card, 2, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(COL_BTN), 0);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    s_dlg_title = lv_label_create(card);
    style_zh(s_dlg_title, COL_TEXT);
    lv_label_set_text(s_dlg_title, "校准水平仪");
    lv_obj_align(s_dlg_title, LV_ALIGN_TOP_MID, 0, 24);

    s_dlg_text = lv_label_create(card);
    style_zh(s_dlg_text, COL_SUB);
    lv_obj_set_width(s_dlg_text, 500);
    lv_label_set_long_mode(s_dlg_text, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(s_dlg_text, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(s_dlg_text, "请将设备水平放置在桌面上保持静止，\n点击 “开始校准” 后等待 1~2 秒");
    lv_obj_align(s_dlg_text, LV_ALIGN_CENTER, 0, 0);

    btn = lv_button_create(card);
    lv_obj_set_size(btn, 200, 70);
    lv_obj_align(btn, LV_ALIGN_BOTTOM_LEFT, 30, -24);
    lv_obj_set_style_radius(btn, 28, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(COL_BTN2), 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_add_event_cb(btn, on_dlg_cancel, LV_EVENT_CLICKED, NULL);
    lbl = lv_label_create(btn);
    style_zh(lbl, COL_TEXT);
    lv_label_set_text(lbl, "取消");
    lv_obj_center(lbl);

    s_dlg_ok = lv_button_create(card);
    lv_obj_set_size(s_dlg_ok, 260, 70);
    lv_obj_align(s_dlg_ok, LV_ALIGN_BOTTOM_RIGHT, -30, -24);
    lv_obj_set_style_radius(s_dlg_ok, 28, 0);
    lv_obj_set_style_bg_color(s_dlg_ok, lv_color_hex(COL_BTN), 0);
    lv_obj_set_style_shadow_width(s_dlg_ok, 0, 0);
    lv_obj_add_event_cb(s_dlg_ok, on_dlg_ok, LV_EVENT_CLICKED, NULL);
    lbl = lv_label_create(s_dlg_ok);
    style_zh(lbl, COL_TEXT);
    lv_label_set_text(lbl, "开始校准");
    lv_obj_center(lbl);
}

static void on_cal(lv_event_t *e)
{
    (void)e;
    show_cal();
}

static void on_reset(lv_event_t *e)
{
    (void)e;
    cal_save(0, 0, 0);
    s_note = 20;
    if (s_status != NULL) {
        lv_label_set_text(s_status, "已重置校准");
        lv_obj_set_style_text_color(s_status, lv_color_hex(COL_WARN), 0);
    }
}

static void on_back(lv_event_t *e)
{
    (void)e;
    xzh_level_close();
    xzh_home_show();
}

static lv_obj_t *ring(lv_obj_t *parent, int radius, int border, uint32_t color, lv_opa_t opa)
{
    lv_obj_t *obj = lv_obj_create(parent);

    chrome(obj);
    lv_obj_set_size(obj, radius * 2, radius * 2);
    lv_obj_align(obj, LV_ALIGN_CENTER, OFF_X, OFF_Y);
    lv_obj_set_style_radius(obj, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(obj, border, 0);
    lv_obj_set_style_border_color(obj, lv_color_hex(color), 0);
    lv_obj_set_style_border_opa(obj, opa, 0);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    return obj;
}

static void add_btn(lv_obj_t *parent, int x, const char *text, uint32_t bg, lv_event_cb_t cb)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_t *lbl;

    lv_obj_set_size(btn, 280, 70);
    lv_obj_set_pos(btn, x, PANEL_H - 70 - 16);
    lv_obj_set_style_radius(btn, 28, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(bg), 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    lbl = lv_label_create(btn);
    style_zh(lbl, COL_TEXT);
    lv_label_set_text(lbl, text);
    lv_obj_center(lbl);
}

void xzh_level_close(void)
{
    if (s_timer != NULL) {
        lv_timer_delete(s_timer);
        s_timer = NULL;
    }
    if (s_dlg_timer != NULL) {
        lv_timer_delete(s_dlg_timer);
        s_dlg_timer = NULL;
    }
    if (s_scr != NULL) {
        lv_obj_t *scr = s_scr;

        s_scr = NULL;
        s_who = NULL;
        s_bubble = NULL;
        s_status = NULL;
        s_angle = NULL;
        s_xyz = NULL;
        s_mask = NULL;
        s_dlg_title = NULL;
        s_dlg_text = NULL;
        s_dlg_ok = NULL;
        lv_obj_delete(scr);
    }
    s_cal_state = CAL_IDLE;
}

void xzh_level_open(void)
{
    lv_obj_t *header;
    lv_obj_t *btn;
    lv_obj_t *lbl;
    lv_obj_t *outer;
    char buf[40];

    xzh_level_close();
    cal_load();
    acc_init();
    s_bx = 0;
    s_by = 0;
    s_note = 0;

    s_scr = lv_obj_create(NULL);
    chrome(s_scr);
    lv_obj_set_size(s_scr, PANEL_W, PANEL_H);
    lv_obj_set_style_bg_color(s_scr, lv_color_hex(COL_BG), 0);
    lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_scr, LV_OBJ_FLAG_SCROLLABLE);

    header = lv_obj_create(s_scr);
    chrome(header);
    lv_obj_set_size(header, PANEL_W, HEADER_H);
    lv_obj_set_style_bg_opa(header, LV_OPA_TRANSP, 0);
    btn = lv_button_create(header);
    lv_obj_set_size(btn, 72, 72);
    lv_obj_align(btn, LV_ALIGN_LEFT_MID, 16, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_TRANSP, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_add_event_cb(btn, on_back, LV_EVENT_CLICKED, NULL);
    lbl = lv_label_create(btn);
    lv_label_set_text(lbl, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(COL_TEXT), 0);
    lv_obj_center(lbl);
    lbl = lv_label_create(header);
    style_zh(lbl, COL_TEXT);
    lv_label_set_text(lbl, "水平仪");
    lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 104, 0);
    s_who = lv_label_create(header);
    lv_obj_set_style_text_font(s_who, &lv_font_montserrat_16, 0);
    if (s_online) {
        snprintf(buf, sizeof(buf), "SC7A20H ID 0x%02X", s_whoami);
        lv_obj_set_style_text_color(s_who, lv_color_hex(COL_MUTED), 0);
    } else {
        snprintf(buf, sizeof(buf), "SC7A20H --");
        lv_obj_set_style_text_color(s_who, lv_color_hex(COL_BAD), 0);
    }
    lv_label_set_text(s_who, buf);
    lv_obj_align(s_who, LV_ALIGN_LEFT_MID, 230, 4);

    outer = ring(s_scr, OUTER_R, 3, COL_RING, LV_OPA_80);
    lv_obj_set_style_bg_color(outer, lv_color_hex(0x101723), 0);
    lv_obj_set_style_bg_opa(outer, LV_OPA_70, 0);
    ring(s_scr, MID_R, 2, COL_RING, LV_OPA_50);

    lbl = lv_obj_create(s_scr);
    chrome(lbl);
    lv_obj_set_size(lbl, OUTER_R * 2 - 20, 2);
    lv_obj_align(lbl, LV_ALIGN_CENTER, OFF_X, OFF_Y);
    lv_obj_set_style_bg_color(lbl, lv_color_hex(COL_RING), 0);
    lv_obj_set_style_bg_opa(lbl, LV_OPA_50, 0);
    lv_obj_remove_flag(lbl, LV_OBJ_FLAG_CLICKABLE);
    lbl = lv_obj_create(s_scr);
    chrome(lbl);
    lv_obj_set_size(lbl, 2, OUTER_R * 2 - 20);
    lv_obj_align(lbl, LV_ALIGN_CENTER, OFF_X, OFF_Y);
    lv_obj_set_style_bg_color(lbl, lv_color_hex(COL_RING), 0);
    lv_obj_set_style_bg_opa(lbl, LV_OPA_50, 0);
    lv_obj_remove_flag(lbl, LV_OBJ_FLAG_CLICKABLE);
    ring(s_scr, TARGET_R, 3, COL_TARGET, LV_OPA_COVER);

    s_bubble = lv_obj_create(s_scr);
    chrome(s_bubble);
    lv_obj_set_size(s_bubble, BUBBLE_R * 2, BUBBLE_R * 2);
    lv_obj_align(s_bubble, LV_ALIGN_CENTER, OFF_X, OFF_Y);
    lv_obj_set_style_radius(s_bubble, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_bubble, lv_color_hex(COL_RING), 0);
    lv_obj_set_style_bg_opa(s_bubble, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_bubble, LV_OBJ_FLAG_CLICKABLE);

    s_status = lv_label_create(s_scr);
    style_zh(s_status, COL_MUTED);
    lv_obj_set_width(s_status, PANEL_W);
    lv_obj_set_style_text_align(s_status, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(s_status, "等待数据...");
    lv_obj_set_pos(s_status, 0, FOOTER_Y - 2);

    s_angle = lv_label_create(s_scr);
    style_zh(s_angle, COL_SUB);
    lv_obj_set_width(s_angle, PANEL_W);
    lv_obj_set_style_text_align(s_angle, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(s_angle, "Pitch: --  Roll: --");
    lv_obj_set_pos(s_angle, 0, FOOTER_Y + 44);

    s_xyz = lv_label_create(s_scr);
    style_zh(s_xyz, COL_MUTED);
    lv_obj_set_width(s_xyz, PANEL_W);
    lv_obj_set_style_text_align(s_xyz, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(s_xyz, "X: -- Y: -- Z: -- (mg)");
    lv_obj_set_pos(s_xyz, 0, FOOTER_Y + 78);

    add_btn(s_scr, (PANEL_W - 280 * 2 - 24) / 2, "校准", COL_BTN, on_cal);
    add_btn(s_scr, (PANEL_W - 280 * 2 - 24) / 2 + 280 + 24, "重置校准", COL_BTN2, on_reset);

    s_timer = lv_timer_create(on_tick, 50, NULL);
    lv_screen_load(s_scr);
}
