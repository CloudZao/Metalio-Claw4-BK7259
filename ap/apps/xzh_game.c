/*
 * Page-2 2048, matched to the ESP32 Game2048 screen.
 * Swipe the board. Best score stays for this boot only.
 */
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#include "lvgl.h"
#include "xzh_game.h"
#include "xzh_home.h"
#include "xzh_font.h"

#define SCR_W      720
#define SCR_H      720
#define MARGIN_X   20
#define HEADER_Y   20
#define HEADER_H   80
#define BOARD_SIZE 552
#define BOARD_X    ((SCR_W - BOARD_SIZE) / 2)
#define BOARD_Y    (HEADER_Y + HEADER_H + 10)
#define FOOTER_Y   (SCR_H - 25 - 14)
#define GRID_N     4
#define PAD        12
#define GAP        12
#define CELL_SIZE  ((BOARD_SIZE - 2 * PAD - 3 * GAP) / GRID_N)
#define SWIPE_TH   40

static uint16_t s_grid[GRID_N][GRID_N];
static uint32_t s_score;
static uint32_t s_best;
static int s_over;
static int s_won;
static int s_win_off;
static int s_seeded;

static lv_obj_t *s_scr;
static lv_obj_t *s_score_val;
static lv_obj_t *s_best_val;
static lv_obj_t *s_cells[GRID_N][GRID_N];
static lv_obj_t *s_labels[GRID_N][GRID_N];
static lv_obj_t *s_overlay;
static lv_obj_t *s_overlay_msg;
static lv_point_t s_press;
static int s_pressing;

static int iabs(int v)
{
    return v < 0 ? -v : v;
}

static uint32_t tile_bg(uint16_t v)
{
    switch (v) {
    case 0: return 0xcdc1b4;
    case 2: return 0xeee4da;
    case 4: return 0xede0c8;
    case 8: return 0xf2b179;
    case 16: return 0xf59563;
    case 32: return 0xf67c5f;
    case 64: return 0xf65e3b;
    case 128: return 0xedcf72;
    case 256: return 0xedcc61;
    case 512: return 0xedc850;
    case 1024: return 0xedc53f;
    case 2048: return 0xedc22e;
    default: return 0x3c3a32;
    }
}

static uint32_t tile_fg(uint16_t v)
{
    return v <= 4 ? 0x776e65 : 0xf9f6f2;
}

static int cell_px(int idx)
{
    return PAD + idx * (CELL_SIZE + GAP);
}

static int grid_empty(void)
{
    int r;
    int c;

    for (r = 0; r < GRID_N; r++) {
        for (c = 0; c < GRID_N; c++) {
            if (s_grid[r][c] == 0) {
                return 1;
            }
        }
    }
    return 0;
}

static int grid_merge(void)
{
    int r;
    int c;

    for (r = 0; r < GRID_N; r++) {
        for (c = 0; c < GRID_N; c++) {
            uint16_t v = s_grid[r][c];

            if (v == 0) {
                continue;
            }
            if (c + 1 < GRID_N && s_grid[r][c + 1] == v) {
                return 1;
            }
            if (r + 1 < GRID_N && s_grid[r + 1][c] == v) {
                return 1;
            }
        }
    }
    return 0;
}

static void spawn_tile(void)
{
    int empties[16];
    int n = 0;
    int r;
    int c;
    int pick;

    for (r = 0; r < GRID_N; r++) {
        for (c = 0; c < GRID_N; c++) {
            if (s_grid[r][c] == 0) {
                empties[n++] = r * GRID_N + c;
            }
        }
    }
    if (n == 0) {
        return;
    }
    pick = empties[rand() % n];
    s_grid[pick / GRID_N][pick % GRID_N] = (rand() % 10 < 9) ? 2 : 4;
}

static int move_line(uint16_t line[4], uint32_t *add)
{
    uint16_t orig[4];
    int w = 0;
    int i;

    memcpy(orig, line, sizeof(orig));
    for (i = 0; i < 4; i++) {
        if (line[i] != 0) {
            line[w++] = line[i];
        }
    }
    while (w < 4) {
        line[w++] = 0;
    }
    for (i = 0; i < 3; i++) {
        if (line[i] != 0 && line[i] == line[i + 1]) {
            int j;

            line[i] = (uint16_t)(line[i] * 2);
            *add += line[i];
            for (j = i + 1; j < 3; j++) {
                line[j] = line[j + 1];
            }
            line[3] = 0;
            i--;
        }
    }
    w = 0;
    for (i = 0; i < 4; i++) {
        if (line[i] != 0) {
            line[w++] = line[i];
        }
    }
    while (w < 4) {
        line[w++] = 0;
    }
    return memcmp(orig, line, sizeof(orig)) != 0;
}

