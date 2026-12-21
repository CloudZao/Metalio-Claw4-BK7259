/*
 * Page-1 电话, matched to ESP32 CallScreen:
 *   720x720 dark dialer, 3x4 keypad, green/red action, ATD<n>; / ATH.
 * Internal SIM (slot 1) cannot CS-dial. No right-swipe (digit swipe false
 * positives). GPIO47 is never driven low. Does not xzh_audio_close.
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>

#include "lvgl.h"
#include "xzh_call.h"
#include "xzh_home.h"
#include "xzh_font.h"
#include "xzh_i18n.h"
#include "xzh_net.h"

#include "os/os.h"
#include <components/log.h>
#include "bk_modem_main.h"
#include "bk_modem_at_cmd.h"
#include "bt_gpio_ext.h"

#define TAG "CallScreen"
#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)

#define PANEL            720
#define PAD              16
#define BACK_SZ          72
#define HEADER_H         88
#define NUMBER_AREA_H    100
#define KEYPAD_Y         (HEADER_H + NUMBER_AREA_H)
#define KEYPAD_H         (PANEL - KEYPAD_Y)
#define KEYPAD_BOTTOM    16

#define NUMBER_LBL_TOP   (HEADER_H + 6)
#define NUMBER_LBL_H     56
#define STATUS_LBL_TOP   (NUMBER_LBL_TOP + NUMBER_LBL_H + 4)
#define STATUS_LBL_H     28
#define BS_SZ            80
#define BS_EXT           16
#define BS_Y             (NUMBER_LBL_TOP + (NUMBER_LBL_H - BS_SZ) / 2)

#define DIGIT_ROWS       4
#define KEYPAD_COLS      3
#define COL_GAP          48
#define ROW_GAP          16
#define KEY_D            96
#define ACTION_D         128
#define ACTION_EDGE      28
#define MAX_DIGITS       24

#define COL_BG           0x000000
#define COL_TEXT         0xFFFFFF
#define COL_SUB          0x9A9A9A
#define COL_KEY_BG       0x303030
#define COL_KEY_PRESS    0x595959
#define COL_KEY_SUB      0xB0B0B0
#define COL_CALL         0x34C759
#define COL_CALL_PRESS   0x66D684
#define COL_HANG         0xFF3B30
#define COL_HANG_PRESS   0xFF6F66

#define ST_IDLE          0
#define ST_CALLING       1

#define JOB_DIAL         0
#define JOB_HANGUP       1

#define OUT_DIAL_OK      0
#define OUT_SIM          1
#define OUT_DIAL_FAIL    2
#define OUT_HANG         3
#define OUT_NO4G         4

typedef struct {
    const char *digit;
    const char *sub;
    int row;
    int col;
} key_def_t;

static const key_def_t s_keys[] = {
    {"1", "",     0, 0}, {"2", "ABC",  0, 1}, {"3", "DEF",  0, 2},
    {"4", "GHI",  1, 0}, {"5", "JKL",  1, 1}, {"6", "MNO",  1, 2},
    {"7", "PQRS", 2, 0}, {"8", "TUV",  2, 1}, {"9", "WXYZ", 2, 2},
    {"0", "+",    3, 1},
};

static lv_obj_t *s_scr;
static lv_obj_t *s_number_lbl;
static lv_obj_t *s_status_lbl;
static lv_obj_t *s_backspace_btn;
static lv_obj_t *s_action_btn;
static lv_obj_t *s_action_icon;

static char s_number[MAX_DIGITS + 1];
static int s_call_state;
static int s_screen_active;
static uint32_t s_call_epoch;
static int s_ppp_paused;
static volatile int s_job_busy;
static volatile int s_hang_pend;
static char s_job_num[MAX_DIGITS + 1];
static int s_job_kind;
static uint32_t s_job_epoch;

typedef struct {
    int kind;
    int outcome;
    uint32_t epoch;
} at_res_t;

static at_res_t s_res;

/* +CREG: n,stat  /  +CAVIMS: 1  — last integer after the tag is the value. */
static int parse_at_stat(const char *rsp, const char *tag)
{
    const char *p;
    int a = -1;
    int b = -1;

    if (rsp == NULL || tag == NULL) {
        return -1;
    }
    p = strstr(rsp, tag);
    if (p == NULL) {
        return -1;
    }
    p += strlen(tag);
    while (*p == ' ' || *p == ':') {
        p++;
    }
    if (sscanf(p, "%d,%d", &a, &b) == 2) {
        return b;
    }
    if (sscanf(p, "%d", &a) == 1) {
        return a;
    }
    return -1;
}

