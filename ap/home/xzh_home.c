/*
 * 720x720 home screen: 3 pages x 3x3 icons, matching the ESP32 prototype.
 * Icons are theme1 PNGs on the SD card. After the first layout each page
 * is snapped to one RGB565 atlas in PSRAM so a swipe blits 1-2 images
 * instead of 18 icons + TinyTTF labels. The per-icon slab is freed then.
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include "lvgl.h"
#include "xzh_home.h"
#include "xzh_apps.h"
#include "xzh_test.h"
#include "xzh_font.h"
#include "xzh_i18n.h"
#include "xzh_net.h"
#include "xzh_pwr.h"
#include "os/os.h"
#include "bk_modem_at_cmd.h"
#include "os/mem.h"
#include "bk_posix.h"
#include "cache.h"
#include <components/log.h>
#include <modules/wifi.h>

#include "xzh_batt.h"

static void mem_dump(const char *site)
{
    BK_LOGI("mem", "site=%s os=%u/min=%u hs=%u/min=%u ps=%u/min=%u\r\n",
            site,
            (unsigned)rtos_get_free_heap_size(),
            (unsigned)rtos_get_minimum_free_heap_size(),
            (unsigned)rtos_get_hsram_free_heap_size(),
            (unsigned)rtos_get_hsram_minimum_free_heap_size(),
            (unsigned)rtos_get_psram_free_heap_size(),
            (unsigned)rtos_get_psram_minimum_free_heap_size());
}

#define HOME_W            720
#define HOME_BAR_H        48
#define HOME_DOT_H        40
#define HOME_PAGE_H       (HOME_W - HOME_BAR_H - HOME_DOT_H)
#define HOME_ICON         128
#define HOME_CELL_W       160
#define HOME_CELL_H       158
#define HOME_PAD_H        60
#define HOME_PAD_V        43
#define HOME_PAGES        3
#define HOME_PER_PAGE     9
#define LOWBAT_PCT        5u
#define LOWBAT_HITS       5

typedef struct {
    const char *suffix;
    const char *name;
} home_app_t;

/* Order matches the prototype launcher, theme1. */
static const home_app_t s_apps[] = {
    {"chat",            "聊天"},
    {"wifi",            "网络配置"},
    {"digital_people",  "数字人"},
    {"call",            "电话"},
    {"music",           "音乐"},
    {"calendar",        "日历"},
    {"rec",             "录像"},
    {"espclaw",         "电视"},
    {"camera",          "相机"},

    {"gps",             "定位"},
    {"spirit_level",    "水平仪"},
    {"magnet",          "磁场"},
    {"vibrate",         "震动"},
    {"calculator",      "计算器"},
    {"weather",         "天气"},
    {"sd",              "SD卡"},
    {"pin",             "引脚测试"},
    {"2048",            "2048"},

    {"info",            "系统信息"},
    {"theme",           "主题"},
    {"test",            "测试"},
    {"settings",        "设置"},
    {"radio",           "电台"},
    {"recording",       "录音"},
    {"ai_image_gen",    "AI生图"},
    {"translate",       "翻译"},
    {"secondary_screen","副屏"},
};

#define HOME_APP_CNT ((int)(sizeof(s_apps) / sizeof(s_apps[0])))

/* lodepng_free() is static inside LVGL; its allocator is lv_malloc. */
extern unsigned lodepng_decode32(unsigned char ** out, unsigned * w, unsigned * h,
                                 const unsigned char * in, size_t insize);

static lv_image_dsc_t s_icon_dsc[HOME_APP_CNT];
static uint8_t s_icon_ok[HOME_APP_CNT];

/* One slot per icon, so a later free cannot hand the same block to the next picture. */
#define ICON_MAX_PX (128 * 128)
static uint16_t *s_px_slab;

static uint16_t *icon_slot(int idx)
{
    return s_px_slab + (size_t)idx * ICON_MAX_PX;
}