static int move_left(void)
{
    int moved = 0;
    uint32_t add = 0;
    int r;

    for (r = 0; r < GRID_N; r++) {
        uint16_t line[4];

        memcpy(line, s_grid[r], sizeof(line));
        if (move_line(line, &add)) {
            moved = 1;
            memcpy(s_grid[r], line, sizeof(line));
        }
    }
    s_score += add;
    return moved;
}

static int move_right(void)
{
    int moved = 0;
    uint32_t add = 0;
    int r;

    for (r = 0; r < GRID_N; r++) {
        uint16_t line[4];
        int c;

        line[0] = s_grid[r][3];
        line[1] = s_grid[r][2];
        line[2] = s_grid[r][1];
        line[3] = s_grid[r][0];
        if (move_line(line, &add)) {
            moved = 1;
            for (c = 0; c < GRID_N; c++) {
                s_grid[r][c] = line[3 - c];
            }
        }
    }
    s_score += add;
    return moved;
}

static int move_up(void)
{
    int moved = 0;
    uint32_t add = 0;
    int c;

    for (c = 0; c < GRID_N; c++) {
        uint16_t line[4];
        int r;

        line[0] = s_grid[0][c];
        line[1] = s_grid[1][c];
        line[2] = s_grid[2][c];
        line[3] = s_grid[3][c];
        if (move_line(line, &add)) {
            moved = 1;
            for (r = 0; r < GRID_N; r++) {
                s_grid[r][c] = line[r];
            }
        }
    }
    s_score += add;
    return moved;
}

static int move_down(void)
{
    int moved = 0;
    uint32_t add = 0;
    int c;

    for (c = 0; c < GRID_N; c++) {
        uint16_t line[4];
        int r;

        line[0] = s_grid[3][c];
        line[1] = s_grid[2][c];
        line[2] = s_grid[1][c];
        line[3] = s_grid[0][c];
        if (move_line(line, &add)) {
            moved = 1;
            for (r = 0; r < GRID_N; r++) {
                s_grid[r][c] = line[3 - r];
            }
        }
    }
    s_score += add;
    return moved;
}

static void paint(void)
{
    char buf[16];
    int r;
    int c;

    if (s_score_val == NULL) {
        return;
    }
    snprintf(buf, sizeof(buf), "%u", (unsigned)s_score);
    lv_label_set_text(s_score_val, buf);
    snprintf(buf, sizeof(buf), "%u", (unsigned)s_best);
    lv_label_set_text(s_best_val, buf);
    for (r = 0; r < GRID_N; r++) {
        for (c = 0; c < GRID_N; c++) {
            uint16_t v = s_grid[r][c];
            lv_obj_t *cell = s_cells[r][c];
            lv_obj_t *lbl = s_labels[r][c];

            lv_obj_set_style_bg_color(cell, lv_color_hex(tile_bg(v)), LV_PART_MAIN);
            if (v == 0) {
                lv_label_set_text(lbl, "");
                lv_obj_add_flag(lbl, LV_OBJ_FLAG_HIDDEN);
            } else {
                snprintf(buf, sizeof(buf), "%u", (unsigned)v);
                lv_label_set_text(lbl, buf);
                lv_obj_remove_flag(lbl, LV_OBJ_FLAG_HIDDEN);
                lv_obj_set_style_text_color(lbl, lv_color_hex(tile_fg(v)), LV_PART_MAIN);
                lv_obj_set_style_text_font(lbl,
                    v >= 1024 ? &lv_font_montserrat_16 : &lv_font_montserrat_24,
                    LV_PART_MAIN);
            }
        }
    }
}

static void show_overlay(const char *msg)
{
    lv_label_set_text(s_overlay_msg, msg);
    lv_obj_remove_flag(s_overlay, LV_OBJ_FLAG_HIDDEN);
}

static void hide_overlay(void)
{
    lv_obj_add_flag(s_overlay, LV_OBJ_FLAG_HIDDEN);
}

static void refresh_after(void)
{
    paint();
    if (s_over) {
        show_overlay("游戏结束!\n点击继续");
    } else if (s_won && !s_win_off) {
        show_overlay("你赢了 2048!\n继续玩或点这里");
    }
}

