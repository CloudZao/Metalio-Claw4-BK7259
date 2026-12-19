/*
 * Page-1 apps: chat, Wi-Fi, music, calendar, camera.
 * Camera is xzh_cam (ESP layout, 180° preview, album, right-swipe).
 * Leaving music does not send AT+MODE=1 (that reboots the dongle).
 */
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "lvgl.h"
#include "xzh_apps.h"
#include "xzh_home.h"
#include "xzh_factory.h"
#include "xzh_net.h"
#include "xzh_chat.h"
#include "xzh_font.h"
#include "xzh_audio.h"
#include "xzh_loc.h"
#include "xzh_sd.h"
#include "xzh_level.h"
#include "xzh_calc.h"
#include "xzh_mag.h"
#include "xzh_weather.h"
#include "xzh_game.h"
#include "xzh_info.h"
#include "xzh_set.h"
#include "xzh_radio.h"
#include "xzh_rec.h"
#include "xzh_cam.h"
#include "xzh_vrec.h"
#include "xzh_call.h"
#include "xzh_test.h"
#include "xzh_pwr.h"

#include "os/os.h"
#include "os/mem.h"
#include "bk_posix.h"
#include <components/log.h>
#include <components/bk_display.h>
#include <components/bk_frame_buffer.h>
#include <components/avdk_utils/avdk_error.h>
#include <common/avdk_pixel_types.h>
#include "lv_vendor.h"
#include <driver/gpio.h>
#include "gpio_driver.h"
#include "bt_gpio_ext.h"

#if CONFIG_TP
#include "driver/drv_tp.h"
#endif

#if CONFIG_AVI_PLAYER && CONFIG_BK_VIDEO_PLAYER_ENABLE_HW_H264_VIDEO_DECODER
#include "components/bk_video_player/bk_video_player_types.h"
#include "components/bk_video_player/bk_video_player_engine.h"
#include "components/bk_video_player/container_parser/bk_video_player_mp4_parser.h"
#include "components/bk_video_player/video_decoder/bk_video_player_hw_h264_decoder.h"
#if CONFIG_BK_VIDEO_PLAYER_ENABLE_AAC_AUDIO_DECODER
#include "components/bk_video_player/audio_decoder/bk_video_player_aac_decoder.h"
#endif
#endif

extern bk_display_ctlr_handle_t xzh_display_handle_get(void);

#define TAG "xzh_app"
#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)

#define APP_CHAT 0
#define APP_WIFI 1
#define APP_CALL 3
#define APP_MUSIC 4
#define APP_CAL 5
#define APP_VREC 6
#define APP_TV 7
#define APP_CAM 8
#define APP_GPS 9
#define APP_LEVEL 10
#define APP_MAG 11
#define APP_CALC 13
#define APP_WEATHER 14
#define APP_SD 15
#define APP_2048 17
#define APP_INFO 18
#define APP_SET 21
#define APP_RADIO 22
#define APP_REC 23

#define TV_DIR   "/sd0/mp4"
#define TV_MAX   16
#define TV_NAME  64

enum {
    PAGE_NONE = 0,
    PAGE_MUSIC,
};

static lv_obj_t *s_page;
static lv_timer_t *s_timer;
static int s_kind;
static lv_obj_t *s_status;

static char s_msg[64];
static volatile int s_msg_seq;
static int s_msg_seen;

static volatile int s_bt_up;
static volatile int s_music_busy;
static volatile int s_at_busy;
static char s_at_line[24];

static char s_tv_name[TV_MAX][TV_NAME];
static int s_tv_cnt;

static void msg_set(const char *text)
{
    snprintf(s_msg, sizeof(s_msg), "%s", text);
    s_msg_seq++;
}

static void style_label(lv_obj_t *lbl, lv_color_t color)
{
    lv_obj_set_style_text_font(lbl, xzh_font_zh(), 0);
    lv_obj_set_style_text_color(lbl, color, 0);
}

static void page_close(void)
{
    s_kind = PAGE_NONE;
    s_status = NULL;
    if (s_timer != NULL) {
        lv_timer_delete(s_timer);
        s_timer = NULL;
    }
    xzh_net_close();
    xzh_chat_close();
    xzh_loc_close();
    xzh_sd_close();
    xzh_level_close();
    xzh_calc_close();
    xzh_mag_close();
    xzh_weather_close();
    xzh_game_close();
    xzh_info_close();
    xzh_set_close();
    xzh_radio_close();
    xzh_cam_close();
    xzh_vrec_close();
    xzh_call_close();
    xzh_pin_close();
    xzh_home_show();
    if (s_page != NULL) {
        lv_obj_t *page = s_page;

        s_page = NULL;
        lv_obj_delete(page);
    }
}

static void on_back(lv_event_t *e)
{
    (void)e;
    page_close();
}

