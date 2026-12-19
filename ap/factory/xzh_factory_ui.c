/*
 * Factory bring-up UI: camera preview / rec 10s / play PCM tracks / face
 * learn+recognize, plus USB MSC auto-start at boot.
 * Rec/play/face borrow the SD card from MSC.
 */
#include <os/os.h>
#include <os/mem.h>
#include <os/str.h>
#include <common/bk_err.h>
#include <components/log.h>
#include "xzh_factory.h"
#if CONFIG_XZH_FACE_RECOG
#include "xzh_face.h"
#endif

#if CONFIG_LVGL
#include "lvgl.h"
#include "lv_vendor.h"
#endif
#if CONFIG_TP
#include "driver/drv_tp.h"
#endif

#define TAG "xzh_ui"
#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGW(...) BK_LOGW(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)

#define XZH_REC_NAME   "mic.wav"
#define XZH_REC_SEC    10u

enum {
    XZH_JOB_MSC_BOOT = 1,
    XZH_JOB_PREVIEW,
    XZH_JOB_REC,
    XZH_JOB_PLAY_OPEN,
    XZH_JOB_PLAY_CLOSE,
    XZH_JOB_PLAY,           /* index in bits 8..15 */
    XZH_JOB_FACE_OPEN,
    XZH_JOB_FACE_CLOSE,
    XZH_JOB_FACE_LEARN,
    XZH_JOB_FACE_RECOG,
};

typedef struct {
    const char *file;
    const char *label;
} xzh_track_t;

/* Raw s16le stereo 16 kHz files on the SD root (copy from host pcm/). */
static const xzh_track_t s_tracks[] = {
    { "400hz.pcm", "400 Hz" },
    { "1khz.pcm",  "1 kHz"  },
    { "2khz.pcm",  "2 kHz"  },
    { "left.pcm",  "Left"   },
    { "right.pcm", "Right"  },
    { "sweep.pcm", "Sweep"  },
};

#define XZH_NTRACK  ((int)(sizeof(s_tracks) / sizeof(s_tracks[0])))

#if CONFIG_LVGL
static lv_obj_t *s_status;
static lv_obj_t *s_home;
static lv_obj_t *s_play_page;
static lv_obj_t *s_btn_cam;
static lv_obj_t *s_btn_rec;
static lv_obj_t *s_btn_play;
static lv_obj_t *s_btn_face;
static lv_obj_t *s_face_page;
static lv_obj_t *s_btn_learn;
static lv_obj_t *s_btn_recog;
static lv_obj_t *s_btn_face_back;
static lv_obj_t *s_btn_track[XZH_NTRACK];
static lv_obj_t *s_btn_back;
static beken_queue_t s_job_q;
static beken_thread_t s_worker;
static bool s_sd_borrowed;
static bool s_msc_was_up;

static void ui_set_status(const char *text)
{
    if (s_status == NULL || text == NULL) {
        return;
    }
    if (cli_app_camera_preview_running()) {
        return;
    }
    lv_vendor_disp_lock();
    lv_label_set_text(s_status, text);
    lv_vendor_disp_unlock();
}

static void btn_set_busy(lv_obj_t *btn, bool busy)
{
    if (btn == NULL) {
        return;
    }
    if (busy) {
        lv_obj_add_state(btn, LV_STATE_DISABLED);
    } else {
        lv_obj_remove_state(btn, LV_STATE_DISABLED);
    }
}

static void ui_set_busy(bool busy)
{
    int i;

    if (s_btn_cam == NULL) {
        return;
    }
    if (cli_app_camera_preview_running()) {
        return;
    }
    lv_vendor_disp_lock();
    btn_set_busy(s_btn_cam, busy);
    btn_set_busy(s_btn_rec, busy);
    btn_set_busy(s_btn_play, busy);
    btn_set_busy(s_btn_face, busy);
    btn_set_busy(s_btn_learn, busy);
    btn_set_busy(s_btn_recog, busy);
    btn_set_busy(s_btn_face_back, busy);
    btn_set_busy(s_btn_back, busy);
    for (i = 0; i < XZH_NTRACK; i++) {
        btn_set_busy(s_btn_track[i], busy);
    }
    lv_vendor_disp_unlock();
}

