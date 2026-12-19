#include "xzh_face.h"

#include "FaceRecognitionModel.h"

#include <stdio.h>
#include <new>
#include <string.h>

extern "C" {
#include <os/os.h>
#include <os/mem.h>
#include <os/str.h>
#include <components/log.h>
#include <components/bk_frame_buffer.h>
#include <common/avdk_pixel_types.h>
void xzh_kws_npu_hold(void);
int xzh_kws_npu_rebind(void);
void xzh_kws_npu_release(void);
}


#include "nn_vfs.h"

#define TAG "xzh_face"
#define LOGI(...) BK_LOGI((char *)TAG, ##__VA_ARGS__)
#define LOGW(...) BK_LOGW((char *)TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE((char *)TAG, ##__VA_ARGS__)

#define FACE_NN_W           XZH_FACE_NN_W
#define FACE_NN_H           XZH_FACE_NN_H
#define FACE_PANEL          XZH_FACE_PANEL
#define FACE_NV12_PANEL     ((FACE_PANEL) * (FACE_PANEL) * 3 / 2)
#define FACE_BGRA_BYTES     ((FACE_NN_W) * (FACE_NN_H) * 4)
#define FACE_SAMPLES        3
#define FACE_MAX_PERSONS    16
#define FACE_DIR            "/sd0/faces"
#define FACE_PSRAM_BSS      __attribute__((section(".psram.bss")))

typedef struct {
    uint32_t id;
    uint32_t n;
    float feat[FACE_SAMPLES][kFaceEmbeddingDim];
} face_person_t;

static FaceRecognitionModel *s_model;
static uint8_t *s_bgra;
static xzh_face_mode_t s_mode = XZH_FACE_MODE_IDLE;
static face_person_t s_book[FACE_MAX_PERSONS] FACE_PSRAM_BSS;
static int s_book_n;
static Box s_boxes[32];
static int s_box_n;
static uint32_t s_learn_id;
static int s_learn_n;
static bool s_learn_done;
static bool s_matched;
static uint32_t s_match_id;
static float s_match_score;
static char s_status[48];
static bool s_inited;
static bool s_npu_held;
static bool s_pending;
static float s_pending_feat[kFaceEmbeddingDim] FACE_PSRAM_BSS;

static void set_status(const char *s)
{
    if (s == NULL) {
        s_status[0] = '\0';
        return;
    }
    os_strncpy(s_status, s, sizeof(s_status) - 1);
    s_status[sizeof(s_status) - 1] = '\0';
}

static uint32_t parse_id_name(const char *name, const char *prefix)
{
    size_t n = os_strlen(prefix);
    if (os_strncmp(name, prefix, n) != 0) {
        return 0;
    }
    uint32_t v = 0;
    for (const char *p = name + n; *p; p++) {
        if (*p < '0' || *p > '9') {
            return 0;
        }
        v = v * 10u + (uint32_t)(*p - '0');
    }
    return v;
}

static int load_archive(void)
{
    s_book_n = 0;
    os_memset(s_book, 0, sizeof(s_book));
    if (nn_vfs_mkdir(FACE_DIR) != 0) {
        LOGW("mkdir %s failed (save will retry)\r\n", FACE_DIR);
    }

    char dirs[FACE_MAX_PERSONS][128];
    int nd = nn_vfs_list_dirs(FACE_DIR, dirs, FACE_MAX_PERSONS);
    if (nd < 0) {
        LOGW("no %s yet\r\n", FACE_DIR);
        return 0;
    }
    for (int i = 0; i < nd; i++) {
        uint32_t id = parse_id_name(dirs[i], "id");
        if (id == 0 || s_book_n >= FACE_MAX_PERSONS) {
            continue;
        }
        face_person_t *p = &s_book[s_book_n];
        p->id = id;
        p->n = 0;
        for (uint32_t s = 1; s <= FACE_SAMPLES; s++) {
            char path[96];
            os_snprintf(path, sizeof(path), FACE_DIR "/id%04u/feature_%04u.bin",
                        (unsigned)id, (unsigned)s);
            if (nn_vfs_read_all(path, (uint8_t *)p->feat[p->n], sizeof(p->feat[0])) == 0) {
                p->n++;
            }
        }
        if (p->n > 0) {
            LOGI("archive id %u samples %u\r\n", (unsigned)p->id, (unsigned)p->n);
            s_book_n++;
        }
    }
    LOGI("archive loaded: %d person(s)\r\n", s_book_n);
    return 0;
}