static lv_obj_t *add_button(lv_obj_t *parent, const char *text, lv_event_cb_t cb, void *user)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_t *lbl;

    lv_obj_set_style_bg_color(btn, lv_color_hex(0x222222), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_radius(btn, 8, 0);
    if (cb != NULL) {
        lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, user);
    }
    lbl = lv_label_create(btn);
    style_label(lbl, lv_color_white());
    lv_label_set_text(lbl, text);
    lv_obj_center(lbl);
    return btn;
}

static lv_obj_t *page_begin(const char *title)
{
    lv_obj_t *scr;
    lv_obj_t *back;
    lv_obj_t *name;

    page_close();
    scr = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    s_page = scr;

    back = add_button(scr, "返回", on_back, NULL);
    lv_obj_set_size(back, 120, 56);
    lv_obj_align(back, LV_ALIGN_TOP_LEFT, 16, 12);

    name = lv_label_create(scr);
    style_label(name, lv_color_white());
    lv_label_set_text(name, title);
    lv_obj_align(name, LV_ALIGN_TOP_MID, 0, 24);
    return scr;
}

static void page_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (s_kind == PAGE_MUSIC &&
        s_status != NULL && s_msg_seq != s_msg_seen) {
        s_msg_seen = s_msg_seq;
        lv_label_set_text(s_status, s_msg);
    }
}

static void arm_timer(void)
{
    s_msg_seen = s_msg_seq - 1;
    s_timer = lv_timer_create(page_timer_cb, 300, NULL);
}

static void open_chat(void)
{
    xzh_chat_open();
}

static bool bh_link(void)
{
    bk_gpio_enable_output(GPIO_47);
    bk_gpio_set_output_high(GPIO_47);
    bt_gpio_ext_init();
    for (int i = 0; i < 10; i++) {
        if (bt_gpio_ext_ping() == BK_OK) {
            (void)bt_gpio_ext_write_pin(BT_GPIO_EXT_PIN_USB_MUX_SEL,
                                        BT_GPIO_EXT_USB_MUX_SAFE_LEVEL);
            (void)bt_gpio_ext_write_pin(BT_GPIO_EXT_PIN_AUDIO_MUX_SEL,
                                        BT_GPIO_EXT_AUDIO_MUX_BT_LEVEL);
            (void)bt_gpio_ext_write_pin(BT_GPIO_EXT_PIN_PA_EN,
                                        BT_GPIO_EXT_PA_ON_LEVEL);
            return true;
        }
        rtos_delay_milliseconds(200);
    }
    return false;
}

static void music_worker(beken_thread_arg_t arg)
{
    (void)arg;
    s_bt_up = 0;
    if (!bh_link()) {
        msg_set("蓝牙未连接");
        s_music_busy = 0;
        rtos_delete_thread(NULL);
        return;
    }
    /* Mode 3 is A2DP. Do not send AT+MODE=1 on the way out. */
    bt_gpio_ext_send_at("AT+RX=1");
    rtos_delay_milliseconds(700);
    bt_gpio_ext_send_at("AT+MODE=3");
    cli_app_audio_bt_invalidate_mode();
    rtos_delay_milliseconds(2000);
    if (!bh_link()) {
        msg_set("蓝牙未连接");
        s_music_busy = 0;
        rtos_delete_thread(NULL);
        return;
    }
    s_bt_up = 1;
    msg_set("蓝牙音乐");
    s_music_busy = 0;
    LOGI("music mode 3\r\n");
    rtos_delete_thread(NULL);
}

static void at_worker(beken_thread_arg_t arg)
{
    (void)arg;
    bt_gpio_ext_send_at(s_at_line);
    s_at_busy = 0;
    rtos_delete_thread(NULL);
}

static void on_music(lv_event_t *e)
{
    const char *cmd = lv_event_get_user_data(e);
    beken_thread_t th = NULL;

    if (!s_bt_up) {
        msg_set("蓝牙未连接");
        return;
    }
    if (s_at_busy || cmd == NULL) {
        return;
    }
    snprintf(s_at_line, sizeof(s_at_line), "%s", cmd);
    s_at_busy = 1;
    if (rtos_create_psram_thread(&th, 5, "xzh_at", at_worker, 4096, NULL) != BK_OK) {
        s_at_busy = 0;
    }
}

static void open_music(void)
{
    lv_obj_t *scr = page_begin("音乐");
    lv_obj_t *row;
    beken_thread_t th = NULL;

    s_kind = PAGE_MUSIC;
    s_status = lv_label_create(scr);
    style_label(s_status, lv_color_hex(0xFFCC00));
    lv_label_set_text(s_status, "正在连接");
    lv_obj_align(s_status, LV_ALIGN_TOP_MID, 0, 120);
    msg_set("正在连接");

    row = lv_obj_create(scr);
    lv_obj_set_size(row, 680, 80);
    lv_obj_align(row, LV_ALIGN_CENTER, 0, -20);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    add_button(row, "上一首", on_music, "AT+PREV");
    add_button(row, "播放", on_music, "AT+PP");
    add_button(row, "下一首", on_music, "AT+NEXT");

    row = lv_obj_create(scr);
    lv_obj_set_size(row, 480, 80);
    lv_obj_align(row, LV_ALIGN_CENTER, 0, 80);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    add_button(row, "音量-", on_music, "AT+VOLDOWN");
    add_button(row, "音量+", on_music, "AT+VOLUP");

    arm_timer();
    lv_screen_load(scr);
    if (s_bt_up) {
        msg_set("蓝牙音乐");
        return;
    }
    if (s_music_busy) {
        return;
    }
    s_music_busy = 1;
    if (rtos_create_psram_thread(&th, 5, "xzh_bt", music_worker, 8192, NULL) != BK_OK) {
        s_music_busy = 0;
        msg_set("蓝牙未连接");
    }
}

