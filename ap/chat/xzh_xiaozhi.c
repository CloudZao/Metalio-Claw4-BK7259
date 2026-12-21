/*
 * Slim xiaozhi stack: OTA activation + WSS hello/listen/TTS/STT + Opus
 * over the BH1098 I2S path. Board id is bk7259-xingzhi-395.
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "xzh_xiaozhi.h"
#include "xzh_audio.h"
#include "xzh_kws.h"
#include "xzh_home.h"

#include "os/os.h"
#include "os/mem.h"
#include <components/log.h>
#include <modules/wifi.h>
#include <components/webclient.h>
#include <bk_websocket_client.h>
#include "cJSON.h"
#include <modules/opus.h>
#include <modules/opus_defines.h>
#include "lwip/netif.h"

#define TAG "xzh_xz"
#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGW(...) BK_LOGW(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)

#define USER_AGENT_NAME "bk7259-xingzhi-395"
#define USER_AGENT_VER  "1.0.0"
#define OTA_URL         "https://api.tenclass.net/xiaozhi/ota/"
#define WSS_FALLBACK    "wss://api.tenclass.net/xiaozhi/v1/"
#define WAKE_TEXT       "你好"

#define SAMPLE_RATE     16000
#define FRAME_MS        60
#define FRAME_SAMPLES   960
#define OPUS_MAX        400
#define WSS_HEAD_LEN    1024
#define WSS_CONN_MS     30000
#define WSS_TX_MS       1000
#define TEXT_BUF        2048
#define PKT_N           32
#define PKT_MAX         256
#define EV_N            16
#define EV_TEXT         160
/* Worker does WSS TLS send + Opus encode on this thread. 8 KB overflows
 * (UsageFault, "Current Task stack overflow: xzh_xz") on first wake. */
#define XZ_WORKER_STACK (32 * 1024)
#define XZ_OTA_STACK    (8 * 1024)

static char s_mac[24];
static char s_uid[64];
static char s_wss_url[256];
static char s_wss_token[256];
static char s_act[12];
static char s_session[64];
static char s_header[WSS_HEAD_LEN];

static volatile int s_active;
static volatile int s_want;
static volatile int s_wake;
static volatile int s_abort;
static volatile int s_interrupt;
static volatile int s_state = XZH_XZ_IDLE;
static volatile int s_connected;
static volatile int s_closing;
static volatile int s_peer_close;
static volatile int s_tts_audio;
static volatile int s_listening;

static beken_thread_t s_ota_th;
static beken_thread_t s_work_th;
static beken_mutex_t s_lock;
static beken_semaphore_t s_conn_sem;
static beken_semaphore_t s_close_sem;

static transport s_ws;
static websocket_client_input_t s_ws_cfg;
static uint8_t *s_text_buf;
static size_t s_text_cap;

static OpusEncoder *s_enc;
static OpusDecoder *s_dec;

typedef struct {
    uint16_t len;
    uint8_t data[PKT_MAX];
} xz_pkt_t;

static xz_pkt_t s_pkt[PKT_N];
static volatile int s_pkt_w;
static volatile int s_pkt_r;

typedef struct {
    uint8_t kind;
    uint8_t extra;
    char text[EV_TEXT];
} xz_ev_t;

static xz_ev_t s_ev[EV_N];
static volatile int s_ev_w;
static volatile int s_ev_r;

static int16_t s_pcm[FRAME_SAMPLES];
static uint8_t s_opus[OPUS_MAX];
static uint8_t s_pkt_tmp[PKT_MAX];

static void ident_fill(void)
{
    uint8_t mac[6] = {0};

    if (s_mac[0] != '\0') {
        return;
    }
    (void)bk_wifi_sta_get_mac(mac);
    snprintf(s_mac, sizeof(s_mac), "%02x:%02x:%02x:%02x:%02x:%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    snprintf(s_uid, sizeof(s_uid),
             "e6a322d5-99af-4af1-b398-%02x%02x%02x%02x%02x%02x",
             (uint8_t)(mac[0] - 1), mac[1], mac[2], mac[3], mac[4], mac[5]);
}

