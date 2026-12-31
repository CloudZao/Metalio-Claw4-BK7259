/*
 * PWR_KEY on GPIO28, aligned with ESP32 pwr_key_handler:
 *   short ≤500 ms on release, long ≥1500 ms while held, 500–1500 ms neither.
 * Short: home→standby, standby→home, chat→ToggleChat, else no-op.
 * Long: reboot / shutdown dialog. Hardware 5 s hold still force-offs the PMIC.
 * Shutdown pulse: GPIO38 -> power-IC PA6, 100 ms low / 100 ms high.
 */
#include "xzh_pwr.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "lvgl.h"
#include "lv_vendor.h"
#include "xzh_home.h"
#include "xzh_font.h"
#include "xzh_i18n.h"
#include "xzh_xiaozhi.h"
#include "xzh_set.h"

#include "os/os.h"
#include <components/log.h>
#include <components/system.h>
#include <driver/gpio.h>
#include "gpio_driver.h"

#define TAG "PwrKey"
#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGW(...) BK_LOGW(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)

#define PWR_GPIO          GPIO_28
#define PWR_PULSE_GPIO    GPIO_38
#define PWR_POLL_MS       50
#define PWR_CLICK_MAX_MS  500
#define PWR_LONG_MS       1500
#define PWR_STACK_MAX     8
#define PANEL             720

#define NAME_NONE     "none"
#define NAME_HOME     "home"
#define NAME_STANDBY  "standby"
#define NAME_CHAT     "chat"
#define NAME_DIGITAL  "digital_people"

static const char *s_stack[PWR_STACK_MAX];
static int s_depth;
static beken_thread_t s_th;
static lv_timer_t *s_ui_tmr;
static volatile int s_short_pend;
static volatile int s_long_pend;
static volatile int s_shutting;

static lv_obj_t *s_dlg_mask;
static lv_obj_t *s_standby;
static lv_obj_t *s_st_clock;
static lv_obj_t *s_st_date;
static lv_timer_t *s_st_timer;

static int name_eq(const char *a, const char *b)
{
    if (a == NULL || b == NULL) {
        return 0;
    }
    return strcmp(a, b) == 0;
}

static const char *stack_top(void)
{
    return (s_depth > 0) ? s_stack[s_depth - 1] : NAME_NONE;
}

void xzh_pwr_load(const char *name)
{
    if (name == NULL || name[0] == '\0') {
        return;
    }
    if (s_depth < PWR_STACK_MAX) {
        s_stack[s_depth++] = name;
    } else {
        s_stack[PWR_STACK_MAX - 1] = name;
        LOGW("stack full, replace top with %s\r\n", name);
    }
}

void xzh_pwr_unload(const char *name)
{
    int i;
    int j;

    if (name == NULL || s_depth <= 0) {
        return;
    }
    for (i = s_depth - 1; i >= 0; i--) {
        if (name_eq(s_stack[i], name)) {
            for (j = i; j < s_depth - 1; j++) {
                s_stack[j] = s_stack[j + 1];
            }
            s_depth--;
            s_stack[s_depth] = NULL;
            return;
        }
    }
}

void xzh_pwr_enter_app(const char *name)
{
    xzh_pwr_unload(NAME_HOME);
    xzh_pwr_load(name);
}

const char *xzh_pwr_active(void)
{
    return stack_top();
}

void xzh_pwr_rearm(void)
{
    gpio_config_t cfg = {
        .io_mode = GPIO_INPUT_ENABLE,
        .pull_mode = GPIO_PULL_UP_EN,
        .func_mode = GPIO_SECOND_FUNC_DISABLE,
    };
    bk_err_t ret;

    gpio_dev_unmap(PWR_GPIO);
    ret = bk_gpio_set_config(PWR_GPIO, &cfg);
    if (ret != BK_OK) {
        LOGE("gpio%d input fail %d (usr_gpio_cfg must list GPIO_INPUT)\r\n",
             (int)PWR_GPIO, (int)ret);
        return;
    }
    LOGI("gpio%d input pull-up, level=%d\r\n",
         (int)PWR_GPIO, bk_gpio_get_input(PWR_GPIO) ? 1 : 0);
}

static void dlg_close(void)
{
    if (s_dlg_mask != NULL) {
        lv_obj_delete(s_dlg_mask);
        s_dlg_mask = NULL;
    }
}