static int month_days(int year, int mon)
{
    static const int mdays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int d = mdays[mon];

    if (mon == 1 && ((year % 4 == 0 && year % 100 != 0) || year % 400 == 0)) {
        d = 29;
    }
    return d;
}

static void open_cal(void)
{
    static int32_t cols[] = {90, 90, 90, 90, 90, 90, 90, LV_GRID_TEMPLATE_LAST};
    static int32_t rows[] = {36, 64, 64, 64, 64, 64, 64, LV_GRID_TEMPLATE_LAST};
    static const char *week[] = {"一", "二", "三", "四", "五", "六", "日"};
    lv_obj_t *scr = page_begin("日历");
    lv_obj_t *title;
    lv_obj_t *grid;
    time_t now = time(NULL);
    struct tm tm;
    int year;
    int mon;
    int today;
    int lead;
    int dim;
    bool valid;
    char buf[32];

    localtime_r(&now, &tm);
    year = tm.tm_year + 1900;
    mon = tm.tm_mon;
    today = tm.tm_mday;
    valid = year >= 2025;

    title = lv_label_create(scr);
    style_label(title, valid ? lv_color_white() : lv_color_hex(0x888888));
    if (valid) {
        snprintf(buf, sizeof(buf), "%d年%d月", year, mon + 1);
    } else {
        snprintf(buf, sizeof(buf), "%s", "时间未设置");
    }
    lv_label_set_text(title, buf);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 80);

    memset(&tm, 0, sizeof(tm));
    tm.tm_year = year - 1900;
    tm.tm_mon = mon;
    tm.tm_mday = 1;
    mktime(&tm);
    lead = (tm.tm_wday + 6) % 7;
    dim = month_days(year, mon);

    grid = lv_obj_create(scr);
    lv_obj_set_size(grid, 630, 420);
    lv_obj_align(grid, LV_ALIGN_TOP_MID, 0, 140);
    lv_obj_set_style_bg_opa(grid, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(grid, 0, 0);
    lv_obj_set_style_pad_all(grid, 0, 0);
    lv_obj_set_style_grid_column_dsc_array(grid, cols, 0);
    lv_obj_set_style_grid_row_dsc_array(grid, rows, 0);
    lv_obj_set_layout(grid, LV_LAYOUT_GRID);
    lv_obj_remove_flag(grid, LV_OBJ_FLAG_SCROLLABLE);

    for (int c = 0; c < 7; c++) {
        lv_obj_t *lbl = lv_label_create(grid);
        bool weekend = c >= 5;

        style_label(lbl, weekend ? lv_color_hex(0xF87171) : lv_color_hex(0x888888));
        lv_label_set_text(lbl, week[c]);
        lv_obj_set_grid_cell(lbl, LV_GRID_ALIGN_CENTER, c, 1, LV_GRID_ALIGN_CENTER, 0, 1);
    }
    for (int i = 0; i < 42; i++) {
        int day = i - lead + 1;
        int col = i % 7;
        int row = i / 7 + 1;
        lv_obj_t *lbl;
        lv_color_t color = lv_color_white();

        if (day < 1 || day > dim) {
            continue;
        }
        lbl = lv_label_create(grid);
        if (!valid) {
            color = lv_color_hex(0x666666);
        } else if (day == today) {
            color = lv_color_hex(0xFFCC00);
        } else if (col >= 5) {
            color = lv_color_hex(0xF87171);
        }
        style_label(lbl, color);
        lv_label_set_text_fmt(lbl, "%d", day);
        lv_obj_set_grid_cell(lbl, LV_GRID_ALIGN_CENTER, col, 1, LV_GRID_ALIGN_CENTER, row, 1);
    }
    lv_screen_load(scr);
}

static int name_is_mp4(const char *name)
{
    int len = (int)strlen(name);

    if (len < 5) {
        return 0;
    }
    name += len - 4;
    return name[0] == '.' &&
           (name[1] == 'm' || name[1] == 'M') &&
           (name[2] == 'p' || name[2] == 'P') &&
           name[3] == '4';
}