static void ev_post(int kind, int extra, const char *text)
{
    int n;

    if (s_lock == NULL) {
        return;
    }
    rtos_lock_mutex(&s_lock);
    n = (s_ev_w + 1) % EV_N;
    if (n != s_ev_r) {
        s_ev[s_ev_w].kind = (uint8_t)kind;
        s_ev[s_ev_w].extra = (uint8_t)extra;
        s_ev[s_ev_w].text[0] = '\0';
        if (text != NULL) {
            snprintf(s_ev[s_ev_w].text, EV_TEXT, "%s", text);
        }
        s_ev_w = n;
    }
    rtos_unlock_mutex(&s_lock);
}

static void kws_sync(void)
{
    if (s_state == XZH_XZ_LISTENING) {
        xzh_kws_pause(1);
    } else if (s_state == XZH_XZ_SPEAKING && !s_interrupt) {
        xzh_kws_pause(1);
    } else {
        xzh_kws_pause(0);
    }
}

static void set_state(int st)
{
    if (s_state == st) {
        return;
    }
    s_state = st;
    xzh_audio_allow_tx(st == XZH_XZ_SPEAKING);
    ev_post(XZH_XZ_EV_STATE, st, NULL);
    kws_sync();
}

static void pkt_push(const uint8_t *data, int len)
{
    int n;

    if (data == NULL || len <= 0 || len > PKT_MAX) {
        return;
    }
    n = (s_pkt_w + 1) % PKT_N;
    if (n == s_pkt_r) {
        s_pkt_r = (s_pkt_r + 1) % PKT_N;
    }
    memcpy(s_pkt[s_pkt_w].data, data, (size_t)len);
    s_pkt[s_pkt_w].len = (uint16_t)len;
    s_pkt_w = n;
}

static int pkt_pop(uint8_t *data, int max)
{
    int len;

    if (s_pkt_r == s_pkt_w) {
        return 0;
    }
    len = s_pkt[s_pkt_r].len;
    if (len > max) {
        len = max;
    }
    memcpy(data, s_pkt[s_pkt_r].data, (size_t)len);
    s_pkt_r = (s_pkt_r + 1) % PKT_N;
    return len;
}

static void pkt_clear(void)
{
    s_pkt_r = s_pkt_w;
}

static int ws_can_send(void)
{
    return s_connected && !s_peer_close && s_ws != NULL &&
           websocket_client_is_connected(s_ws);
}

static void send_text(const char *json)
{
    if (json == NULL || !ws_can_send()) {
        return;
    }
    LOGI("%s\r\n", json);
    if (websocket_client_send_text(s_ws, json, (int)strlen(json), WSS_TX_MS) < 0) {
        LOGE("send text fail\r\n");
    }
}

static void send_json(cJSON *root)
{
    char *txt;

    if (root == NULL) {
        return;
    }
    if (s_session[0] != '\0') {
        cJSON_AddStringToObject(root, "session_id", s_session);
    }
    txt = cJSON_PrintUnformatted(root);
    if (txt != NULL) {
        send_text(txt);
        cJSON_free(txt);
    }
    cJSON_Delete(root);
}

static void send_hello(void)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *aud = cJSON_CreateObject();
    char *txt;

    cJSON_AddStringToObject(root, "type", "hello");
    cJSON_AddNumberToObject(root, "version", 1);
    cJSON_AddStringToObject(root, "transport", "websocket");
    cJSON_AddItemToObject(root, "audio_params", aud);
    cJSON_AddStringToObject(aud, "format", "opus");
    cJSON_AddNumberToObject(aud, "sample_rate", SAMPLE_RATE);
    cJSON_AddNumberToObject(aud, "channels", 1);
    cJSON_AddNumberToObject(aud, "frame_duration", FRAME_MS);
    txt = cJSON_PrintUnformatted(root);
    if (txt != NULL) {
        send_text(txt);
        cJSON_free(txt);
    }
    cJSON_Delete(root);
}