static uint32_t next_person_id(void)
{
    uint32_t max_id = 0;
    for (int i = 0; i < s_book_n; i++) {
        if (s_book[i].id > max_id) {
            max_id = s_book[i].id;
        }
    }
    return max_id + 1u;
}

static int save_sample(uint32_t id, int sample, const float *feat)
{
    char dir[64];
    char path[96];
    os_snprintf(dir, sizeof(dir), FACE_DIR "/id%04u", (unsigned)id);
    if (nn_vfs_mkdir(FACE_DIR) != 0) {
        LOGE("mkdir %s failed\r\n", FACE_DIR);
        return -1;
    }
    if (nn_vfs_mkdir(dir) != 0) {
        LOGE("mkdir %s failed\r\n", dir);
        return -1;
    }
    os_snprintf(path, sizeof(path), "%s/feature_%04u.bin", dir, (unsigned)sample);
    if (nn_vfs_write_all(path, feat, sizeof(float) * (uint32_t)kFaceEmbeddingDim) != 0) {
        LOGE("write %s failed\r\n", path);
        return -1;
    }
    LOGI("saved %s\r\n", path);
    return 0;
}

static void match_against_book(const FaceVerifyResult *result)
{
    s_matched = false;
    s_match_id = 0;
    s_match_score = -2.0f;
    if (result == NULL || !result->valid || s_book_n <= 0) {
        set_status("unknown");
        return;
    }
    float best = -2.0f;
    uint32_t best_id = 0;
    for (int i = 0; i < s_book_n; i++) {
        for (uint32_t s = 0; s < s_book[i].n; s++) {
            float sc = face_recognition_cosine_similarity(result->normalized,
                                                          s_book[i].feat[s],
                                                          kFaceEmbeddingDim);
            if (sc > best) {
                best = sc;
                best_id = s_book[i].id;
            }
        }
    }
    s_match_score = best;
    if (best >= kFaceVerifySameThreshold) {
        s_matched = true;
        s_match_id = best_id;
        os_snprintf(s_status, sizeof(s_status), "id %04u  %.2f",
                    (unsigned)best_id, best);
    } else {
        os_snprintf(s_status, sizeof(s_status), "unknown  %.2f", best);
    }
}

static void on_boxes(Box *boxes, int count)
{
    s_box_n = 0;
    if (boxes == NULL || count <= 0) {
        return;
    }
    if (count > (int)(sizeof(s_boxes) / sizeof(s_boxes[0]))) {
        count = (int)(sizeof(s_boxes) / sizeof(s_boxes[0]));
    }
    os_memcpy(s_boxes, boxes, sizeof(Box) * (uint32_t)count);
    s_box_n = count;
}

static void on_enroll(const FaceVerifyResult *result,
                      const uint8_t *aligned_rgb,
                      uint32_t aligned_rgb_size)
{
    (void)aligned_rgb;
    (void)aligned_rgb_size;
    if (s_mode != XZH_FACE_MODE_LEARN || s_learn_done) {
        return;
    }
    if (result == NULL || !result->valid) {
        return;
    }
    os_memcpy(s_pending_feat, result->normalized, sizeof(s_pending_feat));
    s_pending = true;
    os_snprintf(s_status, sizeof(s_status), "OK to save %u/%u",
                (unsigned)(s_learn_n + 1), (unsigned)FACE_SAMPLES);
}

static void on_verify(const FaceVerifyResult *result)
{
    if (s_mode != XZH_FACE_MODE_RECOGNIZE) {
        return;
    }
    match_against_book(result);
}

static void nv12_720_to_bgra_320(const uint8_t *nv12, uint8_t *bgra)
{
    const uint8_t *y = nv12;
    const uint8_t *uv = nv12 + FACE_PANEL * FACE_PANEL;
    for (int j = 0; j < FACE_NN_H; j++) {
        int sy = (j * FACE_PANEL) / FACE_NN_H;
        const uint8_t *uv_row = uv + (sy / 2) * FACE_PANEL;
        for (int i = 0; i < FACE_NN_W; i++) {
            int sx = (i * FACE_PANEL) / FACE_NN_W;
            int Y = y[sy * FACE_PANEL + sx];
            int U = (int)uv_row[sx & ~1] - 128;
            int V = (int)uv_row[(sx & ~1) + 1] - 128;
            int C = Y - 16;
            if (C < 0) {
                C = 0;
            }
            int R = (298 * C + 409 * V + 128) >> 8;
            int G = (298 * C - 100 * U - 208 * V + 128) >> 8;
            int B = (298 * C + 516 * U + 128) >> 8;
            if (R < 0) R = 0; else if (R > 255) R = 255;
            if (G < 0) G = 0; else if (G > 255) G = 255;
            if (B < 0) B = 0; else if (B > 255) B = 255;
            uint8_t *p = bgra + (j * FACE_NN_W + i) * 4;
            p[0] = (uint8_t)B;
            p[1] = (uint8_t)G;
            p[2] = (uint8_t)R;
            p[3] = 255;
        }
    }
}

