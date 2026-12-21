/*
 * Page-3 设置. Left tabs match the ESP32 settings screen:
 * 亮度 / 待机 / 音量 / 语言 / 充电 / 升级 / 蓝牙.
 *
 * Brightness is GPIO7 PWM 25 kHz (ESP PwmBacklight). Standby dims that PWM;
 * 自动关机 sets duty 0 and restores it on the next touch. Volume scales
 * PCM in xzh_audio_write_pcm. 充电 writes CX25601N ICHG + IINDPM.
 * GPIO47 is never touched. 升级 / 蓝牙 stay as layout stubs.
 */
#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <fcntl.h>

#include "lvgl.h"
#include "xzh_set.h"
#include "xzh_home.h"
#include "xzh_font.h"
#include "xzh_i18n.h"
#include "xzh_audio.h"
#include "xzh_pwr.h"
#include "xzh_factory.h"
#include "cx25601n.h"
#if CONFIG_XIAOZHI_BQ27220
#include "bq27220_app.h"
#endif

#include "os/os.h"
#include <components/log.h>
#include "bk_ef.h"
#include "bk_posix.h"
#include <driver/gpio.h>
#include <driver/pwm.h>

#if !CONFIG_PWM
#error "xzh_set backlight needs CONFIG_PWM (wipe bk7259_ap/config after defconfig)"
#endif

#define TAG "xzh_set"
#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)

#define SET_KEY   "xzh_set"
#define SET_MAGIC 0x53455431u
#define SET_TABS  7
#define LCD_BL         GPIO_7
#define BRI_MIN        5
#define BL_PWM_CHAN    PWM_ID_0
#define BL_PWM_PERIOD  1040u  /* 26 MHz / 25 kHz */
#define CHARGE_LOG     "/sd0/charge.log"

typedef struct {
    uint32_t magic;
    uint8_t bri;
    uint8_t vol;
    uint8_t standby;
    uint8_t shutdown;
    uint8_t charge;
    uint8_t lang;
} set_nv_t;

static const char *const s_tab_name[SET_TABS] = {
    "亮度", "待机", "音量", "语言", "充电", "升级", "蓝牙",
};

static lv_obj_t *s_scr;
static lv_obj_t *s_body;
static lv_obj_t *s_tab[SET_TABS];
static lv_obj_t *s_panel[SET_TABS];
static lv_obj_t *s_bri_lbl;
static lv_obj_t *s_vol_lbl;
static lv_obj_t *s_stb_lbl;
static lv_obj_t *s_off_lbl;
static lv_obj_t *s_chg[2];
static lv_timer_t *s_idle;

static int s_tab_i;
static int s_bri = 75;
static int s_vol = 70;
static int s_standby;
static int s_shutdown;
static int s_charge;
static int s_lang;
static lv_obj_t *s_lang_card[2];
static lv_obj_t *s_lang_mark[2];
static int s_dim;
static int s_bl_off;
static int s_applied = -1;
static int s_loaded;
static int s_pwm_on;
static int s_chg_need_snap;
static uint32_t s_chg_snap_ms;

static void nv_load(void);
static void nv_save(void);
static void apply_bri(int pct);
static void bl_on(int on);
static void show_tab(int idx);
static void paint_charge(void);
static uint32_t charge_ma(void);
static void apply_charge(const char *site);
static void charge_log(const char *site, uint32_t want_ichg, uint32_t want_iin,
                       int wr_ichg, int wr_iin);
static void on_back(lv_event_t *e);
static void on_tab(lv_event_t *e);
static void on_bri(lv_event_t *e);
static void on_vol(lv_event_t *e);
static void on_stb(lv_event_t *e);
static void on_off(lv_event_t *e);
static void on_charge(lv_event_t *e);
static void on_lang(lv_event_t *e);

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
    lv_obj_set_style_bg_opa(obj, LV_OPA_TRANSP, 0);
}

static int clamp_u8(int v, int lo, int hi)
{
    if (v < lo) {
        return lo;
    }
    if (v > hi) {
        return hi;
    }
    return v;
}