static void send_listen(const char *state, const char *mode, const char *text)
{
    cJSON *root = cJSON_CreateObject();

    cJSON_AddStringToObject(root, "type", "listen");
    cJSON_AddStringToObject(root, "state", state);
    if (mode != NULL) {
        cJSON_AddStringToObject(root, "mode", mode);
    }
    if (text != NULL) {
        cJSON_AddStringToObject(root, "text", text);
    }
    send_json(root);
}

static void send_abort_json(void)
{
    cJSON *root = cJSON_CreateObject();

    cJSON_AddStringToObject(root, "type", "abort");
    cJSON_AddStringToObject(root, "reason", "wake_word_detected");
    send_json(root);
}

static int farewell(const char *text)
{
    if (text == NULL) {
        return 0;
    }
    return strstr(text, "拜拜啦") != NULL ||
           strstr(text, "下次再聊") != NULL ||
           strstr(text, "再见啦") != NULL;
}

static void start_listen(void)
{
    s_listening = 1;
    s_tts_audio = 0;
    xzh_audio_pa(0);
    xzh_audio_rx_kick();
    send_listen("start", "auto", NULL);
    set_state(XZH_XZ_LISTENING);
}

static void handle_json(cJSON *root)
{
    cJSON *type;
    cJSON *state;
    cJSON *text;
    cJSON *emotion;
    cJSON *sid;

    if (root == NULL) {
        return;
    }
    type = cJSON_GetObjectItem(root, "type");
    if (type == NULL || !cJSON_IsString(type) || type->valuestring == NULL) {
        cJSON_Delete(root);
        return;
    }
    if (strcmp(type->valuestring, "hello") == 0) {
        sid = cJSON_GetObjectItem(root, "session_id");
        s_session[0] = '\0';
        if (sid != NULL && cJSON_IsString(sid) && sid->valuestring != NULL) {
            snprintf(s_session, sizeof(s_session), "%s", sid->valuestring);
        } else if (sid != NULL && cJSON_IsNumber(sid)) {
            snprintf(s_session, sizeof(s_session), "%.0f", sid->valuedouble);
        }
        LOGI("session %s\r\n", s_session);
        set_state(XZH_XZ_IDLE);
    } else if (strcmp(type->valuestring, "tts") == 0) {
        state = cJSON_GetObjectItem(root, "state");
        if (state != NULL && cJSON_IsString(state) && state->valuestring != NULL) {
            if (strcmp(state->valuestring, "start") == 0) {
                s_tts_audio = 1;
                s_listening = 0;
                set_state(XZH_XZ_SPEAKING);
            } else if (strcmp(state->valuestring, "stop") == 0) {
                s_tts_audio = 0;
                if (s_peer_close) {
                    s_listening = 0;
                    xzh_audio_pa(0);
                    set_state(XZH_XZ_IDLE);
                } else if (s_want) {
                    start_listen();
                }
            } else if (strcmp(state->valuestring, "sentence_start") == 0) {
                text = cJSON_GetObjectItem(root, "text");
                if (text != NULL && cJSON_IsString(text) && text->valuestring) {
                    LOGI("<< %s\r\n", text->valuestring);
                    ev_post(XZH_XZ_EV_ASST, 0, text->valuestring);
                    if (farewell(text->valuestring)) {
                        s_peer_close = 1;
                    }
                }
            }
        }
    } else if (strcmp(type->valuestring, "stt") == 0) {
        text = cJSON_GetObjectItem(root, "text");
        if (text != NULL && cJSON_IsString(text) && text->valuestring) {
            LOGI(">> %s\r\n", text->valuestring);
            ev_post(XZH_XZ_EV_USER, 0, text->valuestring);
        }
    } else if (strcmp(type->valuestring, "llm") == 0) {
        emotion = cJSON_GetObjectItem(root, "emotion");
        if (emotion != NULL && cJSON_IsString(emotion) && emotion->valuestring) {
            ev_post(XZH_XZ_EV_EMOTION, 0, emotion->valuestring);
        }
    } else if (strcmp(type->valuestring, "goodbye") == 0) {
        s_peer_close = 1;
    } else if (strcmp(type->valuestring, "error") == 0) {
        set_state(XZH_XZ_ERROR);
    }
    cJSON_Delete(root);
}

