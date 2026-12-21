/*
 * Home page-1 录像: live camera preview (ISP crop + GPU 180 RGB565) and
 * H.264 Frame + 16 kHz PCM muxed to /sd0/VID_<ms>.mp4. GPIO47 is never
 * driven low. Rec may close I2S; KWS is paused only while recording.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

#include "lvgl.h"
#include "xzh_vrec.h"
#include "xzh_cam_jpeg.h"
#include "xzh_home.h"
#include "xzh_factory.h"
#include "xzh_audio.h"
#include "xzh_kws.h"
#include "xzh_font.h"
#include "xzh_apps.h"

#include "os/os.h"
#include "os/mem.h"
#include "bk_posix.h"
#include "lv_vendor.h"
#include "driver/drv_tp.h"
#include "cache.h"
#include <components/log.h>
#include <components/avdk_utils/avdk_error.h>
#include <common/avdk_pixel_types.h>

#if CONFIG_BK_ENCODER
#include <components/bk_encode/bk_h264_encode_ctlr.h>
#include <components/bk_encode/bk_h264_encode_types.h>
#endif

#if CONFIG_VIDEO_RECORDER
#include "bk_video_recorder_ctlr.h"

avdk_err_t bk_video_recorder_new(bk_video_recorder_handle_t *handle, bk_video_recorder_config_t *config);
avdk_err_t bk_video_recorder_open(bk_video_recorder_handle_t handler);
avdk_err_t bk_video_recorder_close(bk_video_recorder_handle_t handler);
avdk_err_t bk_video_recorder_start(bk_video_recorder_handle_t handler, char *file_path, uint32_t record_type);
avdk_err_t bk_video_recorder_stop(bk_video_recorder_handle_t handler);
avdk_err_t bk_video_recorder_delete(bk_video_recorder_handle_t handler);
#endif

#define TAG "xzh_vrec"
#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)

#define PANEL_W     720
#define PANEL_H     720
#define CAM_W       720
#define CAM_H       600
#define VREC_W      720
#define VREC_H      720
#define NV12_BYTES  (VREC_W * VREC_H * 3 / 2)
#define RGB_DUMMY   (CAM_W * CAM_H * (int)sizeof(uint16_t))
#define RGB_FULL    (VREC_W * VREC_H * (int)sizeof(uint16_t))

#define TAP_X0 260
#define TAP_X1 460
#define TAP_Y0 260
#define TAP_Y1 460
#define GAL_X0 616
#define GAL_X1 696
#define GAL_Y0 620
#define GAL_Y1 700
#define GOP     15
#define PCM_HZ  16000
#define PCM_MS  20
#define PCM_N   (PCM_HZ * PCM_MS / 1000)
#define GAL_MAX 32
#define GAL_NAME 96

static uint16_t *s_dummy;
static uint16_t *s_rgb;
static uint8_t  *s_nv12;
static volatile int s_live;
static volatile int s_boot_stop;
static volatile int s_rec;
static volatile int s_mic;
static beken_thread_t s_boot_th;
static beken_thread_t s_tp_th;
static beken_thread_t s_enc_th;
static lv_obj_t *s_gal;
static char s_gal_name[GAL_MAX][GAL_NAME];
static int s_gal_n;
static lv_coord_t s_sx;
static lv_coord_t s_sy;
static int s_track;

#if CONFIG_BK_ENCODER && CONFIG_VIDEO_RECORDER
static bk_h264_encode_ctlr_handle_t s_enc;
static void *s_out_ptr;
static uint32_t s_out_len;
static uint32_t s_out_st;
static void *s_slot_ptr;
static uint32_t s_slot_len;
static uint32_t s_slot_key;
static volatile int s_slot_have;
static volatile int s_slot_busy;
static bk_video_recorder_handle_t s_mux;
static int s_mux_on;
static char s_path[96];
static int16_t s_pcm[PCM_N];
static int s_pcm_n;
#endif

#if CONFIG_BK_ENCODER && CONFIG_VIDEO_RECORDER
static void *enc_out_malloc(uint32_t size, void *args)
{
    void *p;

    (void)args;
    p = psram_malloc(size);
    if (p == NULL) {
        LOGE("h264 out malloc %u\r\n", (unsigned)size);
    }
    return p;
}

static void enc_out_free(void *outbuf)
{
    if (outbuf != NULL) {
        psram_free(outbuf);
    }
}

static uint32_t enc_complete(bk_h264_encode_outbuf_info_t *info)
{
    if (info == NULL) {
        return 0;
    }
    s_out_ptr = info->outbuf;
    s_out_len = info->length;
    s_out_st = info->status;
    return 0;
}

static int enc_open(void)
{
    bk_h264_encode_frame_config_t cfg;
    avdk_err_t ret;

    os_memset(&cfg, 0, sizeof(cfg));
    cfg.width = VREC_W;
    cfg.height = VREC_H;
    cfg.gop_frame_count = GOP;
    cfg.input_format = BK_PIXEL_FORMAT_NV12;
    cfg.input_flexa_cnt = 1;
    cfg.input_buf = (uint32_t)(uintptr_t)s_nv12;
    cfg.input_size = (uint32_t)NV12_BYTES;
    cfg.outbuf_malloc = enc_out_malloc;
    cfg.outbuf_complete = enc_complete;
    cfg.outbuf_complete_args = NULL;

    ret = bk_h264_encode_frame_new(&s_enc, &cfg);
    if (ret != AVDK_ERR_OK || s_enc == NULL) {
        LOGE("h264 new %d\r\n", (int)ret);
        s_enc = NULL;
        return -1;
    }
    ret = bk_h264_encode_init(s_enc);
    if (ret != AVDK_ERR_OK) {
        LOGE("h264 init %d\r\n", (int)ret);
        bk_h264_encode_delete(s_enc);
        s_enc = NULL;
        return -1;
    }
    ret = bk_h264_encode_open(s_enc);
    if (ret != AVDK_ERR_OK) {
        LOGE("h264 open %d\r\n", (int)ret);
        bk_h264_encode_deinit(s_enc);
        bk_h264_encode_delete(s_enc);
        s_enc = NULL;
        return -1;
    }
    return 0;
}

static void enc_close(void)
{
    if (s_enc != NULL) {
        bk_h264_encode_close(s_enc);
        bk_h264_encode_deinit(s_enc);
        bk_h264_encode_delete(s_enc);
        s_enc = NULL;
    }
}

static int h264_is_idr(const uint8_t *p, uint32_t n)
{
    uint32_t i = 0;

    if (p == NULL || n < 5U) {
        return 0;
    }
    while (i + 4U < n) {
        uint32_t sc;

        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1) {
            sc = 3;
        } else if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 0 && p[i + 3] == 1) {
            sc = 4;
        } else {
            i++;
            continue;
        }
        if (i + sc < n && (p[i + sc] & 0x1FU) == 5U) {
            return 1;
        }
        i += sc + 1U;
    }
    return 0;
}

static void slot_drop(void)
{
    if (s_slot_ptr != NULL) {
        enc_out_free(s_slot_ptr);
        s_slot_ptr = NULL;
    }
    s_slot_len = 0;
    s_slot_key = 0;
    s_slot_have = 0;
    s_slot_busy = 0;
    if (s_out_ptr != NULL) {
        enc_out_free(s_out_ptr);
        s_out_ptr = NULL;
        s_out_len = 0;
    }
}

#endif /* CONFIG_BK_ENCODER && CONFIG_VIDEO_RECORDER */

