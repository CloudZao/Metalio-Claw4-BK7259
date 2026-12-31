/*
 * Boot clip. Same H264 path as the TV page, but LVGL is not running yet
 * and the speaker stays closed. The file is one play-through.
 */
#include "xzh_boot.h"
#include "os/os.h"
#include "os/mem.h"
#include "bk_posix.h"
#include <components/log.h>
#include <components/bk_display.h>
#include <components/bk_frame_buffer.h>
#include <components/avdk_utils/avdk_error.h>
#include <common/avdk_pixel_types.h>
#include <driver/psram.h>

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

#define TAG "xzh_boot"
#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGW(...) BK_LOGW(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)

#define BOOT_MP4 "/sd0/xingzhi-assets/boot_animation.mp4"
#define BOOT_MAX_MS 30000

#if CONFIG_AVI_PLAYER && CONFIG_BK_VIDEO_PLAYER_ENABLE_HW_H264_VIDEO_DECODER

#define BOOT_SLAB_ALIGN 64U
#define BOOT_PKT_PAD    2048U

static bk_display_ctlr_handle_t s_dpu;
static volatile int s_done;
static int s_frames;

static uint32_t slab_size(uint32_t n)
{
    return (n + BOOT_SLAB_ALIGN - 1U) & ~(BOOT_SLAB_ALIGN - 1U);
}

