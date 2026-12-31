/*
 * Page-1 网络配置, matched to the ESP32 NetworkScreen:
 *   WiFi: 附近 WiFi / 已保存 WiFi / 网络切换
 *   4G:   SIM 卡切换 / 网络切换
 * Saved SSIDs, WiFi/4G mode and SIM slot persist in EasyFlash.
 * 4G uses PPP. GPIO47 is never driven low.
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>

#include "lvgl.h"
#include "xzh_net.h"
#include "xzh_home.h"
#include "xzh_font.h"

#include "os/os.h"
#include "os/mem.h"
#include <components/log.h>
#include <components/system.h>
#include <components/event.h>
#include <modules/wifi.h>
#include <components/modem_driver.h>
#include "bk_modem_main.h"
#include "bk_modem_at_cmd.h"
#include <driver/gpio.h>
#include "gpio_driver.h"
#if CONFIG_EASY_FLASH
#include "bk_ef.h"
#endif

extern bk_err_t bk_wifi_init(void);
#define TAG "xzh_net"
#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)

#define PANEL_W 720
#define PANEL_H 720
#define HEADER_H 90
#define TAB_BAR_H 56

#define COL_BG 0x0E1116
#define COL_CARD 0x1B2030
#define COL_BTN 0x2A2F3A
#define COL_ACTIVE 0x3B82F6
#define COL_DANGER 0xDC2626
#define COL_ACCENT 0x10B981
#define COL_TEXT 0xFFFFFF
#define COL_SUB 0x9AA3B2
#define COL_LIST 0x12151C
#define COL_ITEM 0x202736
#define COL_ITEM_SEL 0x2F3A52
#define COL_SCAN 0xF59E0B
#define COL_ERR 0xFF3B30

#define AP_N 16
#define SAVED_N 8
#define NET_WIFI 0
#define NET_CELL 1

#define XZH_WIFI_KEY "xzh_wifi"
#define XZH_NET_KEY  "xzh_net"
#define XZH_SIM_KEY  "xzh_sim"
#define XZH_WIFI_MAGIC 0x58574831u /* 'XWH1' */
#define XZH_NET_MAGIC  0x584E5431u /* 'XNT1' */
#define XZH_SIM_MAGIC  0x5853494Du /* 'XSIM' */
#define SIM_EXT 0
#define SIM_INT 1

typedef struct {
    char ssid[WIFI_SSID_STR_LEN];
    int rssi;
    wifi_security_t sec;
} net_ap_t;

typedef struct {
    char ssid[WIFI_SSID_STR_LEN];
    char pwd[WIFI_PASSWORD_LEN];
} net_saved_t;

typedef struct {
    uint32_t magic;
    uint8_t n;
    uint8_t def;
    uint8_t reserved[2];
    net_saved_t items[SAVED_N];
} xzh_wifi_nv_t;

typedef struct {
    uint32_t magic;
    uint8_t type;
    uint8_t reserved[3];
} xzh_net_nv_t;

typedef struct {
    uint32_t magic;
    uint8_t slot;
    uint8_t reserved[3];
} xzh_sim_nv_t;

static lv_obj_t *s_scr;
static lv_timer_t *s_timer;
static lv_obj_t *s_nearby_list;
static lv_obj_t *s_saved_list;
static lv_obj_t *s_status;
static lv_obj_t *s_scan_btn;
static lv_obj_t *s_scan_lbl;
static lv_obj_t *s_clear_btn;
static lv_obj_t *s_wifi_btn;
static lv_obj_t *s_cell_btn;
static lv_obj_t *s_cur_lbl;
static lv_obj_t *s_ext_btn;
static lv_obj_t *s_int_btn;
static lv_obj_t *s_sim_cur;
static lv_obj_t *s_sim_mask;
static lv_obj_t *s_pwd_mask;
static lv_obj_t *s_pwd_ta;

static char s_msg[80];
static volatile int s_msg_seq;
static int s_msg_seen;
static uint32_t s_msg_color = COL_SUB;

static bool s_wifi_ready;
static volatile int s_scan_busy;
static volatile int s_scan_seq;
static int s_scan_seen;
static beken_semaphore_t s_scan_done_sem;
static net_ap_t s_aps[AP_N];
static int s_ap_n;

static net_saved_t s_saved[SAVED_N];
static int s_saved_n;
static int s_saved_def;
static volatile int s_saved_dirty;

static char s_sel[WIFI_SSID_STR_LEN];
static char s_pwd[WIFI_PASSWORD_LEN];
static volatile int s_conn_busy;
static volatile int s_conn_ok;
static volatile int s_conn_seq;
static int s_conn_seen;

static int s_net_type = NET_WIFI;
static volatile int s_switch_busy;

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

static void post_status(const char *text, uint32_t color)
{
    snprintf(s_msg, sizeof(s_msg), "%s", text != NULL ? text : "");
    s_msg_color = color;
    s_msg_seq++;
}

static void wifi_ensure(void)
{
    if (s_wifi_ready) {
        return;
    }
    if (bk_wifi_init() == BK_OK) {
        s_wifi_ready = true;
        LOGI("wifi init\r\n");
    } else {
        LOGE("wifi init failed\r\n");
    }
}

static int s_sim_slot = SIM_INT;
static int s_sim_loaded;
static volatile int s_at_busy;
static volatile int s_sim_seq;
static int s_sim_seen;
static int s_sim_target;

static int net_is_cell(void)
{
    return s_net_type == NET_CELL;
}

int xzh_net_is_cell(void)
{
    return net_is_cell();
}

static void saved_load(void)
{
    xzh_wifi_nv_t nv;
    int n;

    s_saved_n = 0;
    s_saved_def = 0;
    memset(s_saved, 0, sizeof(s_saved));
#if CONFIG_EASY_FLASH
    memset(&nv, 0, sizeof(nv));
    n = bk_get_env_enhance(XZH_WIFI_KEY, &nv, sizeof(nv));
    if (n < (int)sizeof(nv.magic) || nv.magic != XZH_WIFI_MAGIC) {
        return;
    }
    if (nv.n > SAVED_N) {
        nv.n = SAVED_N;
    }
    s_saved_n = nv.n;
    memcpy(s_saved, nv.items, sizeof(s_saved));
    for (n = 0; n < s_saved_n; n++) {
        s_saved[n].ssid[WIFI_SSID_STR_LEN - 1] = '\0';
        s_saved[n].pwd[WIFI_PASSWORD_LEN - 1] = '\0';
    }
    s_saved_def = nv.def;
    if (s_saved_def < 0 || s_saved_def >= s_saved_n) {
        s_saved_def = 0;
    }
#else
    (void)nv;
    (void)n;
#endif
}

static void saved_store(void)
{
#if CONFIG_EASY_FLASH
    xzh_wifi_nv_t nv;

    memset(&nv, 0, sizeof(nv));
    nv.magic = XZH_WIFI_MAGIC;
    nv.n = (uint8_t)s_saved_n;
    nv.def = (uint8_t)s_saved_def;
    memcpy(nv.items, s_saved, sizeof(nv.items));
    if (bk_set_env_enhance(XZH_WIFI_KEY, &nv, sizeof(nv)) != EF_NO_ERR) {
        LOGE("save wifi cfg fail\r\n");
    }
#else
    LOGE("easyflash off, wifi cfg not saved\r\n");
#endif
}