#if CONFIG_BK_ENCODER && CONFIG_VIDEO_RECORDER
static int mux_get_frame(void *user, video_recorder_frame_data_t *frame)
{
    (void)user;
    if (frame == NULL) {
        return -1;
    }
    if (!s_slot_have || s_slot_ptr == NULL || s_slot_len == 0) {
        return -1;
    }
    frame->data = (uint8_t *)s_slot_ptr;
    frame->length = s_slot_len;
    frame->width = VREC_W;
    frame->height = VREC_H;
    frame->frame_buffer = s_slot_ptr;
    frame->is_key_frame = s_slot_key;
    s_slot_have = 0;
    return 0;
}

static void mux_rel_frame(void *user, video_recorder_frame_data_t *frame)
{
    (void)user;
    if (frame == NULL) {
        return;
    }
    if (frame->frame_buffer != NULL) {
        enc_out_free(frame->frame_buffer);
        if (s_slot_ptr == frame->frame_buffer) {
            s_slot_ptr = NULL;
        }
    }
    s_slot_busy = 0;
    frame->data = NULL;
    frame->length = 0;
    frame->frame_buffer = NULL;
}

static int mux_get_audio(void *user, video_recorder_audio_data_t *audio)
{
    int n;

    (void)user;
    if (audio == NULL || !s_mic) {
        return -1;
    }
    n = xzh_audio_read_pcm(s_pcm + s_pcm_n, PCM_N - s_pcm_n);
    if (n > 0) {
        s_pcm_n += n;
    }
    if (s_pcm_n < PCM_N) {
        return -1;
    }
    audio->data = (uint8_t *)s_pcm;
    audio->length = (uint32_t)PCM_N * 2U;
    s_pcm_n = 0;
    return 0;
}