static void nv_load(void)
{
    if (s_loaded) {
        return;
    }
    s_loaded = 1;
#if CONFIG_EASY_FLASH
    {
        set_nv_t nv;

        memset(&nv, 0, sizeof(nv));
        if (bk_get_env_enhance(SET_KEY, &nv, sizeof(nv)) >= (int)sizeof(nv) &&
            nv.magic == SET_MAGIC) {
            s_bri = clamp_u8(nv.bri, BRI_MIN, 100);
            s_vol = clamp_u8(nv.vol, 0, 100);
            s_standby = clamp_u8(nv.standby, 0, 60);
            s_shutdown = clamp_u8(nv.shutdown, 0, 60);
            s_charge = nv.charge ? 1 : 0;
            s_lang = nv.lang ? XZH_LANG_EN : XZH_LANG_ZH;
        }
    }
#endif
    xzh_i18n_set_locale(s_lang);
    LOGI("bri %d vol %d standby %d off %d lang %d\r\n",
         s_bri, s_vol, s_standby, s_shutdown, s_lang);
}

static void nv_save(void)
{
#if CONFIG_EASY_FLASH
    set_nv_t nv;

    memset(&nv, 0, sizeof(nv));
    nv.magic = SET_MAGIC;
    nv.bri = (uint8_t)s_bri;
    nv.vol = (uint8_t)s_vol;
    nv.standby = (uint8_t)s_standby;
    nv.shutdown = (uint8_t)s_shutdown;
    nv.charge = (uint8_t)s_charge;
    nv.lang = (uint8_t)(s_lang ? 1 : 0);
    if (bk_set_env_enhance(SET_KEY, &nv, sizeof(nv)) != EF_NO_ERR) {
        LOGE("save fail\r\n");
    }
#endif
}

static uint32_t bri_duty(int pct)
{
    if (pct <= 0) {
        return 0;
    }
    if (pct >= 100) {
        return BL_PWM_PERIOD;
    }
    return (BL_PWM_PERIOD * (uint32_t)pct) / 100u;
}

static int bl_pwm_ensure(void)
{
    pwm_init_config_t cfg;

    if (s_pwm_on) {
        return 1;
    }
    if (bk_pwm_driver_init() != BK_OK) {
        LOGE("pwm driver fail\r\n");
        return 0;
    }
    memset(&cfg, 0, sizeof(cfg));
    cfg.period_cycle = BL_PWM_PERIOD;
    cfg.duty_cycle = BL_PWM_PERIOD;
    cfg.psc = 0;
    if (bk_pwm_init(BL_PWM_CHAN, &cfg) != BK_OK) {
        LOGE("pwm init fail\r\n");
        return 0;
    }
    if (bk_pwm_start(BL_PWM_CHAN) != BK_OK) {
        LOGE("pwm start fail\r\n");
        return 0;
    }
    s_pwm_on = 1;
    LOGI("bl pwm gpio%d ch%d 25kHz\r\n", (int)LCD_BL, (int)BL_PWM_CHAN);
    return 1;
}

static void pwm_duty(int pct)
{
    pwm_period_duty_config_t cfg;

    if (!bl_pwm_ensure()) {
        return;
    }
    memset(&cfg, 0, sizeof(cfg));
    cfg.period_cycle = BL_PWM_PERIOD;
    cfg.duty_cycle = bri_duty(pct);
    cfg.psc = 0;
    if (bk_pwm_set_period_duty(BL_PWM_CHAN, &cfg) != BK_OK) {
        LOGE("pwm duty fail\r\n");
    }
}

static void apply_bri(int pct)
{
    if (pct > 0) {
        pct = clamp_u8(pct, BRI_MIN, 100);
    } else {
        pct = 0;
    }
    pwm_duty(pct);
    s_applied = pct;
}

static void bl_on(int on)
{
    if (on) {
        s_bl_off = 0;
        apply_bri(s_bri);
    } else if (!s_bl_off) {
        pwm_duty(0);
        s_applied = 0;
        s_bl_off = 1;
    }
}