static void standby_return(void)
{
    lv_obj_t *scr = s_standby;

    if (s_st_timer != NULL) {
        lv_timer_delete(s_st_timer);
        s_st_timer = NULL;
    }
    s_st_clock = NULL;
    s_st_date = NULL;
    s_standby = NULL;
    xzh_pwr_unload(NAME_STANDBY);
    xzh_home_show();
    if (scr != NULL) {
        lv_obj_delete_async(scr);
    }
}

static void on_standby_click(lv_event_t *e)
{
    if (lv_event_get_target_obj(e) != lv_event_get_current_target_obj(e)) {
        return;
    }
    standby_return();
}

static void standby_refresh(void)
{
    time_t now = time(NULL);
    struct tm tm;
    char buf[48];
    static const char *wd[] = {"日", "一", "二", "三", "四", "五", "六"};
    int w;

    localtime_r(&now, &tm);
    if (s_st_clock != NULL) {
        snprintf(buf, sizeof(buf), "%02d:%02d:%02d",
                 tm.tm_hour, tm.tm_min, tm.tm_sec);
        lv_label_set_text(s_st_clock, buf);
    }
    if (s_st_date != NULL) {
        w = tm.tm_wday;
        if (w < 0 || w > 6) {
            w = 0;
        }
        snprintf(buf, sizeof(buf), "%04d年%02d月%02d日 星期%s",
                 tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                 xzh_i18n_t(wd[w]));
        lv_label_set_text(s_st_date, buf);
    }
}

static void on_standby_tick(lv_timer_t *t)
{
    (void)t;
    standby_refresh();
}