static void tv_scan(void)
{
    DIR *dir;
    struct dirent *ent;

    s_tv_cnt = 0;
    dir = bk_vfs_opendir(TV_DIR);
    if (dir == NULL) {
        LOGI("no %s\r\n", TV_DIR);
        return;
    }
    while ((ent = bk_vfs_readdir(dir)) != NULL && s_tv_cnt < TV_MAX) {
        if (ent->d_name[0] == '.') {
            continue;
        }
        if (ent->d_type == DT_DIR) {
            continue;
        }
        if (!name_is_mp4(ent->d_name)) {
            continue;
        }
        snprintf(s_tv_name[s_tv_cnt], TV_NAME, "%s", ent->d_name);
        s_tv_cnt++;
    }
    bk_vfs_closedir(dir);
    LOGI("mp4 count %d\r\n", s_tv_cnt);
}

static char s_tv_path[96];
static volatile int s_tv_busy;

#if CONFIG_AVI_PLAYER && CONFIG_BK_VIDEO_PLAYER_ENABLE_HW_H264_VIDEO_DECODER

static volatile int s_tv_done;
static volatile int s_tv_fail;
static int s_tv_frames;
static int s_tv_spk;
static uint32_t s_tv_audio_sr;
static uint32_t s_tv_audio_ch;
static bk_display_ctlr_handle_t s_tv_dpu;

/* 1 s of 16 kHz mono. The decode callback only copies into this ring.
 * A separate thread blocks on I2S, so an SD read is never stuck behind the speaker. */
#define TV_PCM_SAMPLES 16000
static int16_t *s_pcm_ring;
static uint32_t s_pcm_w;
static uint32_t s_pcm_r;
static beken_mutex_t s_pcm_lock;
static volatile int s_spk_run;
static beken_thread_t s_spk_th;
static uint32_t s_pcm_drop;

#define TV_SLAB_ALIGN 64U
#define TV_PKT_PAD    2048U

static uint32_t tv_slab_size(uint32_t n)
{
    return (n + TV_SLAB_ALIGN - 1U) & ~(TV_SLAB_ALIGN - 1U);
}

static avdk_err_t tv_pkt_alloc(void *user_data, video_player_buffer_t *buffer)
{
    uint32_t requested;
    void *frame;

    (void)user_data;
    if (buffer == NULL || buffer->length == 0) {
        return AVDK_ERR_INVAL;
    }
    requested = buffer->length;
    frame = bk_frame_buffer_malloc(MEM_SLAB_HEAP_CODED,
                                   tv_slab_size(requested + TV_PKT_PAD));
    if (frame == NULL) {
        buffer->data = NULL;
        buffer->frame_buffer = NULL;
        buffer->length = 0;
        return AVDK_ERR_NOMEM;
    }
    buffer->data = frame;
    buffer->frame_buffer = frame;
    buffer->length = requested;
    buffer->user_data = NULL;
    return AVDK_ERR_OK;
}

static void tv_pkt_free(void *user_data, video_player_buffer_t *buffer)
{
    (void)user_data;
    if (buffer == NULL) {
        return;
    }
    if (buffer->frame_buffer != NULL) {
        bk_frame_buffer_free(buffer->frame_buffer);
        buffer->frame_buffer = NULL;
    }
    buffer->data = NULL;
    buffer->length = 0;
    buffer->pts = 0;
    buffer->user_data = NULL;
}

static avdk_err_t tv_yuv_alloc(void *user_data, video_player_buffer_t *buffer)
{
    uint32_t requested;
    void *frame;

    (void)user_data;
    if (buffer == NULL || buffer->length == 0) {
        return AVDK_ERR_INVAL;
    }
    requested = buffer->length;
    frame = bk_frame_buffer_malloc(MEM_SLAB_HEAP_UNCODED,
                                   tv_slab_size(requested + TV_PKT_PAD));
    if (frame == NULL) {
        frame = bk_frame_buffer_malloc(MEM_SLAB_HEAP_CODED,
                                       tv_slab_size(requested + TV_PKT_PAD));
    }
    if (frame == NULL) {
        buffer->data = NULL;
        buffer->frame_buffer = NULL;
        buffer->length = 0;
        return AVDK_ERR_NOMEM;
    }
    buffer->data = frame;
    buffer->frame_buffer = NULL;
    buffer->length = requested;
    buffer->user_data = NULL;
    return AVDK_ERR_OK;
}

static void tv_yuv_free(void *user_data, video_player_buffer_t *buffer)
{
    (void)user_data;
    if (buffer == NULL) {
        return;
    }
    if (buffer->data != NULL) {
        (void)bk_video_player_hw_h264_decoder_free_output_frame(buffer->data);
    }
    buffer->data = NULL;
    buffer->frame_buffer = NULL;
    buffer->length = 0;
    buffer->pts = 0;
    buffer->user_data = NULL;
}