static void ui_show_home(void)
{
    if (s_home == NULL) {
        return;
    }
    lv_vendor_disp_lock();
    lv_obj_remove_flag(s_home, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_play_page, LV_OBJ_FLAG_HIDDEN);
    if (s_face_page) {
        lv_obj_add_flag(s_face_page, LV_OBJ_FLAG_HIDDEN);
    }
    lv_vendor_disp_unlock();
}

static void ui_show_play(void)
{
    if (s_play_page == NULL) {
        return;
    }
    lv_vendor_disp_lock();
    lv_obj_add_flag(s_home, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(s_play_page, LV_OBJ_FLAG_HIDDEN);
    if (s_face_page) {
        lv_obj_add_flag(s_face_page, LV_OBJ_FLAG_HIDDEN);
    }
    lv_vendor_disp_unlock();
}

static void ui_show_face(void)
{
    if (s_face_page == NULL) {
        return;
    }
    lv_vendor_disp_lock();
    lv_obj_add_flag(s_home, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_play_page, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(s_face_page, LV_OBJ_FLAG_HIDDEN);
    lv_vendor_disp_unlock();
}

static void post_job(uint32_t job)
{
    if (s_job_q == NULL) {
        return;
    }
    if (rtos_push_to_queue(&s_job_q, &job, 0) != BK_OK) {
        LOGW("job queue full (%u)\r\n", (unsigned)job);
    }
}

static void on_cam(lv_event_t *e)
{
    LV_UNUSED(e);
    post_job(XZH_JOB_PREVIEW);
}

static void on_rec(lv_event_t *e)
{
    LV_UNUSED(e);
    post_job(XZH_JOB_REC);
}

static void on_play_open(lv_event_t *e)
{
    LV_UNUSED(e);
    post_job(XZH_JOB_PLAY_OPEN);
}

static void on_face_open(lv_event_t *e)
{
    LV_UNUSED(e);
    post_job(XZH_JOB_FACE_OPEN);
}

static void on_face_back(lv_event_t *e)
{
    LV_UNUSED(e);
    post_job(XZH_JOB_FACE_CLOSE);
}

static void on_face_learn(lv_event_t *e)
{
    LV_UNUSED(e);
    post_job(XZH_JOB_FACE_LEARN);
}

static void on_face_recog(lv_event_t *e)
{
    LV_UNUSED(e);
    post_job(XZH_JOB_FACE_RECOG);
}

static void on_play_back(lv_event_t *e)
{
    LV_UNUSED(e);
    post_job(XZH_JOB_PLAY_CLOSE);
}

static void on_track(lv_event_t *e)
{
    uint32_t idx = (uint32_t)(uintptr_t)lv_event_get_user_data(e);

    if (idx >= (uint32_t)XZH_NTRACK) {
        return;
    }
    post_job(XZH_JOB_PLAY | (idx << 8));
}

static lv_obj_t *make_page(lv_obj_t *parent)
{
    lv_obj_t *page = lv_obj_create(parent);

    lv_obj_remove_style_all(page);
    lv_obj_set_size(page, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_opa(page, LV_OPA_TRANSP, 0);
    lv_obj_remove_flag(page, LV_OBJ_FLAG_SCROLLABLE);
    return page;
}

static lv_obj_t *make_btn(lv_obj_t *parent, const char *title,
                          int w, int h, lv_event_cb_t cb, void *user)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_size(btn, w, h);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, user);

    lv_obj_t *lab = lv_label_create(btn);
    lv_label_set_text(lab, title);
    lv_obj_set_style_text_font(lab, &lv_font_montserrat_24, 0);
    lv_obj_center(lab);
    return btn;
}

static lv_obj_t *make_title(lv_obj_t *parent, const char *text)
{
    lv_obj_t *title = lv_label_create(parent);
    lv_label_set_text(title, text);
    lv_obj_set_style_text_color(title, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_24, 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 48);
    return title;
}

void xzh_factory_ui_init(void)
{
    int i;
    lv_obj_t *scr = lv_screen_active();

    lv_obj_set_style_bg_color(scr, lv_color_hex(0x10243E), 0);

    s_home = make_page(scr);
    make_title(s_home, "xingzhi-ai-395");
    s_btn_cam = make_btn(s_home, "Camera", 250, 110, on_cam, NULL);
    lv_obj_align(s_btn_cam, LV_ALIGN_CENTER, -138, -80);
    s_btn_face = make_btn(s_home, "Face", 250, 110, on_face_open, NULL);
    lv_obj_align(s_btn_face, LV_ALIGN_CENTER, 138, -80);
    s_btn_rec = make_btn(s_home, "Record 10s", 250, 110, on_rec, NULL);
    lv_obj_align(s_btn_rec, LV_ALIGN_CENTER, -138, 80);
    s_btn_play = make_btn(s_home, "Play", 250, 110, on_play_open, NULL);
    lv_obj_align(s_btn_play, LV_ALIGN_CENTER, 138, 80);

    s_play_page = make_page(scr);
    lv_obj_add_flag(s_play_page, LV_OBJ_FLAG_HIDDEN);
    make_title(s_play_page, "Play PCM");
    for (i = 0; i < XZH_NTRACK; i++) {
        int col = i % 2;
        int row = i / 2;
        int x = col ? 138 : -138;
        int y = -150 + row * 105;

        s_btn_track[i] = make_btn(s_play_page, s_tracks[i].label,
                                  250, 90, on_track, (void *)(uintptr_t)i);
        lv_obj_align(s_btn_track[i], LV_ALIGN_CENTER, x, y);
    }
    s_btn_back = make_btn(s_play_page, "Back", 520, 90, on_play_back, NULL);
    lv_obj_align(s_btn_back, LV_ALIGN_CENTER, 0, 180);

    s_face_page = make_page(scr);
    lv_obj_add_flag(s_face_page, LV_OBJ_FLAG_HIDDEN);
    make_title(s_face_page, "Face");
    s_btn_learn = make_btn(s_face_page, "Learn", 520, 110, on_face_learn, NULL);
    lv_obj_align(s_btn_learn, LV_ALIGN_CENTER, 0, -80);
    s_btn_recog = make_btn(s_face_page, "Recognize", 520, 110, on_face_recog, NULL);
    lv_obj_align(s_btn_recog, LV_ALIGN_CENTER, 0, 50);
    s_btn_face_back = make_btn(s_face_page, "Back", 520, 90, on_face_back, NULL);
    lv_obj_align(s_btn_face_back, LV_ALIGN_CENTER, 0, 180);

    s_status = lv_label_create(scr);
    lv_label_set_text(s_status, "starting...");
    lv_obj_set_style_text_color(s_status, lv_color_hex(0xA0C4FF), 0);
    lv_obj_set_style_text_font(s_status, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_align(s_status, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_status, LV_ALIGN_BOTTOM_MID, 0, -56);
}

static void wait_audio_idle(uint32_t timeout_ms)
{
    uint32_t waited = 0;
    while (cli_app_audio_bt_busy() && waited < timeout_ms) {
        rtos_delay_milliseconds(100);
        waited += 100;
    }
}

static int fatfs_borrow(void)
{
    if (cli_app_msc_is_up()) {
        ui_set_status("MSC off, mounting SD...");
        if (cli_app_msc_down() != 0) {
            return -1;
        }
    }
    s_sd_borrowed = true;
    return 0;
}

static void fatfs_restore_msc(bool was_up)
{
    s_sd_borrowed = false;
    if (!was_up) {
        return;
    }
    ui_set_status("MSC on...");
    if (cli_app_msc_up() != 0) {
        LOGW("restore MSC failed\r\n");
        ui_set_status("MSC restore failed");
    }
}

#if CONFIG_TP
static void preview_wait_tap_then_stop(void)
{
    tp_point_infor_t p;
    uint32_t n;

    /* Drop the click that started preview. */
    for (n = 0; n < 40; n++) {
        if (drv_tp_read(&p) == BK_OK && p.m_state == 0) {
            break;
        }
        rtos_delay_milliseconds(25);
    }
    ui_set_status("preview - tap to stop");
    LOGI("preview running, tap screen to stop\r\n");
    for (;;) {
        if (!cli_app_camera_preview_running()) {
            break;
        }
        if (drv_tp_read(&p) == BK_OK && p.m_state == 1) {
            LOGI("preview: tap, stopping\r\n");
            break;
        }
        rtos_delay_milliseconds(30);
    }
    (void)cli_app_camera_preview_off();
}
#else
static void preview_wait_tap_then_stop(void)
{
    /* No TP driver: 15s timeout. */
    for (int i = 0; i < 150 && cli_app_camera_preview_running(); i++) {
        rtos_delay_milliseconds(100);
    }
    (void)cli_app_camera_preview_off();
}
#endif

static void do_preview(void)
{
    ui_set_busy(true);
    ui_set_status("camera on...");
    if (cli_app_camera_preview_on() != 0) {
        ui_set_status("preview failed");
        ui_set_busy(false);
        return;
    }
    preview_wait_tap_then_stop();
    ui_set_status("ready");
    ui_set_busy(false);
}

static void do_rec(void)
{
    bool was_msc = cli_app_msc_is_up();

    ui_set_busy(true);
    if (fatfs_borrow() != 0) {
        ui_set_status("MSC off failed");
        ui_set_busy(false);
        return;
    }
    ui_set_status("recording 10s...");
    if (cli_app_audio_bt_rec(XZH_REC_NAME, XZH_REC_SEC) != 0) {
        ui_set_status("rec failed (SD?)");
        fatfs_restore_msc(was_msc);
        if (was_msc && cli_app_msc_is_up()) {
            ui_set_status("rec failed; MSC up");
        }
        ui_set_busy(false);
        return;
    }
    wait_audio_idle(20000);
    fatfs_restore_msc(was_msc);
    ui_set_status(cli_app_msc_is_up() ? "rec done; USB disk up" : "rec done");
    ui_set_busy(false);
}

static void do_play_open(void)
{
    ui_set_busy(true);
    s_msc_was_up = cli_app_msc_is_up();
    if (fatfs_borrow() != 0) {
        ui_set_status("MSC off failed");
        ui_set_busy(false);
        return;
    }
    if (cli_app_storage_ensure_mounted() != 0) {
        ui_set_status("SD mount failed");
        fatfs_restore_msc(s_msc_was_up);
        ui_set_busy(false);
        return;
    }
    ui_show_play();
    ui_set_status("tap a tone");
    ui_set_busy(false);
}

static void do_play_close(void)
{
    ui_set_busy(true);
    wait_audio_idle(2000);
    fatfs_restore_msc(s_msc_was_up);
    ui_show_home();
    ui_set_status(cli_app_msc_is_up() ? "USB disk ready" : "ready");
    ui_set_busy(false);
}

static void do_play(uint32_t idx)
{
    char msg[40];

    if (idx >= (uint32_t)XZH_NTRACK) {
        return;
    }
    ui_set_busy(true);
    if (!s_sd_borrowed) {
        s_msc_was_up = cli_app_msc_is_up();
        if (fatfs_borrow() != 0) {
            ui_set_status("MSC off failed");
            ui_set_busy(false);
            return;
        }
    }
    os_snprintf(msg, sizeof(msg), "playing %s...", s_tracks[idx].label);
    ui_set_status(msg);
    if (cli_app_audio_bt_play(s_tracks[idx].file) != 0) {
        os_snprintf(msg, sizeof(msg), "no %s ?", s_tracks[idx].file);
        ui_set_status(msg);
        ui_set_busy(false);
        return;
    }
    wait_audio_idle(15000);
    ui_set_status("tap a tone");
    ui_set_busy(false);
}

#if CONFIG_XZH_FACE_RECOG
static void do_face_open(void)
{
    ui_set_busy(true);
    s_msc_was_up = cli_app_msc_is_up();
    if (fatfs_borrow() != 0) {
        ui_set_status("MSC off failed");
        ui_set_busy(false);
        return;
    }
    if (cli_app_storage_ensure_mounted() != 0) {
        ui_set_status("SD mount failed");
        fatfs_restore_msc(s_msc_was_up);
        ui_set_busy(false);
        return;
    }
    ui_show_face();
    ui_set_status("loading models...");
    if (xzh_face_init() != 0) {
        ui_set_status(xzh_face_status()[0] ? xzh_face_status() : "model load failed");
        ui_set_busy(false);
        return;
    }
    ui_set_status("Learn or Recognize");
    ui_set_busy(false);
}

static void do_face_close(void)
{
    ui_set_busy(true);
    xzh_face_deinit();
    fatfs_restore_msc(s_msc_was_up);
    ui_show_home();
    ui_set_status(cli_app_msc_is_up() ? "USB disk ready" : "ready");
    ui_set_busy(false);
}

static void do_face_session(xzh_face_mode_t mode)
{
    ui_set_busy(true);
    if (!s_sd_borrowed) {
        s_msc_was_up = cli_app_msc_is_up();
        if (fatfs_borrow() != 0) {
            ui_set_status("MSC off failed");
            ui_set_busy(false);
            return;
        }
        if (cli_app_storage_ensure_mounted() != 0) {
            ui_set_status("SD mount failed");
            fatfs_restore_msc(s_msc_was_up);
            ui_set_busy(false);
            return;
        }
    }
    ui_set_status(mode == XZH_FACE_MODE_LEARN ? "learn: tap OK to save" :
                  "recognize...");
    if (xzh_face_run_session(mode) != 0) {
        ui_set_status(xzh_face_status()[0] ? xzh_face_status() : "face failed");
        ui_set_busy(false);
        return;
    }
    ui_set_status(xzh_face_status()[0] ? xzh_face_status() : "ready");
    ui_set_busy(false);
}
#endif

static void worker(void *arg)
{
    (void)arg;
    for (;;) {
        uint32_t job = 0;
        if (rtos_pop_from_queue(&s_job_q, &job, BEKEN_WAIT_FOREVER) != BK_OK) {
            continue;
        }
        switch (job & 0xFFu) {
        case XZH_JOB_MSC_BOOT:
            ui_set_status("USB disk...");
            if (cli_app_msc_up() == 0) {
                ui_set_status("USB disk ready");
                LOGI("boot MSC up\r\n");
            } else {
                ui_set_status("USB disk failed");
                LOGE("boot MSC failed\r\n");
            }
            break;
        case XZH_JOB_PREVIEW:
            do_preview();
            break;
        case XZH_JOB_REC:
            do_rec();
            break;
        case XZH_JOB_PLAY_OPEN:
            do_play_open();
            break;
        case XZH_JOB_PLAY_CLOSE:
            do_play_close();
            break;
        case XZH_JOB_PLAY:
            do_play(job >> 8);
            break;
#if CONFIG_XZH_FACE_RECOG
        case XZH_JOB_FACE_OPEN:
            do_face_open();
            break;
        case XZH_JOB_FACE_CLOSE:
            do_face_close();
            break;
        case XZH_JOB_FACE_LEARN:
            do_face_session(XZH_FACE_MODE_LEARN);
            break;
        case XZH_JOB_FACE_RECOG:
            do_face_session(XZH_FACE_MODE_RECOGNIZE);
            break;
#endif
        default:
            break;
        }
    }
}

void xzh_factory_start(void)
{
    if (s_job_q) {
        return;
    }
    if (rtos_init_queue(&s_job_q, "xzh_job", sizeof(uint32_t), 8) != BK_OK) {
        LOGE("job queue failed\r\n");
        return;
    }
    if (rtos_create_thread(&s_worker, 5, "xzh_ui", worker, 24576, NULL) != BK_OK) {
        LOGE("worker thread failed\r\n");
        return;
    }
    post_job(XZH_JOB_MSC_BOOT);
}

#else /* !CONFIG_LVGL */

void xzh_factory_ui_init(void)
{
}

void xzh_factory_start(void)
{
    (void)cli_app_msc_up();
}

#endif