void xzh_pwr_show_standby(void)
{
    lv_obj_t *box;
    const char *top = stack_top();

    if (name_eq(top, NAME_STANDBY) && s_standby != NULL) {
        return;
    }
    dlg_close();
    if (s_st_timer != NULL) {
        lv_timer_delete(s_st_timer);
        s_st_timer = NULL;
    }
    if (s_standby != NULL) {
        lv_obj_t *old = s_standby;

        s_standby = NULL;
        lv_obj_delete(old);
    }
    if (!name_eq(top, NAME_STANDBY)) {
        xzh_pwr_unload(top);
        xzh_pwr_load(NAME_STANDBY);
    }

    s_standby = lv_obj_create(NULL);
    lv_obj_set_size(s_standby, PANEL, PANEL);
    lv_obj_set_style_bg_color(s_standby, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_standby, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(s_standby, 0, 0);
    lv_obj_set_style_border_width(s_standby, 0, 0);
    lv_obj_remove_flag(s_standby, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_standby, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_standby, on_standby_click, LV_EVENT_CLICKED, NULL);

    box = lv_obj_create(s_standby);
    lv_obj_remove_style_all(box);
    lv_obj_set_size(box, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_center(box);
    lv_obj_set_style_bg_opa(box, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_row(box, 28, 0);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(box, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_CLICKABLE);

    s_st_clock = lv_label_create(box);
    lv_obj_set_style_text_font(s_st_clock, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(s_st_clock, lv_color_hex(0xF5F5F7), 0);
    lv_obj_set_style_text_align(s_st_clock, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_remove_flag(s_st_clock, LV_OBJ_FLAG_CLICKABLE);

    s_st_date = lv_label_create(box);
    lv_obj_set_style_text_font(s_st_date, xzh_font_zh(), 0);
    lv_obj_set_style_text_color(s_st_date, lv_color_hex(0xE5E7EB), 0);
    lv_obj_set_style_text_align(s_st_date, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_remove_flag(s_st_date, LV_OBJ_FLAG_CLICKABLE);

    standby_refresh();
    s_st_timer = lv_timer_create(on_standby_tick, 1000, NULL);
    lv_screen_load(s_standby);
}

static void show_shutdown_scr(void)
{
    lv_obj_t *scr;
    lv_obj_t *box;
    lv_obj_t *spin;
    lv_obj_t *lbl;

    dlg_close();
    scr = lv_obj_create(NULL);
    lv_obj_set_size(scr, PANEL, PANEL);
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    box = lv_obj_create(scr);
    lv_obj_remove_style_all(box);
    lv_obj_set_size(box, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_center(box);
    lv_obj_set_style_pad_row(box, 24, 0);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(box, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_CLICKABLE);

    spin = lv_spinner_create(box);
    lv_obj_set_size(spin, 140, 140);
    lv_spinner_set_anim_params(spin, 1000, 200);
    lv_obj_set_style_arc_color(spin, lv_color_hex(0x2A2F3A), LV_PART_MAIN);
    lv_obj_set_style_arc_color(spin, lv_color_hex(0xFFFFFF), LV_PART_INDICATOR);
    lv_obj_set_style_arc_width(spin, 10, LV_PART_MAIN);
    lv_obj_set_style_arc_width(spin, 10, LV_PART_INDICATOR);
    lv_obj_remove_flag(spin, LV_OBJ_FLAG_CLICKABLE);

    lbl = lv_label_create(box);
    lv_label_set_text(lbl, xzh_i18n_t("正在关机..."));
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(lbl, xzh_font_zh(), 0);
    lv_obj_remove_flag(lbl, LV_OBJ_FLAG_CLICKABLE);

    lv_screen_load(scr);
}

static void reboot_task(void *arg)
{
    (void)arg;
    xzh_set_bl_off();
    rtos_delay_milliseconds(1000);
    bk_reboot();
    rtos_delete_thread(NULL);
}

static void shutdown_pulse_task(void *arg)
{
    bk_err_t ret;

    (void)arg;
    gpio_dev_unmap(PWR_PULSE_GPIO);
    ret = bk_gpio_enable_output(PWR_PULSE_GPIO);
    if (ret != BK_OK) {
        LOGE("gpio%d output fail %d, cannot pulse PA6\r\n",
             (int)PWR_PULSE_GPIO, (int)ret);
        rtos_delete_thread(NULL);
        return;
    }
    LOGW("PWR pulse gpio%d (PA6) low/high 100ms until power dies\r\n",
         (int)PWR_PULSE_GPIO);
    while (1) {
        bk_gpio_set_output_low(PWR_PULSE_GPIO);
        rtos_delay_milliseconds(100);
        bk_gpio_set_output_high(PWR_PULSE_GPIO);
        rtos_delay_milliseconds(100);
    }
}

static void on_reboot(lv_event_t *e)
{
    beken_thread_t th = NULL;

    (void)e;
    LOGW("user reboot\r\n");
    dlg_close();
    xzh_set_bl_off();
    if (rtos_create_psram_thread(&th, 5, "pwr_rb", reboot_task,
                                 2048, NULL) != BK_OK) {
        bk_reboot();
    }
}

void xzh_pwr_request_shutdown(const char *reason)
{
    beken_thread_t th = NULL;

    if (s_shutting) {
        return;
    }
    s_shutting = 1;
    LOGW("shutdown (%s): start GPIO38 PA6 pulse\r\n",
         (reason != NULL && reason[0] != '\0') ? reason : "user");
    xzh_set_bl_off();
    show_shutdown_scr();
    if (rtos_create_psram_thread(&th, 5, "pwr_off", shutdown_pulse_task,
                                 2048, NULL) != BK_OK) {
        LOGE("pulse task fail\r\n");
    }
}

static void on_shutdown(lv_event_t *e)
{
    (void)e;
    xzh_pwr_request_shutdown("user");
}

static void on_mask(lv_event_t *e)
{
    if (lv_event_get_target_obj(e) != lv_event_get_current_target_obj(e)) {
        return;
    }
    dlg_close();
}

static lv_obj_t *make_pwr_btn(lv_obj_t *parent, const char *text,
                              lv_event_cb_t cb)
{
    lv_obj_t *btn;
    lv_obj_t *lbl;

    btn = lv_obj_create(parent);
    lv_obj_remove_style_all(btn);
    lv_obj_set_size(btn, 180, 180);
    lv_obj_remove_flag(btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_10, 0);
    lv_obj_set_style_radius(btn, 24, 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_border_color(btn, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_border_opa(btn, LV_OPA_30, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_30, LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_set_flex_flow(btn, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(btn, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);

    lbl = lv_label_create(btn);
    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(lbl, xzh_font_zh(), 0);
    lv_obj_remove_flag(lbl, LV_OBJ_FLAG_CLICKABLE);
    return btn;
}

static void show_power_dialog(void)
{
    lv_obj_t *parent;
    lv_obj_t *mask;
    lv_obj_t *card;
    lv_obj_t *title;
    lv_obj_t *row;
    lv_obj_t *hint;

    if (s_dlg_mask != NULL || s_shutting) {
        return;
    }
    parent = lv_screen_active();
    if (parent == NULL) {
        return;
    }

    mask = lv_obj_create(parent);
    lv_obj_remove_style_all(mask);
    lv_obj_add_flag(mask, LV_OBJ_FLAG_FLOATING);
    lv_obj_set_size(mask, PANEL, PANEL);
    lv_obj_set_pos(mask, 0, 0);
    lv_obj_set_style_bg_color(mask, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(mask, LV_OPA_70, 0);
    lv_obj_remove_flag(mask, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(mask, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(mask, on_mask, LV_EVENT_CLICKED, NULL);
    s_dlg_mask = mask;

    card = lv_obj_create(mask);
    lv_obj_remove_style_all(card);
    lv_obj_set_size(card, 480, 360);
    lv_obj_align(card, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(card, lv_color_hex(0x1B2030), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 24, 0);
    lv_obj_set_style_pad_all(card, 24, 0);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);

    title = lv_label_create(card);
    lv_label_set_text(title, xzh_i18n_t("电源选项"));
    lv_obj_set_style_text_color(title, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(title, xzh_font_zh(), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_remove_flag(title, LV_OBJ_FLAG_CLICKABLE);

    row = lv_obj_create(card);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_align(row, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 32, 0);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    make_pwr_btn(row, xzh_i18n_t("重启"), on_reboot);
    make_pwr_btn(row, xzh_i18n_t("关机"), on_shutdown);

    hint = lv_label_create(card);
    lv_label_set_text(hint, xzh_i18n_t("长按关机键 5 秒可强制关机"));
    lv_obj_set_style_text_color(hint, lv_color_hex(0x9CA3AF), 0);
    lv_obj_set_style_text_font(hint, xzh_font_zh(), 0);
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_remove_flag(hint, LV_OBJ_FLAG_CLICKABLE);
}

static void toggle_chat(void)
{
    int st = xzh_xiaozhi_get_state();

    if (st == XZH_XZ_IDLE) {
        xzh_xiaozhi_wake();
    } else if (st == XZH_XZ_SPEAKING) {
        xzh_xiaozhi_abort();
    } else if (st == XZH_XZ_LISTENING) {
        xzh_xiaozhi_stop();
    }
}

static void on_short_ui(void)
{
    const char *screen = stack_top();

    LOGI("short-press on screen=%s (depth=%d)\r\n", screen, s_depth);

    if (name_eq(screen, NAME_HOME)) {
        xzh_pwr_show_standby();
        return;
    }
    if (name_eq(screen, NAME_STANDBY)) {
        standby_return();
        return;
    }
    if (name_eq(screen, NAME_CHAT) || name_eq(screen, NAME_DIGITAL)) {
        toggle_chat();
        return;
    }
    LOGI("dispatch: no-op\r\n");
}

static void on_long_ui(void)
{
    LOGI("long-press %ums on screen=%s -> power dialog\r\n",
         (unsigned)PWR_LONG_MS, stack_top());
    show_power_dialog();
}

static void pwr_ui_tick(lv_timer_t *t)
{
    (void)t;
    if (s_short_pend) {
        s_short_pend = 0;
        on_short_ui();
    }
    if (s_long_pend) {
        s_long_pend = 0;
        on_long_ui();
    }
}

static int pressed_now(void)
{
    return bk_gpio_get_input(PWR_GPIO) ? 0 : 1;
}

static void pwr_task(void *arg)
{
    int was = 0;
    int long_fired = 0;
    uint32_t t0 = 0;

    (void)arg;
    xzh_pwr_rearm();
    rtos_delay_milliseconds(20);
    was = pressed_now();
    if (was) {
        t0 = rtos_get_time();
    }

    while (1) {
        int down = pressed_now();
        uint32_t now = rtos_get_time();
        uint32_t hold;

        if (down && !was) {
            t0 = now;
            long_fired = 0;
        } else if (down && was) {
            hold = now - t0;
            if (!long_fired && hold >= PWR_LONG_MS) {
                long_fired = 1;
                s_long_pend = 1;
            }
        } else if (!down && was) {
            hold = now - t0;
            if (!long_fired && hold <= PWR_CLICK_MAX_MS) {
                s_short_pend = 1;
            }
        }
        was = down;
        rtos_delay_milliseconds(PWR_POLL_MS);
    }
}

void xzh_pwr_start(void)
{
    if (s_th != NULL) {
        return;
    }
    xzh_pwr_rearm();
    lv_vendor_disp_lock();
    if (s_ui_tmr == NULL) {
        s_ui_tmr = lv_timer_create(pwr_ui_tick, PWR_POLL_MS, NULL);
    }
    lv_vendor_disp_unlock();
    if (rtos_create_psram_thread(&s_th, 4, "xzh_pwr", pwr_task,
                                 3072, NULL) != BK_OK) {
        s_th = NULL;
        LOGE("start fail\r\n");
        return;
    }
    LOGI("armed: short ≤%u ms, long %u ms gpio%d\r\n",
         (unsigned)PWR_CLICK_MAX_MS, (unsigned)PWR_LONG_MS, (int)PWR_GPIO);
}