static avdk_err_t tv_audio_alloc(void *user_data, video_player_buffer_t *buffer)
{
    uint32_t requested;

    (void)user_data;
    if (buffer == NULL || buffer->length == 0) {
        return AVDK_ERR_INVAL;
    }
    requested = buffer->length;
    /* SRAM is already full once H264+GPU are up. AAC packets and PCM live in PSRAM. */
    buffer->data = (uint8_t *)psram_malloc(requested + TV_PKT_PAD);
    if (buffer->data == NULL) {
        buffer->length = 0;
        return AVDK_ERR_NOMEM;
    }
    buffer->frame_buffer = NULL;
    buffer->length = requested;
    buffer->user_data = NULL;
    return AVDK_ERR_OK;
}

static void tv_audio_free(void *user_data, video_player_buffer_t *buffer)
{
    (void)user_data;
    if (buffer == NULL) {
        return;
    }
    if (buffer->data != NULL) {
        psram_free(buffer->data);
        buffer->data = NULL;
    }
    buffer->length = 0;
    buffer->pts = 0;
    buffer->frame_buffer = NULL;
    buffer->user_data = NULL;
}

static avdk_err_t tv_flush_free(void *frame)
{
    return bk_video_player_hw_h264_decoder_free_output_frame(frame);
}

static void tv_video_done(void *user_data,
                          const video_player_video_frame_meta_t *meta,
                          video_player_buffer_t *buffer)
{
    void *pixel;

    (void)user_data;
    if (buffer == NULL || buffer->data == NULL || s_tv_dpu == NULL) {
        return;
    }
    pixel = buffer->data;
    buffer->data = NULL;
    buffer->length = 0;

    if (s_tv_frames == 0) {
        bk_display_pixel_format_config_t fmt = {
            .format = BK_PIXEL_FORMAT_ARGB8888,
            .decompress = true,
        };
        (void)bk_display_pixel_format_set(s_tv_dpu, &fmt);
        LOGI("frame %ux%u fmt=%d\r\n",
             meta ? meta->video.width : 0,
             meta ? meta->video.height : 0,
             meta ? (int)meta->output_format : -1);
    }
    s_tv_frames++;
    if ((s_tv_frames % 30) == 0) {
        LOGI("frames %d\r\n", s_tv_frames);
    }
    if (bk_display_flush(s_tv_dpu, pixel, tv_flush_free) != AVDK_ERR_OK) {
        (void)bk_video_player_hw_h264_decoder_free_output_frame(pixel);
    }
}

static uint32_t tv_pcm_used(void)
{
    return s_pcm_w - s_pcm_r;
}

static void tv_pcm_push(const int16_t *pcm, int n)
{
    uint32_t used;
    uint32_t i;

    if (s_pcm_ring == NULL || s_pcm_lock == NULL || n <= 0) {
        return;
    }
    rtos_lock_mutex(&s_pcm_lock);
    used = tv_pcm_used();
    if (used + (uint32_t)n > TV_PCM_SAMPLES) {
        s_pcm_drop++;
        if ((s_pcm_drop % 50) == 1) {
            LOGI("pcm drop %u\r\n", (unsigned)s_pcm_drop);
        }
        rtos_unlock_mutex(&s_pcm_lock);
        return;
    }
    for (i = 0; i < (uint32_t)n; i++) {
        s_pcm_ring[(s_pcm_w + i) % TV_PCM_SAMPLES] = pcm[i];
    }
    s_pcm_w += (uint32_t)n;
    rtos_unlock_mutex(&s_pcm_lock);
}

static int tv_pcm_pop(int16_t *pcm, int maxn)
{
    uint32_t used;
    uint32_t n;
    uint32_t i;

    if (s_pcm_ring == NULL || s_pcm_lock == NULL || maxn <= 0) {
        return 0;
    }
    rtos_lock_mutex(&s_pcm_lock);
    used = tv_pcm_used();
    n = used;
    if (n > (uint32_t)maxn) {
        n = (uint32_t)maxn;
    }
    for (i = 0; i < n; i++) {
        pcm[i] = s_pcm_ring[(s_pcm_r + i) % TV_PCM_SAMPLES];
    }
    s_pcm_r += n;
    rtos_unlock_mutex(&s_pcm_lock);
    return (int)n;
}

static void tv_spk_thread(beken_thread_arg_t arg)
{
    int16_t chunk[160];

    (void)arg;
    while (s_spk_run) {
        int n = tv_pcm_pop(chunk, 160);

        if (n <= 0) {
            rtos_delay_milliseconds(4);
            continue;
        }
        xzh_audio_allow_tx(1);
        (void)xzh_audio_write_pcm(chunk, n);
    }
    s_spk_th = NULL;
    rtos_delete_thread(NULL);
}

static void tv_spk_off(void)
{
    int i;

    s_tv_spk = 0;
    s_spk_run = 0;
    for (i = 0; i < 50 && s_spk_th != NULL; i++) {
        rtos_delay_milliseconds(20);
    }
    xzh_audio_allow_tx(0);
    if (s_spk_th != NULL) {
        LOGE("speaker thread still running\r\n");
        return;
    }
    if (s_pcm_ring != NULL) {
        psram_free(s_pcm_ring);
        s_pcm_ring = NULL;
    }
    s_pcm_w = 0;
    s_pcm_r = 0;
}