static void mode_load(void)
{
    xzh_net_nv_t nv;
    int n;

    s_net_type = NET_WIFI;
#if CONFIG_EASY_FLASH
    memset(&nv, 0, sizeof(nv));
    n = bk_get_env_enhance(XZH_NET_KEY, &nv, sizeof(nv));
    if (n >= (int)sizeof(nv) && nv.magic == XZH_NET_MAGIC && nv.type == NET_CELL) {
        s_net_type = NET_CELL;
    }
#else
    (void)nv;
    (void)n;
#endif
}

static void mode_store(int type)
{
    s_net_type = (type == NET_CELL) ? NET_CELL : NET_WIFI;
#if CONFIG_EASY_FLASH
    xzh_net_nv_t nv;

    memset(&nv, 0, sizeof(nv));
    nv.magic = XZH_NET_MAGIC;
    nv.type = (uint8_t)s_net_type;
    if (bk_set_env_enhance(XZH_NET_KEY, &nv, sizeof(nv)) != EF_NO_ERR) {
        LOGE("save net mode fail\r\n");
    }
#else
    LOGE("easyflash off, net mode not saved\r\n");
#endif
}

static void sim_load(void)
{
    xzh_sim_nv_t nv;
    int n;

    if (s_sim_loaded) {
        return;
    }
    s_sim_slot = SIM_INT;
    s_sim_loaded = 1;
#if CONFIG_EASY_FLASH
    memset(&nv, 0, sizeof(nv));
    n = bk_get_env_enhance(XZH_SIM_KEY, &nv, sizeof(nv));
    if (n >= (int)sizeof(nv) && nv.magic == XZH_SIM_MAGIC && nv.slot <= SIM_INT) {
        s_sim_slot = nv.slot;
    }
#else
    (void)nv;
    (void)n;
#endif
}

static void sim_store(int slot)
{
    s_sim_slot = (slot == SIM_EXT) ? SIM_EXT : SIM_INT;
    s_sim_loaded = 1;
    bk_modem_at_set_boot_slot((uint8_t)s_sim_slot);
#if CONFIG_EASY_FLASH
    {
        xzh_sim_nv_t nv;

        memset(&nv, 0, sizeof(nv));
        nv.magic = XZH_SIM_MAGIC;
        nv.slot = (uint8_t)s_sim_slot;
        if (bk_set_env_enhance(XZH_SIM_KEY, &nv, sizeof(nv)) != EF_NO_ERR) {
            LOGE("save sim slot fail\r\n");
        }
    }
#endif
    LOGI("sim slot %d\r\n", s_sim_slot);
}

int xzh_net_sim_slot(void)
{
    sim_load();
    return s_sim_slot;
}

static int saved_find(const char *ssid)
{
    int i;

    for (i = 0; i < s_saved_n; i++) {
        if (strcmp(s_saved[i].ssid, ssid) == 0) {
            return i;
        }
    }
    return -1;
}

static void saved_upsert_front(const char *ssid, const char *pwd)
{
    net_saved_t item;
    int i = saved_find(ssid);

    memset(&item, 0, sizeof(item));
    snprintf(item.ssid, sizeof(item.ssid), "%s", ssid);
    snprintf(item.pwd, sizeof(item.pwd), "%s", pwd != NULL ? pwd : "");
    if (i >= 0) {
        for (; i > 0; i--) {
            s_saved[i] = s_saved[i - 1];
        }
        s_saved[0] = item;
    } else {
        if (s_saved_n < SAVED_N) {
            s_saved_n++;
        }
        for (i = s_saved_n - 1; i > 0; i--) {
            s_saved[i] = s_saved[i - 1];
        }
        s_saved[0] = item;
    }
    s_saved_def = 0;
    saved_store();
    s_saved_dirty = 1;
}

static void saved_set_default(int idx)
{
    net_saved_t item;
    int i;

    if (idx <= 0 || idx >= s_saved_n) {
        return;
    }
    item = s_saved[idx];
    for (i = idx; i > 0; i--) {
        s_saved[i] = s_saved[i - 1];
    }
    s_saved[0] = item;
    s_saved_def = 0;
    saved_store();
    s_saved_dirty = 1;
}

static void saved_remove(int idx)
{
    int i;

    if (idx < 0 || idx >= s_saved_n) {
        return;
    }
    for (i = idx; i < s_saved_n - 1; i++) {
        s_saved[i] = s_saved[i + 1];
    }
    s_saved_n--;
    memset(&s_saved[s_saved_n], 0, sizeof(s_saved[0]));
    if (s_saved_def >= s_saved_n) {
        s_saved_def = 0;
    }
    saved_store();
    s_saved_dirty = 1;
}

static void saved_clear(void)
{
    memset(s_saved, 0, sizeof(s_saved));
    s_saved_n = 0;
    s_saved_def = 0;
    saved_store();
    s_saved_dirty = 1;
}

static const char *rssi_text(int rssi)
{
    if (rssi >= -55) {
        return "强";
    }
    if (rssi >= -70) {
        return "中";
    }
    return "弱";
}

static lv_obj_t *make_hdr_btn(lv_obj_t *parent, const char *text, uint32_t bg,
                              int w, lv_event_cb_t cb, void *user)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_t *lbl;

    lv_obj_set_size(btn, w, 44);
    lv_obj_set_style_radius(btn, 12, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    if (cb != NULL) {
        lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, user);
    }
    lbl = lv_label_create(btn);
    style_zh(lbl, COL_TEXT);
    lv_label_set_text(lbl, text);
    lv_obj_center(lbl);
    return btn;
}

static void rebuild_nearby(void);
static void rebuild_saved(void);
static void refresh_switch_ui(void);
static void close_pwd(void);
static void close_pwd_async(void *p);
static void request_close_pwd(void);
static void start_connect(const char *ssid, const char *pwd);
static void on_pwd_cancel(lv_event_t *e);
static void on_pwd_ok(lv_event_t *e);
static void on_kb(lv_event_t *e);

static void on_back(lv_event_t *e)
{
    (void)e;
    xzh_net_close();
    xzh_home_show();
}

