/*
 * Page-1 相机. Matched to ESP32 CameraScreen:
 * 720x600 live preview + 120px 拍照/相册 strip, album grid, right-swipe home.
 * Live preview is HPDMA crop + GPU 16-line vg_lite blit 180° to RGB565.
 * Strip is stamped onto the RGB frame. LVGL is stopped while live so HPDMA/GPU
 * are free.
 * Stills: /sd0/IMG_<ms>.jpg. GPIO47 is never driven low.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <fcntl.h>
#include <sys/stat.h>

#include "lvgl.h"
#include "xzh_cam.h"
#include "xzh_cam_jpeg.h"
#include "xzh_home.h"
#include "xzh_font.h"
#include "xzh_factory.h"

#include "os/os.h"
#include "os/mem.h"
#include "bk_posix.h"
#include "lv_vendor.h"
#include "driver/drv_tp.h"
#include "cache.h"
#include <components/log.h>

#define TAG "xzh_cam"
#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)

#define PANEL_W     720
#define PANEL_H     720
#define CAM_W       720
#define CAM_H       600
#define STRIP_H     120
#define HEADER_H    90
#define PAD         16
#define THUMB_W     220
#define THUMB_H     165
#define GALLERY_MAX 48
#define GAL_NAME    96
#define RGB_BYTES   (CAM_W * CAM_H * (int)sizeof(uint16_t))
#define STRIP_NV12  (PANEL_W * STRIP_H * 3 / 2)

#define CAP_X0 260
#define CAP_X1 460
#define CAP_Y0 620
#define CAP_Y1 700
#define GAL_X0 616
#define GAL_X1 696
#define GAL_Y0 620
#define GAL_Y1 700

#define COL_BG      0x000000
#define COL_TEXT    0xFFFFFF
#define COL_SUB     0x9A9A9A
#define COL_BTN     0x222222
#define COL_FROZEN  0xC62828
#define COL_DEL     0xE74C3C
#define COL_CARD    0x1A1A1A

enum {
    VIEW_CAM = 0,
    VIEW_GALLERY,
    VIEW_VIEWER,
};

typedef struct {
    char name[GAL_NAME];
    char path[160];
    char lv_src[176];
} gal_item_t;

extern unsigned lodepng_decode32(unsigned char **out, unsigned *w, unsigned *h,
                                 const unsigned char *in, size_t insize);

static lv_obj_t *s_scr;
static lv_obj_t *s_cam_panel;
static lv_obj_t *s_canvas;
static lv_obj_t *s_status;
static lv_obj_t *s_strip;
static lv_obj_t *s_btn_cap;
static lv_obj_t *s_btn_cap_lbl;
static lv_obj_t *s_btn_gal;
static lv_obj_t *s_gal_panel;
static lv_obj_t *s_gal_scroll;
static lv_obj_t *s_gal_empty;
static lv_obj_t *s_viewer;
static lv_obj_t *s_viewer_img;
static lv_timer_t *s_tick;
static uint16_t *s_rgb;
static lv_image_dsc_t s_canvas_dsc;
static lv_image_dsc_t s_gal_icon_dsc;
static uint16_t *s_gal_icon_px;
static int s_gal_icon_ok;
static volatile int s_frozen;
static volatile int s_save_busy;
static volatile uint32_t s_seen_seq;
static char s_status_txt[80];
static uint32_t s_status_hex;
static volatile int s_status_seq;
static int s_status_seen;
static int s_view;
static int s_track;
static lv_coord_t s_sx;
static lv_coord_t s_sy;
static gal_item_t *s_items;
static int s_nitem;
static char s_view_path[176];
static beken_thread_t s_save_th;
static uint8_t *s_strip_nv12;
static volatile int s_live;
static volatile int s_boot_stop;
static beken_thread_t s_tp_th;
static beken_thread_t s_boot_th;

static void chrome(lv_obj_t *o)
{
    lv_obj_set_style_border_width(o, 0, 0);
    lv_obj_set_style_pad_all(o, 0, 0);
    lv_obj_set_style_radius(o, 0, 0);
    lv_obj_set_style_shadow_width(o, 0, 0);
}

static void style_zh(lv_obj_t *lbl, uint32_t color)
{
    lv_obj_set_style_text_font(lbl, xzh_font_zh(), 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(color), 0);
}

static void bubble(lv_obj_t *obj)
{
    uint32_t i;
    uint32_t n;

    if (obj == NULL) {
        return;
    }
    if (lv_obj_has_flag(obj, LV_OBJ_FLAG_USER_1)) {
        return;
    }
    lv_obj_add_flag(obj, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_flag(obj, LV_OBJ_FLAG_EVENT_BUBBLE);
    n = lv_obj_get_child_count(obj);
    for (i = 0; i < n; i++) {
        bubble(lv_obj_get_child(obj, i));
    }
}

static int swipe_ignored(lv_obj_t *obj)
{
    while (obj != NULL && obj != s_scr) {
        if (lv_obj_has_flag(obj, LV_OBJ_FLAG_USER_1)) {
            return 1;
        }
        obj = lv_obj_get_parent(obj);
    }
    return 0;
}

static void set_status(const char *txt, uint32_t color)
{
    snprintf(s_status_txt, sizeof(s_status_txt), "%s", txt ? txt : "");
    s_status_hex = color;
    s_status_seq++;
}

static void fill_rgb_rect(uint16_t *rgb, int x0, int y0, int x1, int y1, uint16_t c)
{
    int y;
    int x;

    if (x0 < 0) {
        x0 = 0;
    }
    if (y0 < 0) {
        y0 = 0;
    }
    if (x1 > PANEL_W) {
        x1 = PANEL_W;
    }
    if (y1 > STRIP_H) {
        y1 = STRIP_H;
    }
    for (y = y0; y < y1; y++) {
        uint16_t *row = rgb + y * PANEL_W;

        for (x = x0; x < x1; x++) {
            row[x] = c;
        }
    }
}

static void rgb565_to_nv12_strip(const uint16_t *rgb, uint8_t *nv12)
{
    uint8_t *yplane = nv12;
    uint8_t *uvplane = nv12 + PANEL_W * STRIP_H;
    int y;
    int x;

    for (y = 0; y < STRIP_H; y += 2) {
        for (x = 0; x < PANEL_W; x += 2) {
            int yy;
            int xx;
            int us = 0;
            int vs = 0;

            for (yy = 0; yy < 2; yy++) {
                for (xx = 0; xx < 2; xx++) {
                    uint16_t p = rgb[(y + yy) * PANEL_W + (x + xx)];
                    int r = (p >> 11) << 3;
                    int g = ((p >> 5) & 0x3F) << 2;
                    int b = (p & 0x1F) << 3;
                    int Y = ((66 * r + 129 * g + 25 * b + 128) >> 8) + 16;

                    yplane[(y + yy) * PANEL_W + (x + xx)] = (uint8_t)Y;
                    us += ((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128;
                    vs += ((112 * r - 94 * g - 18 * b + 128) >> 8) + 128;
                }
            }
            uvplane[(y / 2) * PANEL_W + x]     = (uint8_t)(us / 4);
            uvplane[(y / 2) * PANEL_W + x + 1] = (uint8_t)(vs / 4);
        }
    }
}

static void draw_strip_nv12(void)
{
    uint16_t *rgb;

    if (s_strip_nv12 == NULL) {
        return;
    }
    rgb = s_rgb;
    if (rgb == NULL) {
        return;
    }
#if LV_USE_SNAPSHOT
    if (s_strip != NULL) {
        lv_draw_buf_t *db;

        lv_obj_update_layout(s_strip);
        db = lv_snapshot_take(s_strip, LV_COLOR_FORMAT_RGB565);
        if (db != NULL && db->data != NULL &&
            db->header.w >= (uint32_t)PANEL_W && db->header.h >= (uint32_t)STRIP_H) {
            int y;
            uint32_t stride = db->header.stride;

            for (y = 0; y < STRIP_H; y++) {
                memcpy(rgb + y * PANEL_W, db->data + (uint32_t)y * stride,
                       (size_t)PANEL_W * sizeof(uint16_t));
            }
            lv_draw_buf_destroy(db);
            rgb565_to_nv12_strip(rgb, s_strip_nv12);
            bk_dcache_clean_for_producer(s_strip_nv12, (uint32_t)STRIP_NV12);
            return;
        }
        if (db != NULL) {
            lv_draw_buf_destroy(db);
        }
    }
#endif
    /* Fallback: geometric 拍照/相册 hit targets (no glyph raster). */
    fill_rgb_rect(rgb, 0, 0, PANEL_W, STRIP_H, 0x0000);
    fill_rgb_rect(rgb, CAP_X0, CAP_Y0 - CAM_H, CAP_X1, CAP_Y1 - CAM_H, 0x2104);
    fill_rgb_rect(rgb, CAP_X0 + 3, CAP_Y0 - CAM_H + 3, CAP_X1 - 3, CAP_Y1 - CAM_H - 3, 0x2104);
    fill_rgb_rect(rgb, CAP_X0, CAP_Y0 - CAM_H, CAP_X1, CAP_Y0 - CAM_H + 3, 0xFFFF);
    fill_rgb_rect(rgb, CAP_X0, CAP_Y1 - CAM_H - 3, CAP_X1, CAP_Y1 - CAM_H, 0xFFFF);
    fill_rgb_rect(rgb, CAP_X0, CAP_Y0 - CAM_H, CAP_X0 + 3, CAP_Y1 - CAM_H, 0xFFFF);
    fill_rgb_rect(rgb, CAP_X1 - 3, CAP_Y0 - CAM_H, CAP_X1, CAP_Y1 - CAM_H, 0xFFFF);
    fill_rgb_rect(rgb, GAL_X0, GAL_Y0 - CAM_H, GAL_X1, GAL_Y1 - CAM_H, 0x1082);
    rgb565_to_nv12_strip(rgb, s_strip_nv12);
    bk_dcache_clean_for_producer(s_strip_nv12, (uint32_t)STRIP_NV12);
}

