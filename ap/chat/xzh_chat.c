/*
 * Page-1 聊天, matched to the ESP32 ChatScreen:
 * header 聊天 + 待唤醒 + menu; 表情/聊天/打断:关/清空;
 * empty hint 「快来和我聊天吧 / 用 "你好博通" 唤醒我」.
 * Font is MiSans from /sd0/font (TinyTTF), bitmap subset as fallback.
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <ctype.h>

#include "lvgl.h"
#include "xzh_chat.h"
#include "xzh_home.h"
#include "xzh_xiaozhi.h"
#include "xzh_kws.h"
#include "xzh_font.h"

#include "os/os.h"
#include <components/log.h>

#define TAG "xzh_chat"
#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)

#define PANEL_W 720
#define PANEL_H 720
#define HEADER_H 88
#define BACK_SZ 72
#define MENU_W 220
#define MENU_ITEM_H 64
#define MAX_MSG 12

#define COL_BG 0x0E1116
#define COL_HDR 0x12151C
#define COL_DIV 0x2A2F3A
#define COL_BTN 0x2A2F3A
#define COL_BTN_BD 0x3B4556
#define COL_MENU 0x1B2030
#define COL_SEL 0x1E3A2F
#define COL_SEL_BD 0x34D399
#define COL_LEFT 0x202736
#define COL_RIGHT 0x1E3A2F
#define COL_LTEXT 0xE5E7EB
#define COL_RTEXT 0xE8F5E9
#define COL_HINT 0x9AA3B2
#define COL_IDLE 0x9AA3B2
#define COL_LISTEN 0x34D399
#define COL_SPEAK 0x60A5FA
#define COL_CONN 0xFBBF24
#define COL_TEXT 0xFFFFFF

enum {
    VIEW_CHAT = 0,
    VIEW_EMO = 1,
};

enum {
    MENU_EMO = 0,
    MENU_CHAT,
    MENU_INT,
    MENU_CLR,
};

static lv_obj_t *s_scr;
static lv_obj_t *s_header;
static lv_obj_t *s_state_lbl;
static lv_obj_t *s_list;
static lv_obj_t *s_hint;
static lv_obj_t *s_mask;
static lv_obj_t *s_menu;
static lv_obj_t *s_item_emo;
static lv_obj_t *s_item_chat;
static lv_obj_t *s_item_int;
static lv_obj_t *s_item_int_lbl;
static lv_obj_t *s_item_clr;
static lv_obj_t *s_emo_panel;
static lv_obj_t *s_emo_name;
static lv_obj_t *s_cap;
static lv_obj_t *s_act_mask;
static lv_timer_t *s_timer;
static int s_view = VIEW_CHAT;
static int s_last_state = -1;
static int s_act_blocked;
static char s_emotion[40] = "neutral";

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

static void set_hidden(lv_obj_t *obj, int hidden)
{
    if (obj == NULL) {
        return;
    }
    if (hidden) {
        lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_remove_flag(obj, LV_OBJ_FLAG_HIDDEN);
    }
}

static void update_empty(void)
{
    int show;

    if (s_hint == NULL || s_list == NULL) {
        return;
    }
    show = (s_view == VIEW_CHAT) && (lv_obj_get_child_count(s_list) == 0);
    set_hidden(s_hint, !show);
}

static void update_state_lbl(void)
{
    int st = xzh_xiaozhi_get_state();
    const char *text = "待唤醒";
    uint32_t color = COL_IDLE;

    if (st == s_last_state || s_state_lbl == NULL) {
        return;
    }
    s_last_state = st;
    switch (st) {
    case XZH_XZ_LISTENING:
        text = "聆听中";
        color = COL_LISTEN;
        break;
    case XZH_XZ_SPEAKING:
        text = "讲话中";
        color = COL_SPEAK;
        break;
    case XZH_XZ_CONNECTING:
        text = "连接中";
        color = COL_CONN;
        break;
    case XZH_XZ_ACTIVATING:
        text = "待唤醒";
        color = COL_IDLE;
        break;
    case XZH_XZ_ERROR:
        text = "连接中";
        color = COL_CONN;
        break;
    default:
        text = "待唤醒";
        color = COL_IDLE;
        break;
    }
    lv_label_set_text(s_state_lbl, text);
    lv_obj_set_style_text_color(s_state_lbl, lv_color_hex(color), 0);
}

static void style_menu_item(lv_obj_t *btn, int sel)
{
    if (btn == NULL) {
        return;
    }
    lv_obj_set_style_radius(btn, 12, 0);
    lv_obj_set_style_border_width(btn, sel ? 1 : 0, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(sel ? COL_SEL : COL_BTN), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(btn, lv_color_hex(COL_SEL_BD), 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
}

static void close_menu(void)
{
    set_hidden(s_mask, 1);
    set_hidden(s_menu, 1);
}

static void refresh_menu(void)
{
    int chat = (s_view == VIEW_CHAT);
    int on = xzh_xiaozhi_get_interrupt();

    style_menu_item(s_item_chat, chat);
    style_menu_item(s_item_emo, !chat);
    set_hidden(s_item_clr, !chat);
    style_menu_item(s_item_int, on);
    if (s_item_int_lbl != NULL) {
        lv_label_set_text(s_item_int_lbl, on ? "打断:开" : "打断:关");
    }
}

static void apply_view(int view)
{
    s_view = view;
    set_hidden(s_list, view != VIEW_CHAT);
    set_hidden(s_emo_panel, view == VIEW_CHAT);
    set_hidden(s_header, 0);
    close_menu();
    update_empty();
    if (s_emo_name != NULL) {
        lv_label_set_text(s_emo_name, s_emotion);
    }
}

static void add_bubble(const char *text, int right)
{
    lv_obj_t *row;
    lv_obj_t *bubble;
    lv_obj_t *lbl;
    int32_t max_w = PANEL_W * 72 / 100;

    if (s_list == NULL || text == NULL || text[0] == '\0' || s_act_blocked) {
        return;
    }
    row = lv_obj_create(s_list);
    chrome(row);
    lv_obj_set_width(row, LV_PCT(100));
    lv_obj_set_height(row, LV_SIZE_CONTENT);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_pad_bottom(row, 12, 0);

    bubble = lv_obj_create(row);
    lv_obj_set_width(bubble, LV_SIZE_CONTENT);
    lv_obj_set_height(bubble, LV_SIZE_CONTENT);
    lv_obj_set_style_max_width(bubble, max_w, 0);
    lv_obj_set_style_radius(bubble, 18, 0);
    lv_obj_set_style_border_width(bubble, 0, 0);
    lv_obj_set_style_pad_hor(bubble, 18, 0);
    lv_obj_set_style_pad_ver(bubble, 14, 0);
    lv_obj_set_style_shadow_width(bubble, 0, 0);
    lv_obj_remove_flag(bubble, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_opa(bubble, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(bubble, lv_color_hex(right ? COL_RIGHT : COL_LEFT), 0);
    if (right) {
        lv_obj_align(bubble, LV_ALIGN_TOP_RIGHT, -8, 0);
    } else {
        lv_obj_align(bubble, LV_ALIGN_TOP_LEFT, 8, 0);
    }

    lbl = lv_label_create(bubble);
    lv_label_set_text(lbl, text);
    lv_obj_set_width(lbl, LV_SIZE_CONTENT);
    lv_obj_set_style_max_width(lbl, max_w - 36, 0);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
    style_zh(lbl, right ? COL_RTEXT : COL_LTEXT);

    while ((int)lv_obj_get_child_count(s_list) > MAX_MSG) {
        lv_obj_t *old = lv_obj_get_child(s_list, 0);

        if (old == NULL) {
            break;
        }
        lv_obj_delete(old);
    }
    update_empty();
    if (s_view == VIEW_CHAT) {
        lv_obj_update_layout(s_list);
        lv_obj_scroll_to_view_recursive(bubble, LV_ANIM_ON);
    } else if (s_cap != NULL) {
        lv_label_set_text(s_cap, text);
        set_hidden(lv_obj_get_parent(s_cap), 0);
    }
}

static void clear_msgs(void)
{
    if (s_list == NULL) {
        return;
    }
    while (lv_obj_get_child_count(s_list) > 0) {
        lv_obj_t *c = lv_obj_get_child(s_list, 0);

        if (c == NULL) {
            break;
        }
        lv_obj_delete(c);
    }
    if (s_cap != NULL) {
        lv_label_set_text(s_cap, "");
        set_hidden(lv_obj_get_parent(s_cap), 1);
    }
    update_empty();
}

static void close_act(void)
{
    if (s_act_mask != NULL) {
        lv_obj_delete(s_act_mask);
        s_act_mask = NULL;
    }
    s_act_blocked = 0;
}

static void on_back(lv_event_t *e);

static void open_act(void)
{
    lv_obj_t *card;
    lv_obj_t *lbl;
    lv_obj_t *btn;
    const char *code = xzh_xiaozhi_act_code();
    int has = (code != NULL && code[0] != '\0');
    char buf[40];

    if (s_scr == NULL || s_act_mask != NULL) {
        return;
    }
    s_act_blocked = 1;
    s_act_mask = lv_obj_create(s_scr);
    chrome(s_act_mask);
    lv_obj_add_flag(s_act_mask, LV_OBJ_FLAG_FLOATING);
    lv_obj_set_size(s_act_mask, PANEL_W, PANEL_H);
    lv_obj_set_style_bg_color(s_act_mask, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_act_mask, LV_OPA_70, 0);
    lv_obj_remove_flag(s_act_mask, LV_OBJ_FLAG_SCROLLABLE);

    card = lv_obj_create(s_act_mask);
    lv_obj_set_size(card, 520, has ? 360 : 280);
    lv_obj_center(card);
    lv_obj_set_style_bg_color(card, lv_color_hex(COL_MENU), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 24, 0);
    lv_obj_set_style_border_width(card, 0, 0);
    lv_obj_set_style_pad_all(card, 28, 0);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    lbl = lv_label_create(card);
    style_zh(lbl, COL_TEXT);
    lv_label_set_text(lbl, "设备未激活");
    lv_obj_align(lbl, LV_ALIGN_TOP_MID, 0, 0);

    lbl = lv_label_create(card);
    style_zh(lbl, COL_HINT);
    lv_obj_set_width(lbl, 464);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(lbl, "请先完成设备激活后再使用聊天。");
    lv_obj_align(lbl, LV_ALIGN_CENTER, 0, has ? -24 : 0);

    if (has) {
        snprintf(buf, sizeof(buf), "验证码: %s", code);
        lbl = lv_label_create(card);
        style_zh(lbl, COL_CONN);
        lv_label_set_text(lbl, buf);
        lv_obj_align(lbl, LV_ALIGN_BOTTOM_MID, 0, -88);
    }

    btn = lv_button_create(card);
    lv_obj_set_size(btn, 200, 64);
    lv_obj_align(btn, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(COL_BTN), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(btn, 16, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_add_event_cb(btn, on_back, LV_EVENT_CLICKED, NULL);
    lbl = lv_label_create(btn);
    style_zh(lbl, COL_LTEXT);
    lv_label_set_text(lbl, "返回");
    lv_obj_center(lbl);
}

static void sync_act(void)
{
    int block = !xzh_xiaozhi_is_active();

    if (block) {
        if (!s_act_blocked) {
            open_act();
        }
        return;
    }
    if (s_act_blocked) {
        close_act();
        xzh_kws_start();
        xzh_xiaozhi_start();
    }
}

static void on_back(lv_event_t *e)
{
    (void)e;
    xzh_chat_close();
    xzh_home_show();
}

static void on_wake(lv_event_t *e)
{
    (void)e;
    if (s_act_blocked) {
        return;
    }
    if (s_mask != NULL && !lv_obj_has_flag(s_mask, LV_OBJ_FLAG_HIDDEN)) {
        close_menu();
        return;
    }
    xzh_xiaozhi_wake();
}

static void on_emo_tap(lv_event_t *e)
{
    (void)e;
    if (s_view != VIEW_EMO || s_act_blocked) {
        return;
    }
    if (s_mask != NULL && !lv_obj_has_flag(s_mask, LV_OBJ_FLAG_HIDDEN)) {
        close_menu();
        return;
    }
    set_hidden(s_header, !lv_obj_has_flag(s_header, LV_OBJ_FLAG_HIDDEN));
}

static void on_menu_item(lv_event_t *e)
{
    int act = (int)(uintptr_t)lv_event_get_user_data(e);

    close_menu();
    if (s_act_blocked) {
        return;
    }
    switch (act) {
    case MENU_EMO:
        apply_view(VIEW_EMO);
        break;
    case MENU_CHAT:
        apply_view(VIEW_CHAT);
        break;
    case MENU_INT:
        xzh_xiaozhi_set_interrupt(!xzh_xiaozhi_get_interrupt());
        break;
    case MENU_CLR:
        clear_msgs();
        break;
    default:
        break;
    }
}

static void on_menu_btn(lv_event_t *e)
{
    (void)e;
    if (s_act_blocked) {
        return;
    }
    if (s_menu != NULL && !lv_obj_has_flag(s_menu, LV_OBJ_FLAG_HIDDEN)) {
        close_menu();
        return;
    }
    refresh_menu();
    set_hidden(s_mask, 0);
    set_hidden(s_menu, 0);
    if (s_mask) {
        lv_obj_move_foreground(s_mask);
    }
    if (s_menu) {
        lv_obj_move_foreground(s_menu);
    }
}

static void on_mask(lv_event_t *e)
{
    (void)e;
    close_menu();
}

static lv_obj_t *make_item(lv_obj_t *parent, const char *text, int act,
                          lv_obj_t **out_lbl)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_t *lbl;

    lv_obj_set_width(btn, LV_PCT(100));
    lv_obj_set_height(btn, MENU_ITEM_H);
    style_menu_item(btn, 0);
    lv_obj_add_event_cb(btn, on_menu_item, LV_EVENT_CLICKED,
                        (void *)(uintptr_t)act);
    lbl = lv_label_create(btn);
    style_zh(lbl, COL_LTEXT);
    lv_label_set_text(lbl, text);
    lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 20, 0);
    if (out_lbl) {
        *out_lbl = lbl;
    }
    return btn;
}

static void safe_emotion(const char *src)
{
    size_t i = 0;

    if (src == NULL || src[0] == '\0') {
        snprintf(s_emotion, sizeof(s_emotion), "%s", "neutral");
        return;
    }
    while (src[i] != '\0' && i + 1 < sizeof(s_emotion)) {
        unsigned char c = (unsigned char)src[i];

        if (!(isalnum(c) || c == '_' || c == '-')) {
            snprintf(s_emotion, sizeof(s_emotion), "%s", "neutral");
            return;
        }
        s_emotion[i] = (char)c;
        i++;
    }
    s_emotion[i] = '\0';
    if (s_emotion[0] == '\0') {
        snprintf(s_emotion, sizeof(s_emotion), "%s", "neutral");
    }
}

static void on_timer(lv_timer_t *t)
{
    int kind;
    int extra;
    char text[160];

    (void)t;
    sync_act();
    update_state_lbl();
    while (xzh_xiaozhi_poll_event(&kind, &extra, text, sizeof(text))) {
        if (kind == XZH_XZ_EV_STATE) {
            update_state_lbl();
        } else if (kind == XZH_XZ_EV_USER) {
            add_bubble(text, 1);
        } else if (kind == XZH_XZ_EV_ASST) {
            add_bubble(text, 0);
        } else if (kind == XZH_XZ_EV_EMOTION) {
            safe_emotion(text);
            if (s_emo_name != NULL) {
                lv_label_set_text(s_emo_name, s_emotion);
            }
        }
    }
}

void xzh_chat_close(void)
{
    xzh_kws_stop();
    xzh_xiaozhi_stop();
    s_header = NULL;
    s_state_lbl = NULL;
    s_list = NULL;
    s_hint = NULL;
    s_mask = NULL;
    s_menu = NULL;
    s_item_emo = s_item_chat = s_item_int = s_item_int_lbl = s_item_clr = NULL;
    s_emo_panel = s_emo_name = s_cap = NULL;
    s_act_mask = NULL;
    s_act_blocked = 0;
    s_last_state = -1;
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

void xzh_chat_open(void)
{
    lv_obj_t *h;
    lv_obj_t *btn;
    lv_obj_t *lbl;
    lv_obj_t *div;
    lv_obj_t *cap_box;

    xzh_chat_close();
    s_view = VIEW_CHAT;
    snprintf(s_emotion, sizeof(s_emotion), "%s", "neutral");

    s_scr = lv_obj_create(NULL);
    chrome(s_scr);
    lv_obj_set_size(s_scr, PANEL_W, PANEL_H);
    lv_obj_set_style_bg_color(s_scr, lv_color_hex(COL_BG), 0);
    lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_scr, LV_OBJ_FLAG_SCROLLABLE);

    s_list = lv_obj_create(s_scr);
    chrome(s_list);
    lv_obj_set_size(s_list, PANEL_W, PANEL_H - HEADER_H);
    lv_obj_set_pos(s_list, 0, HEADER_H);
    lv_obj_set_style_pad_hor(s_list, 18, 0);
    lv_obj_set_style_pad_top(s_list, 14, 0);
    lv_obj_set_style_pad_bottom(s_list, 32, 0);
    lv_obj_set_scrollbar_mode(s_list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_scroll_dir(s_list, LV_DIR_VER);
    lv_obj_set_flex_flow(s_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_add_flag(s_list, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_list, on_wake, LV_EVENT_CLICKED, NULL);

    s_hint = lv_label_create(s_scr);
    style_zh(s_hint, COL_HINT);
    lv_obj_set_width(s_hint, PANEL_W * 80 / 100);
    lv_label_set_long_mode(s_hint, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(s_hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(s_hint, "快来和我聊天吧\n用 \"你好博通\" 唤醒我");
    lv_obj_align(s_hint, LV_ALIGN_TOP_MID, 0, HEADER_H + (PANEL_H - HEADER_H) / 2 - 40);
    lv_obj_add_flag(s_hint, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_hint, on_wake, LV_EVENT_CLICKED, NULL);

    s_emo_panel = lv_obj_create(s_scr);
    chrome(s_emo_panel);
    lv_obj_set_size(s_emo_panel, PANEL_W, PANEL_H);
    lv_obj_set_style_bg_color(s_emo_panel, lv_color_hex(COL_BG), 0);
    lv_obj_set_style_bg_opa(s_emo_panel, LV_OPA_COVER, 0);
    lv_obj_add_flag(s_emo_panel, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_emo_panel, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(s_emo_panel, on_emo_tap, LV_EVENT_CLICKED, NULL);
    s_emo_name = lv_label_create(s_emo_panel);
    style_zh(s_emo_name, COL_HINT);
    lv_label_set_text(s_emo_name, s_emotion);
    lv_obj_center(s_emo_name);
    cap_box = lv_obj_create(s_emo_panel);
    lv_obj_set_width(cap_box, PANEL_W - 48);
    lv_obj_set_height(cap_box, LV_SIZE_CONTENT);
    lv_obj_align(cap_box, LV_ALIGN_BOTTOM_MID, 0, -36);
    lv_obj_set_style_bg_color(cap_box, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(cap_box, LV_OPA_40, 0);
    lv_obj_set_style_radius(cap_box, 16, 0);
    lv_obj_set_style_border_width(cap_box, 0, 0);
    lv_obj_set_style_pad_hor(cap_box, 16, 0);
    lv_obj_set_style_pad_ver(cap_box, 10, 0);
    lv_obj_add_flag(cap_box, LV_OBJ_FLAG_HIDDEN);
    s_cap = lv_label_create(cap_box);
    style_zh(s_cap, COL_TEXT);
    lv_obj_set_width(s_cap, LV_PCT(100));
    lv_label_set_long_mode(s_cap, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(s_cap, LV_TEXT_ALIGN_CENTER, 0);

    h = lv_obj_create(s_scr);
    s_header = h;
    chrome(h);
    lv_obj_add_flag(h, LV_OBJ_FLAG_FLOATING);
    lv_obj_set_size(h, PANEL_W, HEADER_H);
    lv_obj_set_style_bg_color(h, lv_color_hex(COL_HDR), 0);
    lv_obj_set_style_bg_opa(h, LV_OPA_COVER, 0);
    lv_obj_remove_flag(h, LV_OBJ_FLAG_SCROLLABLE);

    div = lv_obj_create(h);
    chrome(div);
    lv_obj_set_size(div, PANEL_W, 1);
    lv_obj_align(div, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_color(div, lv_color_hex(COL_DIV), 0);
    lv_obj_set_style_bg_opa(div, LV_OPA_COVER, 0);

    btn = lv_button_create(h);
    lv_obj_set_size(btn, BACK_SZ, BACK_SZ);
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
    lv_label_set_text(lbl, "聊天");
    lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 16 + BACK_SZ + 12, 0);

    s_state_lbl = lv_label_create(h);
    style_zh(s_state_lbl, COL_IDLE);
    lv_label_set_text(s_state_lbl, "待唤醒");
    lv_obj_align_to(s_state_lbl, lbl, LV_ALIGN_OUT_RIGHT_MID, 12, 0);

    btn = lv_button_create(h);
    lv_obj_set_size(btn, BACK_SZ, BACK_SZ);
    lv_obj_align(btn, LV_ALIGN_RIGHT_MID, -16, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_color(btn, lv_color_white(), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(btn, LV_OPA_20, LV_STATE_PRESSED);
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_add_event_cb(btn, on_menu_btn, LV_EVENT_CLICKED, NULL);
    lbl = lv_label_create(btn);
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(lbl, lv_color_white(), 0);
    lv_label_set_text(lbl, LV_SYMBOL_LIST);
    lv_obj_center(lbl);

    s_mask = lv_obj_create(s_scr);
    chrome(s_mask);
    lv_obj_add_flag(s_mask, LV_OBJ_FLAG_FLOATING);
    lv_obj_set_size(s_mask, PANEL_W, PANEL_H);
    lv_obj_set_style_bg_opa(s_mask, LV_OPA_TRANSP, 0);
    lv_obj_add_flag(s_mask, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_mask, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(s_mask, on_mask, LV_EVENT_CLICKED, NULL);

    s_menu = lv_obj_create(s_scr);
    lv_obj_add_flag(s_menu, LV_OBJ_FLAG_FLOATING);
    lv_obj_set_size(s_menu, MENU_W, LV_SIZE_CONTENT);
    lv_obj_align(s_menu, LV_ALIGN_TOP_RIGHT, -16, HEADER_H + 4);
    lv_obj_set_style_bg_color(s_menu, lv_color_hex(COL_MENU), 0);
    lv_obj_set_style_bg_opa(s_menu, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_menu, 16, 0);
    lv_obj_set_style_border_color(s_menu, lv_color_hex(COL_BTN_BD), 0);
    lv_obj_set_style_border_width(s_menu, 1, 0);
    lv_obj_set_style_pad_all(s_menu, 8, 0);
    lv_obj_set_style_pad_row(s_menu, 6, 0);
    lv_obj_set_flex_flow(s_menu, LV_FLEX_FLOW_COLUMN);
    lv_obj_remove_flag(s_menu, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_menu, LV_OBJ_FLAG_HIDDEN);
    s_item_emo = make_item(s_menu, "表情", MENU_EMO, NULL);
    s_item_chat = make_item(s_menu, "聊天", MENU_CHAT, NULL);
    s_item_int = make_item(s_menu, "打断:关", MENU_INT, &s_item_int_lbl);
    s_item_clr = make_item(s_menu, "清空", MENU_CLR, NULL);
    refresh_menu();

    s_timer = lv_timer_create(on_timer, 200, NULL);
    lv_screen_load(s_scr);

    if (!xzh_xiaozhi_is_active()) {
        open_act();
    } else {
        xzh_kws_start();
        xzh_xiaozhi_start();
    }
    s_last_state = -1;
    update_state_lbl();
}