static void on_ap_click(lv_event_t *e)
{
    uintptr_t i = (uintptr_t)lv_event_get_user_data(e);

    if (s_scan_busy || i >= (uintptr_t)s_ap_n) {
        return;
    }
    snprintf(s_sel, sizeof(s_sel), "%s", s_aps[i].ssid);
    if (s_aps[i].sec == WIFI_SECURITY_NONE) {
        start_connect(s_aps[i].ssid, "");
        return;
    }
    close_pwd();
    {
        lv_obj_t *mask;
        lv_obj_t *card;
        lv_obj_t *lbl;
        lv_obj_t *ta;
        lv_obj_t *row;
        lv_obj_t *kb;
        lv_obj_t *ok;
        lv_obj_t *cancel;
        char title[48];

        mask = lv_obj_create(s_scr);
        chrome(mask);
        lv_obj_set_size(mask, PANEL_W, PANEL_H);
        lv_obj_set_style_bg_color(mask, lv_color_hex(0x000000), 0);
        lv_obj_set_style_bg_opa(mask, LV_OPA_70, 0);
        lv_obj_add_flag(mask, LV_OBJ_FLAG_CLICKABLE);
        s_pwd_mask = mask;

        card = lv_obj_create(mask);
        chrome(card);
        lv_obj_set_size(card, PANEL_W - 60, 240);
        lv_obj_set_pos(card, 30, 16);
        lv_obj_set_style_bg_color(card, lv_color_hex(COL_CARD), 0);
        lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(card, 18, 0);
        lv_obj_set_style_pad_all(card, 20, 0);

        lbl = lv_label_create(card);
        style_zh(lbl, COL_TEXT);
        snprintf(title, sizeof(title), "连接到 %s", s_sel);
        lv_label_set_text(lbl, title);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
        lv_obj_set_width(lbl, PANEL_W - 100);
        lv_obj_align(lbl, LV_ALIGN_TOP_LEFT, 0, 0);

        lbl = lv_label_create(card);
        style_zh(lbl, COL_SUB);
        lv_label_set_text(lbl, "请输入 WiFi 密码");
        lv_obj_align(lbl, LV_ALIGN_TOP_LEFT, 0, 36);

        ta = lv_textarea_create(card);
        s_pwd_ta = ta;
        lv_obj_set_size(ta, PANEL_W - 100, 52);
        lv_obj_align(ta, LV_ALIGN_TOP_LEFT, 0, 72);
        lv_textarea_set_one_line(ta, true);
        lv_textarea_set_password_mode(ta, true);
        lv_textarea_set_max_length(ta, WIFI_PASSWORD_LEN - 1);
        lv_obj_set_style_text_font(ta, xzh_font_zh(), 0);

        row = lv_obj_create(card);
        chrome(row);
        lv_obj_set_size(row, PANEL_W - 100, 48);
        lv_obj_align(row, LV_ALIGN_BOTTOM_MID, 0, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER,
                              LV_FLEX_ALIGN_CENTER);
        cancel = make_hdr_btn(row, "取消", COL_BTN, 140, on_pwd_cancel, NULL);
        ok = make_hdr_btn(row, "连接", COL_ACTIVE, 140, on_pwd_ok, NULL);
        (void)cancel;
        (void)ok;

        kb = lv_keyboard_create(mask);
        lv_obj_set_size(kb, PANEL_W, 360);
        lv_obj_align(kb, LV_ALIGN_BOTTOM_MID, 0, 0);
        lv_keyboard_set_textarea(kb, ta);
        lv_obj_add_event_cb(kb, on_kb, LV_EVENT_READY, NULL);
        lv_obj_add_event_cb(kb, on_kb, LV_EVENT_CANCEL, NULL);
    }
}

static void on_pwd_cancel(lv_event_t *e)
{
    (void)e;
    request_close_pwd();
}

static void on_pwd_ok(lv_event_t *e)
{
    const char *pwd;

    (void)e;
    pwd = (s_pwd_ta != NULL) ? lv_textarea_get_text(s_pwd_ta) : "";
    start_connect(s_sel, pwd != NULL ? pwd : "");
}

static void on_kb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);

    if (code == LV_EVENT_CANCEL) {
        request_close_pwd();
    } else if (code == LV_EVENT_READY) {
        on_pwd_ok(e);
    }
}

static void close_pwd(void)
{
    (void)lv_async_call_cancel(close_pwd_async, NULL);
    if (s_pwd_mask != NULL) {
        lv_obj_delete(s_pwd_mask);
        s_pwd_mask = NULL;
        s_pwd_ta = NULL;
    }
}

static void close_pwd_async(void *p)
{
    (void)p;
    if (s_pwd_mask != NULL) {
        lv_obj_delete(s_pwd_mask);
        s_pwd_mask = NULL;
        s_pwd_ta = NULL;
    }
}

static void request_close_pwd(void)
{
    if (s_pwd_mask == NULL) {
        return;
    }
    lv_obj_add_flag(s_pwd_mask, LV_OBJ_FLAG_HIDDEN);
    (void)lv_async_call(close_pwd_async, NULL);
}

static void rebuild_nearby(void)
{
    int i;

    if (s_nearby_list == NULL) {
        return;
    }
    lv_obj_clean(s_nearby_list);
    if (s_scan_busy) {
        return;
    }
    if (s_ap_n <= 0) {
        lv_obj_t *hint = lv_label_create(s_nearby_list);

        style_zh(hint, COL_SUB);
        lv_label_set_text(hint, "未发现网络，点右上扫描试试");
        lv_obj_set_width(hint, LV_PCT(100));
        lv_obj_set_style_pad_all(hint, 16, 0);
        return;
    }
    for (i = 0; i < s_ap_n; i++) {
        lv_obj_t *item = lv_button_create(s_nearby_list);
        lv_obj_t *left;
        lv_obj_t *right;
        char rtext[32];

        lv_obj_set_width(item, LV_PCT(100));
        lv_obj_set_height(item, 60);
        lv_obj_set_style_radius(item, 12, 0);
        lv_obj_set_style_bg_color(item, lv_color_hex(COL_ITEM), 0);
        lv_obj_set_style_bg_color(item, lv_color_hex(COL_ITEM_SEL), LV_STATE_PRESSED);
        lv_obj_set_style_pad_hor(item, 14, 0);
        lv_obj_set_style_shadow_width(item, 0, 0);
        lv_obj_set_style_border_width(item, 0, 0);
        lv_obj_add_event_cb(item, on_ap_click, LV_EVENT_CLICKED, (void *)(uintptr_t)i);

        left = lv_label_create(item);
        style_zh(left, COL_TEXT);
        lv_label_set_text(left, s_aps[i].ssid);
        lv_label_set_long_mode(left, LV_LABEL_LONG_DOT);
        lv_obj_set_width(left, 420);
        lv_obj_align(left, LV_ALIGN_LEFT_MID, 0, 0);

        right = lv_label_create(item);
        style_zh(right, COL_SUB);
        snprintf(rtext, sizeof(rtext), "%s  %d dBm", rssi_text(s_aps[i].rssi), s_aps[i].rssi);
        lv_label_set_text(right, rtext);
        lv_obj_align(right, LV_ALIGN_RIGHT_MID, 0, 0);
    }
}

static void on_saved_def(lv_event_t *e)
{
    int idx = (int)(uintptr_t)lv_event_get_user_data(e);

    saved_set_default(idx);
    post_status("已设为默认", COL_ACCENT);
    rebuild_saved();
}

static void on_saved_del(lv_event_t *e)
{
    int idx = (int)(uintptr_t)lv_event_get_user_data(e);

    saved_remove(idx);
    post_status("已删除该网络", COL_ACCENT);
    rebuild_saved();
}