static void stop_live(void);
static void leave(void);
static void show_gallery(void);
static void on_capture(lv_event_t *e);

static void async_leave(void *p)
{
    (void)p;
    leave();
}

static void async_gallery(void *p)
{
    (void)p;
    show_gallery();
}

static void async_boot_fail(void *p)
{
    (void)p;
    set_status("摄像头初始化失败", 0xFF5555);
}

static void cam_tp_task(beken_thread_arg_t arg)
{
    int down = 0;
    lv_coord_t sx = 0;
    lv_coord_t sy = 0;
    tp_point_infor_t dump;

    (void)arg;
    while (drv_tp_read(&dump) == BK_OK) {
        /* drop events queued while LVGL was shutting down */
    }
    while (s_live) {
        tp_point_infor_t p;

        if (drv_tp_read(&p) != BK_OK) {
            rtos_delay_milliseconds(16);
            continue;
        }
        if (p.m_state == 1) {
            if (!down) {
                down = 1;
                sx = (lv_coord_t)p.m_x;
                sy = (lv_coord_t)p.m_y;
            }
        } else if (down) {
            int dx = (int)p.m_x - (int)sx;
            int dy = (int)p.m_y - (int)sy;
            int ady = dy < 0 ? -dy : dy;

            down = 0;
            if (dx > 80 && ady < dx) {
                s_live = 0;
                (void)cli_app_camera_ui_stop();
                lv_async_call(async_leave, NULL);
                break;
            }
            if (sy >= CAP_Y0 && sy < CAP_Y1 && sx >= CAP_X0 && sx < CAP_X1) {
                on_capture(NULL);
            } else if (sy >= GAL_Y0 && sy < GAL_Y1 && sx >= GAL_X0 && sx < GAL_X1) {
                s_live = 0;
                (void)cli_app_camera_ui_stop();
                lv_async_call(async_gallery, NULL);
                break;
            }
        }
        if (!p.m_need_continue) {
            rtos_delay_milliseconds(16);
        }
    }
    s_tp_th = NULL;
    rtos_delete_thread(NULL);
}

