#include "xzh_face.h"
#include "xzh_factory.h"

#include <os/os.h>
#include <os/mem.h>
#include <components/log.h>
#include <components/bk_frame_buffer.h>
#include <components/bk_display.h>
#include <common/avdk_pixel_types.h>
#include "cache.h"
#include "lv_vendor.h"

#if CONFIG_TP
#include "driver/drv_tp.h"
#endif

extern bk_display_ctlr_handle_t xzh_display_handle_get(void);

#define TAG "xzh_face"
#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)

#define FACE_PANEL       XZH_FACE_PANEL
#define FACE_NV12_PANEL  ((FACE_PANEL) * (FACE_PANEL) * 3 / 2)
#define FACE_DST_CNT     2
#define FACE_ISP_W       1280
#define FACE_ISP_H       720
#define FACE_CROP_X      ((FACE_ISP_W - FACE_PANEL) / 2)

enum {
    FACE_HIT_NONE = 0,
    FACE_HIT_EXIT,
    FACE_HIT_OK,
};

static uint8_t *s_dst[FACE_DST_CNT];
static volatile bool s_dst_free[FACE_DST_CNT];

static avdk_err_t face_flush_cb(void *args)
{
    uint32_t addr = (uint32_t)(uintptr_t)args;
    for (int i = 0; i < FACE_DST_CNT; i++) {
        if ((uint32_t)(uintptr_t)s_dst[i] == addr) {
            s_dst_free[i] = true;
            break;
        }
    }
    return AVDK_ERR_OK;
}

static void face_dst_free_all(void)
{
    for (int i = 0; i < FACE_DST_CNT; i++) {
        if (s_dst[i]) {
            bk_frame_buffer_free(s_dst[i]);
            s_dst[i] = NULL;
        }
        s_dst_free[i] = false;
    }
}

static void wait_tp_release(void)
{
#if CONFIG_TP
    tp_point_infor_t p;
    uint32_t n;
    for (n = 0; n < 40; n++) {
        if (drv_tp_read(&p) == BK_OK && p.m_state == 0) {
            break;
        }
        rtos_delay_milliseconds(20);
    }
#endif
}

static void nv12_center_crop_720(const uint8_t *src, uint8_t *dst)
{
    const uint8_t *sy = src;
    const uint8_t *suv = src + FACE_ISP_W * FACE_ISP_H;
    uint8_t *dy = dst;
    uint8_t *duv = dst + FACE_PANEL * FACE_PANEL;
    int j;

    for (j = 0; j < FACE_PANEL; j++) {
        os_memcpy(dy + j * FACE_PANEL, sy + j * FACE_ISP_W + FACE_CROP_X, FACE_PANEL);
    }
    for (j = 0; j < FACE_PANEL / 2; j++) {
        os_memcpy(duv + j * FACE_PANEL, suv + j * FACE_ISP_W + FACE_CROP_X, FACE_PANEL);
    }
}

static int face_hit(void)
{
#if CONFIG_TP
    tp_point_infor_t p;
    if (drv_tp_read(&p) != BK_OK || p.m_state != 1) {
        return FACE_HIT_NONE;
    }
    if (p.m_y < XZH_FACE_EXIT_Y) {
        return FACE_HIT_EXIT;
    }
    if (p.m_y >= XZH_FACE_OK_Y0 &&
        p.m_x >= XZH_FACE_OK_X0 && p.m_x <= XZH_FACE_OK_X1) {
        return FACE_HIT_OK;
    }
#endif
    return FACE_HIT_NONE;
}

