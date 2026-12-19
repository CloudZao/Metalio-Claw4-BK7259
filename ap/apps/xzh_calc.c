/*
 * Page-2 计算器, matched to the ESP32 Calculator screen.
 * Right-swipe on the header or the number area returns home.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lvgl.h"
#include "xzh_calc.h"
#include "xzh_home.h"
#include "xzh_font.h"

#define PANEL 720
#define PAD 16
#define HEADER_H 80
#define HIST_H 40
#define DISP_H 120
#define GRID_Y (HEADER_H + HIST_H + DISP_H)
#define GRID_H (PANEL - GRID_Y - PAD)

#define ACT_DIGIT 0
#define ACT_DOT 1
#define ACT_CLEAR 2
#define ACT_SIGN 3
#define ACT_PCT 4
#define ACT_ADD 5
#define ACT_SUB 6
#define ACT_MUL 7
#define ACT_DIV 8
#define ACT_EQ 9

#define STY_DIGIT 0
#define STY_FUNC 1
#define STY_OP 2

typedef struct {
    const char *label;
    int action;
    char digit;
    int row;
    int col;
    int cspan;
    int style;
} key_t;

static const key_t s_keys[] = {
    {"AC",  ACT_CLEAR, 0,   0, 0, 1, STY_FUNC},
    {"+/-", ACT_SIGN,  0,   0, 1, 1, STY_FUNC},
    {"%",   ACT_PCT,   0,   0, 2, 1, STY_FUNC},
    {"/",   ACT_DIV,   0,   0, 3, 1, STY_OP},
    {"7",   ACT_DIGIT, '7', 1, 0, 1, STY_DIGIT},
    {"8",   ACT_DIGIT, '8', 1, 1, 1, STY_DIGIT},
    {"9",   ACT_DIGIT, '9', 1, 2, 1, STY_DIGIT},
    {"x",   ACT_MUL,   0,   1, 3, 1, STY_OP},
    {"4",   ACT_DIGIT, '4', 2, 0, 1, STY_DIGIT},
    {"5",   ACT_DIGIT, '5', 2, 1, 1, STY_DIGIT},
    {"6",   ACT_DIGIT, '6', 2, 2, 1, STY_DIGIT},
    {"-",   ACT_SUB,   0,   2, 3, 1, STY_OP},
    {"1",   ACT_DIGIT, '1', 3, 0, 1, STY_DIGIT},
    {"2",   ACT_DIGIT, '2', 3, 1, 1, STY_DIGIT},
    {"3",   ACT_DIGIT, '3', 3, 2, 1, STY_DIGIT},
    {"+",   ACT_ADD,   0,   3, 3, 1, STY_OP},
    {"0",   ACT_DIGIT, '0', 4, 0, 2, STY_DIGIT},
    {".",   ACT_DOT,   0,   4, 2, 1, STY_DIGIT},
    {"=",   ACT_EQ,    0,   4, 3, 1, STY_OP},
};

static lv_obj_t *s_scr;
static lv_obj_t *s_hist;
static lv_obj_t *s_disp;
static lv_coord_t s_cols[5];
static lv_coord_t s_rows[6];

static double s_acc;
static int s_has_acc;
static char s_input[24];
static int s_op;
static int s_just_eq;
static int s_error;
static int s_track;
static int s_sx;
static int s_sy;

static int num_bad(double v)
{
    return v != v || v > 1.0e300 || v < -1.0e300;
}

static void fmt_num(double v, char *out, size_t n)
{
    if (num_bad(v)) {
        snprintf(out, n, "错误");
        return;
    }
    snprintf(out, n, "%.12g", v);
}

static double parse_input(void)
{
    if (s_input[0] == '\0' || (s_input[0] == '-' && s_input[1] == '\0')) {
        return 0.0;
    }
    return strtod(s_input, NULL);
}

static void reset_state(void)
{
    s_acc = 0;
    s_has_acc = 0;
    s_input[0] = '\0';
    s_op = 0;
    s_just_eq = 0;
    s_error = 0;
}

static double apply_op(double a, double b, int op)
{
    if (op == '+') {
        return a + b;
    }
    if (op == '-') {
        return a - b;
    }
    if (op == '*') {
        return a * b;
    }
    if (op == '/') {
        return (b == 0.0) ? 1.0e308 : (a / b);
    }
    return b;
}

static void on_digit(char d)
{
    size_t len;

    if (s_error || s_just_eq) {
        reset_state();
    }
    len = strlen(s_input);
    if (len >= sizeof(s_input) - 2) {
        return;
    }
    if (len == 0 || (len == 1 && s_input[0] == '0')) {
        s_input[0] = d;
        s_input[1] = '\0';
        return;
    }
    s_input[len] = d;
    s_input[len + 1] = '\0';
}

static void on_dot(void)
{
    size_t len;

    if (s_error || s_just_eq) {
        reset_state();
    }
    len = strlen(s_input);
    if (len >= sizeof(s_input) - 2) {
        return;
    }
    if (len == 0) {
        snprintf(s_input, sizeof(s_input), "0.");
        return;
    }
    if (strchr(s_input, '.') != NULL) {
        return;
    }
    s_input[len] = '.';
    s_input[len + 1] = '\0';
}

static void on_sign(void)
{
    size_t len;

    if (s_error) {
        return;
    }
    if (s_input[0] == '\0') {
        if (s_has_acc) {
            fmt_num(-s_acc, s_input, sizeof(s_input));
            s_has_acc = 0;
            s_op = 0;
            s_just_eq = 0;
        }
        return;
    }
    if (s_input[0] == '-') {
        memmove(s_input, s_input + 1, strlen(s_input));
        return;
    }
    len = strlen(s_input);
    if (len >= sizeof(s_input) - 2) {
        return;
    }
    memmove(s_input + 1, s_input, len + 1);
    s_input[0] = '-';
}

static void on_pct(void)
{
    double v;

    if (s_error) {
        return;
    }
    v = (s_input[0] != '\0') ? parse_input() : (s_has_acc ? s_acc : 0.0);
    fmt_num(v / 100.0, s_input, sizeof(s_input));
    s_just_eq = 0;
}

static void on_op(int op)
{
    double r;

    if (s_error) {
        return;
    }
    if (s_input[0] != '\0') {
        if (!s_has_acc) {
            s_acc = parse_input();
            s_has_acc = 1;
        } else if (!s_just_eq) {
            r = apply_op(s_acc, parse_input(), s_op);
            if (num_bad(r)) {
                s_error = 1;
                return;
            }
            s_acc = r;
        }
    }
    s_op = op;
    s_input[0] = '\0';
    s_just_eq = 0;
}

static void on_eq(void)
{
    double r;

    if (s_error || !s_has_acc || s_op == 0 || s_input[0] == '\0') {
        return;
    }
    r = apply_op(s_acc, parse_input(), s_op);
    if (num_bad(r)) {
        s_error = 1;
        return;
    }
    fmt_num(r, s_input, sizeof(s_input));
    s_acc = 0;
    s_has_acc = 0;
    s_op = 0;
    s_just_eq = 1;
}

static void refresh(void)
{
    char acc[24];
    char buf[40];
    const char *op = "?";

    if (s_disp == NULL) {
        return;
    }
    if (s_error) {
        lv_obj_set_style_text_font(s_disp, xzh_font_zh(), 0);
        lv_label_set_text(s_hist, "");
        lv_label_set_text(s_disp, "错误");
        return;
    }
    lv_obj_set_style_text_font(s_disp, &lv_font_montserrat_24, 0);
    if (s_has_acc && s_op != 0) {
        fmt_num(s_acc, acc, sizeof(acc));
        if (s_op == '+') {
            op = "+";
        } else if (s_op == '-') {
            op = "-";
        } else if (s_op == '*') {
            op = "x";
        } else if (s_op == '/') {
            op = "/";
        }
        snprintf(buf, sizeof(buf), "%s %s", acc, op);
        lv_label_set_text(s_hist, buf);
    } else {
        lv_label_set_text(s_hist, "");
    }
    if (s_input[0] != '\0') {
        lv_label_set_text(s_disp, s_input);
    } else if (s_has_acc) {
        fmt_num(s_acc, acc, sizeof(acc));
        lv_label_set_text(s_disp, acc);
    } else {
        lv_label_set_text(s_disp, "0");
    }
}

static void on_key(lv_event_t *e)
{
    const key_t *key = lv_event_get_user_data(e);

    if (key == NULL) {
        return;
    }
    switch (key->action) {
    case ACT_DIGIT:
        on_digit(key->digit);
        break;
    case ACT_DOT:
        on_dot();
        break;
    case ACT_CLEAR:
        reset_state();
        break;
    case ACT_SIGN:
        on_sign();
        break;
    case ACT_PCT:
        on_pct();
        break;
    case ACT_ADD:
        on_op('+');
        break;
    case ACT_SUB:
        on_op('-');
        break;
    case ACT_MUL:
        on_op('*');
        break;
    case ACT_DIV:
        on_op('/');
        break;
    case ACT_EQ:
        on_eq();
        break;
    default:
        break;
    }
    refresh();
}

static void leave(void)
{
    xzh_calc_close();
    xzh_home_show();
}

static void on_press(lv_event_t *e)
{
    lv_point_t p;

    if (lv_event_get_target(e) != s_scr || lv_indev_active() == NULL) {
        return;
    }
    lv_indev_get_point(lv_indev_active(), &p);
    s_sx = p.x;
    s_sy = p.y;
    s_track = 1;
}

static void on_release(lv_event_t *e)
{
    lv_point_t p;
    int dx;
    int dy;

    if (!s_track || lv_event_get_target(e) != s_scr || lv_indev_active() == NULL) {
        s_track = 0;
        return;
    }
    s_track = 0;
    lv_indev_get_point(lv_indev_active(), &p);
    dx = p.x - s_sx;
    dy = p.y - s_sy;
    if (dy < 0) {
        dy = -dy;
    }
    if (dx > 80 && dy < 80) {
        leave();
    }
}

static void paint_key(lv_obj_t *grid, const key_t *key)
{
    lv_obj_t *btn;
    lv_obj_t *lbl;
    uint32_t bg;
    uint32_t pressed;
    uint32_t fg;

    if (key->style == STY_FUNC) {
        bg = 0xA5A5A5;
        pressed = 0xD0D0D0;
        fg = 0x1A1A1A;
    } else if (key->style == STY_OP) {
        bg = 0xFF9500;
        pressed = 0xFFB04D;
        fg = 0xFFFFFF;
    } else {
        bg = 0x333333;
        pressed = 0x595959;
        fg = 0xFFFFFF;
    }
    btn = lv_button_create(grid);
    lv_obj_set_grid_cell(btn, LV_GRID_ALIGN_STRETCH, key->col, key->cspan,
                         LV_GRID_ALIGN_STRETCH, key->row, 1);
    lv_obj_set_style_bg_color(btn, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(pressed), LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_add_event_cb(btn, on_key, LV_EVENT_CLICKED, (void *)key);
    lbl = lv_label_create(btn);
    lv_label_set_text(lbl, key->label);
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(fg), 0);
    lv_obj_center(lbl);
}

void xzh_calc_close(void)
{
    s_track = 0;
    if (s_scr != NULL) {
        lv_obj_t *scr = s_scr;

        s_scr = NULL;
        s_hist = NULL;
        s_disp = NULL;
        lv_obj_delete(scr);
    }
}

void xzh_calc_open(void)
{
    lv_obj_t *title;
    lv_obj_t *hint;
    lv_obj_t *grid;
    int i;

    xzh_calc_close();
    reset_state();

    s_scr = lv_obj_create(NULL);
    lv_obj_remove_style_all(s_scr);
    lv_obj_set_size(s_scr, PANEL, PANEL);
    lv_obj_set_style_bg_color(s_scr, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_scr, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_scr, on_press, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_scr, on_release, LV_EVENT_RELEASED, NULL);

    title = lv_label_create(s_scr);
    lv_obj_set_style_text_font(title, xzh_font_zh(), 0);
    lv_obj_set_style_text_color(title, lv_color_hex(0xFFFFFF), 0);
    lv_label_set_text(title, "计算器");
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, PAD + 8, PAD + 16);
    lv_obj_remove_flag(title, LV_OBJ_FLAG_CLICKABLE);

    hint = lv_label_create(s_scr);
    lv_obj_set_style_text_font(hint, xzh_font_zh(), 0);
    lv_obj_set_style_text_color(hint, lv_color_hex(0x6E6E70), 0);
    lv_label_set_text(hint, "右滑返回");
    lv_obj_align(hint, LV_ALIGN_TOP_RIGHT, -PAD - 4, PAD + 20);
    lv_obj_remove_flag(hint, LV_OBJ_FLAG_CLICKABLE);

    s_hist = lv_label_create(s_scr);
    lv_obj_set_style_text_font(s_hist, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_hist, lv_color_hex(0x9A9A9A), 0);
    lv_obj_set_style_text_align(s_hist, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_size(s_hist, PANEL - 2 * PAD, HIST_H);
    lv_obj_set_pos(s_hist, PAD, HEADER_H);
    lv_label_set_text(s_hist, "");
    lv_obj_remove_flag(s_hist, LV_OBJ_FLAG_CLICKABLE);

    s_disp = lv_label_create(s_scr);
    lv_obj_set_style_text_font(s_disp, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(s_disp, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_align(s_disp, LV_TEXT_ALIGN_RIGHT, 0);
    lv_label_set_long_mode(s_disp, LV_LABEL_LONG_SCROLL);
    lv_obj_set_size(s_disp, PANEL - 2 * PAD - 8, DISP_H);
    lv_obj_set_pos(s_disp, PAD + 4, HEADER_H + HIST_H);
    lv_label_set_text(s_disp, "0");
    lv_obj_remove_flag(s_disp, LV_OBJ_FLAG_CLICKABLE);

    for (i = 0; i < 4; i++) {
        s_cols[i] = LV_GRID_FR(1);
    }
    s_cols[4] = LV_GRID_TEMPLATE_LAST;
    for (i = 0; i < 5; i++) {
        s_rows[i] = LV_GRID_FR(1);
    }
    s_rows[5] = LV_GRID_TEMPLATE_LAST;

    grid = lv_obj_create(s_scr);
    lv_obj_remove_style_all(grid);
    lv_obj_set_size(grid, PANEL - 2 * PAD, GRID_H);
    lv_obj_set_pos(grid, PAD, GRID_Y);
    lv_obj_set_style_pad_row(grid, 12, 0);
    lv_obj_set_style_pad_column(grid, 12, 0);
    lv_obj_remove_flag(grid, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_grid_dsc_array(grid, s_cols, s_rows);
    lv_obj_set_layout(grid, LV_LAYOUT_GRID);
    for (i = 0; i < (int)(sizeof(s_keys) / sizeof(s_keys[0])); i++) {
        paint_key(grid, &s_keys[i]);
    }

    refresh();
    lv_screen_load(s_scr);
}