static void on_saved_click(lv_event_t *e)
{
    int idx = (int)(uintptr_t)lv_event_get_user_data(e);

    if (idx < 0 || idx >= s_saved_n) {
        return;
    }
    start_connect(s_saved[idx].ssid, s_saved[idx].pwd);
}

static void on_clear_all(lv_event_t *e)
{
    (void)e;
    saved_clear();
    post_status("已清空所有已保存网络", COL_ACCENT);
    rebuild_saved();
}

static void rebuild_saved(void)
{
    int i;

    if (s_saved_list == NULL) {
        return;
    }
    lv_obj_clean(s_saved_list);
    if (s_clear_btn != NULL) {
        if (s_saved_n == 0) {
            lv_obj_add_state(s_clear_btn, LV_STATE_DISABLED);
        } else {
            lv_obj_remove_state(s_clear_btn, LV_STATE_DISABLED);
        }
    }
    if (s_saved_n == 0) {
        lv_obj_t *hint = lv_label_create(s_saved_list);

        style_zh(hint, COL_SUB);
        lv_label_set_text(hint, "暂无已连接过的 WiFi");
        lv_obj_set_width(hint, LV_PCT(100));
        lv_obj_set_style_pad_all(hint, 16, 0);
        return;
    }
    for (i = 0; i < s_saved_n; i++) {
        lv_obj_t *row = lv_obj_create(s_saved_list);
        lv_obj_t *lbl;
        lv_obj_t *def_btn;
        lv_obj_t *del_btn;
        char ttext[80];

        chrome(row);
        lv_obj_set_width(row, LV_PCT(100));
        lv_obj_set_height(row, 60);
        lv_obj_set_style_radius(row, 12, 0);
        lv_obj_set_style_bg_color(row, lv_color_hex(COL_ITEM), 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_pad_hor(row, 14, 0);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(row, on_saved_click, LV_EVENT_CLICKED, (void *)(uintptr_t)i);

        lbl = lv_label_create(row);
        style_zh(lbl, COL_TEXT);
        if (i == s_saved_def) {
            snprintf(ttext, sizeof(ttext), "%s  (默认)", s_saved[i].ssid);
        } else {
            snprintf(ttext, sizeof(ttext), "%s", s_saved[i].ssid);
        }
        lv_label_set_text(lbl, ttext);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
        lv_obj_set_width(lbl, 300);
        lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 0, 0);

        def_btn = make_hdr_btn(row, "设为默认", COL_ACCENT, 130, on_saved_def,
                               (void *)(uintptr_t)i);
        lv_obj_align(def_btn, LV_ALIGN_RIGHT_MID, -108, 0);
        if (i == s_saved_def) {
            lv_obj_add_state(def_btn, LV_STATE_DISABLED);
        }
        del_btn = make_hdr_btn(row, "删除", COL_DANGER, 100, on_saved_del,
                               (void *)(uintptr_t)i);
        lv_obj_align(del_btn, LV_ALIGN_RIGHT_MID, 0, 0);
        (void)del_btn;
    }
}

static int scan_done_cb(void *arg, event_module_t module, int event_id, void *event_data)
{
    (void)arg;
    (void)event_data;
    if (module != EVENT_MOD_WIFI || event_id != EVENT_WIFI_SCAN_DONE) {
        return BK_OK;
    }
    if (s_scan_done_sem != NULL) {
        (void)rtos_set_semaphore(&s_scan_done_sem);
    }
    return BK_OK;
}

static void scan_worker(beken_thread_arg_t arg)
{
    wifi_scan_result_t res;
    int n = 0;
    int registered = 0;

    (void)arg;
    memset(&res, 0, sizeof(res));
    memset(s_aps, 0, sizeof(s_aps));
    s_ap_n = 0;
    wifi_ensure();
    if (!s_wifi_ready) {
        goto done;
    }
    if (rtos_init_semaphore(&s_scan_done_sem, 1) != BK_OK) {
        s_scan_done_sem = NULL;
        LOGE("scan sem fail\r\n");
        goto done;
    }
    if (bk_event_register_cb(EVENT_MOD_WIFI, EVENT_WIFI_SCAN_DONE,
                             scan_done_cb, NULL) != BK_OK) {
        LOGE("scan event register fail\r\n");
        goto sem_out;
    }
    registered = 1;
    if (bk_wifi_scan_start(NULL) != BK_OK) {
        LOGE("scan start fail\r\n");
        goto unreg;
    }
    /* Connected STA still has the old 1-AP result; wait until this scan
     * actually finishes (log showed 43 APs at ~2s, worker used to grab
     * the stale AP at 1.8s). */
    if (rtos_get_semaphore(&s_scan_done_sem, 8000) != BK_OK) {
        LOGE("scan timeout\r\n");
    }
    if (bk_wifi_scan_get_result(&res) == BK_OK && res.aps != NULL) {
        for (int i = 0; i < res.ap_num && n < AP_N; i++) {
            int j;
            int dup = -1;

            res.aps[i].ssid[WIFI_SSID_STR_LEN - 1] = '\0';
            if (res.aps[i].ssid[0] == '\0') {
                continue;
            }
            for (j = 0; j < n; j++) {
                if (strcmp(s_aps[j].ssid, res.aps[i].ssid) == 0) {
                    dup = j;
                    break;
                }
            }
            if (dup >= 0) {
                if (res.aps[i].rssi > s_aps[dup].rssi) {
                    s_aps[dup].rssi = res.aps[i].rssi;
                    s_aps[dup].sec = res.aps[i].security;
                }
                continue;
            }
            snprintf(s_aps[n].ssid, sizeof(s_aps[n].ssid), "%s", res.aps[i].ssid);
            s_aps[n].rssi = res.aps[i].rssi;
            s_aps[n].sec = res.aps[i].security;
            n++;
        }
        bk_wifi_scan_free_result(&res);
    }
    for (int a = 0; a < n; a++) {
        for (int b = a + 1; b < n; b++) {
            if (s_aps[b].rssi > s_aps[a].rssi) {
                net_ap_t tmp = s_aps[a];

                s_aps[a] = s_aps[b];
                s_aps[b] = tmp;
            }
        }
    }
unreg:
    if (registered) {
        (void)bk_event_unregister_cb(EVENT_MOD_WIFI, EVENT_WIFI_SCAN_DONE,
                                     scan_done_cb);
    }
sem_out:
    rtos_deinit_semaphore(&s_scan_done_sem);
    s_scan_done_sem = NULL;
done:
    s_ap_n = n;
    s_scan_seq++;
    s_scan_busy = 0;
    LOGI("scan done, %d ap\r\n", n);
    rtos_delete_thread(NULL);
}