static void mux_rel_audio(void *user, video_recorder_audio_data_t *audio)
{
    (void)user;
    if (audio != NULL) {
        audio->data = NULL;
        audio->length = 0;
    }
}

static int mux_open(void)
{
    bk_video_recorder_config_t cfg;
    avdk_err_t ret;

    os_memset(&cfg, 0, sizeof(cfg));
    cfg.record_type = VIDEO_RECORDER_TYPE_MP4;
    cfg.record_format = VIDEO_RECORDER_FORMAT_H264;
    cfg.record_framerate = 8;
    cfg.video_width = VREC_W;
    cfg.video_height = VREC_H;
    cfg.audio_channels = 1;
    cfg.audio_rate = PCM_HZ;
    cfg.audio_bits = 16;
    cfg.audio_format = VIDEO_RECORDER_AUDIO_FORMAT_PCM;
    cfg.get_frame_cb = mux_get_frame;
    cfg.get_audio_cb = mux_get_audio;
    cfg.release_frame_cb = mux_rel_frame;
    cfg.release_audio_cb = mux_rel_audio;
    s_mux = NULL;
    ret = bk_video_recorder_new(&s_mux, &cfg);
    if (ret != AVDK_ERR_OK || s_mux == NULL) {
        LOGE("mux new %d\r\n", (int)ret);
        s_mux = NULL;
        return -1;
    }
    ret = bk_video_recorder_open(s_mux);
    if (ret != AVDK_ERR_OK) {
        LOGE("mux open %d\r\n", (int)ret);
        bk_video_recorder_delete(s_mux);
        s_mux = NULL;
        return -1;
    }
    ret = bk_video_recorder_start(s_mux, s_path, VIDEO_RECORDER_TYPE_MP4);
    if (ret != AVDK_ERR_OK) {
        LOGE("mux start %d\r\n", (int)ret);
        bk_video_recorder_close(s_mux);
        bk_video_recorder_delete(s_mux);
        s_mux = NULL;
        return -1;
    }
    s_mux_on = 1;
    return 0;
}

static void mux_close(void)
{
    if (s_mux_on && s_mux != NULL) {
        (void)bk_video_recorder_stop(s_mux);
        s_mux_on = 0;
    }
    if (s_mux != NULL) {
        (void)bk_video_recorder_close(s_mux);
        (void)bk_video_recorder_delete(s_mux);
        s_mux = NULL;
    }
}
#endif

static void rec_teardown(void)
{
    cli_app_camera_ui_set_rec_mark(0);
    s_rec = 0;
#if CONFIG_BK_ENCODER && CONFIG_VIDEO_RECORDER
    mux_close();
    slot_drop();
    enc_close();
    s_pcm_n = 0;
#endif
    if (s_mic) {
        xzh_audio_close();
        s_mic = 0;
        xzh_kws_pause(0);
    }
}