static void draw_hline(uint8_t *y, int x0, int x1, int row, uint8_t v)
{
    if (row < 0 || row >= FACE_PANEL) {
        return;
    }
    if (x0 < 0) x0 = 0;
    if (x1 >= FACE_PANEL) x1 = FACE_PANEL - 1;
    if (x1 < x0) return;
    os_memset(y + row * FACE_PANEL + x0, v, (uint32_t)(x1 - x0 + 1));
}

static void draw_vline(uint8_t *y, int col, int y0, int y1, uint8_t v)
{
    if (col < 0 || col >= FACE_PANEL) {
        return;
    }
    if (y0 < 0) y0 = 0;
    if (y1 >= FACE_PANEL) y1 = FACE_PANEL - 1;
    for (int r = y0; r <= y1; r++) {
        y[r * FACE_PANEL + col] = v;
    }
}

static void nv12_fill_rect(uint8_t *dst, int x0, int y0, int x1, int y1, uint8_t yv)
{
    uint8_t *Y = dst;
    uint8_t *UV = dst + FACE_PANEL * FACE_PANEL;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 >= FACE_PANEL) x1 = FACE_PANEL - 1;
    if (y1 >= FACE_PANEL) y1 = FACE_PANEL - 1;
    if (x1 < x0 || y1 < y0) {
        return;
    }
    for (int r = y0; r <= y1; r++) {
        os_memset(Y + r * FACE_PANEL + x0, yv, (uint32_t)(x1 - x0 + 1));
    }
    int uv_y0 = (y0 & ~1) / 2;
    int uv_y1 = (y1 | 1) / 2;
    int uv_x0 = x0 & ~1;
    int uv_x1 = x1 | 1;
    for (int ur = uv_y0; ur <= uv_y1 && ur < FACE_PANEL / 2; ur++) {
        for (int uc = uv_x0; uc <= uv_x1 && uc < FACE_PANEL; uc += 2) {
            UV[ur * FACE_PANEL + uc] = 128;
            UV[ur * FACE_PANEL + uc + 1] = 128;
        }
    }
}

static void draw_x(uint8_t *y, int cx, int cy, int r, uint8_t v)
{
    for (int i = -r; i <= r; i++) {
        int a = cx + i;
        int b = cy + i;
        int c = cy - i;
        if (a >= 0 && a < FACE_PANEL) {
            if (b >= 0 && b < FACE_PANEL) {
                y[b * FACE_PANEL + a] = v;
                if (a + 1 < FACE_PANEL) {
                    y[b * FACE_PANEL + a + 1] = v;
                }
            }
            if (c >= 0 && c < FACE_PANEL) {
                y[c * FACE_PANEL + a] = v;
                if (a + 1 < FACE_PANEL) {
                    y[c * FACE_PANEL + a + 1] = v;
                }
            }
        }
    }
}

static void draw_check(uint8_t *y, int cx, int cy, uint8_t v)
{
    for (int i = 0; i < 22; i++) {
        int x = cx - 28 + i;
        int yy = cy + i / 2;
        draw_vline(y, x, yy - 1, yy + 1, v);
    }
    for (int i = 0; i < 40; i++) {
        int x = cx - 6 + i;
        int yy = cy + 11 - i;
        draw_vline(y, x, yy - 1, yy + 1, v);
    }
}

static void draw_boxes(uint8_t *dst)
{
    uint8_t *y = dst;
    for (int i = 0; i < s_box_n; i++) {
        int x0 = (int)(s_boxes[i].x * FACE_PANEL / FACE_NN_W);
        int y0 = (int)(s_boxes[i].y * FACE_PANEL / FACE_NN_H);
        int x1 = (int)((s_boxes[i].x + s_boxes[i].w) * FACE_PANEL / FACE_NN_W);
        int y1 = (int)((s_boxes[i].y + s_boxes[i].h) * FACE_PANEL / FACE_NN_H);
        draw_hline(y, x0, x1, y0, 235);
        draw_hline(y, x0, x1, y0 + 1, 235);
        draw_hline(y, x0, x1, y1, 235);
        draw_hline(y, x0, x1, y1 - 1, 235);
        draw_vline(y, x0, y0, y1, 235);
        draw_vline(y, x0 + 1, y0, y1, 235);
        draw_vline(y, x1, y0, y1, 235);
        draw_vline(y, x1 - 1, y0, y1, 235);
    }
}

