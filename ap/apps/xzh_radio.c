/*
 * Page-3 电台. Same station list and HLS (m3u8) playback as the ESP32
 * radio screen. Audio is decoded by bk_audio_player and sent to the
 * BH1098 speaker path at 16 kHz. The onboard DAC and its PA GPIO are
 * not used. GPIO47 is never driven.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "lvgl.h"
#include "xzh_radio.h"
#include "xzh_home.h"
#include "xzh_font.h"
#include "xzh_audio.h"
#include "xzh_kws.h"

#include "os/os.h"
#include <components/log.h>
#include <components/bk_audio_player/bk_audio_player.h>
#include <components/bk_audio_player/plugins/decoders/bk_audio_player_aac_decoder.h>
#include <components/bk_audio_player/plugins/decoders/bk_audio_player_ts_decoder.h>
#include <components/bk_audio_player/plugins/decoders/bk_audio_player_mp3_decoder.h>
#include <components/bk_audio_player/plugins/sources/bk_audio_player_hls_source.h>

#define TAG "xzh_radio"
#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)

#define RADIO_OUT_HZ 16000
#define RADIO_BARS   12
#define RADIO_FFT_N  256
#define RADIO_DEF    14

enum {
    ST_CONN = 0,
    ST_PLAY,
    ST_PAUSE,
    ST_FAIL,
};

enum {
    CMD_NONE = 0,
    CMD_PAUSE,
    CMD_RESUME,
    CMD_JUMP,
};

typedef struct {
    const char *name;
    const char *url;
} radio_station_t;

/* Same table as the ESP32 prototype, including the default station. */
static const radio_station_t s_stations[] = {
    {"中国之声", "http://ngcdn001.cnr.cn/live/zgzs/index.m3u8"},
    {"经济之声", "http://ngcdn002.cnr.cn/live/jjzs/index.m3u8"},
    {"CRI 环球资讯广播 FM90.5", "http://sk.cri.cn/905.m3u8"},
    {"CRI 南海之声", "http://sk.cri.cn/nhzs.m3u8"},
    {"CRI 中文环球(华语环球)", "http://sk.cri.cn/hyhq.m3u8"},
    {"北京新闻广播", "http://satellitepull.cnr.cn/live/wxbjxwgb/playlist.m3u8"},
    {"北京文艺广播 FM87.6", "http://live.xmcdn.com/live/94/64.m3u8"},
    {"上海新闻广播", "http://satellitepull.cnr.cn/live/wx32shrmgb/playlist.m3u8"},
    {"上海东方广播", "http://satellitepull.cnr.cn/live/wx32dfgbdt/playlist.m3u8"},
    {"广东新闻广播", "http://satellitepull.cnr.cn/live/wxgdxwgb/playlist.m3u8"},
    {"广东珠江经济台 FM97.4", "http://live.xmcdn.com/live/252/64.m3u8"},
    {"广东音乐之声 FM99.3", "http://live.xmcdn.com/live/74/64.m3u8"},
    {"广州新闻电台 FM96.2", "http://live.xmcdn.com/live/256/64.m3u8"},
    {"广州交通电台 FM106.1", "http://ls.qingting.fm/live/4955.m3u8"},
    {"深圳飞扬971", "http://satellitepull.cnr.cn/live/wxszfy971/playlist.m3u8"},
    {"深圳交通频率 快乐1062", "http://ls.qingting.fm/live/1272.m3u8"},
    {"浙江之声", "http://satellitepull.cnr.cn/live/wxzjzs/playlist.m3u8"},
    {"浙江交通之声", "http://satellitepull.cnr.cn/live/wxzjjtgb/playlist.m3u8"},
    {"江苏新闻广播", "http://satellitepull.cnr.cn/live/wx32jsxwgb/playlist.m3u8"},
    {"江苏交通广播", "http://satellitepull.cnr.cn/live/wx32jsjtgb/playlist.m3u8"},
    {"楚天交通广播", "http://satellitepull.cnr.cn/live/wx32hubctjtgb/playlist.m3u8"},
    {"湖北之声", "http://satellitepull.cnr.cn/live/wx32hubzsgb/playlist.m3u8"},
    {"湖南交通广播", "http://satellitepull.cnr.cn/live/wx32hunjtgb/playlist.m3u8"},
    {"湖南新闻广播", "http://satellitepull.cnr.cn/live/wx32hunxwgb/playlist.m3u8"},
    {"四川交通广播", "http://satellitepull.cnr.cn/live/wxscjtgb/playlist.m3u8"},
    {"重庆音乐广播", "http://satellitepull.cnr.cn/live/wxcqyygb/playlist.m3u8"},
    {"山东交通广播", "http://satellitepull.cnr.cn/live/wxsdjtgb/playlist.m3u8"},
    {"河北交通广播", "http://satellitepull.cnr.cn/live/wxhebjtgb/playlist.m3u8"},
    {"河南交通广播", "http://stream.hndt.com/live/jiaotong/playlist.m3u8"},
    {"陕西交通广播", "http://satellitepull.cnr.cn/live/wxsxxjtgb/playlist.m3u8"},
    {"福建交通广播", "http://satellitepull.cnr.cn/live/wx32fjdnjtgb/playlist.m3u8"},
    {"辽宁交通广播", "http://satellitepull.cnr.cn/live/wxlnjtgb/playlist.m3u8"},
    {"黑龙江交通广播", "http://satellitepull.cnr.cn/live/wx32hljjtgb/playlist.m3u8"},
    {"第一财经广播", "http://satellitepull.cnr.cn/live/wx32dycjgb/playlist.m3u8"},
    {"东广新闻台 FM90.9", "http://ls.qingting.fm/live/275.m3u8"},
};