static bool decode_icon(const char *path, lv_image_dsc_t *dsc, int idx)
{
    struct stat st;
    int fd;
    uint8_t *file = NULL;
    lv_draw_buf_t *decoded = NULL;
    const uint8_t *rgba;
    unsigned w = 0;
    unsigned h = 0;
    unsigned err;
    unsigned got = 0;
    unsigned stride;
    unsigned x;
    unsigned y;
    uint16_t *px;

    if (bk_vfs_stat(path, &st) != 0 || st.st_size <= 0 || st.st_size > 256 * 1024) {
        return false;
    }
    fd = bk_vfs_open(path, O_RDONLY);
    if (fd < 0) {
        return false;
    }
    /* SD PIO stores into this buffer. Keep it off the PSRAM icon slab. */
    file = hsram_malloc((size_t)st.st_size);
    if (file == NULL) {
        bk_vfs_close(fd);
        return false;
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
        return false;
    }

    /* This SDK's lodepng_decode32 returns an lv_draw_buf_t, not raw RGBA.
     * Pixels live in decoded->data. Freeing the struct alone leaks the
     * plane and the next icon keeps reading the first picture. */
    err = lodepng_decode32((unsigned char **)&decoded, &w, &h, file, got);
    hsram_free(file);
    if (err != 0 || decoded == NULL || decoded->data == NULL || w == 0 || h == 0 ||
        (size_t)w * h > ICON_MAX_PX || s_px_slab == NULL) {
        if (decoded != NULL) {
            lv_draw_buf_destroy(decoded);
        }
        return false;
    }

    rgba = decoded->data;
    stride = decoded->header.stride;
    if (stride < w * 4) {
        stride = w * 4;
    }
    /* lv_color_t is 3-byte RGB888. The image widget reads RGB565 as 2 bytes. */
    px = icon_slot(idx);
    for (y = 0; y < h; y++) {
        const uint8_t *row = rgba + (size_t)y * stride;

        for (x = 0; x < w; x++) {
            uint8_t r = row[x * 4 + 0];
            uint8_t g = row[x * 4 + 1];
            uint8_t b = row[x * 4 + 2];
            uint8_t a = row[x * 4 + 3];

            px[y * w + x] = (a < 16) ? 0 : lv_color_to_u16(lv_color_make(r, g, b));
        }
    }
    lv_draw_buf_destroy(decoded);

    memset(dsc, 0, sizeof(*dsc));
    dsc->header.magic = LV_IMAGE_HEADER_MAGIC;
    dsc->header.cf = LV_COLOR_FORMAT_RGB565;
    dsc->header.w = w;
    dsc->header.h = h;
    dsc->header.stride = w * sizeof(uint16_t);
    dsc->data = (const uint8_t *)px;
    dsc->data_size = (uint32_t)w * h * sizeof(uint16_t);
    return true;
}

static void decode_thread(beken_thread_arg_t arg)
{
    beken_semaphore_t *done = (beken_semaphore_t *)arg;
    int i;

    for (i = 0; i < HOME_APP_CNT; i++) {
        char path[80];

        if (strcmp(s_apps[i].suffix, "espclaw") == 0) {
            snprintf(path, sizeof(path), "/sd0/xingzhi-assets/bilibili.png");
        } else if (strcmp(s_apps[i].suffix, "rec") == 0) {
            snprintf(path, sizeof(path), "/sd0/xingzhi-assets/rec.png");
        } else {
            snprintf(path, sizeof(path),
                     "/sd0/xingzhi-assets/ic_app_home_theme1_%s.png", s_apps[i].suffix);
        }
        s_icon_ok[i] = decode_icon(path, &s_icon_dsc[i], i) ? 1 : 0;
        if (!s_icon_ok[i]) {
            BK_LOGW("home", "icon missing: %s\n", path);
        }
    }
    /* Draw runs on another core. Write the pixels and descriptors back
     * before that core reads them, or every icon stays the first one. */
    if (s_px_slab != NULL) {
        bk_dcache_clean_for_producer(s_px_slab,
                                     HOME_APP_CNT * ICON_MAX_PX * sizeof(uint16_t));
    }
    bk_dcache_clean_for_producer(s_icon_dsc, sizeof(s_icon_dsc));
    bk_dcache_clean_for_producer(s_icon_ok, sizeof(s_icon_ok));
    rtos_set_semaphore(done);
    rtos_delete_thread(NULL);
}

static int s_icons_ready;
static lv_draw_buf_t *s_page_buf[HOME_PAGES];
static lv_timer_t *s_atlas_timer;
static int s_atlas_parked;

/* PNG inflate does not fit the 4 KB main stack or the 8 KB LVGL task stack. */
static void decode_icons(void)
{
    beken_semaphore_t done;
    beken_thread_t th = NULL;

    s_px_slab = psram_malloc(HOME_APP_CNT * ICON_MAX_PX * sizeof(uint16_t));
    if (s_px_slab == NULL) {
        BK_LOGW("home", "icon slab alloc failed\n");
        return;
    }

    if (rtos_init_semaphore(&done, 1) != BK_OK) {
        return;
    }
    if (rtos_create_psram_thread(&th, 5, "home_png", decode_thread,
                                 48 * 1024, &done) != BK_OK) {
        rtos_deinit_semaphore(&done);
        return;
    }
    rtos_get_semaphore(&done, BEKEN_WAIT_FOREVER);
    rtos_deinit_semaphore(&done);
}