static void cam_boot_task(beken_thread_arg_t arg)
{
    (void)arg;
    rtos_delay_milliseconds(10);
    if (s_boot_stop) {
        lv_indev_enable(NULL, true);
        s_boot_th = NULL;
        rtos_delete_thread(NULL);
        return;
    }
    /* Must not run on the LVGL thread: lv_vendor_stop waits for it to exit. */
    lv_vendor_stop();
    rtos_delay_milliseconds(40);
    if (s_boot_stop) {
        lv_vendor_start();
        lv_indev_enable(NULL, true);
        s_boot_th = NULL;
        rtos_delete_thread(NULL);
        return;
    }
    if (cli_app_camera_ui_start(s_rgb, CAM_W, CAM_H) != 0) {
        lv_vendor_start();
        lv_indev_enable(NULL, true);
        lv_async_call(async_boot_fail, NULL);
        s_boot_th = NULL;
        rtos_delete_thread(NULL);
        return;
    }
    if (s_boot_stop) {
        (void)cli_app_camera_ui_stop();
        lv_indev_enable(NULL, true);
        s_boot_th = NULL;
        rtos_delete_thread(NULL);
        return;
    }
    s_live = 1;
    if (rtos_create_thread(&s_tp_th, 4, "cam_tp", cam_tp_task, 3072, NULL) != BK_OK) {
        s_tp_th = NULL;
    }
    s_boot_th = NULL;
    rtos_delete_thread(NULL);
}

static int start_live(void)
{
    draw_strip_nv12();
    if (s_rgb != NULL) {
        memset(s_rgb, 0, (size_t)RGB_BYTES);
    }
    cli_app_camera_ui_set_strip(s_strip_nv12, (uint32_t)STRIP_NV12);
    s_boot_stop = 0;
    s_live = 0;
    if (s_boot_th != NULL) {
        return 0;
    }
    lv_indev_enable(NULL, false);
    if (rtos_create_thread(&s_boot_th, 5, "cam_boot", cam_boot_task, 4096, NULL) != BK_OK) {
        s_boot_th = NULL;
        lv_indev_enable(NULL, true);
        set_status("摄像头初始化失败", 0xFF5555);
        return -1;
    }
    return 0;
}

static void stop_live(void)
{
    int i;

    s_boot_stop = 1;
    s_live = 0;
    /* Do not wait for cam_boot: it may be blocked in lv_vendor_stop. */
    if (s_boot_th != NULL) {
        return;
    }
    for (i = 0; i < 50 && s_tp_th != NULL; i++) {
        rtos_delay_milliseconds(20);
    }
    {
        tp_point_infor_t dump;

        while (drv_tp_read(&dump) == BK_OK) {
        }
    }
    (void)cli_app_camera_ui_stop();
    lv_indev_enable(NULL, true);
}

static int name_is_jpg(const char *name)
{
    int n = (int)strlen(name);

    if (n < 5) {
        return 0;
    }
    name += n - 4;
    return (name[0] == '.') &&
           (name[1] == 'j' || name[1] == 'J') &&
           (name[2] == 'p' || name[2] == 'P') &&
           (name[3] == 'g' || name[3] == 'G');
}

static int cmp_name_desc(const void *a, const void *b)
{
    const gal_item_t *ia = a;
    const gal_item_t *ib = b;

    return strcmp(ib->name, ia->name);
}