static int tv_spk_on(void)
{
    if (s_spk_th != NULL) {
        return -1;
    }
    if (s_pcm_lock == NULL &&
        rtos_init_mutex(&s_pcm_lock) != kNoErr) {
        return -1;
    }
    if (s_pcm_ring == NULL) {
        s_pcm_ring = psram_malloc(TV_PCM_SAMPLES * sizeof(int16_t));
        if (s_pcm_ring == NULL) {
            return -1;
        }
    }
    s_pcm_w = 0;
    s_pcm_r = 0;
    s_pcm_drop = 0;
    s_spk_run = 1;
    if (rtos_create_psram_thread(&s_spk_th, 5, "xzh_spk", tv_spk_thread,
                                 4096, NULL) != BK_OK) {
        s_spk_run = 0;
        s_spk_th = NULL;
        psram_free(s_pcm_ring);
        s_pcm_ring = NULL;
        return -1;
    }
    return 0;
}

static void tv_audio_done(void *user_data,
                          const video_player_audio_packet_meta_t *meta,
                          video_player_buffer_t *buffer)
{
    int16_t *pcm;
    int n;
    int i;

    (void)user_data;
    (void)meta;
    if (buffer == NULL) {
        return;
    }
    pcm = (int16_t *)buffer->data;
    n = (int)(buffer->length / 2);
    if (s_tv_spk && pcm != NULL && n > 0 && s_tv_audio_sr == 16000) {
        if (s_tv_audio_ch == 2) {
            n /= 2;
            for (i = 0; i < n; i++) {
                pcm[i] = pcm[i * 2];
            }
        }
        tv_pcm_push(pcm, n);
    }
    if (buffer->data != NULL) {
        psram_free(buffer->data);
        buffer->data = NULL;
    }
    buffer->length = 0;
}

static avdk_err_t tv_set_volume(void *user_data, uint8_t volume)
{
    (void)user_data;
    (void)volume;
    return AVDK_ERR_OK;
}

static avdk_err_t tv_set_mute(void *user_data, bool mute)
{
    (void)user_data;
    (void)mute;
    return AVDK_ERR_OK;
}

static avdk_err_t tv_audio_cfg(void *user_data, const video_player_audio_params_t *params)
{
    (void)user_data;
    s_tv_audio_sr = 0;
    s_tv_audio_ch = 0;
    tv_spk_off();
    if (params == NULL) {
        return AVDK_ERR_OK;
    }
    LOGI("audio %u Hz ch=%u\r\n",
         (unsigned)params->sample_rate, (unsigned)params->channels);
    if (params->sample_rate != 16000 || params->channels < 1 || params->channels > 2) {
        LOGI("audio not 16 kHz mono/stereo, skipped\r\n");
        return AVDK_ERR_OK;
    }
    if (xzh_audio_open_play() != 0) {
        LOGE("speaker open failed\r\n");
        return AVDK_ERR_OK;
    }
    if (tv_spk_on() != 0) {
        LOGE("speaker thread failed\r\n");
        xzh_audio_allow_tx(0);
        return AVDK_ERR_OK;
    }
    s_tv_audio_sr = params->sample_rate;
    s_tv_audio_ch = params->channels;
    s_tv_spk = 1;
    xzh_audio_allow_tx(1);
    return AVDK_ERR_OK;
}

static void tv_finished(void *user_data, const char *file_path)
{
    (void)user_data;
    (void)file_path;
    s_tv_done = 1;
}

static int tv_pressed(void)
{
#if CONFIG_TP
    tp_point_infor_t p;

    if (drv_tp_read(&p) == BK_OK && p.m_state == 1) {
        return 1;
    }
#endif
    return 0;
}

static void tv_engine_drop(bk_video_player_engine_handle_t eng, int opened)
{
    if (eng == NULL) {
        return;
    }
    if (opened) {
        (void)bk_video_player_engine_stop(eng);
        (void)bk_video_player_engine_close(eng);
    }
    (void)bk_video_player_engine_delete(eng);
}