static void kick_scan(void)
{
    beken_thread_t th = NULL;

    if (s_scan_busy || net_is_cell()) {
        return;
    }
    s_scan_busy = 1;
    post_status("正在扫描", COL_SCAN);
    if (s_scan_lbl != NULL) {
        lv_label_set_text(s_scan_lbl, "扫描中");
    }
    if (s_scan_btn != NULL) {
        lv_obj_add_state(s_scan_btn, LV_STATE_DISABLED);
    }
    rebuild_nearby();
    if (rtos_create_psram_thread(&th, 5, "xzh_scan", scan_worker, 8192, NULL) != BK_OK) {
        s_scan_busy = 0;
        post_status("扫描失败", COL_ERR);
        if (s_scan_lbl != NULL) {
            lv_label_set_text(s_scan_lbl, "扫描");
        }
        if (s_scan_btn != NULL) {
            lv_obj_remove_state(s_scan_btn, LV_STATE_DISABLED);
        }
        rebuild_nearby();
    }
}

static void on_scan(lv_event_t *e)
{
    (void)e;
    kick_scan();
}

static void conn_worker(beken_thread_arg_t arg)
{
    wifi_sta_config_t cfg = WIFI_DEFAULT_STA_CONFIG();
    wifi_link_status_t link;
    bk_err_t err;
    int ok = 0;

    (void)arg;
    snprintf(cfg.ssid, sizeof(cfg.ssid), "%s", s_sel);
    snprintf(cfg.password, sizeof(cfg.password), "%s", s_pwd);
    cfg.security = WIFI_SECURITY_AUTO;
    wifi_ensure();
    err = bk_wifi_sta_set_config(&cfg);
    if (err == BK_OK) {
        err = bk_wifi_sta_start();
        if (err != BK_OK) {
            err = bk_wifi_sta_connect();
        }
    }
    if (err == BK_OK) {
        for (int i = 0; i < 30; i++) {
            rtos_delay_milliseconds(500);
            memset(&link, 0, sizeof(link));
            if (bk_wifi_sta_get_link_status(&link) == BK_OK &&
                (link.state == WIFI_LINKSTATE_STA_GOT_IP ||
                 link.state == WIFI_LINKSTATE_STA_CONNECTED)) {
                ok = 1;
                break;
            }
        }
    }
    s_conn_ok = ok;
    if (ok) {
        saved_upsert_front(s_sel, s_pwd);
    }
    s_conn_seq++;
    s_conn_busy = 0;
    LOGI("sta %s -> %s\r\n", s_sel, ok ? "ok" : "fail");
    rtos_delete_thread(NULL);
}

static void start_connect(const char *ssid, const char *pwd)
{
    beken_thread_t th = NULL;

    if (s_conn_busy || ssid == NULL || ssid[0] == '\0') {
        return;
    }
    request_close_pwd();
    if (ssid != s_sel) {
        snprintf(s_sel, sizeof(s_sel), "%s", ssid);
    }
    if (pwd != s_pwd) {
        snprintf(s_pwd, sizeof(s_pwd), "%s", pwd != NULL ? pwd : "");
    }
    s_conn_busy = 1;
    s_conn_ok = 0;
    post_status("正在连接", COL_SCAN);
    if (rtos_create_psram_thread(&th, 5, "xzh_sta", conn_worker, 8192, NULL) != BK_OK) {
        s_conn_busy = 0;
        post_status("连接失败", COL_ERR);
    }
}

/* GPIO47 is the shared 4G/BT/motor/PA rail. Never drive it low. */
static void cell_power_on(void)
{
    gpio_config_t cfg;

    gpio_dev_unmap(GPIO_40);
    cfg.func_mode = GPIO_SECOND_FUNC_DISABLE;
    cfg.io_mode = GPIO_INPUT_ENABLE;
    cfg.pull_mode = GPIO_PULL_UP_EN;
    bk_gpio_set_config(GPIO_40, &cfg);

    gpio_dev_unmap(GPIO_21);
    bk_gpio_disable_pull(GPIO_21);
    bk_gpio_enable_output(GPIO_21);
    bk_gpio_set_output_low(GPIO_21);

    gpio_dev_unmap(GPIO_47);
    bk_gpio_disable_pull(GPIO_47);
    bk_gpio_enable_output(GPIO_47);
    bk_gpio_set_output_high(GPIO_47);
    rtos_delay_milliseconds(150);
    bk_gpio_set_output_high(GPIO_21);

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
}

static void cell_boot_worker(beken_thread_arg_t arg)
{
    (void)arg;
    cell_power_on();
    rtos_delay_milliseconds(2000);
    bk_modem_deinit();
    rtos_delay_milliseconds(100);
    if (bk_modem_init(PPP_MODE, UART_IF) != BK_OK) {
        LOGE("ppp init fail\r\n");
    }
    rtos_delete_thread(NULL);
}

static void wifi_boot_worker(beken_thread_arg_t arg)
{
    (void)arg;
    saved_load();
    if (s_saved_n > 0) {
        int i = s_saved_def;

        if (i < 0 || i >= s_saved_n) {
            i = 0;
        }
        snprintf(s_sel, sizeof(s_sel), "%s", s_saved[i].ssid);
        snprintf(s_pwd, sizeof(s_pwd), "%s", s_saved[i].pwd);
        s_conn_busy = 1;
        conn_worker(NULL);
        return;
    }
    rtos_delete_thread(NULL);
}

static void switch_worker(beken_thread_arg_t arg)
{
    (void)arg;
    rtos_delay_milliseconds(1500);
    bk_reboot();
    rtos_delete_thread(NULL);
}

