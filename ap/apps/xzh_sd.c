/*
 * Page-2 SD 卡, matched to the ESP32 SdCardScreen.
 *
 * FatFS stays at /sd0. The virtual-U-disk button is cli_app_msc_up/down:
 * MSC and FatFS cannot own the card together, so the list is hidden while
 * the PC has the disk. Leaving the page drops the gadget, same as the
 * prototype's DisableIfActive. SD power is the BH1098 rail inside the
 * storage CLI; this file does not touch GPIO47.
 */
#include <stdio.h>
#include <string.h>

#include "lvgl.h"
#include "xzh_sd.h"
#include "xzh_home.h"
#include "xzh_font.h"
#include "xzh_factory.h"

#include "os/os.h"
#include "os/mem.h"
#include "bk_posix.h"
#include <components/log.h>

#define TAG "xzh_sd"
#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)

#define PANEL_W 720
#define PANEL_H 720
#define HEADER_H 90
#define SD_ROOT "/sd0"
#define SD_N 32
#define SD_NAME 96

#define COL_BG   0x0E1116
#define COL_ROW  0x152033
#define COL_TEXT 0xFFFFFF
#define COL_SUB  0x9AA4B2
#define COL_USB  0x14C8E8
#define COL_STOP 0xC44536
#define COL_OK   0x22C55E
#define COL_BAD  0xEF4444

#define JOB_LIST 0
#define JOB_USB  1

typedef struct {
    char name[SD_NAME];
    uint8_t is_dir;
    uint32_t size;
} ent_t;

typedef struct {
    int mounted;
    int msc;
    int n;
    char show[160];
    char cap[64];
    ent_t ent[SD_N];
} snap_t;

static lv_obj_t *s_scr;
static lv_obj_t *s_dot;
static lv_obj_t *s_status;
static lv_obj_t *s_cap;
static lv_obj_t *s_usb;
static lv_obj_t *s_usb_lbl;
static lv_obj_t *s_path;
static lv_obj_t *s_list;
static lv_obj_t *s_empty;
static lv_timer_t *s_timer;

static char s_cwd[160];
static beken_mutex_t s_lock;
static snap_t *s_build;
static snap_t *s_pub;
static volatile int s_seq;
static int s_seen;
static volatile int s_busy;
static volatile int s_drop;
static volatile int s_alive;
static int s_job;
static char s_job_path[160];

static void style_zh(lv_obj_t *obj, uint32_t color)
{
    lv_obj_set_style_text_font(obj, xzh_font_zh(), 0);
    lv_obj_set_style_text_color(obj, lv_color_hex(color), 0);
}

static void chrome(lv_obj_t *obj)
{
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(obj, 0, 0);
    lv_obj_set_style_pad_all(obj, 0, 0);
    lv_obj_set_style_radius(obj, 0, 0);
    lv_obj_set_style_shadow_width(obj, 0, 0);
}

static int snaps_ready(void)
{
    if (s_build == NULL) {
        s_build = psram_malloc(sizeof(snap_t));
    }
    if (s_pub == NULL) {
        s_pub = psram_malloc(sizeof(snap_t));
    }
    return s_build != NULL && s_pub != NULL;
}

static void fmt_size(uint64_t bytes, char *buf, size_t n)
{
    if (bytes >= 1024ull * 1024ull * 1024ull) {
        unsigned whole = (unsigned)(bytes / (1024ull * 1024ull * 1024ull));
        unsigned frac = (unsigned)((bytes % (1024ull * 1024ull * 1024ull)) /
                                   (10ull * 1024ull * 1024ull));
        snprintf(buf, n, "%u.%02u GB", whole, frac);
    } else if (bytes >= 1024ull * 1024ull) {
        unsigned whole = (unsigned)(bytes / (1024ull * 1024ull));
        unsigned frac = (unsigned)((bytes % (1024ull * 1024ull)) / (10ull * 1024ull));
        snprintf(buf, n, "%u.%02u MB", whole, frac);
    } else if (bytes >= 1024ull) {
        unsigned whole = (unsigned)(bytes / 1024ull);
        unsigned frac = (unsigned)(((bytes % 1024ull) * 100ull) / 1024ull);
        snprintf(buf, n, "%u.%02u KB", whole, frac);
    } else {
        snprintf(buf, n, "%lu B", (unsigned long)bytes);
    }
}