static avdk_err_t pkt_alloc(void *user_data, video_player_buffer_t *buffer)
{
    uint32_t requested;
    void *frame;

    (void)user_data;
    if (buffer == NULL || buffer->length == 0) {
        return AVDK_ERR_INVAL;
    }
    requested = buffer->length;
    frame = bk_frame_buffer_malloc(MEM_SLAB_HEAP_CODED,
                                   slab_size(requested + BOOT_PKT_PAD));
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

static void pkt_free(void *user_data, video_player_buffer_t *buffer)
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

static avdk_err_t yuv_alloc(void *user_data, video_player_buffer_t *buffer)
{
    uint32_t requested;
    void *frame;

    (void)user_data;
    if (buffer == NULL || buffer->length == 0) {
        return AVDK_ERR_INVAL;
    }
    requested = buffer->length;
    /* PSRAM0 (UNCODED) write-through is needed by H264 recon. Keep
     * boot YUV on PSRAM1 so recon can get a channel. */
    frame = bk_frame_buffer_malloc(MEM_SLAB_HEAP_CODED,
                                   slab_size(requested + BOOT_PKT_PAD));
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

static void yuv_free(void *user_data, video_player_buffer_t *buffer)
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

static avdk_err_t audio_alloc(void *user_data, video_player_buffer_t *buffer)
{
    uint32_t requested;

    (void)user_data;
    if (buffer == NULL || buffer->length == 0) {
        return AVDK_ERR_INVAL;
    }
    requested = buffer->length;
    buffer->data = (uint8_t *)psram_malloc(requested + BOOT_PKT_PAD);
    if (buffer->data == NULL) {
        buffer->length = 0;
        return AVDK_ERR_NOMEM;
    }
    buffer->frame_buffer = NULL;
    buffer->length = requested;
    buffer->user_data = NULL;
    return AVDK_ERR_OK;
}

static void audio_free(void *user_data, video_player_buffer_t *buffer)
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

static avdk_err_t flush_free(void *frame)
{
    return bk_video_player_hw_h264_decoder_free_output_frame(frame);
}

static void video_done(void *user_data,
                       const video_player_video_frame_meta_t *meta,
                       video_player_buffer_t *buffer)
{
    void *pixel;

    (void)user_data;
    (void)meta;
    if (buffer == NULL || buffer->data == NULL || s_dpu == NULL) {
        return;
    }
    pixel = buffer->data;
    buffer->data = NULL;
    buffer->length = 0;
    if (s_frames == 0) {
        bk_display_pixel_format_config_t fmt = {
            .format = BK_PIXEL_FORMAT_ARGB8888,
            .decompress = true,
        };

        (void)bk_display_pixel_format_set(s_dpu, &fmt);
    }
    s_frames++;
    if (bk_display_flush(s_dpu, pixel, flush_free) != AVDK_ERR_OK) {
        (void)bk_video_player_hw_h264_decoder_free_output_frame(pixel);
    }
}

static void audio_done(void *user_data,
                       const video_player_audio_packet_meta_t *meta,
                       video_player_buffer_t *buffer)
{
    (void)user_data;
    (void)meta;
    if (buffer == NULL) {
        return;
    }
    if (buffer->data != NULL) {
        psram_free(buffer->data);
        buffer->data = NULL;
    }
    buffer->length = 0;
}

static avdk_err_t audio_stub(void *user_data, uint8_t volume)
{
    (void)user_data;
    (void)volume;
    return AVDK_ERR_OK;
}

static avdk_err_t mute_stub(void *user_data, bool mute)
{
    (void)user_data;
    (void)mute;
    return AVDK_ERR_OK;
}

static avdk_err_t audio_cfg(void *user_data, const video_player_audio_params_t *params)
{
    (void)user_data;
    (void)params;
    return AVDK_ERR_OK;
}

static void finished(void *user_data, const char *file_path)
{
    (void)user_data;
    (void)file_path;
    s_done = 1;
}

static void engine_drop(bk_video_player_engine_handle_t eng, int opened)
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

static void boot_release_psram0_wt(void)
{
    uint8_t i;

    /* Public driver API: drop leftover PSRAM0 covers so H264 recon
     * can allocate. Does not change SDK sources. */
    for (i = 0; i < PSRAM_WRITE_THROUGH_AREA_PER_PSRAM; i++) {
        (void)bk_psram_disable_write_through((psram_write_through_area_t)i);
        (void)bk_psram_free_write_through_channel((psram_write_through_area_t)i);
    }
}

static int play_file(bk_display_ctlr_handle_t dpu)
{
    bk_video_player_config_t cfg;
    bk_video_player_engine_handle_t eng = NULL;
    video_player_media_info_t info;
    avdk_err_t ret;
    int opened = 0;
    uint32_t t0;

    os_memset(&cfg, 0, sizeof(cfg));
    cfg.video.parser_to_decode_buffer_count = 2;
    cfg.video.decode_to_output_buffer_count = 2;
    cfg.audio.parser_to_decode_buffer_count = 2;
    cfg.audio.decode_to_output_buffer_count = 2;
    cfg.audio.buffer_alloc_cb = audio_alloc;
    cfg.audio.buffer_free_cb = audio_free;
    cfg.video.buffer_alloc_cb = yuv_alloc;
    cfg.video.buffer_free_cb = yuv_free;
    cfg.video.packet_buffer_alloc_cb = pkt_alloc;
    cfg.video.packet_buffer_free_cb = pkt_free;
    cfg.audio.decode_complete_cb = audio_done;
    cfg.video.decode_complete_cb = video_done;
    cfg.video.output_format = PIXEL_FMT_NV12;
    cfg.video.display_width = 720;
    cfg.video.display_height = 720;
    cfg.audio.audio_set_volume_cb = audio_stub;
    cfg.audio.audio_set_mute_cb = mute_stub;
    cfg.audio.audio_output_config_cb = audio_cfg;
    cfg.playback_finished_cb = finished;

    s_dpu = dpu;
    s_frames = 0;
    s_done = 0;
    ret = bk_video_player_engine_new(&eng, &cfg);
    if (ret != AVDK_ERR_OK || eng == NULL) {
        LOGE("engine new %d\r\n", ret);
        return -1;
    }
    if (bk_video_player_get_mp4_parser_ops() == NULL ||
        bk_video_player_get_hw_h264_decoder_ops() == NULL) {
        LOGE("mp4/h264 ops missing\r\n");
        engine_drop(eng, 0);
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
        engine_drop(eng, 0);
        return -1;
    }
    opened = 1;

    os_memset(&info, 0, sizeof(info));
    ret = bk_video_player_engine_get_media_info(eng, BOOT_MP4, &info);
    if (ret != AVDK_ERR_OK) {
        LOGE("media info %d\r\n", ret);
        engine_drop(eng, opened);
        return -1;
    }
    if (info.video.format != VIDEO_PLAYER_VIDEO_FORMAT_H264) {
        LOGE("boot clip is not h264\r\n");
        engine_drop(eng, opened);
        return -1;
    }
    LOGI("boot %ux%u %u ms\r\n",
         (unsigned)info.video.width, (unsigned)info.video.height,
         (unsigned)info.duration_ms);

    boot_release_psram0_wt();
    ret = bk_video_player_engine_play_file(eng, BOOT_MP4);
    if (ret != AVDK_ERR_OK) {
        LOGE("play %d\r\n", ret);
        engine_drop(eng, opened);
        return -1;
    }

    t0 = rtos_get_time();
    while (!s_done && (rtos_get_time() - t0) < BOOT_MAX_MS) {
        rtos_delay_milliseconds(30);
    }
    engine_drop(eng, opened);
    s_dpu = NULL;
    LOGI("boot frames=%d\r\n", s_frames);
    return s_frames > 0 ? 0 : -1;
}

#endif /* CONFIG_AVI_PLAYER && HW H264 */

int xzh_boot_play(void)
{
#if CONFIG_AVI_PLAYER && CONFIG_BK_VIDEO_PLAYER_ENABLE_HW_H264_VIDEO_DECODER
    bk_display_ctlr_handle_t dpu;
    bk_display_pixel_format_config_t back = {
        .format = BK_PIXEL_FORMAT_RGB565,
        .decompress = false,
    };
    struct stat st;
    int rc;

    if (bk_vfs_stat(BOOT_MP4, &st) != 0 || st.st_size <= 0) {
        LOGW("no %s\r\n", BOOT_MP4);
        return -1;
    }
    dpu = xzh_display_handle_get();
    if (dpu == NULL) {
        LOGE("no display\r\n");
        return -1;
    }
    rc = play_file(dpu);
    /* Let the last compressed frame leave the DPU before the layer
     * is programmed back to uncompressed RGB565. */
    rtos_delay_milliseconds(80);
    (void)bk_display_pixel_format_set(dpu, &back);
    rtos_delay_milliseconds(40);
    return rc;
#else
    LOGW("video player not in this build\r\n");
    return -1;
#endif
}