static void open_switch_popup(const char *name)
{
    lv_obj_t *mask;
    lv_obj_t *card;
    lv_obj_t *lbl;
    char body[80];
    beken_thread_t th = NULL;

    if (s_scr == NULL) {
        return;
    }
    mask = lv_obj_create(s_scr);
    chrome(mask);
    lv_obj_set_size(mask, PANEL_W, PANEL_H);
    lv_obj_set_style_bg_color(mask, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(mask, LV_OPA_80, 0);
    lv_obj_add_flag(mask, LV_OBJ_FLAG_CLICKABLE);

    card = lv_obj_create(mask);
    chrome(card);
    lv_obj_set_size(card, 520, 280);
    lv_obj_center(card);
    lv_obj_set_style_bg_color(card, lv_color_hex(COL_CARD), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 20, 0);
    lv_obj_set_style_pad_all(card, 24, 0);

    lbl = lv_label_create(card);
    style_zh(lbl, COL_ACTIVE);
    lv_label_set_text(lbl, "切换网络");
    lv_obj_align(lbl, LV_ALIGN_TOP_MID, 0, 20);

    lbl = lv_label_create(card);
    style_zh(lbl, COL_TEXT);
    snprintf(body, sizeof(body), "正在切换到 %s\n设备即将重启", name);
    lv_label_set_text(lbl, body);
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(lbl, LV_ALIGN_CENTER, 0, 20);

    if (rtos_create_psram_thread(&th, 5, "xzh_nsw", switch_worker, 2048, NULL) != BK_OK) {
        s_switch_busy = 0;
        post_status("无法启动切换", COL_ERR);
        lv_obj_delete(mask);
    }
}

static void schedule_switch(int type)
{
    if (s_switch_busy) {
        return;
    }
    if (type == s_net_type) {
        return;
    }
    s_switch_busy = 1;
    mode_store(type);
    post_status(type == NET_CELL ? "准备切换到 4G" : "准备切换到 WiFi", COL_SCAN);
    open_switch_popup(type == NET_CELL ? "4G" : "WiFi");
}

static void on_net_wifi(lv_event_t *e)
{
    (void)e;
    schedule_switch(NET_WIFI);
}

static void on_net_cell(lv_event_t *e)
{
    (void)e;
    schedule_switch(NET_CELL);
}

static void refresh_switch_ui(void)
{
    int wifi = !net_is_cell();

    if (s_wifi_btn != NULL) {
        lv_obj_set_style_bg_color(s_wifi_btn, lv_color_hex(wifi ? COL_ACTIVE : COL_BTN), 0);
    }
    if (s_cell_btn != NULL) {
        lv_obj_set_style_bg_color(s_cell_btn, lv_color_hex(wifi ? COL_BTN : COL_ACTIVE), 0);
    }
    if (s_cur_lbl != NULL) {
        lv_label_set_text(s_cur_lbl, wifi ? "当前: WiFi" : "当前: 4G");
    }
}

static void refresh_sim_ui(void);

static void net_timer(lv_timer_t *t)
{
    (void)t;
    if (s_status != NULL && s_msg_seq != s_msg_seen) {
        s_msg_seen = s_msg_seq;
        lv_label_set_text(s_status, s_msg);
        lv_obj_set_style_text_color(s_status, lv_color_hex(s_msg_color), 0);
    }
    if (!s_scan_busy && s_scan_seq != s_scan_seen) {
        char buf[32];

        s_scan_seen = s_scan_seq;
        if (s_scan_lbl != NULL) {
            lv_label_set_text(s_scan_lbl, "扫描");
        }
        if (s_scan_btn != NULL) {
            lv_obj_remove_state(s_scan_btn, LV_STATE_DISABLED);
        }
        if (s_ap_n > 0) {
            snprintf(buf, sizeof(buf), "找到 %d 个网络", s_ap_n);
            post_status(buf, COL_SUB);
        } else {
            post_status("未发现网络", COL_SUB);
        }
        rebuild_nearby();
    }
    if (!s_conn_busy && s_conn_seq != s_conn_seen) {
        s_conn_seen = s_conn_seq;
        post_status(s_conn_ok ? "已连接" : "连接失败", s_conn_ok ? COL_ACCENT : COL_ERR);
        if (s_conn_ok) {
            rebuild_saved();
        }
    }
    if (s_saved_dirty) {
        s_saved_dirty = 0;
        rebuild_saved();
    }
    if (s_scr != NULL && s_sim_seq != s_sim_seen) {
        s_sim_seen = s_sim_seq;
        refresh_sim_ui();
        if (!s_switch_busy && s_sim_mask != NULL) {
            lv_obj_t *mask = s_sim_mask;

            s_sim_mask = NULL;
            lv_obj_delete(mask);
            post_status("SIM 卡切换失败", COL_ERR);
        }
    }
}

static lv_obj_t *add_toolbar(lv_obj_t *tab, const char *hint, const char *btn,
                             uint32_t color, lv_event_cb_t cb, lv_obj_t **out_btn,
                             lv_obj_t **out_lbl)
{
    lv_obj_t *bar = lv_obj_create(tab);
    lv_obj_t *h;
    lv_obj_t *b;

    chrome(bar);
    lv_obj_set_size(bar, LV_PCT(100), 48);
    h = lv_label_create(bar);
    style_zh(h, COL_SUB);
    lv_label_set_text(h, hint);
    lv_obj_align(h, LV_ALIGN_LEFT_MID, 0, 0);
    b = make_hdr_btn(bar, btn, color, 140, cb, NULL);
    lv_obj_align(b, LV_ALIGN_RIGHT_MID, 0, 0);
    if (out_btn != NULL) {
        *out_btn = b;
    }
    if (out_lbl != NULL) {
        *out_lbl = lv_obj_get_child(b, 0);
    }
    return bar;
}

static lv_obj_t *add_list(lv_obj_t *tab)
{
    lv_obj_t *list = lv_obj_create(tab);

    chrome(list);
    lv_obj_set_width(list, LV_PCT(100));
    lv_obj_set_flex_grow(list, 1);
    lv_obj_set_style_bg_color(list, lv_color_hex(COL_LIST), 0);
    lv_obj_set_style_bg_opa(list, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(list, 14, 0);
    lv_obj_set_style_pad_all(list, 8, 0);
    lv_obj_set_style_pad_row(list, 6, 0);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_AUTO);
    return list;
}

static int parse_sim_slot(const char *rsp)
{
    const char *p;

    if (rsp == NULL) {
        return -1;
    }
    p = strstr(rsp, "\"SimSlot\"");
    if (p == NULL) {
        return -1;
    }
    p = strchr(p, ',');
    if (p == NULL) {
        return -1;
    }
    p++;
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    if (*p == '0') {
        return SIM_EXT;
    }
    if (*p == '1') {
        return SIM_INT;
    }
    return -1;
}

static const char *sim_name(int slot)
{
    return slot == SIM_EXT ? "外置卡" : "内置卡";
}

static void refresh_sim_ui(void)
{
    int ext = s_sim_slot == SIM_EXT;

    if (s_ext_btn != NULL) {
        lv_obj_set_style_bg_color(s_ext_btn, lv_color_hex(ext ? COL_ACTIVE : COL_BTN), 0);
    }
    if (s_int_btn != NULL) {
        lv_obj_set_style_bg_color(s_int_btn, lv_color_hex(ext ? COL_BTN : COL_ACTIVE), 0);
    }
    if (s_sim_cur != NULL) {
        char buf[32];

        snprintf(buf, sizeof(buf), "当前：%s", sim_name(s_sim_slot));
        lv_label_set_text(s_sim_cur, buf);
    }
}

/* Leave PPP data mode so AT can run. GPIO47 stays high. */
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

static void sim_query_worker(beken_thread_arg_t arg)
{
    char rsp[512];
    int paused;
    int slot;

    (void)arg;
    bk_modem_at_factory_hold(1);
    paused = ppp_pause();
    slot = -1;
    if (bk_modem_at_exchange("AT+ECSIMCFG?\r\n", rsp, sizeof(rsp), 5000) == BK_OK) {
        slot = parse_sim_slot(rsp);
        LOGI("ECSIMCFG? slot=%d\r\n", slot);
    }
    if (paused) {
        ppp_resume();
    }
    bk_modem_at_factory_hold(0);
    if ((slot == SIM_EXT || slot == SIM_INT) && slot != s_sim_slot) {
        sim_store(slot);
    }
    s_sim_seq++;
    s_at_busy = 0;
    rtos_delete_thread(NULL);
}

static void kick_sim_query(void)
{
    beken_thread_t th = NULL;

    if (s_at_busy || s_switch_busy) {
        return;
    }
    s_at_busy = 1;
    if (rtos_create_psram_thread(&th, 5, "xzh_simq", sim_query_worker, 8192,
                                 NULL) != BK_OK) {
        s_at_busy = 0;
    }
}

static void sim_switch_worker(beken_thread_arg_t arg)
{
    int slot = s_sim_target;
    int paused;
    int ok;

    (void)arg;
    bk_modem_at_factory_hold(1);
    /* Persist first so a later MODEM_CHECK cannot force SimSlot 1. */
    sim_store(slot);
    paused = ppp_pause();
    ok = (bk_modem_at_select_sim((uint8_t)slot) == BK_OK);
    LOGI("sim switch slot=%d ok=%d paused=%d, reboot\r\n", slot, ok, paused);
    /* Never ATO here: PPP leftover made CFUN look like FAIL and then
     * MODEM_CHECK put SimSlot back to 1. Reboot applies the stored slot. */
    rtos_delay_milliseconds(1500);
    bk_reboot();
    rtos_delete_thread(NULL);
}

static void open_sim_popup(int slot)
{
    lv_obj_t *mask;
    lv_obj_t *card;
    lv_obj_t *lbl;
    char body[80];
    beken_thread_t th = NULL;

    if (s_scr == NULL) {
        s_switch_busy = 0;
        return;
    }
    mask = lv_obj_create(s_scr);
    chrome(mask);
    lv_obj_set_size(mask, PANEL_W, PANEL_H);
    lv_obj_set_style_bg_color(mask, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(mask, LV_OPA_80, 0);
    lv_obj_add_flag(mask, LV_OBJ_FLAG_CLICKABLE);
    s_sim_mask = mask;

    card = lv_obj_create(mask);
    chrome(card);
    lv_obj_set_size(card, 520, 280);
    lv_obj_center(card);
    lv_obj_set_style_bg_color(card, lv_color_hex(COL_CARD), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 20, 0);
    lv_obj_set_style_pad_all(card, 24, 0);

    lbl = lv_label_create(card);
    style_zh(lbl, COL_ACTIVE);
    lv_label_set_text(lbl, "SIM 卡切换");
    lv_obj_align(lbl, LV_ALIGN_TOP_MID, 0, 20);

    lbl = lv_label_create(card);
    style_zh(lbl, COL_TEXT);
    snprintf(body, sizeof(body), "正在切换到%s\n设备即将重启", sim_name(slot));
    lv_label_set_text(lbl, body);
    lv_obj_set_width(lbl, 460);
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(lbl, LV_ALIGN_CENTER, 0, 20);

    if (rtos_create_psram_thread(&th, 5, "xzh_sims", sim_switch_worker, 8192,
                                 NULL) != BK_OK) {
        s_switch_busy = 0;
        s_sim_mask = NULL;
        post_status("无法启动 SIM 切换任务", COL_ERR);
        lv_obj_delete(mask);
    }
}

static void on_sim_slot(lv_event_t *e)
{
    int slot = (int)(uintptr_t)lv_event_get_user_data(e);

    if (!net_is_cell()) {
        post_status("当前不在 4G 模式，无法切换 SIM 卡", COL_ERR);
        return;
    }
    if (s_switch_busy || s_at_busy) {
        return;
    }
    sim_load();
    if (slot == s_sim_slot) {
        return;
    }
    s_switch_busy = 1;
    s_sim_target = slot;
    open_sim_popup(slot);
}

static void build_sim_tab(lv_obj_t *tv)
{
    lv_obj_t *tab = lv_tabview_add_tab(tv, "SIM 卡切换");
    lv_obj_t *card;
    lv_obj_t *lbl;
    lv_obj_t *row;
    lv_obj_t *btn;

    lv_obj_set_style_pad_all(tab, 24, 0);
    lv_obj_remove_flag(tab, LV_OBJ_FLAG_SCROLLABLE);

    card = lv_obj_create(tab);
    chrome(card);
    lv_obj_set_size(card, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(card, lv_color_hex(COL_CARD), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 18, 0);
    lv_obj_set_style_pad_all(card, 24, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(card, 16, 0);

    lbl = lv_label_create(card);
    style_zh(lbl, COL_TEXT);
    lv_label_set_text(lbl, "SIM 卡选择");

    lbl = lv_label_create(card);
    style_zh(lbl, COL_SUB);
    lv_label_set_text(lbl, "选择 4G 模组使用的 SIM 卡。\n切换后设备将自动重启生效。");
    lv_obj_set_width(lbl, LV_PCT(100));
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);

    row = lv_obj_create(card);
    chrome(row);
    lv_obj_set_size(row, LV_PCT(100), 96);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);

    btn = lv_button_create(row);
    s_ext_btn = btn;
    lv_obj_set_size(btn, 280, 80);
    lv_obj_set_style_radius(btn, 16, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_add_event_cb(btn, on_sim_slot, LV_EVENT_CLICKED, (void *)(uintptr_t)SIM_EXT);
    lbl = lv_label_create(btn);
    style_zh(lbl, COL_TEXT);
    lv_label_set_text(lbl, "外置卡");
    lv_obj_center(lbl);

    btn = lv_button_create(row);
    s_int_btn = btn;
    lv_obj_set_size(btn, 280, 80);
    lv_obj_set_style_radius(btn, 16, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_add_event_cb(btn, on_sim_slot, LV_EVENT_CLICKED, (void *)(uintptr_t)SIM_INT);
    lbl = lv_label_create(btn);
    style_zh(lbl, COL_TEXT);
    lv_label_set_text(lbl, "内置卡");
    lv_obj_center(lbl);

    s_sim_cur = lv_label_create(card);
    style_zh(s_sim_cur, COL_SUB);

    lbl = lv_label_create(card);
    style_zh(lbl, COL_SUB);
    lv_label_set_text(lbl, "AT 命令序列：\n  AT+CFUN=0\n  AT+ECSIMCFG=SimSlot,X\n  AT+CFUN=1");
    lv_obj_set_width(lbl, LV_PCT(100));
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
    refresh_sim_ui();
}

static void build_switch_tab(lv_obj_t *tv)
{
    lv_obj_t *tab = lv_tabview_add_tab(tv, "网络切换");
    lv_obj_t *card;
    lv_obj_t *lbl;
    lv_obj_t *row;
    lv_obj_t *btn;

    lv_obj_set_style_pad_all(tab, 24, 0);
    lv_obj_remove_flag(tab, LV_OBJ_FLAG_SCROLLABLE);

    card = lv_obj_create(tab);
    chrome(card);
    lv_obj_set_size(card, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(card, lv_color_hex(COL_CARD), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 18, 0);
    lv_obj_set_style_pad_all(card, 24, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(card, 16, 0);

    lbl = lv_label_create(card);
    style_zh(lbl, COL_TEXT);
    lv_label_set_text(lbl, "上网方式");

    lbl = lv_label_create(card);
    style_zh(lbl, COL_SUB);
    lv_label_set_text(lbl, "选择上网方式。切换后设备将自动重启生效。");
    lv_obj_set_width(lbl, LV_PCT(100));
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);

    row = lv_obj_create(card);
    chrome(row);
    lv_obj_set_size(row, LV_PCT(100), 96);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);

    btn = lv_button_create(row);
    s_wifi_btn = btn;
    lv_obj_set_size(btn, 280, 80);
    lv_obj_set_style_radius(btn, 16, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_add_event_cb(btn, on_net_wifi, LV_EVENT_CLICKED, NULL);
    lbl = lv_label_create(btn);
    style_zh(lbl, COL_TEXT);
    lv_label_set_text(lbl, "WiFi");
    lv_obj_center(lbl);

    btn = lv_button_create(row);
    s_cell_btn = btn;
    lv_obj_set_size(btn, 280, 80);
    lv_obj_set_style_radius(btn, 16, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_add_event_cb(btn, on_net_cell, LV_EVENT_CLICKED, NULL);
    lbl = lv_label_create(btn);
    style_zh(lbl, COL_TEXT);
    lv_label_set_text(lbl, "4G");
    lv_obj_center(lbl);

    s_cur_lbl = lv_label_create(card);
    style_zh(s_cur_lbl, COL_SUB);
    lv_label_set_text(s_cur_lbl, "当前: --");
    refresh_switch_ui();
}

void xzh_net_close(void)
{
    close_pwd();
    s_nearby_list = NULL;
    s_saved_list = NULL;
    s_status = NULL;
    s_scan_btn = NULL;
    s_scan_lbl = NULL;
    s_clear_btn = NULL;
    s_wifi_btn = NULL;
    s_cell_btn = NULL;
    s_cur_lbl = NULL;
    s_ext_btn = NULL;
    s_int_btn = NULL;
    s_sim_cur = NULL;
    s_sim_mask = NULL;
    if (s_timer != NULL) {
        lv_timer_delete(s_timer);
        s_timer = NULL;
    }
    if (s_scr != NULL) {
        lv_obj_t *scr = s_scr;

        s_scr = NULL;
        lv_obj_delete(scr);
    }
}

void xzh_net_open(void)
{
    lv_obj_t *h;
    lv_obj_t *btn;
    lv_obj_t *lbl;
    lv_obj_t *tv;
    lv_obj_t *bar;
    lv_obj_t *content;
    int show_wifi;

    xzh_net_close();
    mode_load();
    saved_load();
    show_wifi = !net_is_cell();

    s_scr = lv_obj_create(NULL);
    chrome(s_scr);
    lv_obj_set_size(s_scr, PANEL_W, PANEL_H);
    lv_obj_set_style_bg_color(s_scr, lv_color_hex(COL_BG), 0);
    lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_scr, LV_OBJ_FLAG_SCROLLABLE);

    h = lv_obj_create(s_scr);
    chrome(h);
    lv_obj_set_size(h, PANEL_W, HEADER_H);
    lv_obj_set_pos(h, 0, 0);

    btn = lv_button_create(h);
    lv_obj_set_size(btn, 72, 72);
    lv_obj_align(btn, LV_ALIGN_LEFT_MID, 16, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_color(btn, lv_color_white(), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(btn, LV_OPA_20, LV_STATE_PRESSED);
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_add_event_cb(btn, on_back, LV_EVENT_CLICKED, NULL);
    lbl = lv_label_create(btn);
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(lbl, lv_color_white(), 0);
    lv_label_set_text(lbl, LV_SYMBOL_LEFT);
    lv_obj_center(lbl);

    lbl = lv_label_create(h);
    style_zh(lbl, COL_TEXT);
    lv_label_set_text(lbl, "网络配置");
    lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 104, 0);

    tv = lv_tabview_create(s_scr);
    lv_obj_set_size(tv, PANEL_W, PANEL_H - HEADER_H);
    lv_obj_set_pos(tv, 0, HEADER_H);
    lv_tabview_set_tab_bar_position(tv, LV_DIR_TOP);
    lv_tabview_set_tab_bar_size(tv, TAB_BAR_H);
    lv_obj_set_style_bg_color(tv, lv_color_hex(COL_BG), 0);
    lv_obj_set_style_bg_opa(tv, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(tv, 0, 0);

    bar = lv_tabview_get_tab_bar(tv);
    lv_obj_set_style_bg_color(bar, lv_color_hex(COL_CARD), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(bar, lv_color_hex(COL_TEXT), 0);
    lv_obj_set_style_text_font(bar, xzh_font_zh(), 0);
    lv_obj_set_style_bg_color(bar, lv_color_hex(COL_ACTIVE), LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, LV_PART_ITEMS | LV_STATE_CHECKED);

    content = lv_tabview_get_content(tv);
    lv_obj_set_style_bg_color(content, lv_color_hex(COL_BG), 0);

    if (show_wifi) {
        lv_obj_t *tab1 = lv_tabview_add_tab(tv, "附近 WiFi");
        lv_obj_t *tab2;

        lv_obj_set_style_pad_all(tab1, 14, 0);
        lv_obj_set_style_pad_row(tab1, 10, 0);
        lv_obj_remove_flag(tab1, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_flex_flow(tab1, LV_FLEX_FLOW_COLUMN);
        add_toolbar(tab1, "扫描附近可用网络", "扫描", COL_ACTIVE, on_scan,
                    &s_scan_btn, &s_scan_lbl);
        s_status = lv_label_create(tab1);
        style_zh(s_status, COL_SUB);
        lv_label_set_text(s_status, "");
        lv_obj_set_width(s_status, LV_PCT(100));
        s_nearby_list = add_list(tab1);

        tab2 = lv_tabview_add_tab(tv, "已保存 WiFi");
        lv_obj_set_style_pad_all(tab2, 14, 0);
        lv_obj_set_style_pad_row(tab2, 10, 0);
        lv_obj_remove_flag(tab2, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_flex_flow(tab2, LV_FLEX_FLOW_COLUMN);
        add_toolbar(tab2, "管理已连接过的网络", "清空全部", COL_DANGER, on_clear_all,
                    &s_clear_btn, NULL);
        lv_obj_set_style_bg_color(s_clear_btn, lv_color_hex(COL_BTN),
                                  LV_STATE_DISABLED);
        s_saved_list = add_list(tab2);
    }

    if (!show_wifi) {
        build_sim_tab(tv);
    }
    build_switch_tab(tv);
    rebuild_nearby();
    rebuild_saved();

    s_msg_seen = s_msg_seq;
    s_scan_seen = s_scan_seq;
    s_conn_seen = s_conn_seq;
    s_sim_seen = s_sim_seq;
    s_timer = lv_timer_create(net_timer, 300, NULL);
    lv_screen_load(s_scr);
    if (show_wifi) {
        kick_scan();
    } else {
        kick_sim_query();
    }
}

void xzh_net_boot_apply(void)
{
    beken_thread_t th = NULL;

    mode_load();
    saved_load();
    sim_load();
    bk_modem_at_set_boot_slot((uint8_t)s_sim_slot);
    if (net_is_cell()) {
        if (rtos_create_psram_thread(&th, 5, "xzh_4gbt", cell_boot_worker, 8192, NULL) != BK_OK) {
            LOGE("4g boot thread fail\r\n");
        }
        return;
    }
    if (s_saved_n > 0) {
        if (rtos_create_psram_thread(&th, 5, "xzh_wibt", wifi_boot_worker, 8192, NULL) != BK_OK) {
            LOGE("wifi boot thread fail\r\n");
        }
    }
}