static int tv_run(void)
{
    bk_video_player_config_t cfg;
    bk_video_player_engine_handle_t eng = NULL;
    video_player_media_info_t info;
    avdk_err_t ret;
    int opened = 0;
    int saw_release = 0;

    os_memset(&cfg, 0, sizeof(cfg));
    cfg.video.parser_to_decode_buffer_count = 2;
    cfg.video.decode_to_output_buffer_count = 2;
    cfg.audio.parser_to_decode_buffer_count = 2;
    cfg.audio.decode_to_output_buffer_count = 2;
    cfg.audio.buffer_alloc_cb = tv_audio_alloc;
    cfg.audio.buffer_free_cb = tv_audio_free;
    cfg.video.buffer_alloc_cb = tv_yuv_alloc;
    cfg.video.buffer_free_cb = tv_yuv_free;
    cfg.video.packet_buffer_alloc_cb = tv_pkt_alloc;
    cfg.video.packet_buffer_free_cb = tv_pkt_free;
    cfg.audio.decode_complete_cb = tv_audio_done;
    cfg.video.decode_complete_cb = tv_video_done;
    cfg.video.output_format = PIXEL_FMT_NV12;
    cfg.video.display_width = 720;
    cfg.video.display_height = 720;
    cfg.audio.audio_set_volume_cb = tv_set_volume;
    cfg.audio.audio_set_mute_cb = tv_set_mute;
    cfg.audio.audio_output_config_cb = tv_audio_cfg;
    cfg.playback_finished_cb = tv_finished;

    s_tv_frames = 0;
    s_tv_done = 0;
    s_tv_audio_sr = 0;
    s_tv_audio_ch = 0;
    ret = bk_video_player_engine_new(&eng, &cfg);
    if (ret != AVDK_ERR_OK || eng == NULL) {
        LOGE("engine new %d\r\n", ret);
        return -1;
    }
    if (bk_video_player_get_mp4_parser_ops() == NULL ||
        bk_video_player_get_hw_h264_decoder_ops() == NULL) {
        LOGE("mp4/h264 ops missing\r\n");
        tv_engine_drop(eng, 0);
        return -1;
    }
    (void)bk_video_player_engine_register_container_parser(
        eng, bk_video_player_get_mp4_parser_ops());
    (void)bk_video_player_engine_register_video_decoder(
        eng, bk_video_player_get_hw_h264_decoder_ops());
#if CONFIG_BK_VIDEO_PLAYER_ENABLE_AAC_AUDIO_DECODER
    if (bk_video_player_get_aac_decoder_ops() != NULL) {
        (void)bk_video_player_engine_register_audio_decoder(
            eng, bk_video_player_get_aac_decoder_ops());
    }
#endif
    ret = bk_video_player_engine_open(eng);
    if (ret != AVDK_ERR_OK) {
        LOGE("engine open %d\r\n", ret);
        tv_engine_drop(eng, 0);
        return -1;
    }
    opened = 1;

    os_memset(&info, 0, sizeof(info));
    ret = bk_video_player_engine_get_media_info(eng, s_tv_path, &info);
    if (ret != AVDK_ERR_OK) {
        LOGE("media info %d\r\n", ret);
        tv_engine_drop(eng, opened);
        return -1;
    }
    LOGI("media %ux%u vfmt=%d dur=%u\r\n",
         (unsigned)info.video.width, (unsigned)info.video.height,
         (int)info.video.format, (unsigned)info.duration_ms);
    if (info.video.format != VIDEO_PLAYER_VIDEO_FORMAT_H264) {
        LOGE("need h264\r\n");
        tv_engine_drop(eng, opened);
        return -1;
    }

    ret = bk_video_player_engine_play_file(eng, s_tv_path);
    if (ret != AVDK_ERR_OK) {
        LOGE("play_file %d\r\n", ret);
        tv_engine_drop(eng, opened);
        return -1;
    }

    while (!s_tv_done) {
        int down = tv_pressed();

        if (!down) {
            saw_release = 1;
        } else if (saw_release) {
            LOGI("touch stop\r\n");
            break;
        }
        rtos_delay_milliseconds(30);
    }

    tv_engine_drop(eng, opened);
    tv_spk_off();
    LOGI("play end frames=%d\r\n", s_tv_frames);
    return s_tv_frames > 0 ? 0 : -1;
}

static void tv_worker(beken_thread_arg_t arg)
{
    bk_display_pixel_format_config_t back = {
        .format = BK_PIXEL_FORMAT_RGB565,
        .decompress = false,
    };

    (void)arg;
    s_tv_fail = 0;
    s_tv_dpu = xzh_display_handle_get();
    if (s_tv_dpu == NULL) {
        LOGE("no display\r\n");
        s_tv_fail = 1;
        s_tv_busy = 0;
        rtos_delete_thread(NULL);
        return;
    }

    rtos_delay_milliseconds(50);
    lv_vendor_stop();
    rtos_delay_milliseconds(40);
    if (tv_run() != 0) {
        s_tv_fail = 1;
    }
    rtos_delay_milliseconds(80);
    (void)bk_display_pixel_format_set(s_tv_dpu, &back);
    s_tv_dpu = NULL;
    lv_vendor_start();
    rtos_delay_milliseconds(30);
    lv_vendor_disp_lock();
    if (s_status != NULL) {
        lv_label_set_text(s_status, s_tv_fail ? "播放失败" : "选择一个视频");
    }
    lv_vendor_disp_unlock();
    s_tv_busy = 0;
    rtos_delete_thread(NULL);
}