static lv_obj_t *s_home;
static lv_obj_t *s_tiles[HOME_PAGES];
static lv_obj_t *s_dots[HOME_PAGES];
static lv_obj_t *s_net_lbl;
static lv_obj_t *s_sig;
static lv_obj_t *s_sig_bars[4];
static int s_sig_level = -1;
static int s_lowbat_hits;
static lv_obj_t *s_sim_lbl;
static lv_obj_t *s_clock_lbl;
static lv_obj_t *s_code_lbl;
static lv_obj_t *s_bat_lbl;
static lv_timer_t *s_st_timer;
static char s_act_code[16];

static void icon_slab_free(void)
{
    if (s_px_slab != NULL) {
        psram_free(s_px_slab);
        s_px_slab = NULL;
    }
    memset(s_icon_dsc, 0, sizeof(s_icon_dsc));
    memset(s_icon_ok, 0, sizeof(s_icon_ok));
    s_icons_ready = 0;
}

static void atlas_free_bufs(void)
{
    int i;

    for (i = 0; i < HOME_PAGES; i++) {
        if (s_page_buf[i] != NULL) {
            lv_draw_buf_destroy(s_page_buf[i]);
            s_page_buf[i] = NULL;
        }
    }
}

static void atlas_cancel(void);

void xzh_home_release_atlas(void)
{
    int i;
    int freed = 0;

    atlas_cancel();
    for (i = 0; i < HOME_PAGES; i++) {
        if (s_page_buf[i] != NULL) {
            freed = 1;
        }
        if (s_tiles[i] == NULL) {
            continue;
        }
        /* Snapshot image is FLOATING at index 0; cells stay. */
        {
            uint32_t c;

            for (c = lv_obj_get_child_count(s_tiles[i]); c > 0; c--) {
                lv_obj_t *ch = lv_obj_get_child(s_tiles[i], c - 1);

                if (ch != NULL && lv_obj_has_flag(ch, LV_OBJ_FLAG_FLOATING)) {
                    lv_obj_delete(ch);
                }
            }
        }
    }
    atlas_free_bufs();
    if (freed) {
        s_atlas_parked = 1;
        BK_LOGI("home", "page atlas parked\n");
        mem_dump("atlas_park");
    }
}

static void atlas_cancel(void)
{
    if (s_atlas_timer != NULL) {
        lv_timer_delete(s_atlas_timer);
        s_atlas_timer = NULL;
    }
}

#if LV_USE_SNAPSHOT
static void atlas_apply(lv_timer_t *t)
{
    lv_draw_buf_t *buf[HOME_PAGES];
    int i;
    int ok = 1;

    (void)t;
    s_atlas_timer = NULL;
    memset(buf, 0, sizeof(buf));

    if (s_home == NULL) {
        return;
    }
    mem_dump("atlas_before");
    for (i = 0; i < HOME_PAGES; i++) {
        if (s_tiles[i] == NULL) {
            ok = 0;
            break;
        }
        lv_obj_update_layout(s_tiles[i]);
        buf[i] = lv_snapshot_take(s_tiles[i], LV_COLOR_FORMAT_RGB565);
        if (buf[i] == NULL || buf[i]->data == NULL) {
            ok = 0;
            break;
        }
    }
    if (!ok) {
        for (i = 0; i < HOME_PAGES; i++) {
            if (buf[i] != NULL) {
                lv_draw_buf_destroy(buf[i]);
            }
        }
        BK_LOGW("home", "page atlas fail, keep widgets\n");
        mem_dump("atlas_fail");
        return;
    }

    for (i = 0; i < HOME_PAGES; i++) {
        uint32_t n;
        uint32_t c;
        lv_obj_t *img;

        s_page_buf[i] = buf[i];
        if (s_page_buf[i]->data_size > 0) {
            bk_dcache_clean_for_producer(s_page_buf[i]->data,
                                         s_page_buf[i]->data_size);
        }

        n = lv_obj_get_child_count(s_tiles[i]);
        for (c = 0; c < n; c++) {
            lv_obj_t *ch = lv_obj_get_child(s_tiles[i], c);

            while (lv_obj_get_child_count(ch) > 0) {
                lv_obj_delete(lv_obj_get_child(ch, 0));
            }
        }

        img = lv_image_create(s_tiles[i]);
        lv_obj_add_flag(img, LV_OBJ_FLAG_FLOATING | LV_OBJ_FLAG_IGNORE_LAYOUT);
        lv_obj_remove_flag(img, LV_OBJ_FLAG_CLICKABLE);
        lv_image_set_src(img, s_page_buf[i]);
        lv_obj_set_size(img, HOME_W, HOME_PAGE_H);
        /* Snapshot is the full tile; align() is relative to content, inside
         * pad_left/pad_top. Offset back so the atlas is not shifted right. */
        lv_obj_align(img, LV_ALIGN_TOP_LEFT, -HOME_PAD_H, -HOME_PAD_V);
        lv_obj_move_to_index(img, 0);
    }
    icon_slab_free();
    BK_LOGI("home", "page atlas ready\n");
    mem_dump("atlas_ready");
}

