/*
 * On-device Beken KWS for the chat page. Idle I2S PCM is fed to TFLM on
 * Ethos-U; a hit on nihaobotong / nihaobaotong calls xzh_xiaozhi_wake().
 * ASR_SERVICE_NO_MIC: we never let bk_asr open the onboard ADC.
 */
#include "xzh_kws.h"

#include "os/os.h"
#include "os/mem.h"
#include <components/log.h>

#include "xzh_audio.h"
#include "xzh_xiaozhi.h"

#define TAG "xzh_kws"
#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGW(...) BK_LOGW(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)

#if CONFIG_BEKEN_KWS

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

#include <stdint.h>
#include <string.h>

#include "bk_kws_asr.h"
#include "bk_ethosu.h"
#include "bk_vfs.h"
#include "bk_partition.h"

#ifndef SEEK_SET
#define SEEK_SET 0
#endif
#ifndef SEEK_END
#define SEEK_END 2
#endif

#define KWS_WAKE_PATH VFS_SD_0_PATITION_0 "/tflite/bk_kws_wakeup.tflite"
#define KWS_CMD_PATH  VFS_SD_0_PATITION_0 "/tflite/bk_kws_commands.tflite"
#define KWS_FRAME     640
#define KWS_STACK     (25 * 1024)
#define KWS_HIT_MS    1500
#define KWS_LOG_MS    1000
#define KWS_REBIND_ALIGN 32u
#define KWS_ALIGN_UP(p, a) \
    ((void *)(((uintptr_t)(p) + ((a) - 1u)) & ~((uintptr_t)((a) - 1u))))

extern uint32_t bk_kws_get_npu_scratch_size(void);

static volatile int s_want;
static volatile int s_paused;
static volatile int s_inited;
static volatile int s_npu_hold;
static beken_thread_t s_th;
static beken_mutex_t s_npu_mutex;
static void *s_rebind_owner;
static uint32_t s_rebind_sz;
static int16_t s_pcm[KWS_FRAME];

static void npu_mutex_ensure(void)
{
    if (s_npu_mutex == NULL) {
        if (rtos_init_mutex(&s_npu_mutex) != kNoErr) {
            s_npu_mutex = NULL;
        }
    }
}

static int file_open(const char *path, void **handle)
{
    int fd;

    if (path == NULL || handle == NULL) {
        return -1;
    }
    fd = bk_vfs_open(path, 0);
    if (fd < 0) {
        return fd;
    }
    *handle = (void *)(intptr_t)fd;
    return 0;
}

static int file_read(void *handle, uint8_t *buf, uint32_t size, uint32_t *read_size)
{
    int fd = (int)(intptr_t)handle;
    ssize_t br;

    if (fd < 0 || buf == NULL || read_size == NULL) {
        return -1;
    }
    br = bk_vfs_read(fd, buf, size);
    if (br < 0) {
        return (int)br;
    }
    *read_size = (uint32_t)br;
    return 0;
}

static int file_size(void *handle, uint32_t *file_size)
{
    int fd = (int)(intptr_t)handle;
    off_t end_pos;

    if (fd < 0 || file_size == NULL) {
        return -1;
    }
    end_pos = bk_vfs_lseek(fd, 0, SEEK_END);
    if (end_pos < 0) {
        return -1;
    }
    if (bk_vfs_lseek(fd, 0, SEEK_SET) < 0) {
        return -1;
    }
    *file_size = (uint32_t)end_pos;
    return (*file_size > 0) ? 0 : -1;
}

static int file_close(void *handle)
{
    int fd = (int)(intptr_t)handle;

    if (fd < 0) {
        return 0;
    }
    return bk_vfs_close(fd);
}

static int load_models(void)
{
    static const bk_tflite_asr_model_file_ops_t ops = {
        .open = file_open,
        .read = file_read,
        .size = file_size,
        .close = file_close,
    };
    int fd;
    int ret;

    fd = bk_vfs_open(KWS_WAKE_PATH, 0);
    if (fd < 0) {
        LOGE("missing wake model %s\r\n", KWS_WAKE_PATH);
        return -1;
    }
    (void)bk_vfs_close(fd);

    ret = bk_tflite_asr_register_model_file_ops(&ops);
    if (ret != 0) {
        LOGE("kws file ops ret=%d\r\n", ret);
        return -1;
    }
    ret = bk_tflite_asr_set_model_from_file(BK_TFLITE_ASR_MODEL_WAKEUP,
                                            KWS_WAKE_PATH);
    if (ret != 0) {
        LOGE("load wake %s ret=%d\r\n", KWS_WAKE_PATH, ret);
        return -1;
    }
    ret = bk_tflite_asr_set_model_from_file(BK_TFLITE_ASR_MODEL_CMDS,
                                            KWS_CMD_PATH);
    if (ret != 0) {
        LOGE("load cmd %s ret=%d\r\n", KWS_CMD_PATH, ret);
        return -1;
    }
    LOGI("models %s %s\r\n", KWS_WAKE_PATH, KWS_CMD_PATH);
    return 0;
}