int xzh_face_run_session(xzh_face_mode_t mode)
{
    if (mode != XZH_FACE_MODE_LEARN && mode != XZH_FACE_MODE_RECOGNIZE) {
        return -1;
    }
    if (cli_app_camera_preview_running()) {
        LOGE("camera preview busy\r\n");
        return -1;
    }
    if (xzh_face_init() != 0) {
        return -1;
    }
    xzh_face_set_mode(mode);

    bk_display_ctlr_handle_t dpu = xzh_display_handle_get();
    if (dpu == NULL) {
        return -1;
    }
    for (int i = 0; i < FACE_DST_CNT; i++) {
        s_dst[i] = (uint8_t *)bk_frame_buffer_malloc(MEM_SLAB_HEAP_CODED, FACE_NV12_PANEL);
        if (s_dst[i] == NULL) {
            LOGE("face dst %d malloc failed\r\n", i);
            face_dst_free_all();
            return -1;
        }
        bk_dcache_clean_for_producer(s_dst[i], FACE_NV12_PANEL);
        s_dst_free[i] = true;
    }

    lv_vendor_stop();
    rtos_delay_milliseconds(40);

    if (cli_app_camera_nn_open(FACE_ISP_W, FACE_ISP_H) != 0) {
        LOGE("camera nn open failed\r\n");
        lv_vendor_start();
        face_dst_free_all();
        return -1;
    }

    bk_display_pixel_format_config_t fmt_cfg = {
        .format = BK_PIXEL_FORMAT_NV12,
        .decompress = false,
    };
    if (bk_display_pixel_format_set(dpu, &fmt_cfg) != AVDK_ERR_OK) {
        LOGE("DPU NV12 switch failed\r\n");
        cli_app_camera_nn_close();
        lv_vendor_start();
        face_dst_free_all();
        return -1;
    }

    wait_tp_release();
    LOGI("face session %s ISP %ux%u -> 720 crop, top=exit%s\r\n",
         mode == XZH_FACE_MODE_LEARN ? "LEARN" : "RECOGNIZE",
         FACE_ISP_W, FACE_ISP_H,
         mode == XZH_FACE_MODE_LEARN ? " bottom=OK" : "");

    uint32_t frames = 0;
    uint32_t t0 = rtos_get_time();
    while (true) {
        int hit = face_hit();
        if (hit == FACE_HIT_EXIT ||
            (mode == XZH_FACE_MODE_RECOGNIZE && hit == FACE_HIT_OK)) {
            LOGI("face: exit\r\n");
            wait_tp_release();
            break;
        }
        if (mode == XZH_FACE_MODE_LEARN && hit == FACE_HIT_OK) {
            wait_tp_release();
            if (xzh_face_confirm_enroll() == 0 && xzh_face_learn_done()) {
                LOGI("face: enroll complete\r\n");
                rtos_delay_milliseconds(400);
                break;
            }
        }
        int slot = -1;
        for (int i = 0; i < FACE_DST_CNT; i++) {
            if (s_dst_free[i]) {
                s_dst_free[i] = false;
                slot = i;
                break;
            }
        }
        if (slot < 0) {
            rtos_delay_milliseconds(2);
            continue;
        }
        uint8_t *nv12 = NULL;
        if (cli_app_camera_nn_pop(&nv12, 200) != 0 || nv12 == NULL) {
            s_dst_free[slot] = true;
            continue;
        }
        nv12_center_crop_720(nv12, s_dst[slot]);
        (void)xzh_face_feed_nv12(s_dst[slot], FACE_PANEL, FACE_PANEL,
                                 s_dst[slot], FACE_NV12_PANEL);
        cli_app_camera_nn_qbuf();
        bk_dcache_clean_for_producer(s_dst[slot], FACE_NV12_PANEL);
        if (bk_display_flush(dpu, s_dst[slot], face_flush_cb) != AVDK_ERR_OK) {
            s_dst_free[slot] = true;
            continue;
        }
        frames++;
    }

    cli_app_camera_nn_close();

    bk_display_pixel_format_config_t back = {
        .format = BK_PIXEL_FORMAT_RGB565,
        .decompress = false,
    };
    (void)bk_display_pixel_format_set(dpu, &back);
    lv_vendor_start();
    for (int t = 0; t < 50; t++) {
        bool all_free = true;
        for (int i = 0; i < FACE_DST_CNT; i++) {
            if (s_dst[i] && !s_dst_free[i]) {
                all_free = false;
            }
        }
        if (all_free) {
            break;
        }
        rtos_delay_milliseconds(20);
    }
    face_dst_free_all();
    xzh_face_set_mode(XZH_FACE_MODE_IDLE);
    uint32_t dt = rtos_get_time() - t0;
    LOGI("face session exit: %u frames in %ums\r\n",
         (unsigned)frames, (unsigned)dt);
    return 0;
}