static void fill_capacity(snap_t *snap)
{
    struct statfs st;

    snap->cap[0] = '\0';
    if (!snap->mounted) {
        return;
    }
    if (bk_vfs_statfs(SD_ROOT, &st) != 0 || st.f_bsize == 0) {
        snprintf(snap->cap, sizeof(snap->cap), "容量读取失败");
        return;
    }
    {
        char free_s[24];
        char total_s[24];
        uint64_t bsize = st.f_bsize;

        fmt_size(bsize * (uint64_t)st.f_bfree, free_s, sizeof(free_s));
        fmt_size(bsize * (uint64_t)st.f_blocks, total_s, sizeof(total_s));
        snprintf(snap->cap, sizeof(snap->cap), "剩余 %s / 总容量 %s", free_s, total_s);
    }
}

static int at_root(const char *path)
{
    return strcmp(path, SD_ROOT) == 0;
}

static void show_path(snap_t *snap, const char *path)
{
    if (path == NULL || at_root(path)) {
        snprintf(snap->show, sizeof(snap->show), "/");
        return;
    }
    if (strncmp(path, SD_ROOT, strlen(SD_ROOT)) == 0) {
        snprintf(snap->show, sizeof(snap->show), "%s", path + strlen(SD_ROOT));
    } else {
        snprintf(snap->show, sizeof(snap->show), "%s", path);
    }
}

static void list_dir(snap_t *snap, const char *path)
{
    DIR *dir;
    struct dirent *ent;

    snap->n = 0;
    dir = bk_vfs_opendir(path);
    if (dir == NULL) {
        LOGE("opendir %s failed\r\n", path);
        return;
    }
    while ((ent = bk_vfs_readdir(dir)) != NULL && snap->n < SD_N) {
        ent_t *row;
        int is_dir;

        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        if (ent->d_name[0] == '\0') {
            continue;
        }
        is_dir = (ent->d_type == DT_DIR);
        row = &snap->ent[snap->n];
        snprintf(row->name, sizeof(row->name), "%s", ent->d_name);
        row->is_dir = is_dir ? 1 : 0;
        row->size = is_dir ? 0 : (uint32_t)ent->d_size;
        snap->n++;
    }
    bk_vfs_closedir(dir);

    /* Directories first, then files. */
    {
        int i;

        for (i = 0; i < snap->n; i++) {
            int j;

            if (snap->ent[i].is_dir) {
                continue;
            }
            for (j = i + 1; j < snap->n; j++) {
                ent_t swap;

                if (!snap->ent[j].is_dir) {
                    continue;
                }
                swap = snap->ent[i];
                snap->ent[i] = snap->ent[j];
                snap->ent[j] = swap;
                break;
            }
        }
    }
}

static void publish(snap_t *snap)
{
    rtos_lock_mutex(&s_lock);
    memcpy(s_pub, snap, sizeof(*snap));
    s_seq++;
    rtos_unlock_mutex(&s_lock);
}

static void sd_thread(void *arg)
{
    int kind = s_job;
    char path[160];

    (void)arg;
    snprintf(path, sizeof(path), "%s", s_job_path);

    if (kind == JOB_USB) {
        if (cli_app_msc_is_up()) {
            (void)cli_app_msc_down();
            (void)cli_app_storage_ensure_mounted();
        } else {
            (void)cli_app_msc_up();
        }
    }

    if (s_drop) {
        if (cli_app_msc_is_up()) {
            (void)cli_app_msc_down();
        }
        (void)cli_app_storage_ensure_mounted();
        s_drop = 0;
        if (!s_alive) {
            s_busy = 0;
            rtos_delete_thread(NULL);
            return;
        }
    }

    memset(s_build, 0, sizeof(*s_build));
    s_build->msc = cli_app_msc_is_up() ? 1 : 0;
    if (s_build->msc) {
        s_build->mounted = 1;
        snprintf(s_build->cap, sizeof(s_build->cap),
                 "SD 正被电脑占用，停用或弹出后可浏览");
        show_path(s_build, path);
    } else {
        s_build->mounted = (cli_app_storage_ensure_mounted() == 0) ? 1 : 0;
        show_path(s_build, path);
        if (s_build->mounted) {
            fill_capacity(s_build);
            list_dir(s_build, path[0] ? path : SD_ROOT);
        }
    }
    publish(s_build);
    if (s_drop && !s_alive) {
        if (cli_app_msc_is_up()) {
            (void)cli_app_msc_down();
        }
        (void)cli_app_storage_ensure_mounted();
        s_drop = 0;
    }
    s_busy = 0;
    rtos_delete_thread(NULL);
}

