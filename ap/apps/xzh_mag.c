#include <math.h>
#include <stdio.h>
#include <string.h>

#include <os/os.h>
#include "sw_i2c.h"
#include "lvgl.h"
#include <driver/i2c_types.h>
#include "xzh_font.h"
#include "xzh_home.h"
#include "xzh_mag.h"

#define QMC_ADDR 0x7C
#define QMC_CHIP 0x90
#define QMC_XOUT 0x01
#define QMC_STATUS 0x09
#define QMC_CR1 0x0A
#define QMC_CR2 0x0B
#define QMC_CR1_BASE 0xD0
#define QMC_CR2_VAL 0x03
#define QMC_CR2_RST 0x80
#define BAR_MAX 5000

static lv_obj_t *s_scr;
static lv_obj_t *s_id;
static lv_obj_t *s_val[3];
static lv_obj_t *s_bar[3];
static lv_obj_t *s_foot;
static lv_timer_t *s_timer;
static sw_i2c_handle_t *s_i2c;
static int s_online;
static uint32_t s_frame;

static void on_back(lv_event_t *e)
{
    (void)e;
    xzh_mag_close();
    xzh_home_show();
}

static int wr(uint8_t reg, uint8_t val)
{
    uint8_t frame[2] = {reg, val};

    if (s_i2c == NULL) {
        return 0;
    }
    return sw_i2c_master_write(s_i2c, QMC_ADDR, frame, 2, 100) == BK_OK;
}

static int rd(uint8_t reg, uint8_t *buf, uint8_t len)
{
    i2c_mem_param_t p;

    if (s_i2c == NULL) {
        return 0;
    }
    memset(&p, 0, sizeof(p));
    p.dev_addr = QMC_ADDR;
    p.mem_addr = reg;
    p.mem_addr_size = I2C_MEM_ADDR_SIZE_8BIT;
    p.data = buf;
    p.data_size = len;
    p.timeout_ms = 100;
    return sw_i2c_memory_read(s_i2c, &p) == BK_OK;
}

static int qmc_mode(uint8_t mode)
{
    if (!wr(QMC_CR1, (uint8_t)(QMC_CR1_BASE | (mode & 0x03)))) {
        return 0;
    }
    if (!wr(QMC_CR2, QMC_CR2_VAL)) {
        return 0;
    }
    rtos_delay_milliseconds(20);
    return 1;
}

static int qmc_setup(uint8_t *id_out)
{
    uint8_t id = 0;
    uint8_t cr1 = 0;
    uint8_t cr2 = 0;

    *id_out = 0;
    if (!rd(0x00, &id, 1) || id != QMC_CHIP) {
        return 0;
    }
    *id_out = id;
    if (!wr(QMC_CR2, QMC_CR2_RST)) {
        return 0;
    }
    rtos_delay_milliseconds(25);
    if (!wr(QMC_CR2, 0x00)) {
        return 0;
    }
    rtos_delay_milliseconds(25);
    if (!qmc_mode(0) || !qmc_mode(1) || !qmc_mode(0) || !qmc_mode(3)) {
        return 0;
    }
    rtos_delay_milliseconds(50);
    if (!rd(QMC_CR1, &cr1, 1) || !rd(QMC_CR2, &cr2, 1)) {
        return 0;
    }
    return cr1 == (uint8_t)(QMC_CR1_BASE | 0x03) && (cr2 & QMC_CR2_VAL) == QMC_CR2_VAL;
}