static int engine_open(void)
{
    if (s_inited) {
        return 0;
    }
    npu_mutex_ensure();
    if (load_models() != 0) {
        return -1;
    }
    mem_dump("kws_before");
    if (bk_tflite_asr_init() != 1) {
        mem_dump("kws_fail");
        LOGE("bk_tflite_asr_init fail\r\n");
        return -1;
    }
    if (bk_tflite_asr_switch_model(BK_TFLITE_ASR_MODEL_WAKEUP) != 0) {
        LOGE("switch wakeup fail\r\n");
        bk_tflite_asr_deinit();
        return -1;
    }
    s_inited = 1;
    LOGI("init ok, model=wakeup\r\n");
    mem_dump("kws_ok");
    return 0;
}

static void engine_close(void)
{
    if (!s_inited) {
        return;
    }
    xzh_kws_npu_hold();
    bk_tflite_asr_deinit();
    s_inited = 0;
    if (s_rebind_owner != NULL) {
        psram_free(s_rebind_owner);
        s_rebind_owner = NULL;
        s_rebind_sz = 0;
    }
    xzh_kws_npu_release();
}

static int engine_recog(void *data, uint32_t len, void *p1, void *p2)
{
    int result;

    if (!s_inited) {
        return -1;
    }
    npu_mutex_ensure();
    if (s_npu_mutex != NULL) {
        rtos_lock_mutex(&s_npu_mutex);
    }
    result = bk_tflite_asr_recog(data, len, p1, p2);
    if (s_npu_mutex != NULL) {
        rtos_unlock_mutex(&s_npu_mutex);
    }
    return result;
}

static int wake_hit(const char *text)
{
    if (text == NULL) {
        return 0;
    }
    return strcmp(text, "nihaobotong") == 0 ||
           strcmp(text, "nihaobaotong") == 0;
}

static int pcm_peak(const int16_t *pcm, int n)
{
    int peak = 0;
    int i;

    for (i = 0; i < n; i++) {
        int v = pcm[i];

        if (v < 0) {
            v = -v;
        }
        if (v > peak) {
            peak = v;
        }
    }
    return peak;
}

static void kws_task(void *arg)
{
    int need = 0;
    uint32_t last_hit = 0;
    uint32_t last_log = 0;
    int peak_acc = 0;
    int frames = 0;
    int empty = 0;
    const char *text = NULL;
    float score = 0.0f;

    (void)arg;
    LOGI("task start\r\n");
    last_log = rtos_get_time();
    while (s_want) {
        int n;
        uint32_t now;

        if (s_paused) {
            rtos_delay_milliseconds(20);
            need = 0;
            continue;
        }
        /* 8 KB I2S RX before MFCC ~23 KB so both os_mallocs fit. */
        if (!xzh_audio_is_open()) {
            if (xzh_audio_open() != 0) {
                rtos_delay_milliseconds(200);
                continue;
            }
        }
        if (!s_inited) {
            if (engine_open() != 0) {
                rtos_delay_milliseconds(200);
                continue;
            }
        }
        n = xzh_audio_read_pcm(s_pcm + need, KWS_FRAME - need);
        now = rtos_get_time();
        if (n <= 0) {
            empty++;
            if ((now - last_log) >= KWS_LOG_MS) {
                LOGI("pcm peak=%d frames=%d empty=%d\r\n",
                     peak_acc, frames, empty);
                last_log = now;
                peak_acc = 0;
                frames = 0;
                empty = 0;
            }
            rtos_delay_milliseconds(5);
            continue;
        }
        need += n;
        if (need < KWS_FRAME) {
            continue;
        }
        {
            int pk = pcm_peak(s_pcm, KWS_FRAME);

            if (pk > peak_acc) {
                peak_acc = pk;
            }
            frames++;
        }
        text = NULL;
        score = 0.0f;
        n = engine_recog(s_pcm, KWS_FRAME * 2, (void *)&text, (void *)&score);
        if (n > 0) {
            LOGI("recog %d \"%s\" score=%d\r\n", n,
                 text != NULL ? text : "", (int)(score * 1000));
            if (wake_hit(text) &&
                (last_hit == 0 || (now - last_hit) > KWS_HIT_MS)) {
                LOGI("hit \"%s\" score=%d\r\n",
                     text != NULL ? text : "", (int)(score * 1000));
                last_hit = now;
                xzh_xiaozhi_wake();
            }
        }
        if ((now - last_log) >= KWS_LOG_MS) {
            LOGI("pcm peak=%d frames=%d empty=%d\r\n",
                 peak_acc, frames, empty);
            last_log = now;
            peak_acc = 0;
            frames = 0;
            empty = 0;
        }
        need = 0;
    }
    engine_close();
    s_th = NULL;
    LOGI("task exit\r\n");
    if (s_want) {
        if (xzh_audio_open() != 0) {
            LOGW("i2s before kws fail\r\n");
        } else if (engine_open() != 0) {
            s_th = NULL;
            s_want = 0;
        }
        if (s_want &&
            rtos_create_psram_thread(&s_th, 5, "xzh_kws", kws_task,
                                     KWS_STACK, NULL) == BK_OK) {
            rtos_delete_thread(NULL);
            return;
        }
        s_th = NULL;
        s_want = 0;
    }
    rtos_delete_thread(NULL);
}