#define RADIO_N ((int)(sizeof(s_stations) / sizeof(s_stations[0])))

static const uint32_t s_bar_color[RADIO_BARS] = {
    0xFF3B5C, 0xFF6B2D, 0xFFB020, 0xFFE84A, 0x7CFF4A, 0x2DFFB0,
    0x2DE8FF, 0x3D8BFF, 0x6B5CFF, 0xB24DFF, 0xFF4DC8, 0xFF4D7A,
};

static const char *const s_status_text[] = {
    "连接中", "正在播放", "已暂停", "播放失败",
};

/*
 * Matches the player's private sink object. audio_sink_close() frees it
 * with player_free(), so it must be allocated with player_malloc().
 */
struct bk_audio_player_sink {
    bk_audio_player_sink_ops_t *ops;
    struct {
        int nChans;
        int sampRate;
        int bitsPerSample;
        int volume;
    } info;
    void *sink_priv;
};

typedef struct {
    audio_info_t *info;
    bk_audio_player_handle_t player;
} radio_sink_param_t;

typedef struct {
    int rate;
    int ch;
    int bits;
    int acc;
    int fft_n;
    int out_n;
    int16_t fft[RADIO_FFT_N];
    int16_t out[160];
} radio_pcm_t;

extern void *player_malloc(uint32_t size);
extern void player_free(void *ptr);

static lv_obj_t *s_scr;
static lv_obj_t *s_title;
static lv_obj_t *s_st_lbl;
static lv_obj_t *s_play;
static lv_obj_t *s_vol;
static lv_obj_t *s_bar[RADIO_BARS];
static lv_obj_t *s_list;
static lv_timer_t *s_ui_timer;

static bk_audio_player_handle_t s_player;
static beken_mutex_t s_lock;
static int s_page;
static int s_th_alive;
static int s_idx = RADIO_DEF;
static int s_cmd;
static int s_cmd_idx;
static volatile int s_status = ST_CONN;
static volatile int s_want = 1;
static volatile int s_restart;
static volatile int s_bar_lv[RADIO_BARS];
static volatile uint32_t s_retry_tick;
static float s_coeff[RADIO_BARS];
static int s_coeff_ready;

static void style_zh(lv_obj_t *obj, uint32_t color)
{
    lv_obj_set_style_text_font(obj, xzh_font_zh(), 0);
    lv_obj_set_style_text_color(obj, lv_color_hex(color), 0);
}

static void lock_init(void)
{
    if (s_lock == NULL) {
        if (rtos_init_mutex(&s_lock) != kNoErr) {
            s_lock = NULL;
        }
    }
}

static void lock(void)
{
    if (s_lock != NULL) {
        rtos_lock_mutex(&s_lock);
    }
}

static void unlock(void)
{
    if (s_lock != NULL) {
        rtos_unlock_mutex(&s_lock);
    }
}

static void spec_ready(void)
{
    static const int ks[RADIO_BARS] = {2, 3, 5, 7, 10, 14, 18, 24, 32, 42, 54, 68};
    int i;

    if (s_coeff_ready) {
        return;
    }
    for (i = 0; i < RADIO_BARS; i++) {
        s_coeff[i] = 2.0f * cosf((2.0f * 3.14159265f * (float)ks[i]) / (float)RADIO_FFT_N);
    }
    s_coeff_ready = 1;
}