#if CONFIG_BK_ENCODER && CONFIG_VIDEO_RECORDER
static void enc_worker(beken_thread_arg_t arg)
{
    uint32_t last = 0;
    uint32_t n = 0;

    (void)arg;
    while (s_rec) {
        uint32_t seq = cli_app_camera_ui_seq();
        bk_h264_encode_input_t in;

        if (s_slot_busy) {
            rtos_delay_milliseconds(5);
            continue;
        }
        if (seq == last || seq == 0) {
            rtos_delay_milliseconds(10);
            continue;
        }
        last = seq;
        if (cli_app_camera_ui_grab_rgb_full(s_rgb, VREC_W, VREC_H) != 0) {
            continue;
        }
        xzh_rgb565_to_nv12(s_rgb, VREC_W, VREC_H, s_nv12);
        bk_dcache_clean_for_producer(s_nv12, (uint32_t)NV12_BYTES);
        in.input_buf = (uint32_t)(uintptr_t)s_nv12;
        in.input_size = (uint32_t)NV12_BYTES;
        if (bk_h264_encode_ioctl(s_enc, BK_H264_ENCODE_IOCTL_SET_INPUT_BUF, &in) != AVDK_ERR_OK) {
            LOGE("set input fail\r\n");
            break;
        }
        s_out_ptr = NULL;
        s_out_len = 0;
        s_out_st = BK_FAIL;
        if (bk_h264_encode_start(s_enc) != AVDK_ERR_OK) {
            LOGE("encode start fail\r\n");
            break;
        }
        if (s_out_ptr == NULL || s_out_len == 0) {
            LOGE("encode frame st=%u len=%u\r\n",
                 (unsigned)s_out_st, (unsigned)s_out_len);
            break;
        }
        if (s_out_st != BK_OK) {
            LOGE("encode frame st=%u len=%u\r\n",
                 (unsigned)s_out_st, (unsigned)s_out_len);
            enc_out_free(s_out_ptr);
            s_out_ptr = NULL;
            break;
        }
        bk_dcache_invalidate_for_consumer(s_out_ptr, s_out_len);
        s_slot_ptr = s_out_ptr;
        s_slot_len = s_out_len;
        s_slot_key = h264_is_idr((const uint8_t *)s_out_ptr, s_out_len) ? 1U : 0U;
        s_out_ptr = NULL;
        s_out_len = 0;
        s_slot_busy = 1;
        s_slot_have = 1;
        n++;
        if ((n % 30U) == 0U) {
            LOGI("rec frames=%u last=%u\r\n", (unsigned)n, (unsigned)s_slot_len);
        }
    }
    rec_teardown();
    s_enc_th = NULL;
    rtos_delete_thread(NULL);
}
#endif

static void rec_request_stop(void)
{
    s_rec = 0;
    cli_app_camera_ui_set_rec_mark(0);
}

static void rec_stop(void)
{
    int i;

    rec_request_stop();
    for (i = 0; i < 250 && s_enc_th != NULL; i++) {
        rtos_delay_milliseconds(20);
    }
    rec_teardown();
}

static int rec_busy(void)
{
#if CONFIG_BK_ENCODER && CONFIG_VIDEO_RECORDER
    return (s_rec || s_enc_th != NULL || s_enc != NULL);
#else
    return s_rec;
#endif
}

static int rec_start(void)
{
#if !(CONFIG_BK_ENCODER && CONFIG_VIDEO_RECORDER)
    LOGE("need CONFIG_BK_ENCODER and CONFIG_VIDEO_RECORDER (wipe config)\r\n");
    return -1;
#else
    if (s_enc_th != NULL) {
        return 0;
    }
    rec_teardown();
    if (s_rgb == NULL || s_nv12 == NULL) {
        return -1;
    }
    if (cli_app_storage_ensure_mounted() != 0) {
        LOGE("no sd\r\n");
        return -1;
    }
    snprintf(s_path, sizeof(s_path), "/sd0/VID_%lu.mp4",
             (unsigned long)rtos_get_time());
    xzh_kws_pause(1);
    if (xzh_audio_open() != 0) {
        LOGE("mic open fail\r\n");
        xzh_kws_pause(0);
        return -1;
    }
    xzh_audio_rx_kick();
    s_mic = 1;
    s_pcm_n = 0;
    if (enc_open() != 0) {
        rec_teardown();
        return -1;
    }
    if (mux_open() != 0) {
        rec_teardown();
        return -1;
    }
    s_rec = 1;
    cli_app_camera_ui_set_rec_mark(1);
    if (rtos_create_psram_thread(&s_enc_th, 5, "vrec_enc", enc_worker,
                                 16 * 1024, NULL) != BK_OK) {
        s_enc_th = NULL;
        rec_teardown();
        LOGE("enc task fail\r\n");
        return -1;
    }
    LOGI("rec start %s\r\n", s_path);
    return 0;
#endif
}