static void drain_sem(beken_semaphore_t *sem)
{
    if (sem == NULL || *sem == NULL) {
        return;
    }
    while (rtos_get_semaphore(sem, 0) == BK_OK) {
    }
}

static void ws_event(void *arg, char *base, int32_t id, void *event_data)
{
    bk_websocket_event_data_t *data = (bk_websocket_event_data_t *)event_data;

    (void)arg;
    (void)base;
    if (data == NULL) {
        return;
    }
    switch (id) {
    case WEBSOCKET_EVENT_CONNECTED:
        s_peer_close = 0;
        s_connected = 1;
        if (s_conn_sem != NULL) {
            rtos_set_semaphore(&s_conn_sem);
        }
        break;
    case WEBSOCKET_EVENT_CLOSED:
        s_connected = 0;
        s_session[0] = '\0';
        if (s_close_sem != NULL) {
            rtos_set_semaphore(&s_close_sem);
        }
        if (!s_closing && s_want) {
            set_state(XZH_XZ_CONNECTING);
        }
        break;
    case WEBSOCKET_EVENT_DISCONNECTED:
        s_connected = 0;
        if (s_conn_sem != NULL) {
            rtos_set_semaphore(&s_conn_sem);
        }
        if (!s_closing && s_want) {
            set_state(XZH_XZ_CONNECTING);
        }
        break;
    case WEBSOCKET_EVENT_DATA:
        if (data->op_code == WS_TRANSPORT_OPCODES_CLOSE) {
            s_peer_close = 1;
            s_connected = 0;
            break;
        }
        if (data->op_code == WS_TRANSPORT_OPCODES_BINARY) {
            if (s_tts_audio || s_state == XZH_XZ_SPEAKING) {
                pkt_push((const uint8_t *)data->data_ptr, data->data_len);
            }
        } else if (data->op_code == WS_TRANSPORT_OPCODES_TEXT) {
            size_t off;
            size_t need;

            if (data->payload_len <= 0 || data->data_len <= 0 ||
                data->data_ptr == NULL) {
                break;
            }
            off = (size_t)data->payload_offset - (size_t)data->data_len;
            need = (size_t)data->payload_len + 1;
            if (need > TEXT_BUF) {
                break;
            }
            if (s_text_buf == NULL) {
                s_text_buf = psram_malloc(need);
                if (s_text_buf == NULL) {
                    break;
                }
                s_text_cap = need;
                os_memset(s_text_buf, 0, s_text_cap);
            }
            if (off + (size_t)data->data_len >= s_text_cap) {
                psram_free(s_text_buf);
                s_text_buf = NULL;
                s_text_cap = 0;
                break;
            }
            os_memcpy(s_text_buf + off, data->data_ptr, (size_t)data->data_len);
            if (data->payload_offset >= data->payload_len) {
                handle_json(cJSON_Parse((char *)s_text_buf));
                psram_free(s_text_buf);
                s_text_buf = NULL;
                s_text_cap = 0;
            }
        }
        break;
    default:
        break;
    }
}

static void build_header(void)
{
    ident_fill();
    snprintf(s_header, sizeof(s_header),
             "Authorization: Bearer %s\r\n"
             "Protocol-Version: 1\r\n"
             "Device-Id: %s\r\n"
             "Client-Id: %s\r\n",
             s_wss_token[0] ? s_wss_token : "test-token",
             s_mac, s_uid);
}

