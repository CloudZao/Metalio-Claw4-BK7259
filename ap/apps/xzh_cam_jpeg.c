/*
 * Camera stills: RGB565 -> NV12 -> VPU JPEG Frame (VCENC).
 * GPIO47 is never driven low.
 */
#include "xzh_cam_jpeg.h"

#include <stdint.h>
#include <string.h>

#include "os/mem.h"
#include "cache.h"
#include <components/log.h>
#include <common/avdk_pixel_types.h>

#if CONFIG_BK_ENCODER
#include <components/bk_encode/bk_jpeg_encode_ctlr.h>
#include <components/bk_encode/bk_jpeg_encode_types.h>
#endif

#define TAG "xzh_jpg"
#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)

#define JPEG_OUT_MAX  (384U * 1024U)

static int clamp_u8(int v)
{
    if (v < 0) {
        return 0;
    }
    if (v > 255) {
        return 255;
    }
    return v;
}

void xzh_rgb565_to_nv12(const uint16_t *rgb, int w, int h, uint8_t *nv12)
{
    uint8_t *yplane;
    uint8_t *uv;
    int y;
    int x;

    if (rgb == NULL || nv12 == NULL || w <= 0 || h <= 0 || (w & 1) || (h & 1)) {
        return;
    }
    yplane = nv12;
    uv = nv12 + (uint32_t)w * (uint32_t)h;
    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x++) {
            uint16_t p = rgb[y * w + x];
            int r = (int)((p >> 11) & 0x1F) << 3;
            int g = (int)((p >> 5) & 0x3F) << 2;
            int b = (int)(p & 0x1F) << 3;
            int yy = clamp_u8(((66 * r + 129 * g + 25 * b + 128) >> 8) + 16);

            yplane[y * w + x] = (uint8_t)yy;
        }
    }
    for (y = 0; y < h; y += 2) {
        for (x = 0; x < w; x += 2) {
            uint16_t p0 = rgb[y * w + x];
            uint16_t p1 = rgb[y * w + x + 1];
            uint16_t p2 = rgb[(y + 1) * w + x];
            uint16_t p3 = rgb[(y + 1) * w + x + 1];
            int r = (((int)((p0 >> 11) & 0x1F) + (int)((p1 >> 11) & 0x1F) +
                      (int)((p2 >> 11) & 0x1F) + (int)((p3 >> 11) & 0x1F)) << 3) >> 2;
            int g = (((int)((p0 >> 5) & 0x3F) + (int)((p1 >> 5) & 0x3F) +
                      (int)((p2 >> 5) & 0x3F) + (int)((p3 >> 5) & 0x3F)) << 2) >> 2;
            int b = (((int)(p0 & 0x1F) + (int)(p1 & 0x1F) +
                      (int)(p2 & 0x1F) + (int)(p3 & 0x1F)) << 3) >> 2;
            int u = clamp_u8(((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128);
            int v = clamp_u8(((112 * r - 94 * g - 18 * b + 128) >> 8) + 128);

            uv[(y / 2) * w + x]     = (uint8_t)u;
            uv[(y / 2) * w + x + 1] = (uint8_t)v;
        }
    }
}

#if CONFIG_BK_ENCODER
typedef struct {
    uint32_t length;
    uint32_t status;
} jpeg_enc_ctx_t;

static uint32_t jpeg_complete_cb(bk_jpeg_encode_outbuf_info_t *info)
{
    jpeg_enc_ctx_t *ctx;

    if (info == NULL) {
        return 0;
    }
    ctx = (jpeg_enc_ctx_t *)info->args;
    if (ctx != NULL) {
        ctx->length = info->length;
        ctx->status = info->status;
    }
    return 0;
}

static int jpeg_encode_nv12(const uint8_t *nv12, uint16_t w, uint16_t h,
                            uint8_t *out, uint32_t cap, uint32_t *out_len)
{
    jpeg_enc_ctx_t ctx = { .length = 0, .status = 0 };
    bk_jpeg_encode_frame_config_t cfg = DEFAULT_JPEG_ENCODE_FRAME_CONFIG;
    bk_jpeg_encode_ctlr_handle_t handle = NULL;
    bk_jpeg_encode_input_t input = {0};
    avdk_err_t ret;

    *out_len = 0;
    cfg.width = w;
    cfg.height = h;
    cfg.input_format = (uint32_t)BK_PIXEL_FORMAT_NV12;
    cfg.quality = 5;
    cfg.outbuf_complete = jpeg_complete_cb;
    cfg.outbuf_complete_args = &ctx;

    ret = bk_jpeg_encode_frame_new(&handle, &cfg);
    if (ret != AVDK_ERR_OK || handle == NULL) {
        LOGE("jpeg new %d\r\n", (int)ret);
        return -1;
    }
    ret = bk_jpeg_encode_init(handle);
    if (ret != AVDK_ERR_OK) {
        LOGE("jpeg init %d\r\n", (int)ret);
        bk_jpeg_encode_delete(handle);
        return -1;
    }
    ret = bk_jpeg_encode_open(handle);
    if (ret != AVDK_ERR_OK) {
        LOGE("jpeg open %d\r\n", (int)ret);
        bk_jpeg_encode_deinit(handle);
        bk_jpeg_encode_delete(handle);
        return -1;
    }

    input.pic_buf = (uint32_t)(uintptr_t)nv12;
    input.out_buf = (uint32_t)(uintptr_t)out;
    input.out_size = cap;
    ret = bk_jpeg_encode_frame(handle, &input);

    bk_jpeg_encode_close(handle);
    bk_jpeg_encode_deinit(handle);
    bk_jpeg_encode_delete(handle);

    if (ret != AVDK_ERR_OK || ctx.length == 0 || ctx.length > cap) {
        LOGE("jpeg frame ret=%d len=%u cap=%u st=%u\r\n",
             (int)ret, (unsigned)ctx.length, (unsigned)cap, (unsigned)ctx.status);
        return -1;
    }
    *out_len = ctx.length;
    return 0;
}
#endif

int xzh_cam_jpeg_rgb565(const uint16_t *rgb, int w, int h,
                        uint8_t **out, uint32_t *len)
{
#if !CONFIG_BK_ENCODER
    (void)rgb;
    (void)w;
    (void)h;
    if (out) {
        *out = NULL;
    }
    if (len) {
        *len = 0;
    }
    LOGE("CONFIG_BK_ENCODER is off\r\n");
    return -1;
#else
    uint8_t *nv12 = NULL;
    uint8_t *jpg = NULL;
    uint32_t nsz;
    uint32_t jlen = 0;
    int ret = -1;

    if (rgb == NULL || out == NULL || len == NULL || w <= 0 || h <= 0 ||
        (w & 1) || (h & 1)) {
        return -1;
    }
    *out = NULL;
    *len = 0;
    {
        int ew = (w + 15) & ~15;
        int eh = (h + 15) & ~15;

        nsz = (uint32_t)ew * (uint32_t)eh * 3U / 2U;
        nv12 = psram_malloc(nsz);
        jpg = psram_malloc(JPEG_OUT_MAX);
        if (nv12 == NULL || jpg == NULL) {
            LOGE("jpeg malloc fail\r\n");
            goto done;
        }
        if (ew == w && eh == h) {
            xzh_rgb565_to_nv12(rgb, w, h, nv12);
        } else {
            uint8_t *tight = psram_malloc((uint32_t)w * (uint32_t)h * 3U / 2U);
            int y;

            if (tight == NULL) {
                LOGE("jpeg pad malloc fail\r\n");
                goto done;
            }
            xzh_rgb565_to_nv12(rgb, w, h, tight);
            memset(nv12, 16, (uint32_t)ew * (uint32_t)eh);
            memset(nv12 + (uint32_t)ew * (uint32_t)eh, 128,
                   (uint32_t)ew * (uint32_t)eh / 2U);
            for (y = 0; y < h; y++) {
                memcpy(nv12 + (uint32_t)y * (uint32_t)ew,
                       tight + (uint32_t)y * (uint32_t)w, (size_t)w);
            }
            {
                uint8_t *uvd = nv12 + (uint32_t)ew * (uint32_t)eh;
                uint8_t *uvs = tight + (uint32_t)w * (uint32_t)h;

                for (y = 0; y < h / 2; y++) {
                    memcpy(uvd + (uint32_t)y * (uint32_t)ew,
                           uvs + (uint32_t)y * (uint32_t)w, (size_t)w);
                }
            }
            psram_free(tight);
        }
        bk_dcache_clean_for_producer(nv12, nsz);
        if (jpeg_encode_nv12(nv12, (uint16_t)ew, (uint16_t)eh, jpg, JPEG_OUT_MAX, &jlen) != 0) {
            goto done;
        }
        w = ew;
        h = eh;
    }
    bk_dcache_invalidate_for_consumer(jpg, jlen);
    *out = jpg;
    *len = jlen;
    jpg = NULL;
    ret = 0;
    LOGI("vpu jpeg %dx%d -> %u\r\n", w, h, (unsigned)jlen);
done:
    if (nv12 != NULL) {
        psram_free(nv12);
    }
    if (jpg != NULL) {
        psram_free(jpg);
    }
    return ret;
#endif
}