static void voice_prepare(char *rsp, size_t rsp_sz)
{
    int creg;
    int cereg;
    int cevdp;
    int cireg;

    (void)bk_modem_at_exchange("AT+CREG?\r\n", rsp, (uint32_t)rsp_sz, 3000);
    creg = parse_at_stat(rsp, "+CREG:");
    LOGI("CREG? stat=%d %s\r\n", creg, rsp);

    (void)bk_modem_at_exchange("AT+CEREG?\r\n", rsp, (uint32_t)rsp_sz, 3000);
    cereg = parse_at_stat(rsp, "+CEREG:");
    LOGI("CEREG? stat=%d %s\r\n", cereg, rsp);

    (void)bk_modem_at_exchange("AT+CEVDP?\r\n", rsp, (uint32_t)rsp_sz, 3000);
    cevdp = parse_at_stat(rsp, "+CEVDP:");
    LOGI("CEVDP? %d %s\r\n", cevdp, rsp);

    /* CEVDP=1 is CS-only. Unicom LTE voice is VoLTE, and that setting
     * stuck in the modem. Put it back to IMS preferred (4). */
    if (cevdp == 1) {
        (void)bk_modem_at_exchange("AT+CEVDP=4\r\n", rsp, (uint32_t)rsp_sz, 3000);
        LOGI("CEVDP=4 %s\r\n", rsp);
        rtos_delay_milliseconds(500);
    }

    (void)bk_modem_at_exchange("AT+CIREG?\r\n", rsp, (uint32_t)rsp_sz, 3000);
    cireg = parse_at_stat(rsp, "+CIREG:");
    LOGI("CIREG? stat=%d %s\r\n", cireg, rsp);
}

static int atd_ok(const char *rsp)
{
    if (rsp == NULL) {
        return 0;
    }
    if (strstr(rsp, "NO CARRIER") != NULL || strstr(rsp, "BUSY") != NULL ||
        strstr(rsp, "NO ANSWER") != NULL || strstr(rsp, "ERROR") != NULL) {
        return 0;
    }
    return (strstr(rsp, "OK") != NULL || strstr(rsp, "CONNECT") != NULL);
}

static void format_number(const char *in, char *out, size_t out_sz)
{
    size_t len;
    size_t i;
    size_t n;

    if (out_sz == 0) {
        return;
    }
    len = strlen(in);
    if (len == 0) {
        out[0] = '\0';
        return;
    }
    if (len == 11) {
        snprintf(out, out_sz, "%.3s %.4s %.4s", in, in + 3, in + 7);
        return;
    }
    n = 0;
    for (i = 0; i < len && n + 1 < out_sz; i++) {
        if (i > 0 && (i % 4) == 0 && n + 1 < out_sz) {
            out[n++] = ' ';
        }
        out[n++] = in[i];
    }
    out[n] = '\0';
}

static void refresh_number(void)
{
    char formatted[40];

    if (s_number_lbl == NULL) {
        return;
    }
    format_number(s_number, formatted, sizeof(formatted));
    lv_label_set_text(s_number_lbl, formatted);
    if (s_backspace_btn == NULL) {
        return;
    }
    if (s_number[0] != '\0' && s_call_state == ST_IDLE) {
        lv_obj_remove_flag(s_backspace_btn, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_backspace_btn, LV_OBJ_FLAG_HIDDEN);
    }
}