static void live_free_bufs(void)
{
    if (s_dummy != NULL) {
        psram_free(s_dummy);
        s_dummy = NULL;
    }
    if (s_rgb != NULL) {
        psram_free(s_rgb);
        s_rgb = NULL;
    }
    if (s_nv12 != NULL) {
        psram_free(s_nv12);
        s_nv12 = NULL;
    }
}

static int live_alloc_bufs(void)
{
    live_free_bufs();
    s_dummy = psram_malloc((size_t)RGB_DUMMY);
    s_rgb = psram_malloc((size_t)RGB_FULL);
    s_nv12 = psram_malloc((size_t)NV12_BYTES);
    if (s_dummy == NULL || s_rgb == NULL || s_nv12 == NULL) {
        live_free_bufs();
        return -1;
    }
    memset(s_dummy, 0, (size_t)RGB_DUMMY);
    return 0;
}

static void gal_destroy(void)
{
    if (s_gal != NULL) {
        lv_obj_t *scr = s_gal;

        s_gal = NULL;
        lv_obj_delete(scr);
    }
}

static void async_leave(void *p)
{
    (void)p;
    xzh_vrec_close();
    xzh_home_show();
}

static void style_zh(lv_obj_t *lbl, uint32_t color)
{
    lv_obj_set_style_text_font(lbl, xzh_font_zh(), 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(color), 0);
}

static int name_is_vid_mp4(const char *name)
{
    int n;

    if (name == NULL || strncmp(name, "VID_", 4) != 0) {
        return 0;
    }
    n = (int)strlen(name);
    if (n < 9) {
        return 0;
    }
    name += n - 4;
    return (name[0] == '.') &&
           (name[1] == 'm' || name[1] == 'M') &&
           (name[2] == 'p' || name[2] == 'P') &&
           (name[3] == '4');
}

static int cmp_name_desc(const void *a, const void *b)
{
    return strcmp((const char *)b, (const char *)a);
}

static void on_vid_pick(lv_event_t *e)
{
    int i = (int)(uintptr_t)lv_event_get_user_data(e);
    char path[96];

    if (i < 0 || i >= s_gal_n || xzh_tv_play_busy()) {
        return;
    }
    snprintf(path, sizeof(path), "/sd0/%s", s_gal_name[i]);
    xzh_tv_play_file(path);
}

static void start_live(void);

static void on_gal_back(lv_event_t *e)
{
    (void)e;
    if (xzh_tv_play_busy()) {
        return;
    }
    start_live();
}

static void on_gal_press(lv_event_t *e)
{
    lv_point_t p;

    (void)e;
    if (lv_indev_active() == NULL) {
        return;
    }
    lv_indev_get_point(lv_indev_active(), &p);
    s_sx = p.x;
    s_sy = p.y;
    s_track = 1;
}

static void on_gal_release(lv_event_t *e)
{
    lv_point_t p;
    int dx;
    int dy;

    (void)e;
    if (!s_track || lv_indev_active() == NULL) {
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
        if (xzh_tv_play_busy()) {
            return;
        }
        if (lv_indev_active() != NULL) {
            lv_indev_wait_release(lv_indev_active());
        }
        xzh_vrec_close();
        xzh_home_show();
    }
}