static void leave(void);

static void on_press(lv_event_t *e)
{
    lv_point_t p;

    if (lv_indev_active() == NULL) {
        return;
    }
    if (swipe_ignored(lv_event_get_target(e))) {
        s_track = 0;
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

    if (!s_track || lv_indev_active() == NULL) {
        s_track = 0;
        return;
    }
    if (swipe_ignored(lv_event_get_target(e))) {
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
    if (dx > 80 && dy < dx) {
        if (lv_indev_active() != NULL) {
            lv_indev_wait_release(lv_indev_active());
        }
        leave();
    }
}

static void show_camera(void);
static void show_gallery(void);
static void on_capture(lv_event_t *e);
static void on_thumb(lv_event_t *e);

static void close_viewer(void)
{
    if (s_viewer != NULL) {
        lv_obj_add_flag(s_viewer, LV_OBJ_FLAG_HIDDEN);
    }
    s_view_path[0] = '\0';
    if (s_view == VIEW_VIEWER) {
        s_view = VIEW_GALLERY;
    }
}

static void rebuild_gallery(void)
{
    DIR *dir;
    struct dirent *ent;
    int i;

    if (s_gal_scroll == NULL || s_items == NULL) {
        return;
    }
    lv_obj_clean(s_gal_scroll);
    s_nitem = 0;
    dir = bk_vfs_opendir("/sd0");
    if (dir == NULL) {
        if (s_gal_empty != NULL) {
            lv_label_set_text(s_gal_empty, "请插入 SD 卡");
            lv_obj_remove_flag(s_gal_empty, LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }
    while ((ent = bk_vfs_readdir(dir)) != NULL && s_nitem < GALLERY_MAX) {
        if (ent->d_name[0] == '.') {
            continue;
        }
        if (ent->d_type == DT_DIR) {
            continue;
        }
        if (!name_is_jpg(ent->d_name)) {
            continue;
        }
        snprintf(s_items[s_nitem].name, sizeof(s_items[s_nitem].name), "%s", ent->d_name);
        snprintf(s_items[s_nitem].path, sizeof(s_items[s_nitem].path), "/sd0/%s", ent->d_name);
        snprintf(s_items[s_nitem].lv_src, sizeof(s_items[s_nitem].lv_src),
                 "/:%s", s_items[s_nitem].path + 1);
        s_nitem++;
    }
    bk_vfs_closedir(dir);
    if (s_nitem > 1) {
        qsort(s_items, (size_t)s_nitem, sizeof(s_items[0]), cmp_name_desc);
    }
    if (s_nitem == 0) {
        if (s_gal_empty != NULL) {
            lv_label_set_text(s_gal_empty, "暂无照片");
            lv_obj_remove_flag(s_gal_empty, LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }
    if (s_gal_empty != NULL) {
        lv_obj_add_flag(s_gal_empty, LV_OBJ_FLAG_HIDDEN);
    }
    for (i = 0; i < s_nitem; i++) {
        lv_obj_t *item;
        lv_obj_t *img;
        lv_obj_t *cap;

        item = lv_button_create(s_gal_scroll);
        lv_obj_set_size(item, THUMB_W, THUMB_H + 36);
        lv_obj_set_style_bg_color(item, lv_color_hex(COL_CARD), 0);
        lv_obj_set_style_bg_opa(item, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(item, 8, 0);
        lv_obj_set_style_border_width(item, 1, 0);
        lv_obj_set_style_border_color(item, lv_color_hex(0x333333), 0);
        lv_obj_set_style_pad_all(item, 4, 0);
        lv_obj_set_flex_flow(item, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(item, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                              LV_FLEX_ALIGN_CENTER);
        img = lv_image_create(item);
        lv_obj_set_size(img, THUMB_W - 8, THUMB_H);
        lv_image_set_inner_align(img, LV_IMAGE_ALIGN_CENTER);
        lv_image_set_src(img, s_items[i].lv_src);
        lv_obj_remove_flag(img, LV_OBJ_FLAG_CLICKABLE);
        cap = lv_label_create(item);
        lv_label_set_text(cap, s_items[i].name);
        lv_label_set_long_mode(cap, LV_LABEL_LONG_DOT);
        lv_obj_set_width(cap, THUMB_W - 8);
        style_zh(cap, 0xCCCCCC);
        lv_obj_set_style_text_align(cap, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_remove_flag(cap, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(item, on_thumb, LV_EVENT_CLICKED, (void *)(uintptr_t)i);
    }
}

static void on_thumb(lv_event_t *e)
{
    int i = (int)(uintptr_t)lv_event_get_user_data(e);

    if (i < 0 || i >= s_nitem || s_viewer == NULL || s_viewer_img == NULL) {
        return;
    }
    lv_image_set_src(s_viewer_img, s_items[i].lv_src);
    snprintf(s_view_path, sizeof(s_view_path), "%s", s_items[i].path);
    lv_obj_remove_flag(s_viewer, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_viewer);
    s_view = VIEW_VIEWER;
}

static void show_gallery(void)
{
    stop_live();
    if (cli_app_storage_ensure_mounted() != 0) {
        set_status("请插入 SD 卡", 0xFFAA00);
        return;
    }
    s_view = VIEW_GALLERY;
    close_viewer();
    if (s_cam_panel != NULL) {
        lv_obj_add_flag(s_cam_panel, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_strip != NULL) {
        lv_obj_add_flag(s_strip, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_gal_panel != NULL) {
        lv_obj_remove_flag(s_gal_panel, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(s_gal_panel);
    }
    rebuild_gallery();
}

static void show_camera(void)
{
    s_view = VIEW_CAM;
    close_viewer();
    if (s_gal_panel != NULL) {
        lv_obj_add_flag(s_gal_panel, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_cam_panel != NULL) {
        lv_obj_remove_flag(s_cam_panel, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_strip != NULL) {
        lv_obj_remove_flag(s_strip, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(s_strip);
    }
    (void)start_live();
}

static void on_gal_back(lv_event_t *e)
{
    (void)e;
    show_camera();
}

static void on_gal_tab(lv_event_t *e)
{
    (void)e;
    show_gallery();
}

static void on_viewer_bg(lv_event_t *e)
{
    (void)e;
    close_viewer();
}

static void on_viewer_del(lv_event_t *e)
{
    (void)e;
    lv_event_stop_bubbling(e);
    if (s_view_path[0] == '\0') {
        return;
    }
    if (bk_vfs_unlink(s_view_path) != 0) {
        set_status("删除失败", 0xFF5555);
        return;
    }
    close_viewer();
    rebuild_gallery();
}

static void paint_cap(void)
{
    if (s_btn_cap_lbl != NULL) {
        lv_label_set_text(s_btn_cap_lbl, s_frozen ? "实时预览" : "拍照");
    }
    if (s_btn_cap != NULL) {
        lv_obj_set_style_bg_color(s_btn_cap,
                                  lv_color_hex(s_frozen ? COL_FROZEN : COL_BTN), 0);
    }
}

static void save_worker(beken_thread_arg_t arg)
{
    uint8_t *jpg = NULL;
    uint32_t jlen = 0;
    char path[96];
    int fd;

    (void)arg;
    if (s_rgb == NULL) {
        set_status("内存不足，保存失败", 0xFF5555);
        goto out;
    }
    if (xzh_cam_jpeg_rgb565(s_rgb, CAM_W, CAM_H, &jpg, &jlen) != 0 || jpg == NULL) {
        set_status("编码失败，未保存", 0xFF5555);
        goto out;
    }
    snprintf(path, sizeof(path), "/sd0/IMG_%lu.jpg", (unsigned long)rtos_get_time());
    fd = bk_vfs_open(path, O_CREAT | O_TRUNC | O_WRONLY);
    if (fd < 0) {
        set_status("写入失败，未保存", 0xFF5555);
        goto out;
    }
    {
        uint32_t off = 0;

        while (off < jlen) {
            int n = bk_vfs_write(fd, jpg + off, jlen - off);

            if (n <= 0) {
                break;
            }
            off += (uint32_t)n;
        }
        bk_vfs_close(fd);
        if (off != jlen) {
            set_status("写入失败，未保存", 0xFF5555);
        } else {
            LOGI("saved %s (%u)\r\n", path, (unsigned)jlen);
            set_status("已保存到 SD 卡", 0x66FF66);
        }
    }
out:
    if (jpg != NULL) {
        psram_free(jpg);
    }
    s_save_busy = 0;
    s_save_th = NULL;
    rtos_delete_thread(NULL);
}

static void on_capture(lv_event_t *e)
{
    int was = s_frozen;

    (void)e;
    s_frozen = !s_frozen;
    cli_app_camera_ui_freeze(s_frozen);
    if (!s_live) {
        paint_cap();
    }
    if (s_frozen && !was) {
        if (cli_app_camera_ui_grab_rgb(s_rgb, CAM_W, CAM_H) != 0) {
            set_status("预览未就绪，未保存", 0xFFAA00);
        } else if (cli_app_storage_ensure_mounted() != 0) {
            set_status("无 SD 卡，未保存", 0xFFAA00);
        } else if (!s_save_busy) {
            s_save_busy = 1;
            set_status("正在保存…", 0xFFFFFF);
            if (rtos_create_psram_thread(&s_save_th, 5, "cam_save", save_worker,
                                         24 * 1024, NULL) != BK_OK) {
                s_save_busy = 0;
                s_save_th = NULL;
                set_status("保存任务启动失败", 0xFF5555);
            }
        }
    } else if (!s_frozen && was) {
        set_status("", 0);
    }
}

static void on_tick(lv_timer_t *t)
{
    uint32_t seq;

    (void)t;
    if (s_live || s_canvas == NULL) {
        return;
    }
    seq = cli_app_camera_ui_seq();
    if (seq != s_seen_seq) {
        s_seen_seq = seq;
        lv_obj_invalidate(s_canvas);
    }
    if (s_status_seq != s_status_seen && s_status != NULL) {
        s_status_seen = s_status_seq;
        if (s_status_txt[0] == '\0') {
            lv_obj_add_flag(s_status, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_label_set_text(s_status, s_status_txt);
            lv_obj_set_style_text_color(s_status, lv_color_hex(s_status_hex), 0);
            lv_obj_remove_flag(s_status, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static int load_gal_icon(void)
{
    struct stat st;
    int fd;
    uint8_t *file;
    lv_draw_buf_t *decoded = NULL;
    unsigned w = 0;
    unsigned h = 0;
    unsigned err;
    unsigned got = 0;
    unsigned x;
    unsigned y;
    const uint8_t *rgba;
    unsigned stride;

    if (bk_vfs_stat("/sd0/xingzhi-assets/ic_s_camera_picture.png", &st) != 0 ||
        st.st_size <= 0 || st.st_size > 256 * 1024) {
        return 0;
    }
    fd = bk_vfs_open("/sd0/xingzhi-assets/ic_s_camera_picture.png", O_RDONLY);
    if (fd < 0) {
        return 0;
    }
    file = hsram_malloc((size_t)st.st_size);
    if (file == NULL) {
        bk_vfs_close(fd);
        return 0;
    }
    while (got < (unsigned)st.st_size) {
        int n = bk_vfs_read(fd, file + got, (size_t)st.st_size - got);

        if (n <= 0) {
            break;
        }
        got += (unsigned)n;
    }
    bk_vfs_close(fd);
    if (got != (unsigned)st.st_size) {
        hsram_free(file);
        return 0;
    }
    err = lodepng_decode32((unsigned char **)&decoded, &w, &h, file, got);
    hsram_free(file);
    if (err != 0 || decoded == NULL || decoded->data == NULL || w == 0 || h == 0 ||
        w > 128 || h > 128) {
        if (decoded != NULL) {
            lv_draw_buf_destroy(decoded);
        }
        return 0;
    }
    s_gal_icon_px = psram_malloc((size_t)w * h * sizeof(uint16_t));
    if (s_gal_icon_px == NULL) {
        lv_draw_buf_destroy(decoded);
        return 0;
    }
    rgba = decoded->data;
    stride = decoded->header.stride;
    for (y = 0; y < h; y++) {
        const uint8_t *row = rgba + y * stride;

        for (x = 0; x < w; x++) {
            uint8_t r = row[x * 4 + 0];
            uint8_t g = row[x * 4 + 1];
            uint8_t b = row[x * 4 + 2];
            uint8_t a = row[x * 4 + 3];

            s_gal_icon_px[y * w + x] = (a < 16) ? 0 : lv_color_to_u16(lv_color_make(r, g, b));
        }
    }
    lv_draw_buf_destroy(decoded);
    memset(&s_gal_icon_dsc, 0, sizeof(s_gal_icon_dsc));
    s_gal_icon_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_gal_icon_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    s_gal_icon_dsc.header.w = (uint32_t)w;
    s_gal_icon_dsc.header.h = (uint32_t)h;
    s_gal_icon_dsc.header.stride = w * sizeof(uint16_t);
    s_gal_icon_dsc.data = (const uint8_t *)s_gal_icon_px;
    s_gal_icon_dsc.data_size = (uint32_t)w * h * sizeof(uint16_t);
    return 1;
}

static void leave(void)
{
    xzh_cam_close();
    xzh_home_show();
}

void xzh_cam_close(void)
{
    int i;

    stop_live();
    if (s_tick != NULL) {
        lv_timer_delete(s_tick);
        s_tick = NULL;
    }
    s_save_busy = 1;
    for (i = 0; i < 50 && s_save_th != NULL; i++) {
        rtos_delay_milliseconds(20);
    }
    s_save_busy = 0;
    s_cam_panel = NULL;
    s_canvas = NULL;
    s_status = NULL;
    s_strip = NULL;
    s_btn_cap = NULL;
    s_btn_cap_lbl = NULL;
    s_btn_gal = NULL;
    s_gal_panel = NULL;
    s_gal_scroll = NULL;
    s_gal_empty = NULL;
    s_viewer = NULL;
    s_viewer_img = NULL;
    s_frozen = 0;
    s_track = 0;
    s_view = VIEW_CAM;
    if (s_scr != NULL) {
        lv_obj_t *scr = s_scr;

        s_scr = NULL;
        lv_obj_delete(scr);
    }
    if (s_rgb != NULL) {
        psram_free(s_rgb);
        s_rgb = NULL;
    }
    if (s_items != NULL) {
        psram_free(s_items);
        s_items = NULL;
    }
    if (s_gal_icon_px != NULL) {
        psram_free(s_gal_icon_px);
        s_gal_icon_px = NULL;
    }
    if (s_strip_nv12 != NULL) {
        psram_free(s_strip_nv12);
        s_strip_nv12 = NULL;
    }
    s_gal_icon_ok = 0;
    s_live = 0;
}

void xzh_cam_open(void)
{
    lv_obj_t *hdr;
    lv_obj_t *back;
    lv_obj_t *title;
    lv_obj_t *icon;
    lv_obj_t *del;
    lv_obj_t *dlbl;

    xzh_cam_close();
    xzh_home_release_atlas();
    s_rgb = psram_malloc((size_t)RGB_BYTES);
    s_items = psram_malloc(sizeof(gal_item_t) * GALLERY_MAX);
    s_strip_nv12 = psram_malloc((size_t)STRIP_NV12);
    if (s_rgb == NULL || s_items == NULL) {
        LOGE("alloc fail\r\n");
        xzh_cam_close();
        xzh_home_show();
        return;
    }
    memset(s_rgb, 0, (size_t)RGB_BYTES);
    memset(s_items, 0, sizeof(gal_item_t) * GALLERY_MAX);
    s_nitem = 0;
    s_frozen = 0;
    s_view = VIEW_CAM;
    s_status_txt[0] = '\0';
    s_view_path[0] = '\0';
    s_seen_seq = 0;
    s_status_seen = s_status_seq - 1;
    s_gal_icon_ok = load_gal_icon();

    memset(&s_canvas_dsc, 0, sizeof(s_canvas_dsc));
    s_canvas_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_canvas_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    s_canvas_dsc.header.w = CAM_W;
    s_canvas_dsc.header.h = CAM_H;
    s_canvas_dsc.header.stride = CAM_W * sizeof(uint16_t);
    s_canvas_dsc.data = (const uint8_t *)s_rgb;
    s_canvas_dsc.data_size = (uint32_t)RGB_BYTES;

    s_scr = lv_obj_create(NULL);
    chrome(s_scr);
    lv_obj_set_size(s_scr, PANEL_W, PANEL_H);
    lv_obj_set_style_bg_color(s_scr, lv_color_hex(COL_BG), 0);
    lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_scr, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_scr, on_press, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_scr, on_release, LV_EVENT_RELEASED, NULL);

    s_cam_panel = lv_obj_create(s_scr);
    chrome(s_cam_panel);
    lv_obj_set_size(s_cam_panel, CAM_W, CAM_H);
    lv_obj_set_pos(s_cam_panel, 0, 0);
    lv_obj_set_style_bg_color(s_cam_panel, lv_color_black(), 0);
    lv_obj_remove_flag(s_cam_panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(s_cam_panel, LV_OBJ_FLAG_CLICKABLE);

    s_canvas = lv_image_create(s_cam_panel);
    lv_image_set_src(s_canvas, &s_canvas_dsc);
    lv_obj_set_pos(s_canvas, 0, 0);
    lv_obj_remove_flag(s_canvas, LV_OBJ_FLAG_CLICKABLE);

    s_status = lv_label_create(s_cam_panel);
    lv_label_set_text(s_status, "正在启动摄像头…");
    style_zh(s_status, COL_TEXT);
    lv_obj_align(s_status, LV_ALIGN_CENTER, 0, 0);
    lv_obj_remove_flag(s_status, LV_OBJ_FLAG_CLICKABLE);

    s_gal_panel = lv_obj_create(s_scr);
    chrome(s_gal_panel);
    lv_obj_set_size(s_gal_panel, PANEL_W, PANEL_H);
    lv_obj_set_pos(s_gal_panel, 0, 0);
    lv_obj_set_style_bg_color(s_gal_panel, lv_color_black(), 0);
    lv_obj_add_flag(s_gal_panel, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(s_gal_panel, LV_OBJ_FLAG_SCROLLABLE);

    hdr = lv_obj_create(s_gal_panel);
    chrome(hdr);
    lv_obj_set_size(hdr, PANEL_W, HEADER_H);
    lv_obj_set_style_bg_opa(hdr, LV_OPA_TRANSP, 0);
    lv_obj_remove_flag(hdr, LV_OBJ_FLAG_SCROLLABLE);
    back = lv_obj_create(hdr);
    lv_obj_set_size(back, 72, 72);
    lv_obj_align(back, LV_ALIGN_LEFT_MID, PAD + 8, 0);
    lv_obj_set_style_bg_opa(back, LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_color(back, lv_color_hex(0xFFFFFF), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(back, LV_OPA_20, LV_STATE_PRESSED);
    lv_obj_set_style_radius(back, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(back, 0, 0);
    lv_obj_remove_flag(back, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(back, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(back, on_gal_back, LV_EVENT_CLICKED, NULL);
    {
        lv_obj_t *sym = lv_label_create(back);

        lv_label_set_text(sym, LV_SYMBOL_LEFT);
        lv_obj_set_style_text_font(sym, &lv_font_montserrat_24, 0);
        lv_obj_set_style_text_color(sym, lv_color_white(), 0);
        lv_obj_center(sym);
    }
    title = lv_label_create(hdr);
    lv_label_set_text(title, "相册");
    style_zh(title, COL_TEXT);
    lv_obj_align(title, LV_ALIGN_CENTER, 0, 0);

    s_gal_scroll = lv_obj_create(s_gal_panel);
    chrome(s_gal_scroll);
    lv_obj_set_size(s_gal_scroll, PANEL_W, PANEL_H - HEADER_H);
    lv_obj_set_pos(s_gal_scroll, 0, HEADER_H);
    lv_obj_set_style_bg_color(s_gal_scroll, lv_color_black(), 0);
    lv_obj_set_flex_flow(s_gal_scroll, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_flex_align(s_gal_scroll, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(s_gal_scroll, 10, 0);
    lv_obj_set_style_pad_column(s_gal_scroll, 10, 0);
    lv_obj_set_style_pad_all(s_gal_scroll, 10, 0);
    lv_obj_set_scrollbar_mode(s_gal_scroll, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_add_flag(s_gal_scroll, LV_OBJ_FLAG_USER_1);

    s_gal_empty = lv_label_create(s_gal_panel);
    lv_label_set_text(s_gal_empty, "暂无照片");
    style_zh(s_gal_empty, COL_SUB);
    lv_obj_align(s_gal_empty, LV_ALIGN_CENTER, 0, HEADER_H / 2);
    lv_obj_add_flag(s_gal_empty, LV_OBJ_FLAG_HIDDEN);

    s_viewer = lv_obj_create(s_gal_panel);
    chrome(s_viewer);
    lv_obj_set_size(s_viewer, PANEL_W, PANEL_H - HEADER_H);
    lv_obj_set_pos(s_viewer, 0, HEADER_H);
    lv_obj_set_style_bg_color(s_viewer, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_viewer, LV_OPA_90, 0);
    lv_obj_add_flag(s_viewer, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(s_viewer, on_viewer_bg, LV_EVENT_CLICKED, NULL);
    s_viewer_img = lv_image_create(s_viewer);
    lv_obj_set_size(s_viewer_img, PANEL_W - 20, PANEL_H - HEADER_H - 100);
    lv_image_set_inner_align(s_viewer_img, LV_IMAGE_ALIGN_CENTER);
    lv_obj_align(s_viewer_img, LV_ALIGN_CENTER, 0, -20);
    lv_obj_remove_flag(s_viewer_img, LV_OBJ_FLAG_CLICKABLE);
    del = lv_button_create(s_viewer);
    lv_obj_set_size(del, 160, 56);
    lv_obj_align(del, LV_ALIGN_BOTTOM_MID, 0, -16);
    lv_obj_set_style_radius(del, 10, 0);
    lv_obj_set_style_bg_color(del, lv_color_hex(COL_DEL), 0);
    lv_obj_add_event_cb(del, on_viewer_del, LV_EVENT_CLICKED, NULL);
    lv_obj_add_flag(del, LV_OBJ_FLAG_USER_1);
    dlbl = lv_label_create(del);
    lv_label_set_text(dlbl, "删除");
    style_zh(dlbl, COL_TEXT);
    lv_obj_center(dlbl);

    s_strip = lv_obj_create(s_scr);
    chrome(s_strip);
    lv_obj_set_size(s_strip, PANEL_W, STRIP_H);
    lv_obj_set_pos(s_strip, 0, CAM_H);
    lv_obj_set_style_bg_color(s_strip, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_strip, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_strip, LV_OBJ_FLAG_SCROLLABLE);

    s_btn_gal = lv_button_create(s_strip);
    lv_obj_set_size(s_btn_gal, 80, 80);
    lv_obj_align(s_btn_gal, LV_ALIGN_RIGHT_MID, -24, 0);
    lv_obj_set_style_radius(s_btn_gal, 40, 0);
    lv_obj_set_style_bg_color(s_btn_gal, lv_color_hex(0x111111), 0);
    lv_obj_set_style_border_width(s_btn_gal, 0, 0);
    lv_obj_set_style_pad_all(s_btn_gal, 0, 0);
    lv_obj_set_style_shadow_width(s_btn_gal, 0, 0);
    lv_obj_add_event_cb(s_btn_gal, on_gal_tab, LV_EVENT_CLICKED, NULL);
    icon = lv_image_create(s_btn_gal);
    if (s_gal_icon_ok) {
        lv_image_set_src(icon, &s_gal_icon_dsc);
    } else {
        lv_obj_t *sym = lv_label_create(s_btn_gal);

        lv_label_set_text(sym, LV_SYMBOL_IMAGE);
        lv_obj_set_style_text_color(sym, lv_color_white(), 0);
        lv_obj_center(sym);
        lv_obj_add_flag(icon, LV_OBJ_FLAG_HIDDEN);
    }
    lv_image_set_inner_align(icon, LV_IMAGE_ALIGN_CENTER);
    lv_obj_center(icon);
    lv_obj_remove_flag(icon, LV_OBJ_FLAG_CLICKABLE);

    s_btn_cap = lv_button_create(s_strip);
    lv_obj_set_size(s_btn_cap, 200, 80);
    lv_obj_align(s_btn_cap, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_radius(s_btn_cap, 40, 0);
    lv_obj_set_style_bg_color(s_btn_cap, lv_color_hex(COL_BTN), 0);
    lv_obj_set_style_bg_opa(s_btn_cap, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(s_btn_cap, lv_color_white(), 0);
    lv_obj_set_style_border_width(s_btn_cap, 3, 0);
    lv_obj_add_event_cb(s_btn_cap, on_capture, LV_EVENT_CLICKED, NULL);
    s_btn_cap_lbl = lv_label_create(s_btn_cap);
    lv_label_set_text(s_btn_cap_lbl, "拍照");
    style_zh(s_btn_cap_lbl, COL_TEXT);
    lv_obj_center(s_btn_cap_lbl);

    bubble(s_scr);
    s_tick = lv_timer_create(on_tick, 80, NULL);
    lv_screen_load(s_scr);

    if (start_live() != 0) {
        set_status("摄像头初始化失败", 0xFF5555);
    }
}