static void spec_commit(radio_pcm_t *pcm)
{
    int b;
    int n;

    for (b = 0; b < RADIO_BARS; b++) {
        float q0 = 0.0f;
        float q1 = 0.0f;
        float q2 = 0.0f;
        float coeff = s_coeff[b];
        float mag;
        int level;
        int prev;

        for (n = 0; n < RADIO_FFT_N; n++) {
            q0 = coeff * q1 - q2 + (float)pcm->fft[n];
            q2 = q1;
            q1 = q0;
        }
        mag = q1 * q1 + q2 * q2 - q1 * q2 * coeff;
        if (mag < 1.0f) {
            mag = 1.0f;
        }
        mag = sqrtf(mag) / (float)(RADIO_FFT_N / 2);
        /* Map -60 dBFS..0 dBFS onto 0..100. */
        level = (int)((20.0f * log10f(mag / 32768.0f + 1e-8f) + 60.0f) *
                      (100.0f / 60.0f));
        if (level < 0) {
            level = 0;
        }
        if (level > 100) {
            level = 100;
        }
        prev = s_bar_lv[b];
        if (level > prev) {
            s_bar_lv[b] = prev + ((level - prev) * 55) / 100;
        } else {
            s_bar_lv[b] = prev + ((level - prev) * 18) / 100;
        }
    }
    pcm->fft_n = 0;
}

static void push_out(radio_pcm_t *pcm, int16_t sample)
{
    pcm->out[pcm->out_n++] = sample;
    if (pcm->out_n >= (int)(sizeof(pcm->out) / sizeof(pcm->out[0]))) {
        xzh_audio_write_pcm(pcm->out, pcm->out_n);
        pcm->out_n = 0;
    }
    pcm->fft[pcm->fft_n++] = sample;
    if (pcm->fft_n >= RADIO_FFT_N) {
        spec_commit(pcm);
    }
}

static void flush_out(radio_pcm_t *pcm)
{
    if (pcm->out_n > 0) {
        xzh_audio_write_pcm(pcm->out, pcm->out_n);
        pcm->out_n = 0;
    }
}

/* Drop or repeat samples so the BH1098 path always runs at 16 kHz. */
static void resample(radio_pcm_t *pcm, int16_t sample)
{
    int rate = pcm->rate;
    int guard = 0;

    if (rate < 8000) {
        rate = RADIO_OUT_HZ;
    }
    pcm->acc += RADIO_OUT_HZ;
    while (pcm->acc >= rate && guard < 8) {
        pcm->acc -= rate;
        push_out(pcm, sample);
        guard++;
    }
}

static int i2s_sink_open(audio_sink_type_t sink_type, void *param, bk_audio_player_sink_t **sink_pp)
{
    radio_sink_param_t *in;
    bk_audio_player_sink_t *sink;
    radio_pcm_t *pcm;
    audio_info_t *info;

    if (sink_type != AUDIO_SINK_DEVICE || param == NULL) {
        return AUDIO_PLAYER_INVALID;
    }
    in = (radio_sink_param_t *)param;
    if (in->info == NULL) {
        return AUDIO_PLAYER_ERR;
    }
    info = in->info;
    sink = player_malloc(sizeof(*sink) + sizeof(*pcm));
    if (sink == NULL) {
        return AUDIO_PLAYER_NO_MEM;
    }
    sink->sink_priv = sink + 1;
    pcm = (radio_pcm_t *)sink->sink_priv;
    memset(pcm, 0, sizeof(*pcm));
    pcm->rate = info->sample_rate > 0 ? info->sample_rate : RADIO_OUT_HZ;
    pcm->ch = info->channel_number > 0 ? info->channel_number : 1;
    pcm->bits = info->sample_bits > 0 ? info->sample_bits : 16;
    sink->info.sampRate = pcm->rate;
    sink->info.nChans = pcm->ch;
    sink->info.bitsPerSample = pcm->bits;
    spec_ready();
    if (xzh_audio_open_play() != 0) {
        LOGE("speaker open failed\r\n");
        player_free(sink);
        return AUDIO_PLAYER_ERR;
    }
    xzh_audio_allow_tx(1);
    *sink_pp = sink;
    LOGI("sink %d Hz %d ch\r\n", pcm->rate, pcm->ch);
    return AUDIO_PLAYER_OK;
}