static void show_gallery(void *p)
{
    lv_obj_t *back;
    lv_obj_t *title;
    lv_obj_t *list;
    lv_obj_t *empty;
    DIR *dir;
    struct dirent *ent;
    int i;

    lv_obj_t *old = s_gal;

    (void)p;
    s_gal = lv_obj_create(NULL);
    lv_obj_set_size(s_gal, PANEL_W, PANEL_H);
    lv_obj_set_style_bg_color(s_gal, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_gal, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_gal, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_gal, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_gal, on_gal_press, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_gal, on_gal_release, LV_EVENT_RELEASED, NULL);

    back = lv_button_create(s_gal);
    lv_obj_set_size(back, 120, 56);
    lv_obj_align(back, LV_ALIGN_TOP_LEFT, 16, 12);
    lv_obj_set_style_bg_color(back, lv_color_hex(0x222222), 0);
    lv_obj_set_style_border_width(back, 0, 0);
    lv_obj_set_style_shadow_width(back, 0, 0);
    lv_obj_set_style_radius(back, 8, 0);
    lv_obj_add_event_cb(back, on_gal_back, LV_EVENT_CLICKED, NULL);
    {
        lv_obj_t *lbl = lv_label_create(back);

        style_zh(lbl, 0xFFFFFF);
        lv_label_set_text(lbl, "返回");
        lv_obj_center(lbl);
    }

    title = lv_label_create(s_gal);
    style_zh(title, 0xFFFFFF);
    lv_label_set_text(title, "回放");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 24);

    empty = lv_label_create(s_gal);
    style_zh(empty, 0x888888);
    lv_obj_align(empty, LV_ALIGN_CENTER, 0, 0);

    list = lv_obj_create(s_gal);
    lv_obj_set_size(list, 680, 540);
    lv_obj_align(list, LV_ALIGN_BOTTOM_MID, 0, -20);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(list, 0, 0);
    lv_obj_set_style_pad_all(list, 0, 0);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(list, 12, 0);

    if (cli_app_storage_ensure_mounted() != 0) {
        lv_label_set_text(empty, "请插入 SD 卡");
        lv_screen_load(s_gal);
        if (old != NULL) {
            lv_obj_delete(old);
        }
        return;
    }
    dir = bk_vfs_opendir("/sd0");
    if (dir == NULL) {
        lv_label_set_text(empty, "请插入 SD 卡");
        lv_screen_load(s_gal);
        if (old != NULL) {
            lv_obj_delete(old);
        }
        return;
    }
    s_gal_n = 0;
    while ((ent = bk_vfs_readdir(dir)) != NULL && s_gal_n < GAL_MAX) {
        if (ent->d_name[0] == '.') {
            continue;
        }
        if (ent->d_type == DT_DIR) {
            continue;
        }
        if (!name_is_vid_mp4(ent->d_name)) {
            continue;
        }
        snprintf(s_gal_name[s_gal_n], sizeof(s_gal_name[s_gal_n]), "%s", ent->d_name);
        s_gal_n++;
    }
    bk_vfs_closedir(dir);
    if (s_gal_n > 1) {
        qsort(s_gal_name, (size_t)s_gal_n, sizeof(s_gal_name[0]), cmp_name_desc);
    }
    if (s_gal_n == 0) {
        lv_label_set_text(empty, "暂无录像");
        lv_screen_load(s_gal);
        if (old != NULL) {
            lv_obj_delete(old);
        }
        return;
    }
    lv_obj_add_flag(empty, LV_OBJ_FLAG_HIDDEN);
    for (i = 0; i < s_gal_n; i++) {
        lv_obj_t *btn = lv_button_create(list);
        lv_obj_t *lbl = lv_label_create(btn);

        lv_obj_set_size(btn, 640, 72);
        lv_obj_set_style_bg_color(btn, lv_color_hex(0x222222), 0);
        lv_obj_set_style_border_width(btn, 0, 0);
        lv_obj_set_style_shadow_width(btn, 0, 0);
        lv_obj_set_style_radius(btn, 8, 0);
        lv_obj_add_event_cb(btn, on_vid_pick, LV_EVENT_CLICKED, (void *)(uintptr_t)i);
        style_zh(lbl, 0xFFFFFF);
        lv_label_set_text(lbl, s_gal_name[i]);
        lv_obj_center(lbl);
    }
    lv_screen_load(s_gal);
    if (old != NULL) {
        lv_obj_delete(old);
    }
}

static void open_gallery_from_live(void)
{
    rec_stop();
    s_live = 0;
    cli_app_camera_ui_set_vrec_hud(0);
    (void)cli_app_camera_ui_stop();
    lv_indev_enable(NULL, true);
    live_free_bufs();
    lv_async_call(show_gallery, NULL);
}