static void refresh_action(void)
{
    if (s_action_btn == NULL) {
        return;
    }
    if (s_call_state == ST_CALLING) {
        lv_obj_set_style_bg_color(s_action_btn, lv_color_hex(COL_HANG), 0);
        lv_obj_set_style_bg_color(s_action_btn, lv_color_hex(COL_HANG_PRESS),
                                  LV_PART_MAIN | LV_STATE_PRESSED);
        if (s_action_icon != NULL) {
            lv_label_set_text(s_action_icon, LV_SYMBOL_CLOSE);
        }
    } else {
        lv_obj_set_style_bg_color(s_action_btn, lv_color_hex(COL_CALL), 0);
        lv_obj_set_style_bg_color(s_action_btn, lv_color_hex(COL_CALL_PRESS),
                                  LV_PART_MAIN | LV_STATE_PRESSED);
        if (s_action_icon != NULL) {
            lv_label_set_text(s_action_icon, LV_SYMBOL_CALL);
        }
    }
}

static void set_status(const char *txt)
{
    if (s_status_lbl != NULL) {
        lv_label_set_text(s_status_lbl, txt != NULL ? txt : "");
    }
}

static void refresh_status(void)
{
    if (s_call_state == ST_CALLING && s_number[0] != '\0') {
        set_status(xzh_i18n_t("拨号中..."));
    } else {
        set_status("");
    }
}

static int ppp_pause(void)
{
    if (bk_modem_env.comm_proto == PPP_MODE &&
        bk_modem_env.bk_modem_ppp_mode == PPP_DATA_MODE) {
        char tmp[160];

        bk_modem_env.bk_modem_ppp_mode = PPP_CMD_MODE;
        rtos_delay_milliseconds(1100);
        (void)bk_modem_at_exchange("+++", tmp, sizeof(tmp), 4000);
        LOGI("ppp escape: %s\r\n", tmp);
        return 1;
    }
    return 0;
}

static void ppp_resume(void)
{
    char tmp[160];

    (void)bk_modem_at_exchange("ATO\r\n", tmp, sizeof(tmp), 8000);
    LOGI("ATO: %s\r\n", tmp);
    if (strstr(tmp, "CONNECT") == NULL) {
        (void)bk_modem_at_exchange("ATD*99#\r\n", tmp, sizeof(tmp), 8000);
        LOGI("redial: %s\r\n", tmp);
    }
    bk_modem_env.bk_modem_ppp_mode = PPP_DATA_MODE;
}

static void ppp_release(void)
{
    if (s_ppp_paused) {
        ppp_resume();
        s_ppp_paused = 0;
    }
    bk_modem_at_factory_hold(0);
}

static void pa_route_4g(int on)
{
    bt_gpio_ext_init();
    (void)bt_gpio_ext_write_pin(BT_GPIO_EXT_PIN_AUDIO_MUX_SEL,
                                on ? 0 : BT_GPIO_EXT_AUDIO_MUX_BT_LEVEL);
    (void)bt_gpio_ext_write_pin(BT_GPIO_EXT_PIN_PA_EN, BT_GPIO_EXT_PA_ON_LEVEL);
    LOGI("%s: AUDIO_MUX=%d (4G=0)\r\n", on ? "load" : "unload", on ? 0 : 1);
}