static int i2s_sink_write(bk_audio_player_sink_t *sink, char *buffer, int len)
{
    radio_pcm_t *pcm;
    int frames;
    int i;
    int ch;
    int bits;

    if (sink == NULL || sink->sink_priv == NULL || buffer == NULL || len <= 0) {
        return len;
    }
    pcm = (radio_pcm_t *)sink->sink_priv;
    ch = pcm->ch > 0 ? pcm->ch : 1;
    bits = pcm->bits > 0 ? pcm->bits : 16;
    if (bits == 16) {
        const int16_t *in = (const int16_t *)buffer;

        frames = len / (2 * ch);
        for (i = 0; i < frames; i++) {
            int32_t mono = in[0];

            if (ch > 1) {
                mono = (in[0] + in[1]) / 2;
            }
            resample(pcm, (int16_t)mono);
            in += ch;
        }
    } else if (bits == 32) {
        const int32_t *in = (const int32_t *)buffer;

        frames = len / (4 * ch);
        for (i = 0; i < frames; i++) {
            int32_t mono = in[0] >> 16;

            if (ch > 1) {
                mono = ((in[0] >> 16) + (in[1] >> 16)) / 2;
            }
            resample(pcm, (int16_t)mono);
            in += ch;
        }
    }
    flush_out(pcm);
    return len;
}

static int i2s_sink_control(bk_audio_player_sink_t *sink, audio_sink_control_t control)
{
    radio_pcm_t *pcm;

    if (sink == NULL || sink->sink_priv == NULL) {
        return AUDIO_PLAYER_OK;
    }
    pcm = (radio_pcm_t *)sink->sink_priv;
    if (control == AUDIO_SINK_PAUSE || control == AUDIO_SINK_MUTE) {
        xzh_audio_allow_tx(0);
    } else if (control == AUDIO_SINK_RESUME || control == AUDIO_SINK_UNMUTE) {
        xzh_audio_allow_tx(1);
    } else if (control == AUDIO_SINK_FRAME_INFO_CHANGE) {
        pcm->rate = sink->info.sampRate > 0 ? sink->info.sampRate : RADIO_OUT_HZ;
        pcm->ch = sink->info.nChans > 0 ? sink->info.nChans : 1;
        pcm->bits = sink->info.bitsPerSample > 0 ? sink->info.bitsPerSample : 16;
        pcm->acc = 0;
        LOGI("sink now %d Hz %d ch\r\n", pcm->rate, pcm->ch);
    }
    return AUDIO_PLAYER_OK;
}

static int i2s_sink_close(bk_audio_player_sink_t *sink)
{
    (void)sink;
    xzh_audio_allow_tx(0);
    return AUDIO_PLAYER_OK;
}

static const bk_audio_player_sink_ops_t s_i2s_sink = {
    .open = i2s_sink_open,
    .write = i2s_sink_write,
    .control = i2s_sink_control,
    .close = i2s_sink_close,
};

static void on_player_event(audio_player_event_type_t event, void *extra, void *args)
{
    (void)extra;
    (void)args;
    if (event == AUDIO_PLAYER_EVENT_SONG_START ||
        event == AUDIO_PLAYER_EVENT_SONG_RESUME) {
        s_status = ST_PLAY;
        s_restart = 0;
    } else if (event == AUDIO_PLAYER_EVENT_SONG_PAUSE) {
        s_status = ST_PAUSE;
    } else if (event == AUDIO_PLAYER_EVENT_SONG_FAILURE) {
        s_status = ST_FAIL;
        s_restart = 1;
        s_retry_tick = rtos_get_time();
    } else if (event == AUDIO_PLAYER_EVENT_SONG_FINISH) {
        if (s_want) {
            s_status = ST_CONN;
            s_restart = 1;
            s_retry_tick = rtos_get_time();
        }
    }
}