void xzh_kws_npu_hold(void)
{
    npu_mutex_ensure();
    if (s_npu_mutex == NULL) {
        return;
    }
    if (s_npu_hold == 0) {
        rtos_lock_mutex(&s_npu_mutex);
    }
    s_npu_hold++;
}

int xzh_kws_npu_rebind(void)
{
    uint32_t scratch_sz;
    void *aligned;
    int ret;

    if (!s_inited) {
        return 0;
    }
    scratch_sz = bk_kws_get_npu_scratch_size();
    if (scratch_sz == 0) {
        scratch_sz = 81920;
    }
    if (s_rebind_owner == NULL || s_rebind_sz < scratch_sz) {
        if (s_rebind_owner != NULL) {
            psram_free(s_rebind_owner);
            s_rebind_owner = NULL;
        }
        s_rebind_owner = psram_malloc(scratch_sz + KWS_REBIND_ALIGN);
        if (s_rebind_owner == NULL) {
            s_rebind_owner = os_malloc(scratch_sz + KWS_REBIND_ALIGN);
        }
        if (s_rebind_owner == NULL) {
            LOGE("rebind scratch fail sz=%u\r\n", (unsigned)scratch_sz);
            return -1;
        }
        s_rebind_sz = scratch_sz;
    }
    aligned = KWS_ALIGN_UP(s_rebind_owner, KWS_REBIND_ALIGN);
    ret = bk_ethosu_init(aligned, scratch_sz);
    if (ret != 0) {
        LOGE("ethosu_init ret=%d\r\n", ret);
        return -1;
    }
    if (bk_tflite_asr_switch_model(BK_TFLITE_ASR_MODEL_WAKEUP) != 0) {
        LOGW("rebind switch wakeup fail\r\n");
    }
    LOGI("npu rebound scratch=%u\r\n", (unsigned)scratch_sz);
    return 0;
}

void xzh_kws_npu_release(void)
{
    if (s_npu_mutex == NULL || s_npu_hold <= 0) {
        return;
    }
    s_npu_hold--;
    if (s_npu_hold == 0) {
        rtos_unlock_mutex(&s_npu_mutex);
    }
}

void xzh_kws_start(void)
{
    if (s_th != NULL) {
        s_want = 1;
        s_paused = 0;
        return;
    }
    s_want = 1;
    s_paused = 0;
    /* I2S RX 8 KB first, then MFCC ~23 KB. */
    if (xzh_audio_open() != 0) {
        LOGW("i2s before kws fail\r\n");
    } else if (engine_open() != 0) {
        s_want = 0;
        return;
    }
    if (rtos_create_psram_thread(&s_th, 5, "xzh_kws", kws_task,
                                 KWS_STACK, NULL) != BK_OK) {
        LOGE("task fail\r\n");
        s_th = NULL;
        s_want = 0;
        engine_close();
    }
}

void xzh_kws_stop(void)
{
    s_want = 0;
    s_paused = 1;
}

void xzh_kws_pause(int on)
{
    s_paused = on ? 1 : 0;
}

int xzh_kws_owns_mic(void)
{
    return s_want && s_inited && !s_paused;
}

#else /* !CONFIG_BEKEN_KWS */

void xzh_kws_start(void) {}
void xzh_kws_stop(void) {}
void xzh_kws_pause(int on) { (void)on; }
int xzh_kws_owns_mic(void) { return 0; }
void xzh_kws_npu_hold(void) {}
int xzh_kws_npu_rebind(void) { return 0; }
void xzh_kws_npu_release(void) {}

#endif