static void vrec_tp_task(beken_thread_arg_t arg)
{
    int down = 0;
    lv_coord_t sx = 0;
    lv_coord_t sy = 0;
    tp_point_infor_t dump;

    (void)arg;
    while (drv_tp_read(&dump) == BK_OK) {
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
                rec_stop();
                s_live = 0;
                cli_app_camera_ui_set_vrec_hud(0);
                (void)cli_app_camera_ui_stop();
                lv_async_call(async_leave, NULL);
                break;
            }
            if (sy >= GAL_Y0 && sy < GAL_Y1 && sx >= GAL_X0 && sx < GAL_X1) {
                open_gallery_from_live();
                break;
            }
            if (sy >= TAP_Y0 && sy < TAP_Y1 && sx >= TAP_X0 && sx < TAP_X1) {
                if (rec_busy()) {
                    rec_request_stop();
                } else {
                    (void)rec_start();
                }
            }
        }
        if (!p.m_need_continue) {
            rtos_delay_milliseconds(16);
        }
    }
    s_tp_th = NULL;
    rtos_delete_thread(NULL);
}

static void vrec_boot_task(beken_thread_arg_t arg)
{
    (void)arg;
    rtos_delay_milliseconds(10);
    if (s_boot_stop) {
        lv_indev_enable(NULL, true);
        s_boot_th = NULL;
        rtos_delete_thread(NULL);
        return;
    }
    lv_vendor_stop();
    rtos_delay_milliseconds(40);
    if (s_boot_stop) {
        lv_vendor_start();
        lv_indev_enable(NULL, true);
        s_boot_th = NULL;
        rtos_delete_thread(NULL);
        return;
    }
    cli_app_camera_ui_set_strip(NULL, 0);
    if (cli_app_camera_ui_start(s_dummy, CAM_W, CAM_H) != 0) {
        lv_vendor_start();
        lv_indev_enable(NULL, true);
        lv_async_call(async_leave, NULL);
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
    cli_app_camera_ui_set_vrec_hud(1);
    s_live = 1;
    if (rtos_create_thread(&s_tp_th, 4, "vrec_tp", vrec_tp_task, 3072, NULL) != BK_OK) {
        s_tp_th = NULL;
    }
    s_boot_th = NULL;
    rtos_delete_thread(NULL);
}

static int boot_live(void)
{
    s_boot_stop = 0;
    s_live = 0;
    s_rec = 0;
    lv_indev_enable(NULL, false);
    if (rtos_create_thread(&s_boot_th, 5, "vrec_boot", vrec_boot_task, 4096, NULL) != BK_OK) {
        s_boot_th = NULL;
        lv_indev_enable(NULL, true);
        return -1;
    }
    return 0;
}

static void start_live(void)
{
    lv_obj_t *hold = lv_obj_create(NULL);

    lv_obj_set_style_bg_color(hold, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(hold, LV_OPA_COVER, 0);
    lv_screen_load(hold);
    if (s_gal != NULL && s_gal != hold) {
        lv_obj_t *old = s_gal;

        s_gal = NULL;
        lv_obj_delete(old);
    }
    s_gal = hold;
    if (live_alloc_bufs() != 0) {
        LOGE("alloc fail\r\n");
        xzh_vrec_close();
        xzh_home_show();
        return;
    }
    if (boot_live() != 0) {
        xzh_vrec_close();
        xzh_home_show();
    }
}

void xzh_vrec_close(void)
{
    int i;

    s_boot_stop = 1;
    s_live = 0;
    rec_stop();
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
    cli_app_camera_ui_set_vrec_hud(0);
    (void)cli_app_camera_ui_stop();
    lv_indev_enable(NULL, true);
    live_free_bufs();
    gal_destroy();
}

void xzh_vrec_open(void)
{
    xzh_vrec_close();
    xzh_home_release_atlas();
    gal_destroy();
    if (live_alloc_bufs() != 0) {
        LOGE("alloc fail\r\n");
        xzh_vrec_close();
        xzh_home_show();
        return;
    }
    if (boot_live() != 0) {
        xzh_vrec_close();
        xzh_home_show();
    }
}