static int opus_open(void)
{
    int err = OPUS_OK;

    if (s_enc == NULL) {
        s_enc = opus_encoder_create(SAMPLE_RATE, 1, OPUS_APPLICATION_VOIP, &err);
        if (s_enc == NULL || err != OPUS_OK) {
            LOGE("opus enc %d\r\n", err);
            return -1;
        }
        opus_encoder_ctl(s_enc, OPUS_SET_BITRATE(16000));
        opus_encoder_ctl(s_enc, OPUS_SET_COMPLEXITY(1));
        opus_encoder_ctl(s_enc, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
    }
    if (s_dec == NULL) {
        err = OPUS_OK;
        s_dec = opus_decoder_create(SAMPLE_RATE, 1, &err);
        if (s_dec == NULL || err != OPUS_OK) {
            LOGE("opus dec %d\r\n", err);
            return -1;
        }
    }
    return 0;
}

static void opus_close(void)
{
    if (s_enc != NULL) {
        opus_encoder_destroy(s_enc);
        s_enc = NULL;
    }
    if (s_dec != NULL) {
        opus_decoder_destroy(s_dec);
        s_dec = NULL;
    }
}

static void ws_teardown(void)
{
    transport c = s_ws;

    s_closing = 1;
    s_ws = NULL;
    s_connected = 0;
    s_session[0] = '\0';
    if (c != NULL) {
        c->auto_reconnect = 0;
        if (websocket_client_is_connected(c)) {
            (void)websocket_client_destroy(c);
            if (s_close_sem != NULL) {
                (void)rtos_get_semaphore(&s_close_sem, 15000);
            }
        } else {
            if (s_close_sem != NULL) {
                (void)rtos_get_semaphore(&s_close_sem, 2000);
            }
            c->ws_event_handler = NULL;
        }
    }
    if (s_text_buf != NULL) {
        psram_free(s_text_buf);
        s_text_buf = NULL;
        s_text_cap = 0;
    }
    s_closing = 0;
}

static int ws_connect(void)
{
    int ret;

    if (s_wss_url[0] == '\0') {
        snprintf(s_wss_url, sizeof(s_wss_url), "%s", WSS_FALLBACK);
    }
    build_header();
    os_memset(&s_ws_cfg, 0, sizeof(s_ws_cfg));
    s_ws_cfg.uri = s_wss_url;
    s_ws_cfg.headers = s_header;
    s_ws_cfg.buffer_size = 2048;
    s_ws_cfg.ws_event_handler = ws_event;
    s_ws_cfg.enable_auto_reconnect = 0;

    s_connected = 0;
    s_peer_close = 0;
    drain_sem(&s_conn_sem);
    drain_sem(&s_close_sem);

    if (s_ws != NULL) {
        ws_teardown();
    }
    s_ws = websocket_client_init(&s_ws_cfg);
    if (s_ws == NULL) {
        return -1;
    }
    if (websocket_client_start(s_ws) != 0) {
        transport c = s_ws;

        s_ws = NULL;
        if (c != NULL) {
            c->ws_event_handler = NULL;
        }
        return -1;
    }
    ret = rtos_get_semaphore(&s_conn_sem, WSS_CONN_MS);
    if (ret != BK_OK || !s_connected) {
        transport c = s_ws;

        s_ws = NULL;
        s_connected = 0;
        if (c != NULL) {
            c->auto_reconnect = 0;
            if (s_close_sem != NULL) {
                (void)rtos_get_semaphore(&s_close_sem, 15000);
            }
            c->ws_event_handler = NULL;
        }
        return -1;
    }
    send_hello();
    return 0;
}

static int pcm_peak(const int16_t *pcm, int n)
{
    int i;
    int p = 0;

    for (i = 0; i < n; i++) {
        int v = pcm[i];

        if (v < 0) {
            v = -v;
        }
        if (v > p) {
            p = v;
        }
    }
    return p;
}

static void play_queued(void)
{
    int n;
    int got;

    n = pkt_pop(s_pkt_tmp, PKT_MAX);
    if (n <= 0 || s_dec == NULL) {
        return;
    }
    got = opus_decode(s_dec, s_pkt_tmp, n, s_pcm, FRAME_SAMPLES, 0);
    if (got > 0) {
        xzh_audio_write_pcm(s_pcm, got);
    }
}

static void capture_send(void)
{
    int need = 0;
    int n;
    uint32_t t0 = rtos_get_time();
    static uint32_t s_cap_log;
    static uint32_t s_opus_ok;
    static uint32_t s_opus_log;

    /* 60 ms frame: wait up to 100 ms. Do not cap loop count — empty
     * polls used to burn the old 80-spin budget before 960 samples. */
    while (need < FRAME_SAMPLES && s_want && s_listening) {
        n = xzh_audio_read_pcm(s_pcm + need, FRAME_SAMPLES - need);
        if (n > 0) {
            need += n;
            continue;
        }
        if ((rtos_get_time() - t0) >= 100) {
            break;
        }
        rtos_delay_milliseconds(2);
    }
    if (need < FRAME_SAMPLES) {
        if (s_cap_log == 0 || (rtos_get_time() - s_cap_log) >= 1000) {
            LOGW("cap need=%d\r\n", need);
            s_cap_log = rtos_get_time();
        }
        return;
    }
    if (s_enc == NULL || !ws_can_send()) {
        return;
    }
    n = opus_encode(s_enc, s_pcm, FRAME_SAMPLES, s_opus, OPUS_MAX);
    if (n > 0) {
        int pk = pcm_peak(s_pcm, FRAME_SAMPLES);

        if (websocket_client_send_binary(s_ws, (char *)s_opus, n, WSS_TX_MS) < 0) {
            LOGE("opus send fail\r\n");
            return;
        }
        s_opus_ok++;
        if (s_opus_ok <= 3 || (rtos_get_time() - s_opus_log) >= 1000) {
            LOGI("opus n=%d peak=%d sent=%u\r\n", n, pk, (unsigned)s_opus_ok);
            s_opus_log = rtos_get_time();
        }
    }
}

static void worker(void *arg)
{
    (void)arg;
    LOGI("worker start\r\n");
    while (s_want) {
        if (!s_active) {
            set_state(XZH_XZ_ACTIVATING);
            rtos_delay_milliseconds(500);
            continue;
        }
        if (!s_connected) {
            set_state(XZH_XZ_CONNECTING);
            /* I2S RX is opened in xzh_kws_start before MFCC; this is
             * idempotent if chat already holds the ring. */
            if (xzh_audio_open() != 0) {
                LOGW("audio open fail\r\n");
            }
            if (opus_open() != 0) {
                rtos_delay_milliseconds(2000);
                continue;
            }
            if (ws_connect() != 0) {
                LOGE("wss connect fail\r\n");
                set_state(XZH_XZ_ERROR);
                rtos_delay_milliseconds(3000);
                continue;
            }
            set_state(XZH_XZ_IDLE);
        }

        if (s_abort) {
            s_abort = 0;
            pkt_clear();
            send_abort_json();
            if (s_interrupt) {
                start_listen();
            } else {
                s_listening = 0;
                xzh_audio_pa(0);
                set_state(XZH_XZ_IDLE);
            }
        }
        if (s_wake) {
            s_wake = 0;
            s_peer_close = 0;
            if (s_state == XZH_XZ_SPEAKING && s_interrupt) {
                pkt_clear();
                send_abort_json();
            }
            send_listen("detect", NULL, WAKE_TEXT);
            start_listen();
        }

        if (s_state == XZH_XZ_SPEAKING) {
            play_queued();
            /* Match 16 kHz RX to the 60 ms TX frame. 160 samples left
             * the ring to fill and kicked L/R off by 4 bytes. */
            if (!(s_interrupt && xzh_kws_owns_mic())) {
                int n = xzh_audio_read_pcm(s_pcm, FRAME_SAMPLES);

                if (s_interrupt && n > 0 && pcm_peak(s_pcm, n) > 12000) {
                    s_abort = 1;
                }
            }
        } else if (s_listening && s_connected && !s_peer_close) {
            capture_send();
        } else {
            if (!xzh_kws_owns_mic()) {
                xzh_audio_rx_kick();
            }
            rtos_delay_milliseconds(10);
        }

        if (s_peer_close && s_state != XZH_XZ_SPEAKING) {
            s_listening = 0;
            xzh_audio_pa(0);
            set_state(XZH_XZ_IDLE);
            s_peer_close = 0;
        }
    }

    ws_teardown();
    opus_close();
    xzh_audio_close();
    s_listening = 0;
    s_tts_audio = 0;
    set_state(XZH_XZ_IDLE);
    s_work_th = NULL;
    LOGI("worker exit\r\n");
    if (s_want) {
        if (rtos_create_psram_thread(&s_work_th, 5, "xzh_xz", worker,
                                     XZ_WORKER_STACK, NULL) != BK_OK) {
            s_work_th = NULL;
            s_want = 0;
        }
    }
    rtos_delete_thread(NULL);
}

static char *board_json(void)
{
    cJSON *root;
    cJSON *app;
    char *out;

    ident_fill();
    root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "mac_address", s_mac);
    cJSON_AddStringToObject(root, "chip_model_name", "bk7259");
    app = cJSON_CreateObject();
    cJSON_AddItemToObject(root, "application", app);
    cJSON_AddStringToObject(app, "name", "xiaozhi");
    cJSON_AddStringToObject(app, "version", USER_AGENT_VER);
    cJSON_AddStringToObject(app, "compile_time", __DATE__ " " __TIME__);
    cJSON_AddStringToObject(app, "bk_avdk_smp", "v3.1.1.5");
    out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}