static int player_up(void)
{
    bk_audio_player_cfg_t cfg = DEFAULT_AUDIO_PLAYER_CONFIG();
    int i;
    int ret;

    cfg.event_handler = on_player_event;
    ret = bk_audio_player_new(&s_player, &cfg);
    if (ret != AUDIO_PLAYER_OK || s_player == NULL) {
        LOGE("player new %d\r\n", ret);
        s_player = NULL;
        return -1;
    }
    bk_audio_player_register_source(s_player, bk_audio_player_get_hls_source_ops());
    bk_audio_player_register_decoder(s_player, bk_audio_player_get_aac_decoder_ops());
    bk_audio_player_register_decoder(s_player, bk_audio_player_get_ts_decoder_ops());
    bk_audio_player_register_decoder(s_player, bk_audio_player_get_mp3_decoder_ops());
    bk_audio_player_register_sink(s_player, &s_i2s_sink);
    bk_audio_player_set_play_mode(s_player, AUDIO_PLAYER_MODE_ONE_SONG);
    for (i = 0; i < RADIO_N; i++) {
        bk_audio_player_add_music(s_player, (char *)s_stations[i].name,
                                  (char *)s_stations[i].url);
    }
    if (!s_page) {
        return -1;
    }
    s_status = ST_CONN;
    s_want = 1;
    if (s_idx < 0 || s_idx >= RADIO_N) {
        s_idx = RADIO_DEF;
    }
    LOGI("play %s\r\n", s_stations[s_idx].name);
    bk_audio_player_jumpto(s_player, s_idx);
    return 0;
}

static void player_down(void)
{
    bk_audio_player_handle_t player = s_player;

    s_player = NULL;
    s_want = 0;
    if (player != NULL) {
        bk_audio_player_stop(player);
        bk_audio_player_delete(player);
    }
    xzh_audio_allow_tx(0);
}

static void radio_thread(void *arg)
{
    int cmd;
    int idx;

    (void)arg;
    if (player_up() != 0) {
        s_status = ST_FAIL;
        s_retry_tick = rtos_get_time();
    }
    while (s_page) {
        if (s_player == NULL) {
            if ((rtos_get_time() - s_retry_tick) > 1200 && player_up() != 0) {
                s_status = ST_FAIL;
                s_retry_tick = rtos_get_time();
            }
            rtos_delay_milliseconds(100);
            continue;
        }
        lock();
        cmd = s_cmd;
        idx = s_cmd_idx;
        s_cmd = CMD_NONE;
        unlock();
        if (cmd == CMD_PAUSE) {
            s_want = 0;
            s_restart = 0;
            s_status = ST_PAUSE;
            bk_audio_player_pause(s_player);
        } else if (cmd == CMD_RESUME) {
            s_want = 1;
            s_restart = 0;
            s_status = ST_CONN;
            bk_audio_player_resume(s_player);
        } else if (cmd == CMD_JUMP) {
            if (idx >= 0 && idx < RADIO_N) {
                s_idx = idx;
                s_want = 1;
                s_restart = 0;
                s_status = ST_CONN;
                LOGI("jump %s\r\n", s_stations[idx].name);
                bk_audio_player_jumpto(s_player, idx);
            }
        } else if (s_restart && s_want &&
                   (rtos_get_time() - s_retry_tick) > 1200) {
            s_restart = 0;
            s_retry_tick = rtos_get_time();
            s_status = ST_CONN;
            bk_audio_player_jumpto(s_player, s_idx);
        }
        rtos_delay_milliseconds(40);
    }
    player_down();
    lock();
    s_th_alive = 0;
    unlock();
    rtos_delete_thread(NULL);
}

static void start_worker(void)
{
    beken_thread_t th = NULL;

    lock();
    if (!s_page || s_th_alive) {
        unlock();
        return;
    }
    s_th_alive = 1;
    unlock();
    if (rtos_create_psram_thread(&th, 5, "xzh_radio", radio_thread,
                                 16 * 1024, NULL) != BK_OK) {
        lock();
        s_th_alive = 0;
        unlock();
        s_status = ST_FAIL;
        LOGE("thread failed\r\n");
    }
}

static void post_cmd(int cmd, int idx)
{
    lock();
    s_cmd_idx = idx;
    s_cmd = cmd;
    unlock();
}

static void refresh_play_icon(void)
{
    if (s_play == NULL) {
        return;
    }
    lv_label_set_text(s_play, s_status == ST_PLAY ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);
}

static void ui_timer(lv_timer_t *t)
{
    int i;
    int st;

    (void)t;
    if (!s_page) {
        return;
    }
    start_worker();
    st = s_status;
    if (st < ST_CONN || st > ST_FAIL) {
        st = ST_CONN;
    }
    if (s_st_lbl != NULL) {
        if (strcmp(lv_label_get_text(s_st_lbl), s_status_text[st]) != 0) {
            lv_label_set_text(s_st_lbl, s_status_text[st]);
        }
    }
    refresh_play_icon();
    for (i = 0; i < RADIO_BARS; i++) {
        int h;

        if (s_bar[i] == NULL) {
            continue;
        }
        h = 12 + (s_bar_lv[i] * (252 - 12)) / 100;
        lv_obj_set_height(s_bar[i], h);
        lv_obj_align(s_bar[i], LV_ALIGN_BOTTOM_LEFT, 29 + i * (22 + 18), -10);
    }
}