void xzh_tv_play_file(const char *path)
{
    beken_thread_t th = NULL;

    if (path == NULL || path[0] == '\0' || s_tv_busy) {
        return;
    }
    snprintf(s_tv_path, sizeof(s_tv_path), "%s", path);
    LOGI("play %s\r\n", s_tv_path);
    s_tv_busy = 1;
    if (s_status != NULL) {
        lv_label_set_text(s_status, "播放中，点屏幕退出");
    }
    if (rtos_create_psram_thread(&th, 5, "xzh_tv", tv_worker, 8192, NULL) != BK_OK) {
        s_tv_busy = 0;
        if (s_status != NULL) {
            lv_label_set_text(s_status, "播放失败");
        }
        LOGE("tv thread\r\n");
    }
}

int xzh_tv_play_busy(void)
{
    return s_tv_busy;
}

#else /* !CONFIG_AVI_PLAYER || !HW H264 */

void xzh_tv_play_file(const char *path)
{
    if (path == NULL) {
        return;
    }
    LOGI("play %s\r\n", path);
    if (s_status != NULL) {
        lv_label_set_text(s_status, "播放器未编进固件");
    }
    LOGE("wipe config and rebuild for CONFIG_AVI_PLAYER\r\n");
}

int xzh_tv_play_busy(void)
{
    return s_tv_busy;
}

#endif /* CONFIG_AVI_PLAYER && HW H264 */

static void on_tv_pick(lv_event_t *e)
{
    uintptr_t i = (uintptr_t)lv_event_get_user_data(e);
    char path[96];

    if (i >= (uintptr_t)s_tv_cnt || s_tv_busy) {
        return;
    }
    snprintf(path, sizeof(path), "%s/%s", TV_DIR, s_tv_name[i]);
    xzh_tv_play_file(path);
}

static void open_tv(void)
{
    lv_obj_t *scr = page_begin("电视");
    lv_obj_t *list;
    int i;

    tv_scan();
    s_status = lv_label_create(scr);
    style_label(s_status, lv_color_hex(0x888888));
    lv_label_set_text(s_status, s_tv_cnt > 0 ? "选择一个视频" : "没有 mp4");
    lv_obj_align(s_status, LV_ALIGN_TOP_MID, 0, 80);

    list = lv_obj_create(scr);
    lv_obj_set_size(list, 680, 540);
    lv_obj_align(list, LV_ALIGN_BOTTOM_MID, 0, -20);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(list, 0, 0);
    lv_obj_set_style_pad_all(list, 0, 0);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(list, 12, 0);

    for (i = 0; i < s_tv_cnt; i++) {
        lv_obj_t *btn = add_button(list, s_tv_name[i], on_tv_pick,
                                   (void *)(uintptr_t)i);

        lv_obj_set_size(btn, 640, 72);
    }
    lv_screen_load(scr);
}

static void open_cam(void)
{
    xzh_cam_open();
}

static const char *app_scr(int idx)
{
    switch (idx) {
    case APP_CHAT:
        return "chat";
    case APP_WIFI:
        return "network";
    case APP_CALL:
        return "call";
    case APP_MUSIC:
        return "music";
    case APP_CAL:
        return "calendar";
    case APP_VREC:
        return "rec";
    case APP_TV:
        return "espclaw";
    case APP_CAM:
        return "camera";
    case APP_GPS:
        return "gps";
    case APP_LEVEL:
        return "level";
    case APP_MAG:
        return "magnet";
    case APP_CALC:
        return "calculator";
    case APP_WEATHER:
        return "weather";
    case APP_SD:
        return "sd_card";
    case APP_2048:
        return "game_2048";
    case APP_INFO:
        return "info";
    case APP_SET:
        return "settings";
    case APP_RADIO:
        return "radio";
    case APP_REC:
        return "recording";
    default:
        return NULL;
    }
}

void xzh_app_open(int app_index)
{
    const char *name = app_scr(app_index);

    if (name != NULL) {
        xzh_pwr_enter_app(name);
    }
    switch (app_index) {
    case APP_CHAT:
        open_chat();
        break;
    case APP_WIFI:
        xzh_net_open();
        break;
    case APP_CALL:
        xzh_call_open();
        break;
    case APP_MUSIC:
        open_music();
        break;
    case APP_CAL:
        open_cal();
        break;
    case APP_VREC:
        xzh_vrec_open();
        break;
    case APP_TV:
        open_tv();
        break;
    case APP_CAM:
        open_cam();
        break;
    case APP_GPS:
        xzh_loc_open();
        break;
    case APP_LEVEL:
        xzh_level_open();
        break;
    case APP_MAG:
        xzh_mag_open();
        break;
    case APP_CALC:
        xzh_calc_open();
        break;
    case APP_WEATHER:
        xzh_weather_open();
        break;
    case APP_SD:
        xzh_sd_open();
        break;
    case APP_2048:
        xzh_game_open();
        break;
    case APP_INFO:
        xzh_info_open();
        break;
    case APP_SET:
        xzh_set_open();
        break;
    case APP_RADIO:
        xzh_radio_open();
        break;
    case APP_REC:
        xzh_rec_open();
        break;
    default:
        break;
    }
}