static int16_t le16(const uint8_t *p)
{
    return (int16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static lv_obj_t *axis_card(lv_obj_t *parent, const char *name, uint32_t color, int y,
                           lv_obj_t **val, lv_obj_t **bar)
{
    lv_obj_t *card = lv_obj_create(parent);
    lv_obj_t *title;

    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(card, 640, 130);
    lv_obj_set_pos(card, 40, y);
    lv_obj_set_style_bg_color(card, lv_color_hex(0x152033), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(card, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(card, 16, LV_PART_MAIN);
    lv_obj_set_style_pad_all(card, 12, LV_PART_MAIN);

    title = lv_label_create(card);
    lv_label_set_text(title, name);
    lv_obj_set_style_text_font(title, xzh_font_zh(), LV_PART_MAIN);
    lv_obj_set_style_text_color(title, lv_color_hex(color), LV_PART_MAIN);
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 0, 0);

    *val = lv_label_create(card);
    lv_label_set_text(*val, "--");
    lv_obj_set_style_text_font(*val, &lv_font_montserrat_24, LV_PART_MAIN);
    lv_obj_set_style_text_color(*val, lv_color_hex(0xFFFFFF), LV_PART_MAIN);
    lv_obj_align(*val, LV_ALIGN_TOP_LEFT, 0, 28);

    *bar = lv_bar_create(card);
    lv_obj_set_size(*bar, 600, 18);
    lv_obj_align(*bar, LV_ALIGN_BOTTOM_MID, 0, -4);
    lv_bar_set_mode(*bar, LV_BAR_MODE_SYMMETRICAL);
    lv_bar_set_range(*bar, -BAR_MAX, BAR_MAX);
    lv_bar_set_value(*bar, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(*bar, lv_color_hex(0x0E1116), LV_PART_MAIN);
    lv_obj_set_style_bg_color(*bar, lv_color_hex(color), LV_PART_INDICATOR);
    return card;
}

static void sample(lv_timer_t *t)
{
    uint8_t raw[6];
    uint8_t st = 0;
    int16_t ax[3];
    float mag;
    char buf[96];
    int i;

    (void)t;
    if (s_scr == NULL || !s_online) {
        return;
    }
    if (!rd(QMC_STATUS, &st, 1) || !rd(QMC_XOUT, raw, 6)) {
        return;
    }
    ax[0] = le16(raw);
    ax[1] = le16(raw + 2);
    ax[2] = le16(raw + 4);
    s_frame++;
    for (i = 0; i < 3; i++) {
        int v = ax[i];

        if (v > BAR_MAX) {
            v = BAR_MAX;
        }
        if (v < -BAR_MAX) {
            v = -BAR_MAX;
        }
        snprintf(buf, sizeof(buf), "%+d   %+.3f G   %+.1f uT",
                 ax[i], ax[i] / 1000.0f, ax[i] / 10.0f);
        lv_label_set_text(s_val[i], buf);
        lv_bar_set_value(s_bar[i], v, LV_ANIM_OFF);
    }
    mag = sqrtf((float)ax[0] * ax[0] + (float)ax[1] * ax[1] + (float)ax[2] * ax[2]);
    snprintf(buf, sizeof(buf), "|B| %.3f G   %.1f uT    STATUS 0x%02X  FRAME %lu",
             mag / 1000.0f, mag / 10.0f, st, (unsigned long)s_frame);
    lv_label_set_text(s_foot, buf);
}

void xzh_mag_close(void)
{
    if (s_timer != NULL) {
        lv_timer_delete(s_timer);
        s_timer = NULL;
    }
    if (s_i2c != NULL) {
        sw_i2c_deinit(s_i2c);
        s_i2c = NULL;
    }
    s_online = 0;
    if (s_scr != NULL) {
        lv_obj_t *scr = s_scr;

        s_scr = NULL;
        s_id = NULL;
        s_foot = NULL;
        s_val[0] = s_val[1] = s_val[2] = NULL;
        s_bar[0] = s_bar[1] = s_bar[2] = NULL;
        lv_obj_delete(scr);
    }
}

void xzh_mag_open(void)
{
    lv_obj_t *back;
    lv_obj_t *title;
    uint8_t id = 0;
    char line[40];

    xzh_mag_close();
    s_frame = 0;
    {
        sw_i2c_config_t cfg;

        cfg.scl_pin = GPIO_45;
        cfg.sda_pin = GPIO_46;
        s_i2c = sw_i2c_init(&cfg);
    }
    if (s_i2c != NULL) {
        s_online = qmc_setup(&id);
    }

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
    title = lv_label_create(back);
    lv_label_set_text(title, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_24, LV_PART_MAIN);
    lv_obj_set_style_text_color(title, lv_color_hex(0xFFFFFF), LV_PART_MAIN);
    lv_obj_center(title);

    title = lv_label_create(s_scr);
    lv_label_set_text(title, "磁场");
    lv_obj_set_style_text_font(title, xzh_font_zh(), LV_PART_MAIN);
    lv_obj_set_style_text_color(title, lv_color_hex(0xFFFFFF), LV_PART_MAIN);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 24);

    s_id = lv_label_create(s_scr);
    if (s_online) {
        snprintf(line, sizeof(line), "QMC6309 ID 0x%02X", id);
    } else {
        snprintf(line, sizeof(line), "QMC6309 未检测到");
    }
    lv_label_set_text(s_id, line);
    lv_obj_set_style_text_font(s_id, xzh_font_zh(), LV_PART_MAIN);
    lv_obj_set_style_text_color(s_id, lv_color_hex(s_online ? 0x9AA3B2 : 0xF87171), LV_PART_MAIN);
    lv_obj_align(s_id, LV_ALIGN_TOP_MID, 0, 64);

    axis_card(s_scr, "X 轴", 0xF87171, 120, &s_val[0], &s_bar[0]);
    axis_card(s_scr, "Y 轴", 0x34D399, 264, &s_val[1], &s_bar[1]);
    axis_card(s_scr, "Z 轴", 0x60A5FA, 408, &s_val[2], &s_bar[2]);

    s_foot = lv_label_create(s_scr);
    lv_label_set_text(s_foot, s_online ? "|B| --" : "检查 I2C 接线");
    lv_obj_set_style_text_font(s_foot, xzh_font_zh(), LV_PART_MAIN);
    lv_obj_set_style_text_color(s_foot, lv_color_hex(0xC7CDD9), LV_PART_MAIN);
    lv_obj_set_width(s_foot, 640);
    lv_obj_set_style_text_align(s_foot, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_align(s_foot, LV_ALIGN_BOTTOM_MID, 0, -28);

    lv_screen_load(s_scr);
    if (s_online) {
        s_timer = lv_timer_create(sample, 50, NULL);
    }
}