static void close_list(void)
{
    if (s_list != NULL) {
        lv_obj_t *list = s_list;

        s_list = NULL;
        lv_obj_delete(list);
    }
}

static void on_back(lv_event_t *e)
{
    (void)e;
    xzh_radio_close();
    xzh_home_show();
}

static void on_station(lv_event_t *e);
static void on_list_back(lv_event_t *e);

static void open_list(void)
{
    lv_obj_t *back;
    lv_obj_t *head;
    lv_obj_t *scroll;
    int i;

    if (s_scr == NULL || s_list != NULL) {
        return;
    }
    s_list = lv_obj_create(s_scr);
    lv_obj_set_size(s_list, 720, 720);
    lv_obj_set_style_bg_color(s_list, lv_color_hex(0x0E1116), 0);
    lv_obj_set_style_bg_opa(s_list, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_list, 0, 0);
    lv_obj_set_style_pad_all(s_list, 0, 0);
    lv_obj_remove_flag(s_list, LV_OBJ_FLAG_SCROLLABLE);

    back = lv_obj_create(s_list);
    lv_obj_set_size(back, 72, 72);
    lv_obj_align(back, LV_ALIGN_TOP_LEFT, 32, 36);
    lv_obj_set_style_bg_opa(back, LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_color(back, lv_color_hex(0xFFFFFF), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(back, LV_OPA_20, LV_STATE_PRESSED);
    lv_obj_set_style_radius(back, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(back, 0, 0);
    lv_obj_remove_flag(back, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(back, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(back, on_list_back, LV_EVENT_CLICKED, NULL);
    {
        lv_obj_t *sym = lv_label_create(back);

        lv_label_set_text(sym, LV_SYMBOL_LEFT);
        lv_obj_set_style_text_font(sym, &lv_font_montserrat_24, 0);
        lv_obj_set_style_text_color(sym, lv_color_hex(0xFFFFFF), 0);
        lv_obj_center(sym);
    }

    head = lv_label_create(s_list);
    lv_label_set_text(head, "选择电台");
    style_zh(head, 0xFFFFFF);
    lv_obj_align(head, LV_ALIGN_TOP_MID, 0, 52);

    scroll = lv_obj_create(s_list);
    lv_obj_set_size(scroll, 672, 600);
    lv_obj_align(scroll, LV_ALIGN_TOP_MID, 0, 96);
    lv_obj_set_style_bg_opa(scroll, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(scroll, 0, 0);
    lv_obj_set_style_pad_all(scroll, 0, 0);
    lv_obj_set_flex_flow(scroll, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(scroll, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(scroll, 10, 0);

    for (i = 0; i < RADIO_N; i++) {
        lv_obj_t *row = lv_obj_create(scroll);
        lv_obj_t *name;
        int on = (i == s_idx);

        lv_obj_set_size(row, 656, 64);
        lv_obj_set_style_bg_color(row, lv_color_hex(on ? 0x2A3320 : 0x1A1F28), 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(row, 16, 0);
        lv_obj_set_style_border_width(row, 2, 0);
        lv_obj_set_style_border_color(row, lv_color_hex(on ? 0xE0FB3C : 0x2E3542), 0);
        lv_obj_set_style_border_opa(row, on ? LV_OPA_COVER : LV_OPA_40, 0);
        lv_obj_set_style_pad_hor(row, 20, 0);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(row, on_station, LV_EVENT_CLICKED, (void *)(uintptr_t)i);
        name = lv_label_create(row);
        lv_label_set_text(name, s_stations[i].name);
        lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
        lv_obj_set_width(name, 600);
        style_zh(name, on ? 0xE0FB3C : 0xFFFFFF);
        lv_obj_align(name, LV_ALIGN_LEFT_MID, 0, 0);
    }
}

static void on_list_back(lv_event_t *e)
{
    (void)e;
    close_list();
}

static void on_title(lv_event_t *e)
{
    (void)e;
    open_list();
}

static void on_station(lv_event_t *e)
{
    int idx = (int)(uintptr_t)lv_event_get_user_data(e);

    if (idx < 0 || idx >= RADIO_N) {
        return;
    }
    s_idx = idx;
    if (s_title != NULL) {
        lv_label_set_text(s_title, s_stations[idx].name);
    }
    post_cmd(CMD_JUMP, idx);
    close_list();
}

static void on_play(lv_event_t *e)
{
    (void)e;
    if (s_status == ST_PLAY) {
        post_cmd(CMD_PAUSE, s_idx);
    } else if (s_status == ST_PAUSE) {
        post_cmd(CMD_RESUME, s_idx);
    } else {
        post_cmd(CMD_JUMP, s_idx);
    }
}

static void set_vol(int delta)
{
    int vol = xzh_audio_get_volume() + delta;
    char buf[24];

    if (vol < 0) {
        vol = 0;
    }
    if (vol > 100) {
        vol = 100;
    }
    xzh_audio_set_volume(vol);
    if (s_vol != NULL) {
        snprintf(buf, sizeof(buf), "音量 %d%%", vol);
        lv_label_set_text(s_vol, buf);
    }
}

static void on_vol_down(lv_event_t *e)
{
    (void)e;
    set_vol(-5);
}

static void on_vol_up(lv_event_t *e)
{
    (void)e;
    set_vol(5);
}

static lv_obj_t *round_btn(lv_obj_t *parent, int size, const char *sym, lv_event_cb_t cb)
{
    lv_obj_t *btn = lv_obj_create(parent);
    lv_obj_t *lbl;

    lv_obj_set_size(btn, size, size);
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(size > 90 ? 0x3A4150 : 0x232732), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_remove_flag(btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    lbl = lv_label_create(btn);
    lv_label_set_text(lbl, sym);
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_center(lbl);
    return lbl;
}

void xzh_radio_close(void)
{
    int opened = s_page || s_scr != NULL;

    s_page = 0;
    s_want = 0;
    s_restart = 0;
    if (s_ui_timer != NULL) {
        lv_timer_delete(s_ui_timer);
        s_ui_timer = NULL;
    }
    s_title = NULL;
    s_st_lbl = NULL;
    s_play = NULL;
    s_vol = NULL;
    s_list = NULL;
    memset(s_bar, 0, sizeof(s_bar));
    if (s_scr != NULL) {
        lv_obj_t *scr = s_scr;

        s_scr = NULL;
        lv_obj_delete(scr);
    }
    if (opened) {
        xzh_kws_pause(0);
    }
}

void xzh_radio_open(void)
{
    lv_obj_t *back;
    lv_obj_t *viz;
    lv_obj_t *row;
    lv_obj_t *hint;
    char buf[24];
    int i;

    lock_init();
    if (s_scr != NULL) {
        s_page = 1;
        s_want = 1;
        xzh_kws_pause(1);
        lv_screen_load(s_scr);
        return;
    }
    xzh_kws_pause(1);
    if (s_idx < 0 || s_idx >= RADIO_N) {
        s_idx = RADIO_DEF;
    }
    s_page = 1;
    s_want = 1;
    s_status = ST_CONN;
    s_scr = lv_obj_create(NULL);
    lv_obj_remove_flag(s_scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_scr, lv_color_hex(0x0E1116), 0);
    lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_scr, 0, 0);
    lv_obj_set_style_pad_all(s_scr, 0, 0);

    back = lv_obj_create(s_scr);
    lv_obj_set_size(back, 72, 72);
    lv_obj_align(back, LV_ALIGN_TOP_LEFT, 32, 36);
    lv_obj_set_style_bg_opa(back, LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_color(back, lv_color_hex(0xFFFFFF), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(back, LV_OPA_20, LV_STATE_PRESSED);
    lv_obj_set_style_radius(back, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(back, 0, 0);
    lv_obj_remove_flag(back, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(back, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(back, on_back, LV_EVENT_CLICKED, NULL);
    {
        lv_obj_t *sym = lv_label_create(back);

        lv_label_set_text(sym, LV_SYMBOL_LEFT);
        lv_obj_set_style_text_font(sym, &lv_font_montserrat_24, 0);
        lv_obj_set_style_text_color(sym, lv_color_hex(0xFFFFFF), 0);
        lv_obj_center(sym);
    }

    {
        lv_obj_t *list_btn = lv_obj_create(s_scr);
        lv_obj_t *list_lbl;

        lv_obj_set_size(list_btn, 96, 72);
        lv_obj_align(list_btn, LV_ALIGN_TOP_RIGHT, -24, 36);
        lv_obj_set_style_bg_opa(list_btn, LV_OPA_TRANSP, 0);
        lv_obj_set_style_bg_color(list_btn, lv_color_hex(0xFFFFFF), LV_STATE_PRESSED);
        lv_obj_set_style_bg_opa(list_btn, LV_OPA_20, LV_STATE_PRESSED);
        lv_obj_set_style_radius(list_btn, 20, 0);
        lv_obj_set_style_border_width(list_btn, 0, 0);
        lv_obj_remove_flag(list_btn, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(list_btn, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(list_btn, on_title, LV_EVENT_CLICKED, NULL);
        list_lbl = lv_label_create(list_btn);
        lv_label_set_text(list_lbl, "列表");
        style_zh(list_lbl, 0xE0FB3C);
        lv_obj_center(list_lbl);
    }

    s_title = lv_label_create(s_scr);
    lv_label_set_text(s_title, s_stations[s_idx].name);
    style_zh(s_title, 0xFFFFFF);
    lv_obj_set_width(s_title, 500);
    lv_obj_set_style_text_align(s_title, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(s_title, LV_LABEL_LONG_DOT);
    lv_obj_align(s_title, LV_ALIGN_TOP_MID, 0, 48);
    lv_obj_add_flag(s_title, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_title, on_title, LV_EVENT_CLICKED, NULL);

    s_st_lbl = lv_label_create(s_scr);
    lv_label_set_text(s_st_lbl, s_status_text[ST_CONN]);
    style_zh(s_st_lbl, 0xE0FB3C);
    lv_obj_set_width(s_st_lbl, 640);
    lv_obj_set_style_text_align(s_st_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_st_lbl, LV_ALIGN_TOP_MID, 0, 100);

    viz = lv_obj_create(s_scr);
    lv_obj_set_size(viz, 520, 280);
    lv_obj_align(viz, LV_ALIGN_TOP_MID, 0, 150);
    lv_obj_set_style_bg_color(viz, lv_color_hex(0x1C2230), 0);
    lv_obj_set_style_bg_opa(viz, LV_OPA_40, 0);
    lv_obj_set_style_radius(viz, 28, 0);
    lv_obj_set_style_border_width(viz, 0, 0);
    lv_obj_set_style_pad_all(viz, 0, 0);
    lv_obj_set_style_clip_corner(viz, true, 0);
    lv_obj_remove_flag(viz, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(viz, LV_OBJ_FLAG_CLICKABLE);
    for (i = 0; i < RADIO_BARS; i++) {
        s_bar[i] = lv_obj_create(viz);
        lv_obj_set_size(s_bar[i], 22, 12);
        lv_obj_set_style_bg_color(s_bar[i], lv_color_hex(s_bar_color[i]), 0);
        lv_obj_set_style_bg_opa(s_bar[i], LV_OPA_70, 0);
        lv_obj_set_style_radius(s_bar[i], 11, 0);
        lv_obj_set_style_border_width(s_bar[i], 0, 0);
        lv_obj_remove_flag(s_bar[i], LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(s_bar[i], LV_OBJ_FLAG_CLICKABLE);
        lv_obj_align(s_bar[i], LV_ALIGN_BOTTOM_LEFT, 29 + i * (22 + 18), -10);
    }

    s_vol = lv_label_create(s_scr);
    snprintf(buf, sizeof(buf), "音量 %d%%", xzh_audio_get_volume());
    lv_label_set_text(s_vol, buf);
    style_zh(s_vol, 0x9AA3B2);
    lv_obj_set_width(s_vol, 640);
    lv_obj_set_style_text_align(s_vol, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_vol, LV_ALIGN_TOP_MID, 0, 454);

    row = lv_obj_create(s_scr);
    lv_obj_set_size(row, 520, 120);
    lv_obj_align(row, LV_ALIGN_TOP_MID, 0, 530);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    round_btn(row, 80, LV_SYMBOL_MINUS, on_vol_down);
    s_play = round_btn(row, 112, LV_SYMBOL_PLAY, on_play);
    round_btn(row, 80, LV_SYMBOL_PLUS, on_vol_up);

    hint = lv_label_create(s_scr);
    lv_label_set_text(hint, "请勿在 4G 模式下使用电台，非常消耗流量，请在 WiFi 下使用");
    style_zh(hint, 0x9AA3B2);
    lv_obj_set_width(hint, 640);
    lv_label_set_long_mode(hint, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -16);

    s_ui_timer = lv_timer_create(ui_timer, 80, NULL);
    start_worker();
    lv_screen_load(s_scr);
}