static void on_at_result(void *user)
{
    at_res_t *res = (at_res_t *)user;

    if (!s_screen_active || res == NULL) {
        return;
    }
    if (res->epoch != s_call_epoch) {
        return;
    }
    if (res->kind == JOB_DIAL) {
        switch (res->outcome) {
        case OUT_DIAL_OK:
            set_status(xzh_i18n_t("通话中"));
            break;
        case OUT_SIM:
            s_call_state = ST_IDLE;
            s_call_epoch++;
            refresh_action();
            refresh_number();
            set_status(xzh_i18n_t("请检查移动网络"));
            break;
        case OUT_NO4G:
            s_call_state = ST_IDLE;
            s_call_epoch++;
            refresh_action();
            refresh_number();
            set_status(xzh_i18n_t("无 4G 模块"));
            break;
        case OUT_DIAL_FAIL:
        default:
            s_call_state = ST_IDLE;
            s_call_epoch++;
            refresh_action();
            refresh_number();
            set_status(xzh_i18n_t("拨号失败"));
            break;
        }
    } else if (s_call_state == ST_IDLE) {
        set_status("");
    }
}

static void at_job_task(beken_thread_arg_t arg)
{
    int kind = s_job_kind;
    uint32_t epoch = s_job_epoch;
    char num[MAX_DIGITS + 1];
    char rsp[256];
    char cmd[40];
    int outcome;
    int ok;

    (void)arg;
    snprintf(num, sizeof(num), "%s", s_job_num);
    outcome = (kind == JOB_HANGUP) ? OUT_HANG : OUT_DIAL_FAIL;

    bk_modem_at_factory_hold(1);
    if (!s_ppp_paused) {
        s_ppp_paused = ppp_pause();
    }

    if (kind == JOB_HANGUP) {
        (void)bk_modem_at_exchange("ATH\r\n", rsp, sizeof(rsp), 5000);
        LOGI("ATH -> %s\r\n", rsp);
        ppp_release();
        outcome = OUT_HANG;
    } else if (!xzh_net_is_cell()) {
        outcome = OUT_NO4G;
        ppp_release();
    } else {
        ok = (bk_modem_at_exchange("AT+CPIN?\r\n", rsp, sizeof(rsp), 3000) == BK_OK);
        LOGI("CPIN? -> %s\r\n", rsp);
        if (!ok || strstr(rsp, "READY") == NULL || strstr(rsp, "OK") == NULL) {
            outcome = OUT_SIM;
            ppp_release();
        } else {
            /* Voice is ATD<n>;  — without ';' the module treats it as CSD
             * and LTE returns NO CARRIER. Probe CS/IMS then dial. */
            voice_prepare(rsp, sizeof(rsp));
            snprintf(cmd, sizeof(cmd), "ATD%s;\r\n", num);
            (void)bk_modem_at_exchange(cmd, rsp, sizeof(rsp), 10000);
            LOGI("%s -> %s\r\n", cmd, rsp);
            if (atd_ok(rsp)) {
                outcome = OUT_DIAL_OK;
            } else {
                outcome = OUT_DIAL_FAIL;
                ppp_release();
            }
        }
        if (s_hang_pend) {
            s_hang_pend = 0;
            (void)bk_modem_at_exchange("ATH\r\n", rsp, sizeof(rsp), 5000);
            LOGI("ATH (pend) -> %s\r\n", rsp);
            ppp_release();
            outcome = OUT_HANG;
        }
    }

    s_res.kind = kind;
    s_res.outcome = outcome;
    s_res.epoch = epoch;
    s_job_busy = 0;
    (void)lv_async_call(on_at_result, &s_res);
    rtos_delete_thread(NULL);
}

static void dispatch_job(int kind, const char *number)
{
    beken_thread_t th = NULL;

    if (s_job_busy) {
        if (kind == JOB_HANGUP) {
            s_hang_pend = 1;
        } else if (kind == JOB_DIAL) {
            set_status(xzh_i18n_t("系统忙"));
        }
        return;
    }
    s_job_busy = 1;
    s_job_kind = kind;
    s_job_epoch = s_call_epoch;
    s_job_num[0] = '\0';
    if (number != NULL) {
        snprintf(s_job_num, sizeof(s_job_num), "%s", number);
    }
    if (rtos_create_psram_thread(&th, 5, "call_at", at_job_task, 8192,
                                 NULL) != BK_OK) {
        s_job_busy = 0;
        if (kind == JOB_DIAL) {
            set_status(xzh_i18n_t("系统忙"));
        }
    }
}