static int kick(int kind, const char *path)
{
    beken_thread_t th = NULL;

    if (s_busy || !snaps_ready()) {
        return -1;
    }
    s_busy = 1;
    s_job = kind;
    snprintf(s_job_path, sizeof(s_job_path), "%s", path ? path : SD_ROOT);
    if (rtos_create_psram_thread(&th, 5, "xzh_sd", sd_thread, 16 * 1024, NULL) != BK_OK) {
        s_busy = 0;
        return -1;
    }
    return 0;
}

static ent_t s_lv[SD_N];
static int s_lv_n;

static void paint_row(const ent_t *ent)
{
    lv_obj_t *row;
    lv_obj_t *name;
    lv_obj_t *sub;
    char size_s[24];

    row = lv_obj_create(s_list);
    chrome(row);
    lv_obj_set_width(row, LV_PCT(100));
    lv_obj_set_height(row, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(row, lv_color_hex(COL_ROW), 0);
    lv_obj_set_style_radius(row, 12, 0);
    lv_obj_set_style_pad_hor(row, 16, 0);
    lv_obj_set_style_pad_ver(row, 12, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_COLUMN);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    name = lv_label_create(row);
    style_zh(name, COL_TEXT);
    lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
    lv_obj_set_width(name, 620);
    lv_label_set_text(name, ent->name);

    sub = lv_label_create(row);
    style_zh(sub, COL_SUB);
    if (ent->is_dir) {
        lv_label_set_text(sub, "目录");
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    } else {
        fmt_size(ent->size, size_s, sizeof(size_s));
        lv_label_set_text(sub, size_s);
    }
}

static void on_enter(lv_event_t *e)
{
    uintptr_t index = (uintptr_t)lv_event_get_user_data(e);
    char next[160];

    if (s_busy || cli_app_msc_is_up()) {
        return;
    }
    if (index >= (uintptr_t)s_lv_n || !s_lv[index].is_dir) {
        return;
    }
    if (strlen(s_cwd) + 1 + strlen(s_lv[index].name) + 1 > sizeof(next)) {
        return;
    }
    snprintf(next, sizeof(next), "%s/%s", s_cwd, s_lv[index].name);
    if (kick(JOB_LIST, next) == 0) {
        snprintf(s_cwd, sizeof(s_cwd), "%s", next);
    }
}

static void apply_snap(void)
{
    snap_t snap;
    int i;

    if (s_scr == NULL || s_pub == NULL) {
        return;
    }
    rtos_lock_mutex(&s_lock);
    if (s_seq == s_seen) {
        rtos_unlock_mutex(&s_lock);
        return;
    }
    memcpy(&snap, s_pub, sizeof(snap));
    s_seen = s_seq;
    rtos_unlock_mutex(&s_lock);

    if (snap.mounted) {
        lv_obj_set_style_bg_color(s_dot, lv_color_hex(COL_OK), 0);
        lv_label_set_text(s_status, "SD卡已插入");
    } else {
        lv_obj_set_style_bg_color(s_dot, lv_color_hex(COL_BAD), 0);
        lv_label_set_text(s_status, "未检测到 SD 卡");
    }
    lv_label_set_text(s_cap, snap.cap);
    lv_label_set_text(s_path, snap.show[0] ? snap.show : "/");

    if (snap.msc) {
        lv_label_set_text(s_usb_lbl, "停用虚拟U盘");
        lv_obj_set_style_bg_color(s_usb, lv_color_hex(COL_STOP), 0);
    } else {
        lv_label_set_text(s_usb_lbl, "启用虚拟U盘");
        lv_obj_set_style_bg_color(s_usb, lv_color_hex(COL_USB), 0);
    }

    lv_obj_clean(s_list);
    if (snap.msc) {
        lv_obj_remove_flag(s_empty, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(s_empty, "SD 正被电脑占用，停用或弹出后可浏览");
        return;
    }
    if (!snap.mounted) {
        lv_obj_remove_flag(s_empty, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(s_empty, "请插入 SD 卡");
        return;
    }
    if (snap.n == 0) {
        lv_obj_remove_flag(s_empty, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(s_empty, at_root(s_cwd) ? "SD 卡内没有文件" : "此文件夹为空");
        return;
    }
    lv_obj_add_flag(s_empty, LV_OBJ_FLAG_HIDDEN);
    s_lv_n = snap.n;
    memcpy(s_lv, snap.ent, (size_t)snap.n * sizeof(s_lv[0]));
    for (i = 0; i < snap.n; i++) {
        lv_obj_t *row;
        int before = (int)lv_obj_get_child_count(s_list);

        paint_row(&snap.ent[i]);
        row = lv_obj_get_child(s_list, before);
        if (row != NULL && snap.ent[i].is_dir) {
            lv_obj_add_event_cb(row, on_enter, LV_EVENT_CLICKED,
                                (void *)(uintptr_t)i);
        }
    }
}

static void on_tick(lv_timer_t *t)
{
    (void)t;
    if (s_scr == NULL) {
        return;
    }
    apply_snap();
}

static void on_usb(lv_event_t *e)
{
    (void)e;
    if (s_scr == NULL) {
        return;
    }
    (void)kick(JOB_USB, s_cwd);
}

static void go_up(void)
{
    char next[160];
    char *slash;

    if (at_root(s_cwd)) {
        return;
    }
    snprintf(next, sizeof(next), "%s", s_cwd);
    slash = strrchr(next, '/');
    if (slash == NULL || (size_t)(slash - next) <= strlen(SD_ROOT)) {
        snprintf(next, sizeof(next), "%s", SD_ROOT);
    } else {
        *slash = '\0';
    }
    if (kick(JOB_LIST, next) == 0) {
        snprintf(s_cwd, sizeof(s_cwd), "%s", next);
    }
}

static void on_back(lv_event_t *e)
{
    (void)e;
    if (!at_root(s_cwd) && !cli_app_msc_is_up()) {
        go_up();
        return;
    }
    xzh_sd_close();
    xzh_home_show();
}

static void ui_destroy(void)
{
    if (s_timer != NULL) {
        lv_timer_delete(s_timer);
        s_timer = NULL;
    }
    if (s_scr != NULL) {
        lv_obj_t *scr = s_scr;

        s_scr = NULL;
        s_dot = NULL;
        s_status = NULL;
        s_cap = NULL;
        s_usb = NULL;
        s_usb_lbl = NULL;
        s_path = NULL;
        s_list = NULL;
        s_empty = NULL;
        lv_obj_delete(scr);
    }
    s_alive = 0;
    s_lv_n = 0;
}

void xzh_sd_close(void)
{
    int was_open = s_scr != NULL;

    ui_destroy();
    /* Only the SD page turns the gadget off. A close from another app
     * must not drop an MSC session it did not start. */
    if (was_open && cli_app_msc_is_up()) {
        s_drop = 1;
        if (!s_busy) {
            (void)kick(JOB_LIST, SD_ROOT);
        }
    }
}

void xzh_sd_open(void)
{
    lv_obj_t *header;
    lv_obj_t *btn;
    lv_obj_t *lbl;
    lv_obj_t *status_row;
    lv_obj_t *hint;

    if (s_lock == NULL) {
        if (rtos_init_mutex(&s_lock) != kNoErr) {
            return;
        }
    }
    ui_destroy();
    s_drop = 0;
    s_seen = s_seq;
    snprintf(s_cwd, sizeof(s_cwd), "%s", SD_ROOT);

    s_scr = lv_obj_create(NULL);
    chrome(s_scr);
    lv_obj_set_size(s_scr, PANEL_W, PANEL_H);
    lv_obj_set_style_bg_color(s_scr, lv_color_hex(COL_BG), 0);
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
    lv_obj_set_style_text_color(lbl, lv_color_hex(COL_TEXT), 0);
    lv_obj_center(lbl);
    lbl = lv_label_create(header);
    style_zh(lbl, COL_TEXT);
    lv_label_set_text(lbl, "SD 卡");
    lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 104, 0);

    status_row = lv_obj_create(s_scr);
    chrome(status_row);
    lv_obj_set_size(status_row, PANEL_W - 48, 36);
    lv_obj_align(status_row, LV_ALIGN_TOP_MID, 0, HEADER_H + 8);
    lv_obj_set_style_bg_opa(status_row, LV_OPA_TRANSP, 0);
    lv_obj_set_flex_flow(status_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(status_row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(status_row, 12, 0);
    s_dot = lv_obj_create(status_row);
    chrome(s_dot);
    lv_obj_set_size(s_dot, 14, 14);
    lv_obj_set_style_radius(s_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_dot, lv_color_hex(COL_BAD), 0);
    s_status = lv_label_create(status_row);
    style_zh(s_status, COL_TEXT);
    lv_label_set_text(s_status, "检测中...");

    s_cap = lv_label_create(s_scr);
    style_zh(s_cap, COL_SUB);
    lv_obj_set_width(s_cap, PANEL_W - 48);
    lv_label_set_long_mode(s_cap, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(s_cap, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(s_cap, "");
    lv_obj_align(s_cap, LV_ALIGN_TOP_MID, 0, HEADER_H + 52);

    s_usb = lv_button_create(s_scr);
    lv_obj_set_size(s_usb, LV_SIZE_CONTENT, 52);
    lv_obj_set_style_pad_hor(s_usb, 22, 0);
    lv_obj_set_style_radius(s_usb, 16, 0);
    lv_obj_set_style_bg_color(s_usb, lv_color_hex(COL_USB), 0);
    lv_obj_set_style_shadow_width(s_usb, 0, 0);
    lv_obj_align(s_usb, LV_ALIGN_TOP_LEFT, 24, HEADER_H + 108);
    lv_obj_add_event_cb(s_usb, on_usb, LV_EVENT_CLICKED, NULL);
    s_usb_lbl = lv_label_create(s_usb);
    style_zh(s_usb_lbl, COL_TEXT);
    lv_label_set_text(s_usb_lbl, "启用虚拟U盘");
    lv_obj_center(s_usb_lbl);

    hint = lv_label_create(s_scr);
    style_zh(hint, COL_SUB);
    lv_obj_set_width(hint, PANEL_W - 48);
    lv_label_set_long_mode(hint, LV_LABEL_LONG_WRAP);
    lv_label_set_text(hint, "启用后电脑可将本机识别为 U 盘");
    lv_obj_align(hint, LV_ALIGN_TOP_LEFT, 24, HEADER_H + 172);

    s_path = lv_label_create(s_scr);
    style_zh(s_path, COL_SUB);
    lv_obj_set_width(s_path, PANEL_W - 48);
    lv_label_set_long_mode(s_path, LV_LABEL_LONG_DOT);
    lv_label_set_text(s_path, "/");
    lv_obj_align(s_path, LV_ALIGN_TOP_LEFT, 24, HEADER_H + 220);

    s_list = lv_obj_create(s_scr);
    chrome(s_list);
    lv_obj_set_size(s_list, PANEL_W - 48, PANEL_H - HEADER_H - 268);
    lv_obj_align(s_list, LV_ALIGN_TOP_MID, 0, HEADER_H + 256);
    lv_obj_set_style_bg_opa(s_list, LV_OPA_TRANSP, 0);
    lv_obj_set_flex_flow(s_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_list, 10, 0);
    lv_obj_set_scrollbar_mode(s_list, LV_SCROLLBAR_MODE_AUTO);

    s_empty = lv_label_create(s_scr);
    style_zh(s_empty, COL_SUB);
    lv_obj_set_width(s_empty, PANEL_W - 80);
    lv_label_set_long_mode(s_empty, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(s_empty, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(s_empty, "检测中...");
    lv_obj_align(s_empty, LV_ALIGN_TOP_MID, 0, HEADER_H + 300);

    s_timer = lv_timer_create(on_tick, 200, NULL);
    s_alive = 1;
    lv_screen_load(s_scr);
    if (s_busy) {
        return;
    }
    if (kick(JOB_LIST, s_cwd) != 0) {
        lv_label_set_text(s_status, "未检测到 SD 卡");
        lv_label_set_text(s_empty, "请插入 SD 卡");
    }
}