static void ota_parse(const char *body)
{
    cJSON *root;
    cJSON *act;
    cJSON *code;
    cJSON *ws;
    cJSON *url;
    cJSON *token;
    int has_code = 0;

    root = cJSON_Parse(body);
    if (root == NULL) {
        return;
    }
    ws = cJSON_GetObjectItem(root, "websocket");
    if (ws != NULL) {
        url = cJSON_GetObjectItem(ws, "url");
        token = cJSON_GetObjectItem(ws, "token");
        if (url != NULL && cJSON_IsString(url) && url->valuestring) {
            snprintf(s_wss_url, sizeof(s_wss_url), "%s", url->valuestring);
        }
        if (token != NULL && cJSON_IsString(token) && token->valuestring) {
            snprintf(s_wss_token, sizeof(s_wss_token), "%s", token->valuestring);
        }
    }
    act = cJSON_GetObjectItem(root, "activation");
    if (act != NULL) {
        code = cJSON_GetObjectItem(act, "code");
        if (code != NULL && cJSON_IsString(code) && code->valuestring &&
            code->valuestring[0] != '\0') {
            snprintf(s_act, sizeof(s_act), "%s", code->valuestring);
            has_code = 1;
        }
    }
    if (has_code) {
        s_active = 0;
        xzh_home_set_activation_code(s_act);
        LOGI("activation code %s\r\n", s_act);
    } else {
        s_act[0] = '\0';
        s_active = 1;
        xzh_home_set_activation_code("");
        LOGI("device active\r\n");
    }
    cJSON_Delete(root);
}