static void append_digit(const char *d)
{
    size_t len;

    if (s_call_state == ST_CALLING || d == NULL || d[0] == '\0') {
        return;
    }
    len = strlen(s_number);
    if (len >= MAX_DIGITS) {
        return;
    }
    s_number[len] = d[0];
    s_number[len + 1] = '\0';
    refresh_number();
}

static void backspace(void)
{
    size_t len;

    if (s_call_state == ST_CALLING) {
        return;
    }
    len = strlen(s_number);
    if (len == 0) {
        return;
    }
    s_number[len - 1] = '\0';
    refresh_number();
}

static void start_call(void)
{
    if (s_number[0] == '\0') {
        return;
    }
    if (xzh_net_sim_slot() == 1) {
        set_status(xzh_i18n_t("内置卡无法拨打电话，请切换到外置卡"));
        return;
    }
    s_call_state = ST_CALLING;
    s_call_epoch++;
    refresh_action();
    refresh_number();
    set_status(xzh_i18n_t("正在检查网络..."));
    dispatch_job(JOB_DIAL, s_number);
}

static void hangup_call(void)
{
    int was = (s_call_state == ST_CALLING);

    s_call_state = ST_IDLE;
    s_call_epoch++;
    refresh_action();
    refresh_status();
    refresh_number();
    if (was) {
        dispatch_job(JOB_HANGUP, NULL);
    }
}

static void on_key(lv_event_t *e)
{
    const key_def_t *k = (const key_def_t *)lv_event_get_user_data(e);

    if (k != NULL) {
        append_digit(k->digit);
    }
}

static void on_backspace(lv_event_t *e)
{
    (void)e;
    backspace();
}

static void on_backspace_long(lv_event_t *e)
{
    (void)e;
    if (s_call_state == ST_CALLING) {
        return;
    }
    s_number[0] = '\0';
    refresh_number();
}

static void on_action(lv_event_t *e)
{
    (void)e;
    if (s_call_state == ST_IDLE) {
        start_call();
    } else {
        hangup_call();
    }
}

static void leave(void)
{
    xzh_call_close();
    xzh_home_show();
}

static void on_back(lv_event_t *e)
{
    (void)e;
    leave();
}

static void on_unloaded(lv_event_t *e)
{
    (void)e;
    s_screen_active = 0;
    s_number_lbl = NULL;
    s_status_lbl = NULL;
    s_backspace_btn = NULL;
    s_action_btn = NULL;
    s_action_icon = NULL;
}