static void draw_hud(uint8_t *dst)
{
    uint8_t *y = dst;

    nv12_fill_rect(dst, 250, 18, 470, 78, 40);
    nv12_fill_rect(dst, 262, 28, 458, 68, 210);
    draw_x(y, 360, 48, 14, 16);

    if (s_mode == XZH_FACE_MODE_LEARN) {
        uint8_t btn = s_pending ? 220 : 70;
        nv12_fill_rect(dst, XZH_FACE_OK_X0, XZH_FACE_OK_Y0, XZH_FACE_OK_X1, FACE_PANEL - 16, 30);
        nv12_fill_rect(dst, XZH_FACE_OK_X0 + 18, XZH_FACE_OK_Y0 + 16,
                       XZH_FACE_OK_X1 - 18, FACE_PANEL - 32, btn);
        if (s_pending) {
            draw_check(y, 360, 640, 16);
        }
        for (int i = 0; i < FACE_SAMPLES; i++) {
            int x0 = 292 + i * 48;
            uint8_t tick = (i < s_learn_n) ? 230 : 90;
            nv12_fill_rect(dst, x0, XZH_FACE_OK_Y0 - 28, x0 + 28, XZH_FACE_OK_Y0 - 8, tick);
        }
    } else if (s_mode == XZH_FACE_MODE_RECOGNIZE) {
        uint8_t bar = s_matched ? 220 : (s_box_n > 0 ? 90 : 30);
        nv12_fill_rect(dst, XZH_FACE_OK_X0, XZH_FACE_OK_Y0, XZH_FACE_OK_X1, FACE_PANEL - 16, bar);
    }
}

int xzh_face_init(void)
{
    if (s_inited) {
        return 0;
    }
    xzh_kws_npu_hold();
    s_npu_held = true;
    s_bgra = (uint8_t *)bk_frame_buffer_malloc(MEM_SLAB_HEAP_UNCODED, FACE_BGRA_BYTES);
    if (s_bgra == NULL) {
        LOGE("alloc BGRA 320 failed\r\n");
        xzh_kws_npu_release();
        s_npu_held = false;
        return -1;
    }
    s_model = new (std::nothrow) FaceRecognitionModel();
    if (s_model == NULL) {
        bk_frame_buffer_free(s_bgra);
        s_bgra = NULL;
        xzh_kws_npu_release();
        s_npu_held = false;
        return -1;
    }
    s_model->setModelFilePath("/sd0/tflite/face_detection_int8_vela.tflite");
    s_model->setVerifyModelFilePath("/sd0/tflite/face_verify_int8_vela.tflite");
    s_model->setBoxDetectionCallback(on_boxes);
    if (s_model->init() != 0) {
        LOGE("FaceRecognitionModel init failed (models on SD?)\r\n");
        set_status("model load failed");
        delete s_model;
        s_model = NULL;
        bk_frame_buffer_free(s_bgra);
        s_bgra = NULL;
        xzh_kws_npu_release();
        s_npu_held = false;
        return -1;
    }
    load_archive();
    s_mode = XZH_FACE_MODE_IDLE;
    s_learn_id = 0;
    s_learn_n = 0;
    s_learn_done = false;
    s_matched = false;
    s_pending = false;
    set_status("ready");
    s_inited = true;
    LOGI("face init ok, archive=%d\r\n", s_book_n);
    return 0;
}

void xzh_face_deinit(void)
{
    if (s_model) {
        s_model->deinit();
        delete s_model;
        s_model = NULL;
    }
    if (s_bgra) {
        bk_frame_buffer_free(s_bgra);
        s_bgra = NULL;
    }
    s_inited = false;
    s_mode = XZH_FACE_MODE_IDLE;
    s_box_n = 0;
    s_pending = false;
    if (s_npu_held) {
        (void)xzh_kws_npu_rebind();
        xzh_kws_npu_release();
        s_npu_held = false;
    }
}