static int ota_post(void)
{
    struct webclient_session *ss;
    char *post;
    char *rep;
    unsigned char *buf;
    int status;
    int n;
    int ret = -1;

    ident_fill();
    post = board_json();
    if (post == NULL) {
        return -1;
    }
    ss = webclient_session_create(768);
    if (ss == NULL) {
        cJSON_free(post);
        return -1;
    }
    webclient_header_fields_add(ss, "Content-Length: %d\r\n", (int)strlen(post));
    webclient_header_fields_add(ss, "Host: api.tenclass.net\r\n");
    webclient_header_fields_add(ss, "Activation-Version:1\r\n");
    webclient_header_fields_add(ss, "User-Agent: %s/%s\r\n",
                                USER_AGENT_NAME, USER_AGENT_VER);
    webclient_header_fields_add(ss, "Device-Id: %s\r\n", s_mac);
    webclient_header_fields_add(ss, "Client-Id: %s\r\n", s_uid);
    webclient_header_fields_add(ss, "Content-Type: application/json\r\n");
    status = webclient_post(ss, OTA_URL, post, strlen(post));
    cJSON_free(post);
    if (status != 200) {
        LOGE("ota http %d\r\n", status);
        webclient_close(ss);
        return -1;
    }
    rep = os_zalloc(1536);
    buf = os_malloc(512);
    if (rep == NULL || buf == NULL) {
        goto out;
    }
    do {
        n = webclient_read(ss, buf, 511);
        if (n <= 0) {
            break;
        }
        buf[n] = 0;
        if (strlen(rep) + (size_t)n < 1535) {
            strcat(rep, (char *)buf);
        }
    } while (1);
    LOGI("ota: %s\r\n", rep);
    ota_parse(rep);
    ret = 0;
out:
    if (rep) {
        os_free(rep);
    }
    if (buf) {
        os_free(buf);
    }
    webclient_close(ss);
    return ret;
}