static void build_header(lv_obj_t *parent)
{
    lv_obj_t *back;
    lv_obj_t *sym;
    lv_obj_t *title;

    back = lv_button_create(parent);
    lv_obj_remove_style_all(back);
    lv_obj_set_size(back, BACK_SZ, BACK_SZ);
    lv_obj_set_style_bg_opa(back, LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_color(back, lv_color_hex(0xFFFFFF),
                              LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(back, LV_OPA_20, LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_set_style_radius(back, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_shadow_width(back, 0, 0);
    lv_obj_align(back, LV_ALIGN_TOP_LEFT, PAD, (HEADER_H - BACK_SZ) / 2);
    lv_obj_add_event_cb(back, on_back, LV_EVENT_CLICKED, NULL);

    sym = lv_label_create(back);
    lv_label_set_text(sym, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(sym, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(sym, lv_color_hex(COL_TEXT), 0);
    lv_obj_center(sym);

    title = lv_label_create(parent);
    lv_label_set_text(title, xzh_i18n_t("电话"));
    lv_obj_set_style_text_color(title, lv_color_hex(COL_TEXT), 0);
    lv_obj_set_style_text_font(title, xzh_font_zh(), 0);
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, PAD + BACK_SZ + 16,
                 (HEADER_H - 20) / 2);
    lv_obj_remove_flag(title, LV_OBJ_FLAG_CLICKABLE);
}

static void build_number(lv_obj_t *parent)
{
    lv_obj_t *bs_lbl;

    s_number_lbl = lv_label_create(parent);
    lv_label_set_text(s_number_lbl, "");
    lv_obj_set_style_text_color(s_number_lbl, lv_color_hex(COL_TEXT), 0);
    lv_obj_set_style_text_font(s_number_lbl, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_align(s_number_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(s_number_lbl, LV_LABEL_LONG_SCROLL);
    lv_obj_set_size(s_number_lbl, PANEL - 2 * PAD - BS_SZ - 24, NUMBER_LBL_H);
    lv_obj_align(s_number_lbl, LV_ALIGN_TOP_MID, 0, NUMBER_LBL_TOP);
    lv_obj_remove_flag(s_number_lbl, LV_OBJ_FLAG_CLICKABLE);

    s_status_lbl = lv_label_create(parent);
    lv_label_set_text(s_status_lbl, "");
    lv_obj_set_style_text_color(s_status_lbl, lv_color_hex(COL_SUB), 0);
    lv_obj_set_style_text_font(s_status_lbl, xzh_font_zh(), 0);
    lv_obj_set_style_text_align(s_status_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_size(s_status_lbl, PANEL - 2 * PAD, STATUS_LBL_H);
    lv_obj_align(s_status_lbl, LV_ALIGN_TOP_MID, 0, STATUS_LBL_TOP);
    lv_obj_remove_flag(s_status_lbl, LV_OBJ_FLAG_CLICKABLE);

    s_backspace_btn = lv_button_create(parent);
    lv_obj_set_size(s_backspace_btn, BS_SZ, BS_SZ);
    lv_obj_align(s_backspace_btn, LV_ALIGN_TOP_RIGHT, -PAD - 4, BS_Y);
    lv_obj_set_ext_click_area(s_backspace_btn, BS_EXT);
    lv_obj_set_style_bg_opa(s_backspace_btn, LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_opa(s_backspace_btn, LV_OPA_30,
                            LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_set_style_bg_color(s_backspace_btn, lv_color_hex(0xFFFFFF),
                              LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_set_style_radius(s_backspace_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(s_backspace_btn, 0, 0);
    lv_obj_set_style_shadow_width(s_backspace_btn, 0, 0);
    lv_obj_set_style_pad_all(s_backspace_btn, 0, 0);
    lv_obj_add_event_cb(s_backspace_btn, on_backspace, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(s_backspace_btn, on_backspace_long,
                        LV_EVENT_LONG_PRESSED, NULL);

    bs_lbl = lv_label_create(s_backspace_btn);
    lv_label_set_text(bs_lbl, LV_SYMBOL_BACKSPACE);
    lv_obj_set_style_text_font(bs_lbl, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(bs_lbl, lv_color_hex(COL_TEXT), 0);
    lv_obj_center(bs_lbl);
    lv_obj_add_flag(s_backspace_btn, LV_OBJ_FLAG_HIDDEN);
}

static void style_key(lv_obj_t *btn)
{
    lv_obj_set_style_bg_color(btn, lv_color_hex(COL_KEY_BG), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(COL_KEY_PRESS),
                              LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
}

static void build_keypad(lv_obj_t *parent)
{
    int i;
    int row_w = KEYPAD_COLS * KEY_D + (KEYPAD_COLS - 1) * COL_GAP;
    int digit_h = DIGIT_ROWS * KEY_D + (DIGIT_ROWS - 1) * ROW_GAP;
    int x0 = (PANEL - row_w) / 2;
    int avail = KEYPAD_H - KEYPAD_BOTTOM;
    int y0 = KEYPAD_Y + (avail - digit_h) / 2;
    int step_x = KEY_D + COL_GAP;
    int step_y = KEY_D + ROW_GAP;

    for (i = 0; i < (int)(sizeof(s_keys) / sizeof(s_keys[0])); i++) {
        const key_def_t *k = &s_keys[i];
        lv_obj_t *btn = lv_button_create(parent);
        lv_obj_t *digit;
        lv_obj_t *sub;

        lv_obj_set_size(btn, KEY_D, KEY_D);
        lv_obj_set_pos(btn, x0 + k->col * step_x, y0 + k->row * step_y);
        style_key(btn);
        lv_obj_add_event_cb(btn, on_key, LV_EVENT_CLICKED, (void *)k);
        lv_obj_set_flex_flow(btn, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(btn, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                              LV_FLEX_ALIGN_CENTER);

        digit = lv_label_create(btn);
        lv_label_set_text(digit, k->digit);
        lv_obj_set_style_text_color(digit, lv_color_hex(COL_TEXT), 0);
        lv_obj_set_style_text_font(digit, &lv_font_montserrat_24, 0);
        lv_obj_remove_flag(digit, LV_OBJ_FLAG_CLICKABLE);

        if (k->sub[0] != '\0') {
            sub = lv_label_create(btn);
            lv_label_set_text(sub, k->sub);
            lv_obj_set_style_text_color(sub, lv_color_hex(COL_KEY_SUB), 0);
            lv_obj_set_style_text_font(sub, &lv_font_montserrat_16, 0);
            lv_obj_set_style_pad_top(sub, 2, 0);
            lv_obj_remove_flag(sub, LV_OBJ_FLAG_CLICKABLE);
        }
    }

    s_action_btn = lv_button_create(parent);
    lv_obj_set_size(s_action_btn, ACTION_D, ACTION_D);
    lv_obj_align(s_action_btn, LV_ALIGN_BOTTOM_RIGHT, -ACTION_EDGE, -ACTION_EDGE);
    lv_obj_set_style_radius(s_action_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(s_action_btn, 0, 0);
    lv_obj_set_style_shadow_width(s_action_btn, 0, 0);
    lv_obj_set_style_pad_all(s_action_btn, 0, 0);
    lv_obj_add_event_cb(s_action_btn, on_action, LV_EVENT_CLICKED, NULL);

    s_action_icon = lv_label_create(s_action_btn);
    lv_label_set_text(s_action_icon, LV_SYMBOL_CALL);
    lv_obj_set_style_text_font(s_action_icon, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(s_action_icon, lv_color_hex(COL_TEXT), 0);
    lv_obj_center(s_action_icon);
}

void xzh_call_close(void)
{
    int had = (s_scr != NULL);

    s_screen_active = 0;
    if (s_call_state == ST_CALLING) {
        if (s_job_busy) {
            s_hang_pend = 1;
        } else {
            dispatch_job(JOB_HANGUP, NULL);
        }
    }
    s_call_state = ST_IDLE;
    s_call_epoch++;
    if (!had) {
        return;
    }
    pa_route_4g(0);
    {
        lv_obj_t *scr = s_scr;

        s_scr = NULL;
        s_number_lbl = NULL;
        s_status_lbl = NULL;
        s_backspace_btn = NULL;
        s_action_btn = NULL;
        s_action_icon = NULL;
        lv_obj_delete(scr);
    }
}

void xzh_call_open(void)
{
    xzh_call_close();

    s_number[0] = '\0';
    s_call_state = ST_IDLE;
    s_call_epoch++;
    s_screen_active = 1;

    s_scr = lv_obj_create(NULL);
    lv_obj_remove_flag(s_scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_scr, lv_color_hex(COL_BG), 0);
    lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(s_scr, 0, 0);
    lv_obj_set_style_border_width(s_scr, 0, 0);

    build_header(s_scr);
    build_number(s_scr);
    build_keypad(s_scr);
    refresh_number();
    refresh_action();
    refresh_status();
    lv_obj_add_event_cb(s_scr, on_unloaded, LV_EVENT_SCREEN_UNLOADED, NULL);

    pa_route_4g(1);
    lv_screen_load(s_scr);
}