static void idle_cb(lv_timer_t *t)
{
    uint32_t ms = lv_display_get_inactive_time(NULL);

    (void)t;
    if (s_chg_need_snap && rtos_get_time() >= s_chg_snap_ms) {
        uint32_t ichg = charge_ma();

        s_chg_need_snap = 0;
        charge_log("snap", ichg, (ichg >= 1000u) ? 1500u : 500u, -1, -1);
    }
    if (s_shutdown > 0 && ms >= (uint32_t)s_shutdown * 60000u) {
        bl_on(0);
        return;
    }
    if (s_bl_off) {
        bl_on(1);
        s_dim = 0;
        apply_bri(s_bri);
    }
    if (s_standby > 0 && ms >= (uint32_t)s_standby * 60000u) {
        if (strcmp(xzh_pwr_active(), "home") == 0) {
            xzh_pwr_show_standby();
            return;
        }
        if (strcmp(xzh_pwr_active(), "standby") != 0 && !s_dim) {
            apply_bri(BRI_MIN);
            s_dim = 1;
        }
    } else if (s_dim) {
        apply_bri(s_bri);
        s_dim = 0;
    }
}

static void style_slider(lv_obj_t *sl)
{
    lv_obj_set_width(sl, 520);
    lv_obj_set_height(sl, 8);
    lv_obj_set_style_bg_color(sl, lv_color_hex(0x2A2F3A), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(sl, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(sl, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_bg_color(sl, lv_color_hex(0x3B82F6), LV_PART_INDICATOR);
    lv_obj_set_style_radius(sl, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(sl, lv_color_hex(0xFFFFFF), LV_PART_KNOB);
    lv_obj_set_style_pad_all(sl, 10, LV_PART_KNOB);
    lv_obj_set_style_radius(sl, LV_RADIUS_CIRCLE, LV_PART_KNOB);
}

static lv_obj_t *make_panel(void)
{
    lv_obj_t *p = lv_obj_create(s_body);

    chrome(p);
    lv_obj_set_size(p, 600, 630);
    lv_obj_set_pos(p, 0, 0);
    lv_obj_remove_flag(p, LV_OBJ_FLAG_SCROLLABLE);
    return p;
}

static lv_obj_t *add_label(lv_obj_t *parent, const char *text, int x, int y, uint32_t color)
{
    lv_obj_t *l = lv_label_create(parent);

    lv_label_set_text(l, text);
    lv_obj_set_pos(l, x, y);
    style_zh(l, color);
    return l;
}

static void set_minutes(lv_obj_t *lbl, int minutes, const char *never)
{
    char buf[32];

    if (lbl == NULL) {
        return;
    }
    if (minutes <= 0) {
        lv_label_set_text(lbl, xzh_i18n_t(never));
        return;
    }
    snprintf(buf, sizeof(buf), xzh_i18n_t("%d 分钟"), minutes);
    lv_label_set_text(lbl, buf);
}

static void build_brightness(void)
{
    lv_obj_t *p = make_panel();
    lv_obj_t *sl;
    char buf[16];

    s_panel[0] = p;
    s_bri_lbl = lv_label_create(p);
    snprintf(buf, sizeof(buf), "%d%%", s_bri);
    lv_label_set_text(s_bri_lbl, buf);
    lv_obj_set_style_text_font(s_bri_lbl, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(s_bri_lbl, lv_color_hex(0x60A5FA), 0);
    lv_obj_align(s_bri_lbl, LV_ALIGN_TOP_MID, 0, 36);

    lv_obj_align(add_label(p, xzh_i18n_t("当前亮度"), 0, 0, 0x9AA3B2), LV_ALIGN_TOP_MID, 0, 78);
    add_label(p, xzh_i18n_t("拖动调节"), 40, 140, 0xE5E7EB);
    {
        lv_obj_t *r = lv_label_create(p);

        lv_label_set_text(r, "5% ~ 100%");
        lv_obj_set_style_text_font(r, &lv_font_montserrat_16, 0);
        lv_obj_set_style_text_color(r, lv_color_hex(0x9AA3B2), 0);
        lv_obj_align(r, LV_ALIGN_TOP_RIGHT, -36, 142);
    }

    sl = lv_slider_create(p);
    style_slider(sl);
    lv_slider_set_range(sl, BRI_MIN, 100);
    lv_slider_set_value(sl, s_bri, LV_ANIM_OFF);
    lv_obj_align(sl, LV_ALIGN_TOP_MID, 0, 190);
    lv_obj_add_event_cb(sl, on_bri, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(sl, on_bri, LV_EVENT_RELEASED, NULL);
    add_label(p, xzh_i18n_t("亮度设置会自动保存"), 40, 240, 0x9AA3B2);
}

static void build_standby(void)
{
    lv_obj_t *p = make_panel();
    lv_obj_t *sl;

    s_panel[1] = p;
    add_label(p, xzh_i18n_t("进入待机"), 40, 28, 0xE5E7EB);
    s_stb_lbl = add_label(p, "", 40, 64, 0x60A5FA);
    set_minutes(s_stb_lbl, s_standby, "永不进入");
    sl = lv_slider_create(p);
    style_slider(sl);
    lv_slider_set_range(sl, 0, 60);
    lv_slider_set_value(sl, s_standby, LV_ANIM_OFF);
    lv_obj_align(sl, LV_ALIGN_TOP_MID, 0, 110);
    lv_obj_add_event_cb(sl, on_stb, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(sl, on_stb, LV_EVENT_RELEASED, NULL);
    add_label(p, xzh_i18n_t("0 表示永不进入待机"), 40, 150, 0x9AA3B2);

    add_label(p, xzh_i18n_t("自动关机"), 40, 220, 0xE5E7EB);
    s_off_lbl = add_label(p, "", 40, 256, 0x60A5FA);
    set_minutes(s_off_lbl, s_shutdown, "永不关机");
    sl = lv_slider_create(p);
    style_slider(sl);
    lv_slider_set_range(sl, 0, 60);
    lv_slider_set_value(sl, s_shutdown, LV_ANIM_OFF);
    lv_obj_align(sl, LV_ALIGN_TOP_MID, 0, 302);
    lv_obj_add_event_cb(sl, on_off, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(sl, on_off, LV_EVENT_RELEASED, NULL);
    add_label(p, xzh_i18n_t("0 表示永不关机。到时只关背光，触摸后亮起"), 40, 342, 0x9AA3B2);
    add_label(p, xzh_i18n_t("待机设置会自动保存"), 40, 390, 0x9AA3B2);
}

static void build_volume(void)
{
    lv_obj_t *p = make_panel();
    lv_obj_t *sl;
    char buf[16];

    s_panel[2] = p;
    s_vol_lbl = lv_label_create(p);
    snprintf(buf, sizeof(buf), "%d%%", s_vol);
    lv_label_set_text(s_vol_lbl, buf);
    lv_obj_set_style_text_font(s_vol_lbl, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(s_vol_lbl, lv_color_hex(0x60A5FA), 0);
    lv_obj_align(s_vol_lbl, LV_ALIGN_TOP_MID, 0, 36);

    lv_obj_align(add_label(p, xzh_i18n_t("当前音量"), 0, 0, 0x9AA3B2), LV_ALIGN_TOP_MID, 0, 78);
    add_label(p, xzh_i18n_t("拖动调节"), 40, 140, 0xE5E7EB);
    {
        lv_obj_t *r = lv_label_create(p);

        lv_label_set_text(r, "0% ~ 100%");
        lv_obj_set_style_text_font(r, &lv_font_montserrat_16, 0);
        lv_obj_set_style_text_color(r, lv_color_hex(0x9AA3B2), 0);
        lv_obj_align(r, LV_ALIGN_TOP_RIGHT, -36, 142);
    }
    sl = lv_slider_create(p);
    style_slider(sl);
    lv_slider_set_range(sl, 0, 100);
    lv_slider_set_value(sl, s_vol, LV_ANIM_OFF);
    lv_obj_align(sl, LV_ALIGN_TOP_MID, 0, 190);
    lv_obj_add_event_cb(sl, on_vol, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(sl, on_vol, LV_EVENT_RELEASED, NULL);
    add_label(p, xzh_i18n_t("音量设置会自动保存"), 40, 240, 0x9AA3B2);
}

static lv_obj_t *make_card(lv_obj_t *parent, int y, const char *title, const char *sub)
{
    lv_obj_t *c = lv_obj_create(parent);
    lv_obj_t *a;
    lv_obj_t *b;

    lv_obj_set_size(c, 520, 96);
    lv_obj_set_pos(c, 40, y);
    lv_obj_set_style_bg_color(c, lv_color_hex(0x1B2030), 0);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(c, 16, 0);
    lv_obj_set_style_border_width(c, 2, 0);
    lv_obj_set_style_border_color(c, lv_color_hex(0x1B2030), 0);
    lv_obj_set_style_pad_all(c, 16, 0);
    lv_obj_set_style_shadow_width(c, 0, 0);
    lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE);

    a = lv_label_create(c);
    lv_label_set_text(a, title);
    style_zh(a, 0xE5E7EB);
    b = lv_label_create(c);
    lv_label_set_text(b, sub);
    style_zh(b, 0x9AA3B2);
    lv_obj_align(b, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    return c;
}

static void paint_lang(void)
{
    int i;

    for (i = 0; i < 2; i++) {
        if (s_lang_card[i] == NULL) {
            continue;
        }
        lv_obj_set_style_border_color(s_lang_card[i],
                                      lv_color_hex(i == s_lang ? 0x3B82F6 : 0x1B2030), 0);
        if (s_lang_mark[i] != NULL) {
            if (i == s_lang) {
                lv_obj_remove_flag(s_lang_mark[i], LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_add_flag(s_lang_mark[i], LV_OBJ_FLAG_HIDDEN);
            }
        }
    }
}

static void build_language(void)
{
    lv_obj_t *p = make_panel();
    lv_obj_t *mark;

    s_panel[3] = p;
    add_label(p, xzh_i18n_t("选择界面显示语言"), 40, 8, 0x9AA3B2);
    s_lang_card[0] = make_card(p, 40, "简体中文", "Chinese");
    s_lang_card[1] = make_card(p, 156, "English", "English");
    lv_obj_add_flag(s_lang_card[0], LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_lang_card[1], LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_lang_card[0], on_lang, LV_EVENT_CLICKED, (void *)(uintptr_t)0);
    lv_obj_add_event_cb(s_lang_card[1], on_lang, LV_EVENT_CLICKED, (void *)(uintptr_t)1);
    mark = add_label(s_lang_card[0], xzh_i18n_t("当前语言"), 0, 0, 0x60A5FA);
    lv_obj_align(mark, LV_ALIGN_RIGHT_MID, -8, 0);
    s_lang_mark[0] = mark;
    mark = add_label(s_lang_card[1], xzh_i18n_t("当前语言"), 0, 0, 0x60A5FA);
    lv_obj_align(mark, LV_ALIGN_RIGHT_MID, -8, 0);
    s_lang_mark[1] = mark;
    paint_lang();
    add_label(p, xzh_i18n_t("切换后立即生效并返回主页"), 40, 280, 0x9AA3B2);
}

static uint32_t charge_ma(void)
{
    return s_charge ? 500u : 1000u;
}

static const char *wr_str(int st)
{
    if (st < 0) {
        return "skip";
    }
    return st ? "fail" : "ok";
}

static void charge_log(const char *site, uint32_t want_ichg, uint32_t want_iin,
                       int wr_ichg, int wr_iin)
{
    char line[384];
    int n;
    int fd;
    int ready = cx25601n_is_ready() ? 1 : 0;
    uint32_t rd_ichg = 0;
    uint32_t rd_iin = 0;
    uint8_t vbus = 0xFF;
    uint8_t chg = 0xFF;
#if CONFIG_XIAOZHI_BQ27220
    bq27220_sample_t bat;
    int bat_ok;
#endif

    if (cli_app_storage_ensure_mounted() != 0) {
        return;
    }
    if (ready) {
        (void)cx25601n_get_ichg_ma(&rd_ichg);
        (void)cx25601n_get_iindpm_ma(&rd_iin);
        (void)cx25601n_get_vbus_stat(&vbus);
        (void)cx25601n_get_chrg_stat(&chg);
    }
#if CONFIG_XIAOZHI_BQ27220
    memset(&bat, 0, sizeof(bat));
    bat_ok = (bq27220_read_sample(&bat) == BK_OK);
#endif
    n = snprintf(line, sizeof(line),
                 "t=%lu site=%s gear=%s want_ichg=%u want_iin=%u wr_ichg=%s wr_iin=%s "
                 "ready=%d rd_ichg=%u rd_iin=%u vbus=%u(%s) chg=%u(%s)",
                 (unsigned long)rtos_get_time(),
                 site ? site : "?",
                 s_charge ? "500" : "1000",
                 (unsigned)want_ichg, (unsigned)want_iin,
                 wr_str(wr_ichg), wr_str(wr_iin),
                 ready, (unsigned)rd_ichg, (unsigned)rd_iin,
                 (unsigned)vbus,
                 ready ? cx25601n_vbus_stat_str(vbus) : "-",
                 (unsigned)chg,
                 ready ? cx25601n_chrg_stat_str(chg) : "-");
#if CONFIG_XIAOZHI_BQ27220
    if (n > 0 && n < (int)sizeof(line)) {
        n += snprintf(line + n, sizeof(line) - (size_t)n,
                      " bat=%s %umV %+dma soc=%u%%",
                      bat_ok ? "ok" : "fail",
                      (unsigned)bat.voltage_mv,
                      (int)bat.current_ma,
                      (unsigned)bat.soc_percent);
    }
#endif
    if (n < 0) {
        return;
    }
    if (n > (int)sizeof(line) - 3) {
        n = (int)sizeof(line) - 3;
    }
    line[n++] = '\r';
    line[n++] = '\n';
    line[n] = '\0';

    fd = bk_vfs_open(CHARGE_LOG, O_WRONLY | O_CREAT | O_APPEND);
    if (fd < 0) {
        LOGE("charge.log open fail %d\r\n", fd);
        return;
    }
    (void)bk_vfs_write(fd, line, (uint32_t)n);
    (void)bk_vfs_close(fd);
    LOGI("%s", line);
}

static void apply_charge(const char *site)
{
    uint32_t ichg = charge_ma();
    uint32_t iin = (ichg >= 1000u) ? 1500u : 500u;
    int wr_ichg = -1;
    int wr_iin = -1;

    if (cx25601n_is_ready()) {
        wr_ichg = (cx25601n_set_ichg_ma(ichg) == BK_OK) ? 0 : 1;
        if (wr_ichg != 0) {
            LOGE("set ichg fail\r\n");
        }
        wr_iin = (cx25601n_set_iindpm_ma(iin) == BK_OK) ? 0 : 1;
        if (wr_iin != 0) {
            LOGE("set iindpm fail\r\n");
        }
        (void)cx25601n_enable_charge(true);
    }
    charge_log(site, ichg, iin, wr_ichg, wr_iin);
    s_chg_snap_ms = rtos_get_time() + 3000;
    s_chg_need_snap = 1;
}

static void paint_charge(void)
{
    int i;

    for (i = 0; i < 2; i++) {
        if (s_chg[i] == NULL) {
            continue;
        }
        lv_obj_set_style_border_color(s_chg[i],
                                      lv_color_hex(i == s_charge ? 0x3B82F6 : 0x1B2030), 0);
    }
}

static void build_charge(void)
{
    lv_obj_t *p = make_panel();

    s_panel[4] = p;
    add_label(p, xzh_i18n_t("选择充电电流"), 40, 8, 0x9AA3B2);
    s_chg[0] = make_card(p, 40, xzh_i18n_t("快速充电"), "1000 mA");
    s_chg[1] = make_card(p, 156, xzh_i18n_t("正常充电"), "500 mA");
    lv_obj_add_flag(s_chg[0], LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_chg[1], LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_chg[0], on_charge, LV_EVENT_CLICKED, (void *)(uintptr_t)0);
    lv_obj_add_event_cb(s_chg[1], on_charge, LV_EVENT_CLICKED, (void *)(uintptr_t)1);
    paint_charge();
    if (cx25601n_is_ready()) {
        add_label(p, xzh_i18n_t("充电设置会自动保存"), 40, 280, 0x9AA3B2);
    } else {
        add_label(p, xzh_i18n_t("本机没有充电芯片，选项会保存但不会改电流"), 40, 280, 0x9AA3B2);
    }
}

static void build_upgrade(void)
{
    lv_obj_t *p = make_panel();

    s_panel[5] = p;
    make_card(p, 28, xzh_i18n_t("固件版本"), "1.0.0");
    add_label(p, xzh_i18n_t("已是当前版本"), 40, 150, 0xE5E7EB);
    add_label(p, xzh_i18n_t("样机的升级页是给协处理器的，本机没有那颗芯片"), 40, 190, 0x9AA3B2);
}

static void build_bluetooth(void)
{
    lv_obj_t *p = make_panel();

    s_panel[6] = p;
    make_card(p, 28, xzh_i18n_t("蓝牙"), "Onboard");
    add_label(p, xzh_i18n_t("喇叭走板载蓝牙模组，这里不能配对手机"), 40, 150, 0x9AA3B2);
}

static void style_tab_btn(int i, int on)
{
    if (s_tab[i] == NULL) {
        return;
    }
    lv_obj_set_style_bg_color(s_tab[i], lv_color_hex(on ? 0x3B82F6 : 0x12151C), 0);
    lv_obj_set_style_bg_opa(s_tab[i], on ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    lv_obj_set_style_text_color(lv_obj_get_child(s_tab[i], 0),
                                lv_color_hex(on ? 0xFFFFFF : 0x9AA3B2), 0);
}

static void show_tab(int idx)
{
    int i;

    if (idx < 0 || idx >= SET_TABS) {
        idx = 0;
    }
    s_tab_i = idx;
    for (i = 0; i < SET_TABS; i++) {
        if (s_panel[i] != NULL) {
            if (i == idx) {
                lv_obj_remove_flag(s_panel[i], LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_add_flag(s_panel[i], LV_OBJ_FLAG_HIDDEN);
            }
        }
        style_tab_btn(i, i == idx);
    }
}

static void on_back(lv_event_t *e)
{
    (void)e;
    if (s_applied != s_bri) {
        s_dim = 0;
        apply_bri(s_bri);
    }
    nv_save();
    xzh_set_close();
    xzh_home_show();
}

static void on_tab(lv_event_t *e)
{
    show_tab((int)(uintptr_t)lv_event_get_user_data(e));
}

static void on_bri(lv_event_t *e)
{
    lv_obj_t *sl = lv_event_get_target(e);
    char buf[16];

    s_bri = lv_slider_get_value(sl);
    s_dim = 0;
    snprintf(buf, sizeof(buf), "%d%%", s_bri);
    if (s_bri_lbl != NULL) {
        lv_label_set_text(s_bri_lbl, buf);
    }
    apply_bri(s_bri);
    if (lv_event_get_code(e) == LV_EVENT_RELEASED) {
        nv_save();
    }
}

static void on_vol(lv_event_t *e)
{
    lv_obj_t *sl = lv_event_get_target(e);
    char buf[16];

    s_vol = lv_slider_get_value(sl);
    snprintf(buf, sizeof(buf), "%d%%", s_vol);
    if (s_vol_lbl != NULL) {
        lv_label_set_text(s_vol_lbl, buf);
    }
    xzh_audio_set_volume(s_vol);
    if (lv_event_get_code(e) == LV_EVENT_RELEASED) {
        nv_save();
    }
}

static void on_stb(lv_event_t *e)
{
    s_standby = lv_slider_get_value(lv_event_get_target(e));
    set_minutes(s_stb_lbl, s_standby, "永不进入");
    if (s_standby == 0 && s_dim) {
        apply_bri(s_bri);
        s_dim = 0;
    }
    if (lv_event_get_code(e) == LV_EVENT_RELEASED) {
        nv_save();
    }
}

static void on_off(lv_event_t *e)
{
    s_shutdown = lv_slider_get_value(lv_event_get_target(e));
    set_minutes(s_off_lbl, s_shutdown, "永不关机");
    if (s_shutdown == 0 && s_bl_off) {
        bl_on(1);
        apply_bri(s_bri);
    }
    if (lv_event_get_code(e) == LV_EVENT_RELEASED) {
        nv_save();
    }
}

static void on_charge(lv_event_t *e)
{
    s_charge = (int)(uintptr_t)lv_event_get_user_data(e) ? 1 : 0;
    paint_charge();
    nv_save();
    apply_charge("ui");
}

static void lang_apply_async(void *user)
{
    (void)user;
    xzh_set_close();
    xzh_home_reload();
}

static void on_lang(lv_event_t *e)
{
    int lang = (int)(uintptr_t)lv_event_get_user_data(e) ? XZH_LANG_EN : XZH_LANG_ZH;

    if (lang == s_lang) {
        return;
    }
    s_lang = lang;
    xzh_i18n_set_locale(s_lang);
    nv_save();
    lv_async_call(lang_apply_async, NULL);
}

static void build_tabs(lv_obj_t *bar)
{
    int i;

    for (i = 0; i < SET_TABS; i++) {
        lv_obj_t *b = lv_obj_create(bar);
        lv_obj_t *l;

        chrome(b);
        lv_obj_set_size(b, 100, 56);
        lv_obj_set_pos(b, 10, 10 + i * 64);
        lv_obj_set_style_radius(b, 12, 0);
        lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(b, on_tab, LV_EVENT_CLICKED, (void *)(uintptr_t)i);
        l = lv_label_create(b);
        lv_label_set_text(l, xzh_i18n_t(s_tab_name[i]));
        style_zh(l, 0x9AA3B2);
        lv_obj_center(l);
        s_tab[i] = b;
    }
}

void xzh_set_bl_init(void)
{
    (void)bl_pwm_ensure();
}

void xzh_set_boot(void)
{
    nv_load();
    xzh_audio_set_volume(s_vol);
    apply_charge("boot");
    if (s_idle == NULL) {
        s_idle = lv_timer_create(idle_cb, 1000, NULL);
    }
}

void xzh_set_apply_bri(void)
{
    if (!s_loaded) {
        nv_load();
    }
    apply_bri(s_bri);
}

void xzh_set_bl_off(void)
{
    pwm_duty(0);
    s_applied = 0;
    s_bl_off = 1;
}

void xzh_set_close(void)
{
    if (s_scr != NULL) {
        lv_obj_t *scr = s_scr;

        s_scr = NULL;
        s_body = NULL;
        s_bri_lbl = NULL;
        s_vol_lbl = NULL;
        s_stb_lbl = NULL;
        s_off_lbl = NULL;
        s_chg[0] = NULL;
        s_chg[1] = NULL;
        s_lang_card[0] = NULL;
        s_lang_card[1] = NULL;
        s_lang_mark[0] = NULL;
        s_lang_mark[1] = NULL;
        memset(s_tab, 0, sizeof(s_tab));
        memset(s_panel, 0, sizeof(s_panel));
        lv_obj_delete(scr);
    }
}

void xzh_set_open(void)
{
    lv_obj_t *bar;
    lv_obj_t *back;
    lv_obj_t *title;

    nv_load();
    xzh_set_close();
    s_scr = lv_obj_create(NULL);
    lv_obj_remove_flag(s_scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_scr, lv_color_hex(0x0E1116), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_scr, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_scr, 0, LV_PART_MAIN);

    back = lv_button_create(s_scr);
    lv_obj_set_size(back, 72, 72);
    lv_obj_set_pos(back, 8, 9);
    lv_obj_set_style_bg_opa(back, LV_OPA_TRANSP, 0);
    lv_obj_set_style_shadow_width(back, 0, 0);
    lv_obj_add_event_cb(back, on_back, LV_EVENT_CLICKED, NULL);
    {
        lv_obj_t *sym = lv_label_create(back);

        lv_label_set_text(sym, LV_SYMBOL_LEFT);
        lv_obj_set_style_text_font(sym, &lv_font_montserrat_24, 0);
        lv_obj_set_style_text_color(sym, lv_color_hex(0xFFFFFF), 0);
        lv_obj_center(sym);
    }
    title = lv_label_create(s_scr);
    lv_label_set_text(title, xzh_i18n_t("设置"));
    style_zh(title, 0xFFFFFF);
    lv_obj_set_pos(title, 80, 32);

    bar = lv_obj_create(s_scr);
    chrome(bar);
    lv_obj_set_size(bar, 120, 630);
    lv_obj_set_pos(bar, 0, 90);
    lv_obj_set_style_bg_color(bar, lv_color_hex(0x12151C), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE);
    build_tabs(bar);

    s_body = lv_obj_create(s_scr);
    chrome(s_body);
    lv_obj_set_size(s_body, 600, 630);
    lv_obj_set_pos(s_body, 120, 90);
    lv_obj_remove_flag(s_body, LV_OBJ_FLAG_SCROLLABLE);

    build_brightness();
    build_standby();
    build_volume();
    build_language();
    build_charge();
    build_upgrade();
    build_bluetooth();
    show_tab(s_tab_i);
    lv_screen_load(s_scr);
}