static int ota_has_ip(void)
{
    struct netif *n;

    NETIF_FOREACH(n) {
        if (netif_is_up(n) &&
            !ip4_addr_isany_val(*netif_ip4_addr(n)) &&
            !ip4_addr_isloopback(netif_ip4_addr(n))) {
            return 1;
        }
    }
    return 0;
}

static void ota_thread(void *arg)
{
    (void)arg;
    LOGI("ota wait ip\r\n");
    while (!ota_has_ip()) {
        rtos_delay_milliseconds(500);
    }
    LOGI("ota ip ready\r\n");
    while (1) {
        if (ota_post() == 0 && s_active) {
            break;
        }
        rtos_delay_milliseconds(3000);
    }
    s_ota_th = NULL;
    rtos_delete_thread(NULL);
}

void xzh_xiaozhi_boot(void)
{
    if (s_lock == NULL) {
        rtos_init_mutex(&s_lock);
        rtos_init_semaphore_ex(&s_conn_sem, 1, 0);
        rtos_init_semaphore_ex(&s_close_sem, 1, 0);
    }
    if (s_ota_th != NULL) {
        return;
    }
    if (rtos_create_psram_thread(&s_ota_th, 5, "xzh_ota", ota_thread,
                                 XZ_OTA_STACK, NULL) != BK_OK) {
        LOGE("ota thread fail\r\n");
        s_ota_th = NULL;
    }
}

void xzh_xiaozhi_start(void)
{
    s_want = 1;
    s_wake = 0;
    s_abort = 0;
    s_peer_close = 0;
    if (s_work_th != NULL) {
        return;
    }
    if (!s_active) {
        set_state(XZH_XZ_ACTIVATING);
    } else {
        set_state(XZH_XZ_CONNECTING);
    }
    if (rtos_create_psram_thread(&s_work_th, 5, "xzh_xz", worker,
                                 XZ_WORKER_STACK, NULL) != BK_OK) {
        LOGE("worker fail\r\n");
        s_work_th = NULL;
        s_want = 0;
        set_state(XZH_XZ_ERROR);
    }
}

void xzh_xiaozhi_stop(void)
{
    s_want = 0;
    s_wake = 0;
    s_abort = 0;
    s_listening = 0;
    if (s_conn_sem != NULL) {
        rtos_set_semaphore(&s_conn_sem);
    }
    set_state(XZH_XZ_IDLE);
}

void xzh_xiaozhi_wake(void)
{
    if (!s_want) {
        xzh_xiaozhi_start();
    }
    s_wake = 1;
}

void xzh_xiaozhi_abort(void)
{
    s_abort = 1;
}

void xzh_xiaozhi_set_interrupt(int on)
{
    s_interrupt = on ? 1 : 0;
    kws_sync();
}

int xzh_xiaozhi_get_interrupt(void)
{
    return s_interrupt;
}

int xzh_xiaozhi_get_state(void)
{
    return s_state;
}

int xzh_xiaozhi_is_active(void)
{
    return s_active;
}

const char *xzh_xiaozhi_act_code(void)
{
    return s_act;
}

int xzh_xiaozhi_poll_event(int *kind, int *extra, char *text, int text_sz)
{
    int ok = 0;

    if (s_lock == NULL) {
        return 0;
    }
    rtos_lock_mutex(&s_lock);
    if (s_ev_r != s_ev_w) {
        if (kind) {
            *kind = s_ev[s_ev_r].kind;
        }
        if (extra) {
            *extra = s_ev[s_ev_r].extra;
        }
        if (text != NULL && text_sz > 0) {
            snprintf(text, (size_t)text_sz, "%s", s_ev[s_ev_r].text);
        }
        s_ev_r = (s_ev_r + 1) % EV_N;
        ok = 1;
    }
    rtos_unlock_mutex(&s_lock);
    return ok;
}