static void atlas_schedule(void)
{
    atlas_cancel();
    s_atlas_timer = lv_timer_create(atlas_apply, 50, NULL);
    if (s_atlas_timer != NULL) {
        lv_timer_set_repeat_count(s_atlas_timer, 1);
    }
}
#else
static void atlas_schedule(void)
{
}
#endif

static void flat(lv_obj_t *obj)
{
    lv_obj_set_style_bg_opa(obj, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(obj, 0, 0);
    lv_obj_set_style_shadow_width(obj, 0, 0);
    lv_obj_set_style_pad_all(obj, 0, 0);
    lv_obj_set_style_radius(obj, 0, 0);
}

static void set_dot(int page)
{
    int i;

    if (page < 0) {
        page = 0;
    }
    if (page >= HOME_PAGES) {
        page = HOME_PAGES - 1;
    }
    for (i = 0; i < HOME_PAGES; i++) {
        lv_obj_set_style_bg_color(s_dots[i],
                                  lv_color_hex(i == page ? 0xFFFFFF : 0x555555), 0);
    }
}

static void on_page(lv_event_t *e)
{
    lv_obj_t *tv = lv_event_get_target(e);
    lv_obj_t *act = lv_tileview_get_tile_active(tv);
    int i;

    for (i = 0; i < HOME_PAGES; i++) {
        if (s_tiles[i] == act) {
            set_dot(i);
            return;
        }
    }
}

static void on_back(lv_event_t *e)
{
    lv_obj_t *app = lv_event_get_user_data(e);

    xzh_home_show();
    if (app != NULL) {
        lv_obj_delete(app);
    }
}

static void open_placeholder(const home_app_t *app)
{
    lv_obj_t *scr;
    lv_obj_t *back;
    lv_obj_t *back_lbl;
    lv_obj_t *title;
    lv_obj_t *hint;

    scr = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    back = lv_button_create(scr);
    flat(back);
    lv_obj_set_style_bg_opa(back, LV_OPA_TRANSP, 0);
    lv_obj_set_size(back, 120, 56);
    lv_obj_align(back, LV_ALIGN_TOP_LEFT, 8, 4);
    lv_obj_add_event_cb(back, on_back, LV_EVENT_CLICKED, scr);
    back_lbl = lv_label_create(back);
    lv_obj_set_style_text_font(back_lbl, xzh_font_zh(), 0);
    lv_obj_set_style_text_color(back_lbl, lv_color_white(), 0);
    lv_label_set_text(back_lbl, xzh_i18n_t("返回"));
    lv_obj_center(back_lbl);

    title = lv_label_create(scr);
    lv_obj_set_style_text_font(title, xzh_font_zh_bold(), 0);
    lv_obj_set_style_text_color(title, lv_color_white(), 0);
    lv_label_set_text(title, xzh_i18n_t(app->name));
    lv_obj_align(title, LV_ALIGN_CENTER, 0, -16);

    hint = lv_label_create(scr);
    lv_obj_set_style_text_font(hint, xzh_font_zh(), 0);
    lv_obj_set_style_text_color(hint, lv_color_hex(0x888888), 0);
    lv_label_set_text(hint, xzh_i18n_t("未实现"));
    lv_obj_align(hint, LV_ALIGN_CENTER, 0, 24);

    xzh_pwr_enter_app(app->suffix);
    lv_screen_load(scr);
}

static void on_app(lv_event_t *e)
{
    uintptr_t idx = (uintptr_t)lv_event_get_user_data(e);

    if (idx >= (uintptr_t)HOME_APP_CNT) {
        return;
    }
    if (idx == 0 || idx == 1 || idx == 3 || idx == 4 || idx == 5 || idx == 6 || idx == 7 || idx == 8 ||
        idx == 9 || idx == 10 || idx == 11 || idx == 13 || idx == 14 ||
        idx == 15 || idx == 17 || idx == 18 || idx == 21 || idx == 22 ||
        idx == 23) {
        xzh_app_open((int)idx);
        return;
    }
    if (idx == 16) {
        xzh_pwr_enter_app("pin_test");
        xzh_pin_open();
        return;
    }
    if (idx == 20) {
        xzh_pwr_enter_app("test");
        xzh_test_open();
        return;
    }
    open_placeholder(&s_apps[idx]);
}

void xzh_home_show(void)
{
    const char *top = xzh_pwr_active();

    if (strcmp(top, "home") != 0) {
        xzh_pwr_unload(top);
    }
    if (strcmp(xzh_pwr_active(), "home") != 0) {
        xzh_pwr_load("home");
    }
    if (s_atlas_parked) {
        s_atlas_parked = 0;
        xzh_home_reload();
        return;
    }
    if (s_home != NULL) {
        lv_screen_load(s_home);
    }
}

void xzh_home_reload(void)
{
    lv_obj_t *old = s_home;

    s_atlas_parked = 0;
    mem_dump("reload_before");
    atlas_cancel();
    if (s_st_timer != NULL) {
        lv_timer_pause(s_st_timer);
    }
    s_home = NULL;
    s_net_lbl = NULL;
    s_sig = NULL;
    s_sim_lbl = NULL;
    s_clock_lbl = NULL;
    s_code_lbl = NULL;
    s_bat_lbl = NULL;
    memset(s_tiles, 0, sizeof(s_tiles));
    memset(s_dots, 0, sizeof(s_dots));
    memset(s_sig_bars, 0, sizeof(s_sig_bars));
    s_sig_level = -1;
    s_lowbat_hits = 0;
    if (old != NULL) {
        lv_obj_delete(old);
    }
    atlas_free_bufs();
    xzh_home_ui_init();
    mem_dump("reload_after");
    if (s_st_timer != NULL) {
        lv_timer_resume(s_st_timer);
    }
}

void xzh_home_set_activation_code(const char *code)
{
    if (code == NULL || code[0] == '\0') {
        s_act_code[0] = '\0';
        return;
    }
    snprintf(s_act_code, sizeof(s_act_code), "%s", code);
}

static void set_label(lv_obj_t *lbl, const char *text)
{
    if (lbl == NULL || text == NULL) {
        return;
    }
    if (strcmp(lv_label_get_text(lbl), text) != 0) {
        lv_label_set_text(lbl, text);
    }
}

static int csq_level(int csq)
{
    if (csq < 0 || csq > 31) {
        return 0;
    }
    if (csq <= 9) {
        return 1;
    }
    if (csq <= 14) {
        return 2;
    }
    if (csq <= 19) {
        return 3;
    }
    return 4;
}

static int wifi_rssi_connected(int *rssi)
{
    wifi_link_status_t link;

    os_memset(&link, 0, sizeof(link));
    if (bk_wifi_sta_get_link_status(&link) != BK_OK) {
        return 0;
    }
    if (link.state != WIFI_LINKSTATE_STA_GOT_IP &&
        link.state != WIFI_LINKSTATE_STA_CONNECTED) {
        return 0;
    }
    if (rssi != NULL) {
        *rssi = link.rssi;
    }
    return 1;
}

static void refresh_signal(int show, int level)
{
    int i;

    if (s_sig == NULL) {
        return;
    }
    if (!show) {
        if (!lv_obj_has_flag(s_sig, LV_OBJ_FLAG_HIDDEN)) {
            lv_obj_add_flag(s_sig, LV_OBJ_FLAG_HIDDEN);
        }
        s_sig_level = -1;
        return;
    }
    if (lv_obj_has_flag(s_sig, LV_OBJ_FLAG_HIDDEN)) {
        lv_obj_remove_flag(s_sig, LV_OBJ_FLAG_HIDDEN);
    }
    if (level == s_sig_level) {
        return;
    }
    s_sig_level = level;
    for (i = 0; i < 4; i++) {
        if (s_sig_bars[i] == NULL) {
            continue;
        }
        lv_obj_set_style_bg_color(s_sig_bars[i],
                                  lv_color_hex(i < level ? 0xFFFFFF : 0x4B5563), 0);
    }
}

static void refresh_status(void)
{
    char buf[40];
    time_t now;
    struct tm tm;
    int cell = xzh_net_is_cell();

    /* Saved mode owns the icon: WiFi never paints the 4G bar widget.
     * 4G CSQ is cached from before PPP — do not send AT while up. */
    if (s_net_lbl != NULL) {
        lv_obj_set_style_text_color(s_net_lbl, lv_color_white(), 0);
    }
    if (cell) {
        int csq = bk_modem_at_csq_value();

        refresh_signal(1, csq_level(csq));
        if (s_net_lbl != NULL) {
            if (csq >= 0 && csq <= 31) {
                snprintf(buf, sizeof(buf), "4G %d", csq);
            } else {
                snprintf(buf, sizeof(buf), "4G");
            }
            set_label(s_net_lbl, buf);
        }
    } else {
        int rssi = 0;

        refresh_signal(0, 0);
        if (s_net_lbl != NULL) {
            if (wifi_rssi_connected(&rssi)) {
                snprintf(buf, sizeof(buf), LV_SYMBOL_WIFI " %ddBm", rssi);
            } else {
                snprintf(buf, sizeof(buf), LV_SYMBOL_WIFI " WiFi");
            }
            set_label(s_net_lbl, buf);
        }
    }
    if (s_sim_lbl != NULL) {
        if (cell) {
            set_label(s_sim_lbl, xzh_i18n_t(xzh_net_sim_slot() == 0 ? "外置卡" : "内置卡"));
            lv_obj_remove_flag(s_sim_lbl, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_sim_lbl, LV_OBJ_FLAG_HIDDEN);
        }
    }

    if (s_clock_lbl != NULL) {
        now = time(NULL);
        localtime_r(&now, &tm);
        if (tm.tm_year + 1900 >= 2025) {
            snprintf(buf, sizeof(buf), "%02d:%02d", tm.tm_hour, tm.tm_min);
        } else {
            snprintf(buf, sizeof(buf), "%s", "--:--");
        }
        set_label(s_clock_lbl, buf);
    }

    if (s_code_lbl != NULL) {
        if (s_act_code[0] != '\0') {
            snprintf(buf, sizeof(buf), xzh_i18n_t("验证码: %s"), s_act_code);
            set_label(s_code_lbl, buf);
            lv_obj_remove_flag(s_code_lbl, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_code_lbl, LV_OBJ_FLAG_HIDDEN);
        }
    }

    if (s_bat_lbl != NULL) {
        xzh_batt_t s;
        const char *icon = LV_SYMBOL_BATTERY_FULL;
        lv_color_t color = lv_color_white();

        if (xzh_batt_get(&s) == BK_OK) {
            if (s.charging) {
                icon = LV_SYMBOL_CHARGE;
            } else if (s.percent >= 80) {
                icon = LV_SYMBOL_BATTERY_FULL;
            } else if (s.percent >= 60) {
                icon = LV_SYMBOL_BATTERY_3;
            } else if (s.percent >= 40) {
                icon = LV_SYMBOL_BATTERY_2;
            } else if (s.percent >= 20) {
                icon = LV_SYMBOL_BATTERY_1;
            } else {
                icon = LV_SYMBOL_BATTERY_EMPTY;
                color = lv_color_hex(0xF87171);
            }
            snprintf(buf, sizeof(buf), "%s %u%%", icon, (unsigned)s.percent);
            set_label(s_bat_lbl, buf);
            lv_obj_set_style_text_color(s_bat_lbl, color, 0);

            /* Filtered percent; xzh_batt_get() already dropped bad voltages. */
            if (!s.charging && s.percent <= LOWBAT_PCT) {
                if (s_lowbat_hits < LOWBAT_HITS) {
                    s_lowbat_hits++;
                }
                if (s_lowbat_hits >= LOWBAT_HITS) {
                    xzh_pwr_request_shutdown("lowbat");
                }
            } else {
                s_lowbat_hits = 0;
            }
        } else {
            /* No reading, or an impossible voltage: do not show it as full. */
            set_label(s_bat_lbl, LV_SYMBOL_BATTERY_EMPTY " --");
            lv_obj_set_style_text_color(s_bat_lbl, lv_color_hex(0x9AA3B2), 0);
            s_lowbat_hits = 0;
        }
    }
}

static void on_status_timer(lv_timer_t *t)
{
    (void)t;
    refresh_status();
}

static void build_status(lv_obj_t *scr)
{
    lv_obj_t *bar;
    lv_obj_t *left;
    lv_obj_t *wifi;
    lv_obj_t *mid;
    lv_obj_t *clock;
    lv_obj_t *code;

    bar = lv_obj_create(scr);
    flat(bar);
    lv_obj_set_size(bar, HOME_W, HOME_BAR_H);
    lv_obj_align(bar, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_set_style_bg_color(bar, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_flex_flow(bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(bar, LV_FLEX_ALIGN_SPACE_BETWEEN,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_left(bar, 18, 0);
    lv_obj_set_style_pad_right(bar, 18, 0);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE);

    left = lv_obj_create(bar);
    flat(left);
    lv_obj_set_size(left, LV_SIZE_CONTENT, HOME_BAR_H);
    lv_obj_set_flex_flow(left, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(left, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(left, 6, 0);
    lv_obj_remove_flag(left, LV_OBJ_FLAG_SCROLLABLE);

    s_sig = lv_obj_create(left);
    flat(s_sig);
    lv_obj_set_size(s_sig, 26, 20);
    lv_obj_set_flex_flow(s_sig, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_sig, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_END,
                          LV_FLEX_ALIGN_END);
    lv_obj_set_style_pad_column(s_sig, 2, 0);
    lv_obj_remove_flag(s_sig, LV_OBJ_FLAG_SCROLLABLE);
    {
        static const int heights[] = {6, 10, 14, 18};
        int i;

        for (i = 0; i < 4; i++) {
            lv_obj_t *tick = lv_obj_create(s_sig);

            flat(tick);
            lv_obj_set_size(tick, 4, heights[i]);
            lv_obj_set_style_bg_color(tick, lv_color_hex(0x4B5563), 0);
            lv_obj_set_style_bg_opa(tick, LV_OPA_COVER, 0);
            lv_obj_set_style_radius(tick, 1, 0);
            s_sig_bars[i] = tick;
        }
    }
    lv_obj_add_flag(s_sig, LV_OBJ_FLAG_HIDDEN);

    wifi = lv_label_create(left);
    lv_obj_set_style_text_font(wifi, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(wifi, lv_color_white(), 0);
    lv_label_set_text(wifi, LV_SYMBOL_WIFI " WiFi");
    s_net_lbl = wifi;

    s_sim_lbl = lv_label_create(left);
    lv_obj_set_style_text_font(s_sim_lbl, xzh_font_zh(), 0);
    lv_obj_set_style_text_color(s_sim_lbl, lv_color_hex(0xC9D1D9), 0);
    lv_label_set_text(s_sim_lbl, xzh_i18n_t(xzh_net_sim_slot() == 0 ? "外置卡" : "内置卡"));
    lv_obj_add_flag(s_sim_lbl, LV_OBJ_FLAG_HIDDEN);

    mid = lv_obj_create(bar);
    flat(mid);
    lv_obj_set_size(mid, LV_SIZE_CONTENT, HOME_BAR_H);
    lv_obj_set_flex_flow(mid, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(mid, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(mid, 12, 0);
    lv_obj_remove_flag(mid, LV_OBJ_FLAG_SCROLLABLE);
    clock = lv_label_create(mid);
    lv_obj_set_style_text_font(clock, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(clock, lv_color_white(), 0);
    lv_label_set_text(clock, "--:--");
    s_clock_lbl = clock;
    code = lv_label_create(mid);
    lv_obj_set_style_text_font(code, xzh_font_zh(), 0);
    lv_obj_set_style_text_color(code, lv_color_hex(0xFFCC00), 0);
    {
        char dash[24];

        snprintf(dash, sizeof(dash), xzh_i18n_t("验证码: %s"), "------");
        lv_label_set_text(code, dash);
    }
    lv_obj_add_flag(code, LV_OBJ_FLAG_HIDDEN);
    s_code_lbl = code;

    s_bat_lbl = lv_label_create(bar);
    lv_obj_set_style_text_font(s_bat_lbl, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_bat_lbl, lv_color_white(), 0);
    lv_label_set_text(s_bat_lbl, LV_SYMBOL_BATTERY_FULL);
    refresh_status();
    if (s_st_timer == NULL) {
        s_st_timer = lv_timer_create(on_status_timer, 1000, NULL);
    }
}

static void build_page(lv_obj_t *tile, int page)
{
    static int32_t col_dsc[] = {HOME_CELL_W, HOME_CELL_W, HOME_CELL_W, LV_GRID_TEMPLATE_LAST};
    static int32_t row_dsc[] = {HOME_CELL_H, HOME_CELL_H, HOME_CELL_H, LV_GRID_TEMPLATE_LAST};
    int i;

    flat(tile);
    lv_obj_set_style_bg_color(tile, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_left(tile, HOME_PAD_H, 0);
    lv_obj_set_style_pad_right(tile, HOME_PAD_H, 0);
    lv_obj_set_style_pad_top(tile, HOME_PAD_V, 0);
    lv_obj_set_style_pad_bottom(tile, HOME_PAD_V, 0);
    lv_obj_set_style_pad_column(tile, 60, 0);
    lv_obj_set_style_pad_row(tile, 36, 0);
    lv_obj_set_style_grid_column_dsc_array(tile, col_dsc, 0);
    lv_obj_set_style_grid_row_dsc_array(tile, row_dsc, 0);
    lv_obj_set_layout(tile, LV_LAYOUT_GRID);
    lv_obj_remove_flag(tile, LV_OBJ_FLAG_SCROLLABLE);

    for (i = 0; i < HOME_PER_PAGE; i++) {
        int idx = page * HOME_PER_PAGE + i;
        const home_app_t *app;
        lv_obj_t *cell;
        lv_obj_t *icon;
        lv_obj_t *name;

        if (idx >= HOME_APP_CNT) {
            break;
        }
        app = &s_apps[idx];
        cell = lv_obj_create(tile);
        flat(cell);
        lv_obj_set_size(cell, HOME_CELL_W, HOME_CELL_H);
        lv_obj_set_grid_cell(cell, LV_GRID_ALIGN_CENTER, i % 3, 1,
                             LV_GRID_ALIGN_CENTER, i / 3, 1);
        lv_obj_add_flag(cell, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(cell, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_event_cb(cell, on_app, LV_EVENT_CLICKED, (void *)(uintptr_t)idx);

        icon = lv_image_create(cell);
        if (s_icon_ok[idx]) {
            lv_image_set_src(icon, &s_icon_dsc[idx]);
        }
        lv_obj_set_size(icon, HOME_ICON, HOME_ICON);
        lv_obj_align(icon, LV_ALIGN_TOP_MID, 0, 0);
        lv_obj_remove_flag(icon, LV_OBJ_FLAG_CLICKABLE);

        name = lv_label_create(cell);
        lv_obj_set_width(name, HOME_CELL_W);
        lv_obj_set_style_text_font(name, xzh_font_zh_bold(), 0);
        lv_obj_set_style_text_color(name, lv_color_white(), 0);
        lv_obj_set_style_text_align(name, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_text(name, xzh_i18n_t(app->name));
        lv_obj_align(name, LV_ALIGN_TOP_MID, 0, HOME_ICON + 6);
        lv_obj_remove_flag(name, LV_OBJ_FLAG_CLICKABLE);
    }
}

static void build_dots(lv_obj_t *scr)
{
    lv_obj_t *row;
    int i;

    row = lv_obj_create(scr);
    flat(row);
    lv_obj_set_size(row, HOME_W, HOME_DOT_H);
    lv_obj_align(row, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_color(row, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 12, 0);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    for (i = 0; i < HOME_PAGES; i++) {
        s_dots[i] = lv_obj_create(row);
        lv_obj_set_size(s_dots[i], 8, 8);
        lv_obj_set_style_radius(s_dots[i], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_border_width(s_dots[i], 0, 0);
        lv_obj_set_style_bg_opa(s_dots[i], LV_OPA_COVER, 0);
        lv_obj_remove_flag(s_dots[i], LV_OBJ_FLAG_SCROLLABLE);
    }
    set_dot(0);
}

void xzh_home_prepare(void)
{
    if (s_icons_ready) {
        return;
    }
    decode_icons();
    s_icons_ready = 1;
}

void xzh_home_ui_init(void)
{
    static const lv_dir_t dirs[HOME_PAGES] = {
        LV_DIR_RIGHT,
        LV_DIR_LEFT | LV_DIR_RIGHT,
        LV_DIR_LEFT,
    };
    lv_obj_t *tv;
    int i;

    xzh_home_prepare();

    s_home = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_home, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_home, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_home, LV_OBJ_FLAG_SCROLLABLE);

    build_status(s_home);

    tv = lv_tileview_create(s_home);
    lv_obj_set_size(tv, HOME_W, HOME_PAGE_H);
    lv_obj_align(tv, LV_ALIGN_TOP_MID, 0, HOME_BAR_H);
    lv_obj_set_style_bg_color(tv, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(tv, LV_OPA_COVER, 0);
    lv_obj_set_scrollbar_mode(tv, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(tv, on_page, LV_EVENT_VALUE_CHANGED, NULL);

    for (i = 0; i < HOME_PAGES; i++) {
        s_tiles[i] = lv_tileview_add_tile(tv, i, 0, dirs[i]);
        build_page(s_tiles[i], i);
    }
    build_dots(s_home);
    lv_screen_load(s_home);
    if (strcmp(xzh_pwr_active(), "home") != 0) {
        xzh_pwr_load("home");
    }
    mem_dump("home_ui");
    atlas_schedule();
}