static void check_end(void)
{
    int r;
    int c;

    if (s_score > s_best) {
        s_best = s_score;
    }
    if (!s_won) {
        for (r = 0; r < GRID_N; r++) {
            for (c = 0; c < GRID_N; c++) {
                if (s_grid[r][c] >= 2048) {
                    s_won = 1;
                }
            }
        }
    }
    if (!grid_empty() && !grid_merge()) {
        s_over = 1;
    }
}

static int do_move(int (*fn)(void))
{
    if (s_over) {
        return 0;
    }
    if (!fn()) {
        return 0;
    }
    spawn_tile();
    check_end();
    refresh_after();
    return 1;
}

static void game_reset(void)
{
    if (!s_seeded) {
        srand((unsigned)lv_tick_get());
        s_seeded = 1;
    }
    s_score = 0;
    s_over = 0;
    s_won = 0;
    s_win_off = 0;
    memset(s_grid, 0, sizeof(s_grid));
    spawn_tile();
    spawn_tile();
    hide_overlay();
    refresh_after();
}

static void on_board(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *indev = lv_indev_active();
    lv_point_t rel;
    int dx;
    int dy;

    if (indev == NULL || s_scr == NULL) {
        return;
    }
    if (code == LV_EVENT_PRESSED) {
        lv_indev_get_point(indev, &s_press);
        s_pressing = 1;
        return;
    }
    if (code != LV_EVENT_RELEASED || !s_pressing) {
        return;
    }
    lv_indev_get_point(indev, &rel);
    s_pressing = 0;
    dx = rel.x - s_press.x;
    dy = rel.y - s_press.y;
    if (iabs(dx) < SWIPE_TH && iabs(dy) < SWIPE_TH) {
        return;
    }
    if (iabs(dx) > iabs(dy)) {
        do_move(dx > 0 ? move_right : move_left);
    } else {
        do_move(dy > 0 ? move_down : move_up);
    }
}

static void on_new(lv_event_t *e)
{
    (void)e;
    game_reset();
}

static void on_overlay(lv_event_t *e)
{
    (void)e;
    if (s_over) {
        game_reset();
    } else if (s_won) {
        s_win_off = 1;
        hide_overlay();
    }
}

static void on_back(lv_event_t *e)
{
    (void)e;
    xzh_game_close();
    xzh_home_show();
}

static lv_obj_t *score_box(lv_obj_t *parent, const char *title, lv_obj_t **value, int x)
{
    lv_obj_t *box = lv_obj_create(parent);
    lv_obj_t *t;

    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(box, 120, 64);
    lv_obj_set_pos(box, x, HEADER_Y + 8);
    lv_obj_set_style_radius(box, 6, LV_PART_MAIN);
    lv_obj_set_style_bg_color(box, lv_color_hex(0xbbada0), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(box, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(box, 6, LV_PART_MAIN);

    t = lv_label_create(box);
    lv_label_set_text(t, title);
    lv_obj_set_style_text_font(t, xzh_font_zh(), LV_PART_MAIN);
    lv_obj_set_style_text_color(t, lv_color_hex(0xeee4da), LV_PART_MAIN);
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 0);

    *value = lv_label_create(box);
    lv_label_set_text(*value, "0");
    lv_obj_set_style_text_font(*value, &lv_font_montserrat_24, LV_PART_MAIN);
    lv_obj_set_style_text_color(*value, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_align(*value, LV_ALIGN_BOTTOM_MID, 0, 0);
    return box;
}

static lv_obj_t *text_btn(lv_obj_t *parent, const char *text, int x, int w, uint32_t bg,
                          lv_event_cb_t cb)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_t *lbl;

    lv_obj_set_size(btn, w, 38);
    lv_obj_set_pos(btn, x, HEADER_Y + 38);
    lv_obj_set_style_bg_color(btn, lv_color_hex(bg), LV_PART_MAIN);
    lv_obj_set_style_radius(btn, 6, LV_PART_MAIN);
    lv_obj_set_style_shadow_width(btn, 0, LV_PART_MAIN);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    lbl = lv_label_create(btn);
    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_font(lbl, xzh_font_zh(), LV_PART_MAIN);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xf9f6f2), LV_PART_MAIN);
    lv_obj_center(lbl);
    return btn;
}

void xzh_game_close(void)
{
    s_pressing = 0;
    if (s_scr != NULL) {
        lv_obj_t *scr = s_scr;

        s_scr = NULL;
        s_score_val = NULL;
        s_best_val = NULL;
        s_overlay = NULL;
        s_overlay_msg = NULL;
        lv_obj_delete(scr);
    }
}