void xzh_face_set_mode(xzh_face_mode_t mode)
{
    s_mode = mode;
    s_learn_done = false;
    s_matched = false;
    s_match_score = -2.0f;
    s_pending = false;
    if (s_model == NULL) {
        return;
    }
    if (mode == XZH_FACE_MODE_LEARN) {
        s_learn_id = next_person_id();
        if (s_learn_id == 0) {
            s_learn_id = 1;
        }
        s_learn_n = 0;
        s_model->setVerifyEnabled(true);
        s_model->setEnrollResultCallback(on_enroll);
        s_model->setVerifyResultCallback(nullptr);
        os_snprintf(s_status, sizeof(s_status), "learn id%04u 0/%u",
                    (unsigned)s_learn_id, (unsigned)FACE_SAMPLES);
    } else if (mode == XZH_FACE_MODE_RECOGNIZE) {
        s_model->setVerifyEnabled(false);
        s_model->setEnrollResultCallback(nullptr);
        s_model->setVerifyResultCallback(on_verify);
        set_status(s_book_n > 0 ? "recognize..." : "no enrolled faces");
    } else {
        s_model->setVerifyEnabled(false);
        s_model->setEnrollResultCallback(nullptr);
        s_model->setVerifyResultCallback(nullptr);
        set_status("idle");
    }
}

int xzh_face_feed_nv12(const uint8_t *nv12, uint16_t w, uint16_t h,
                       uint8_t *dst720, uint32_t dst_size)
{
    if (!s_inited || s_model == NULL || nv12 == NULL ||
        w != FACE_PANEL || h != FACE_PANEL) {
        return -1;
    }
    if (s_mode == XZH_FACE_MODE_LEARN) {
        s_pending = false;
    }
    nv12_720_to_bgra_320(nv12, s_bgra);
    s_box_n = 0;
    if (s_mode == XZH_FACE_MODE_RECOGNIZE) {
        s_matched = false;
    }
    (void)s_model->run(s_bgra, FACE_BGRA_BYTES, BK_PIXEL_FORMAT_BGRA8888);
    if (dst720 && dst_size >= FACE_NV12_PANEL) {
        if (dst720 != nv12) {
            os_memcpy(dst720, nv12, FACE_NV12_PANEL);
        }
        draw_boxes(dst720);
        draw_hud(dst720);
    }
    return 0;
}

int xzh_face_confirm_enroll(void)
{
    if (s_mode != XZH_FACE_MODE_LEARN || s_learn_done) {
        return -1;
    }
    if (!s_pending) {
        set_status("no face, hold still");
        return -1;
    }
    if (s_learn_id == 0) {
        s_learn_id = next_person_id();
        if (s_learn_id == 0) {
            s_learn_id = 1;
        }
    }
    int sample = s_learn_n + 1;
    if (save_sample(s_learn_id, sample, s_pending_feat) != 0) {
        set_status("save failed");
        return -1;
    }
    if (s_book_n < FACE_MAX_PERSONS) {
        face_person_t *p = NULL;
        for (int i = 0; i < s_book_n; i++) {
            if (s_book[i].id == s_learn_id) {
                p = &s_book[i];
                break;
            }
        }
        if (p == NULL) {
            p = &s_book[s_book_n++];
            os_memset(p, 0, sizeof(*p));
            p->id = s_learn_id;
        }
        if (p->n < FACE_SAMPLES) {
            os_memcpy(p->feat[p->n], s_pending_feat, sizeof(p->feat[0]));
            p->n++;
        }
    }
    s_learn_n = sample;
    s_pending = false;
    os_snprintf(s_status, sizeof(s_status), "learn %u/%u id%04u",
                (unsigned)s_learn_n, (unsigned)FACE_SAMPLES, (unsigned)s_learn_id);
    LOGI("%s\r\n", s_status);
    if (s_learn_n >= FACE_SAMPLES) {
        s_learn_done = true;
    }
    return 0;
}

bool xzh_face_pending(void) { return s_pending; }
bool xzh_face_learn_done(void) { return s_learn_done; }
uint32_t xzh_face_learn_id(void) { return s_learn_id; }
int xzh_face_learn_samples(void) { return s_learn_n; }
bool xzh_face_matched(void) { return s_matched; }
uint32_t xzh_face_match_id(void) { return s_match_id; }
float xzh_face_match_score(void) { return s_match_score; }
const char *xzh_face_status(void) { return s_status; }

int xzh_face_list(char *buf, size_t len)
{
    if (buf == NULL || len == 0) {
        return -1;
    }
    int n = os_snprintf(buf, len, "faces: %d\n", s_book_n);
    if (n < 0) {
        return -1;
    }
    size_t used = (size_t)n;
    for (int i = 0; i < s_book_n && used < len; i++) {
        n = os_snprintf(buf + used, len - used, "  id%04u samples=%u\n",
                        (unsigned)s_book[i].id, (unsigned)s_book[i].n);
        if (n < 0) {
            break;
        }
        used += (size_t)n;
    }
    return 0;
}