void xzh_game_open(void)
{
    lv_obj_t *title;
    lv_obj_t *hint;
    lv_obj_t *board;
    int r;
    int c;

    xzh_game_close();
    s_scr = lv_obj_create(NULL);
    lv_obj_remove_flag(s_scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_scr, lv_color_hex(0xfaf8ef), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_scr, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_scr, 0, LV_PART_MAIN);

    title = lv_label_create(s_scr);
    lv_label_set_text(title, "2048");
    lv_obj_set_style_text_font(title, &lv_font_montserrat_24, LV_PART_MAIN);
    lv_obj_set_style_text_color(title, lv_color_hex(0x776e65), LV_PART_MAIN);
    lv_obj_set_pos(title, MARGIN_X, HEADER_Y + 4);

    score_box(s_scr, "分数", &s_score_val, SCR_W - MARGIN_X - 120 * 2 - 10);
    score_box(s_scr, "最高", &s_best_val, SCR_W - MARGIN_X - 120);
    text_btn(s_scr, "新游戏", MARGIN_X, 120, 0x8f7a66, on_new);
    text_btn(s_scr, "返回", MARGIN_X + 130, 90, 0xa39489, on_back);

    board = lv_obj_create(s_scr);
    lv_obj_remove_flag(board, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(board, BOARD_SIZE, BOARD_SIZE);
    lv_obj_set_pos(board, BOARD_X, BOARD_Y);
    lv_obj_set_style_radius(board, 10, LV_PART_MAIN);
    lv_obj_set_style_bg_color(board, lv_color_hex(0xbbada0), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(board, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(board, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(board, 0, LV_PART_MAIN);
    lv_obj_add_flag(board, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(board, on_board, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(board, on_board, LV_EVENT_RELEASED, NULL);

    for (r = 0; r < GRID_N; r++) {
        for (c = 0; c < GRID_N; c++) {
            lv_obj_t *cell = lv_obj_create(board);
            lv_obj_t *lbl;

            s_cells[r][c] = cell;
            lv_obj_remove_flag(cell, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_clear_flag(cell, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_set_size(cell, CELL_SIZE, CELL_SIZE);
            lv_obj_set_pos(cell, cell_px(c), cell_px(r));
            lv_obj_set_style_radius(cell, 6, LV_PART_MAIN);
            lv_obj_set_style_bg_color(cell, lv_color_hex(0xcdc1b4), LV_PART_MAIN);
            lv_obj_set_style_bg_opa(cell, LV_OPA_COVER, LV_PART_MAIN);
            lv_obj_set_style_border_width(cell, 0, LV_PART_MAIN);
            lbl = lv_label_create(cell);
            s_labels[r][c] = lbl;
            lv_obj_set_style_text_font(lbl, &lv_font_montserrat_24, LV_PART_MAIN);
            lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
            lv_obj_center(lbl);
            lv_obj_clear_flag(lbl, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_flag(lbl, LV_OBJ_FLAG_HIDDEN);
        }
    }

    hint = lv_label_create(s_scr);
    lv_label_set_text(hint, "在棋盘上滑动：上下左右移动方块");
    lv_obj_set_style_text_font(hint, xzh_font_zh(), LV_PART_MAIN);
    lv_obj_set_style_text_color(hint, lv_color_hex(0x776e65), LV_PART_MAIN);
    lv_obj_set_width(hint, SCR_W - 2 * MARGIN_X);
    lv_obj_set_pos(hint, MARGIN_X, FOOTER_Y);

    s_overlay = lv_obj_create(s_scr);
    lv_obj_remove_flag(s_overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(s_overlay, BOARD_SIZE, BOARD_SIZE);
    lv_obj_set_pos(s_overlay, BOARD_X, BOARD_Y);
    lv_obj_set_style_bg_color(s_overlay, lv_color_hex(0x000000), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_overlay, LV_OPA_60, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_overlay, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(s_overlay, 10, LV_PART_MAIN);
    lv_obj_add_flag(s_overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_overlay, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(s_overlay, on_overlay, LV_EVENT_CLICKED, NULL);
    s_overlay_msg = lv_label_create(s_overlay);
    lv_obj_set_style_text_font(s_overlay_msg, xzh_font_zh(), LV_PART_MAIN);
    lv_obj_set_style_text_color(s_overlay_msg, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_set_style_text_align(s_overlay_msg, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_set_width(s_overlay_msg, BOARD_SIZE - 40);
    lv_label_set_long_mode(s_overlay_msg, LV_LABEL_LONG_WRAP);
    lv_obj_center(s_overlay_msg);

    lv_screen_load(s_scr);
    game_reset();
}
