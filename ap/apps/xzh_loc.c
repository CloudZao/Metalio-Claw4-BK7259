/*
 * Page-2 定位, matched to the ESP32 GpsScreen cell / WiFi tabs.
 *
 * Cell: leave PPP data mode, AT+ECBCINFO, ATO back, POST accesstype 0.
 * WiFi: AT+ECWIFISCAN the same way; if that returns no AP, scan with the
 * BK radio. POST accesstype 1.
 * GPIO47 is not touched.
 *
 * Map row GETs a 480px static PNG over HTTP and shows it. Zoom only
 * re-downloads that picture, and a click is ignored while one is in flight.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "lvgl.h"
#include "xzh_loc.h"
#include "xzh_home.h"
#include "xzh_font.h"

#include "os/os.h"
#include "os/mem.h"
#include <components/log.h>
#include <components/webclient.h>
#include <modules/wifi.h>
#include "bk_modem_main.h"
#include "bk_modem_at_cmd.h"
#include "cJSON.h"
#include "cache.h"

/* This SDK's lodepng_decode32 returns an lv_draw_buf_t, same as home icons. */
extern unsigned lodepng_decode32(unsigned char **out, unsigned *w, unsigned *h,
                                 const unsigned char *in, size_t insize);

extern bk_err_t bk_wifi_init(void);

#define TAG "xzh_loc"
#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)

#define PANEL_W 720
#define PANEL_H 720
#define HEADER_H 90
#define TAB_BAR_H 56

#define COL_BG     0x0E1116
#define COL_CARD   0x0E4C86
#define COL_MAP    0x162033
#define COL_TEXT   0xFFFFFF
#define COL_SUB    0xD6DEEA
#define COL_BTN    0x22C55E
#define COL_TAB    0x2F6BFF
#define COL_OK     0x1F8A4C
#define COL_WAIT   0xC4761A
#define COL_IDLE   0x4B5563
#define COL_FAIL   0xB91C1C

#define MODE_WIFI 1
#define MODE_CELL 2

#define LOC_URL "http://claw.cloudzao.cn/xiaozhi/device/gps/location/report/cell"
#define MAP_URL "http://claw.cloudzao.cn/xiaozhi/device/gps/location/static-map"
#define AP_N 12
#define MAP_ZOOM_MIN 3
#define MAP_ZOOM_MAX 18
#define MAP_PX       480
#define MAP_STAGE    520
#define MAP_FILE_MAX (256 * 1024)

typedef struct {
    int rssi;
    char mac[20];
    char ssid[33];
} ap_t;

typedef struct {
    int has;
    int fail;
    double lat;
    double lon;
    double acc;
    char address[160];
    char url[512];
} fix_t;

typedef struct {
    lv_obj_t *badge;
    lv_obj_t *badge_lbl;
    lv_obj_t *lat;
    lv_obj_t *lon;
    lv_obj_t *acc;
    lv_obj_t *addr;
} tab_ui_t;

static lv_obj_t *s_scr;
static lv_obj_t *s_map;
static lv_obj_t *s_map_img;
static lv_obj_t *s_map_status;
static lv_obj_t *s_zoom_lbl;
static lv_timer_t *s_timer;
static lv_image_dsc_t s_map_dsc;
static uint16_t *s_map_px;
static int s_zoom = MAP_ZOOM_MAX;
static int s_map_mode;
static int s_map_job_zoom;
static double s_map_job_lat;
static double s_map_job_lon;
extern void lv_image_cache_drop(const void *src);
static volatile int s_map_busy;
static volatile int s_map_seq;
static int s_map_seen;
static int s_map_ok;
static char s_map_err[48];
static tab_ui_t s_ui[3];
static fix_t s_tab[3];
static beken_mutex_t s_lock;
static volatile int s_seq;
static int s_seen;
static volatile int s_busy;
static volatile int s_paused;
static int s_last_mode;
static int s_wifi_ready;
static char s_imei[20];

static void chrome(lv_obj_t *o)
{
    lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(o, 0, 0);
    lv_obj_set_style_pad_all(o, 0, 0);
    lv_obj_set_style_radius(o, 0, 0);
    lv_obj_set_style_shadow_width(o, 0, 0);
}

static void style_zh(lv_obj_t *lbl, uint32_t color)
{
    lv_obj_set_style_text_font(lbl, xzh_font_zh(), 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(color), 0);
}

static void style_num(lv_obj_t *lbl)
{
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(lbl, lv_color_white(), 0);
}

static int modem_ready(void)
{
    uint8_t st = bk_modem_get_state();

    return st == PPP_START || st == MODEM_CONNED;
}

static const char *find_ci(const char *hay, const char *needle)
{
    size_t n;

    if (hay == NULL || needle == NULL) {
        return NULL;
    }
    n = strlen(needle);
    for (; *hay != '\0'; hay++) {
        size_t i;

        for (i = 0; i < n; i++) {
            char a = hay[i];
            char b = needle[i];

            if (a == '\0') {
                return NULL;
            }
            if (a >= 'A' && a <= 'Z') {
                a = (char)(a - 'A' + 'a');
            }
            if (b >= 'A' && b <= 'Z') {
                b = (char)(b - 'A' + 'a');
            }
            if (a != b) {
                break;
            }
        }
        if (i == n) {
            return hay;
        }
    }
    return NULL;
}

static int next_tok(const char **pp, char *out, int out_sz)
{
    const char *p = *pp;
    int n = 0;

    while (*p == ' ' || *p == '\t') {
        p++;
    }
    if (*p == '\0' || *p == ')') {
        return 0;
    }
    if (*p == '"') {
        p++;
        while (*p != '\0' && *p != '"' && n + 1 < out_sz) {
            out[n++] = *p++;
        }
        if (*p == '"') {
            p++;
        }
    } else {
        while (*p != '\0' && *p != ',' && *p != ')' && n + 1 < out_sz) {
            out[n++] = *p++;
        }
    }
    out[n] = '\0';
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    if (*p == ',') {
        p++;
    }
    *pp = p;
    return 1;
}

static void fill_id(char *id, int sz)
{
    uint8_t mac[6] = {0};

    (void)bk_wifi_sta_get_mac(mac);
    snprintf(id, (size_t)sz, "%02x:%02x:%02x:%02x:%02x:%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

static void grab_imei(const char *rsp)
{
    int n = 0;
    char dig[20];

    if (rsp == NULL) {
        return;
    }
    for (; *rsp != '\0' && n < 16; rsp++) {
        if (*rsp >= '0' && *rsp <= '9') {
            dig[n++] = *rsp;
        } else if (n >= 14) {
            break;
        } else {
            n = 0;
        }
    }
    dig[n] = '\0';
    if (n >= 14) {
        snprintf(s_imei, sizeof(s_imei), "%s", dig);
    }
}

static int ppp_pause(void)
{
    s_paused = 0;
    if (!modem_ready()) {
        return -1;
    }
    if (bk_modem_env.comm_proto == PPP_MODE &&
        bk_modem_env.bk_modem_ppp_mode == PPP_DATA_MODE) {
        char tmp[128];

        /* Stopping PPP TX is the guard silence. RX is steered to AT. */
        bk_modem_env.bk_modem_ppp_mode = PPP_CMD_MODE;
        rtos_delay_milliseconds(1100);
        (void)bk_modem_at_exchange("+++", tmp, sizeof(tmp), 4000);
        s_paused = 1;
        LOGI("ppp escape: %s\r\n", tmp);
    }
    return 0;
}

static void ppp_resume(void)
{
    char tmp[160];

    if (!s_paused) {
        return;
    }
    (void)bk_modem_at_exchange("ATO\r\n", tmp, sizeof(tmp), 8000);
    LOGI("ATO: %s\r\n", tmp);
    if (strstr(tmp, "CONNECT") == NULL) {
        (void)bk_modem_at_exchange("ATD*99#\r\n", tmp, sizeof(tmp), 8000);
        LOGI("redial: %s\r\n", tmp);
    }
    bk_modem_env.bk_modem_ppp_mode = PPP_DATA_MODE;
    s_paused = 0;
}

static void ensure_imei(void)
{
    char rsp[256];

    if (s_imei[0] != '\0') {
        return;
    }
    (void)bk_modem_at_exchange("AT+CGSN=1\r\n", rsp, sizeof(rsp), 5000);
    grab_imei(rsp);
}

static void finish(int mode, int ok, double lat, double lon, double acc,
                   const char *addr)
{
    if (s_lock != NULL) {
        rtos_lock_mutex(&s_lock);
    }
    s_tab[mode].has = ok ? 1 : 0;
    s_tab[mode].fail = ok ? 0 : 1;
    s_tab[mode].lat = lat;
    s_tab[mode].lon = lon;
    s_tab[mode].acc = acc;
    snprintf(s_tab[mode].address, sizeof(s_tab[mode].address), "%s",
             (addr != NULL && addr[0] != '\0') ? addr : (ok ? "--" : "定位失败"));
    s_last_mode = mode;
    s_seq++;
    if (s_lock != NULL) {
        rtos_unlock_mutex(&s_lock);
    }
}

static int loc_post(const char *body, char *resp, int resp_sz)
{
    struct webclient_session *ss;
    int status;
    int total = 0;

    resp[0] = '\0';
    ss = webclient_session_create(1024);
    if (ss == NULL) {
        return -1;
    }
    webclient_header_fields_add(ss, "Content-Type: application/json\r\n");
    webclient_header_fields_add(ss, "Accept: application/json\r\n");
    webclient_header_fields_add(ss, "Connection: close\r\n");
    webclient_header_fields_add(ss, "Content-Length: %d\r\n", (int)strlen(body));
    status = webclient_post(ss, LOC_URL, body, strlen(body));
    if (status == 200) {
        while (total + 1 < resp_sz) {
            int n = webclient_read(ss, (unsigned char *)resp + total,
                                   (size_t)(resp_sz - 1 - total));

            if (n <= 0) {
                break;
            }
            total += n;
        }
        resp[total] = '\0';
    }
    webclient_close(ss);
    LOGI("http %d %s\r\n", status, resp);
    return status;
}

static double json_num(cJSON *item)
{
    if (cJSON_IsNumber(item)) {
        return item->valuedouble;
    }
    if (cJSON_IsString(item) && item->valuestring != NULL) {
        return atof(item->valuestring);
    }
    return 0.0;
}

static void post_and_finish(int mode, const char *body)
{
    char *resp;
    cJSON *root;
    cJSON *data;
    cJSON *code;
    cJSON *msg;
    int status;
    double lat;
    double lon;
    double acc;
    const char *addr = "";

    resp = psram_malloc(4096);
    if (resp == NULL) {
        finish(mode, 0, 0, 0, 0, "内存不足");
        return;
    }
    status = loc_post(body, resp, 4096);
    if (status != 200) {
        char err[32];

        snprintf(err, sizeof(err), "HTTP %d", status);
        finish(mode, 0, 0, 0, 0, status < 0 ? "网络不可用" : err);
        psram_free(resp);
        return;
    }
    root = cJSON_Parse(resp);
    psram_free(resp);
    if (root == NULL) {
        finish(mode, 0, 0, 0, 0, "响应解析失败");
        return;
    }
    code = cJSON_GetObjectItem(root, "code");
    msg = cJSON_GetObjectItem(root, "msg");
    data = cJSON_GetObjectItem(root, "data");
    {
        int code_ok = 0;

        if (cJSON_IsNumber(code) && code->valuedouble == 0.0) {
            code_ok = 1;
        } else if (cJSON_IsString(code) && code->valuestring != NULL &&
                   strcmp(code->valuestring, "0") == 0) {
            code_ok = 1;
        }
        if (!code_ok) {
            finish(mode, 0, 0, 0, 0,
                   (cJSON_IsString(msg) && msg->valuestring) ? msg->valuestring
                                                             : "接口返回错误");
            cJSON_Delete(root);
            return;
        }
    }
    if (!cJSON_IsObject(data)) {
        finish(mode, 0, 0, 0, 0, "未返回定位数据");
        cJSON_Delete(root);
        return;
    }
    lat = json_num(cJSON_GetObjectItem(data, "latitude"));
    lon = json_num(cJSON_GetObjectItem(data, "longitude"));
    acc = json_num(cJSON_GetObjectItem(data, "accuracy"));
    {
        cJSON *a = cJSON_GetObjectItem(data, "address");

        if (cJSON_IsString(a) && a->valuestring != NULL) {
            addr = a->valuestring;
        }
    }
    if (lat == 0.0 && lon == 0.0 && addr[0] == '\0') {
        finish(mode, 0, 0, 0, 0,
               (cJSON_IsString(msg) && msg->valuestring) ? msg->valuestring
                                                         : "未返回定位数据");
        cJSON_Delete(root);
        return;
    }
    finish(mode, 1, lat, lon, acc, addr);
    {
        cJSON *u = cJSON_GetObjectItem(data, "staticMapUrl");
        const char *url = (cJSON_IsString(u) && u->valuestring != NULL)
                              ? u->valuestring : "";

        if (s_lock != NULL) {
            rtos_lock_mutex(&s_lock);
        }
        snprintf(s_tab[mode].url, sizeof(s_tab[mode].url), "%s", url);
        if (s_lock != NULL) {
            rtos_unlock_mutex(&s_lock);
        }
    }
    cJSON_Delete(root);
}

static int map_http_get(const char *url, uint8_t **out, int *out_n)
{
    struct webclient_session *ss;
    uint8_t *buf = NULL;
    int cap = 0;
    int total = 0;
    int status;
    int clen = -1;

    *out = NULL;
    *out_n = 0;
    ss = webclient_session_create(2048);
    if (ss == NULL) {
        return -1;
    }
    webclient_header_fields_add(ss, "Accept: */*\r\n");
    webclient_header_fields_add(ss, "Connection: close\r\n");
    webclient_header_fields_add(ss, "User-Agent: metalio-claw-4/1.0\r\n");
    status = webclient_get(ss, url);
    if (status == 200) {
        clen = webclient_content_length_get(ss);
        if (clen > MAP_FILE_MAX) {
            status = -1;
        } else if (clen > 0) {
            cap = clen;
        } else {
            cap = 32 * 1024;
        }
    }
    if (status == 200) {
        buf = psram_malloc((size_t)cap);
        if (buf == NULL) {
            status = -1;
        }
    }
    while (status == 200 && total < MAP_FILE_MAX) {
        int n;

        if (total >= cap) {
            int ncap = cap * 2;
            uint8_t *nbuf;

            if (ncap > MAP_FILE_MAX) {
                ncap = MAP_FILE_MAX;
            }
            if (ncap <= cap) {
                break;
            }
            nbuf = psram_malloc((size_t)ncap);
            if (nbuf == NULL) {
                break;
            }
            memcpy(nbuf, buf, (size_t)total);
            psram_free(buf);
            buf = nbuf;
            cap = ncap;
        }
        n = webclient_read(ss, buf + total, (size_t)(cap - total));
        if (n <= 0) {
            break;
        }
        total += n;
        if (clen > 0 && total >= clen) {
            break;
        }
    }
    webclient_close(ss);
    if (status != 200 || total < 8 || buf == NULL) {
        if (buf != NULL) {
            psram_free(buf);
        }
        return status > 0 ? status : -1;
    }
    if (total < cap) {
        uint8_t *tight = psram_malloc((size_t)total);

        if (tight != NULL) {
            memcpy(tight, buf, (size_t)total);
            psram_free(buf);
            buf = tight;
        }
    }
    *out = buf;
    *out_n = total;
    return 200;
}

static int map_png_to_rgb565(uint8_t *png, int n)
{
    static const uint8_t magic[] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
    lv_draw_buf_t *decoded = NULL;
    unsigned w = 0;
    unsigned h = 0;
    unsigned err;
    unsigned stride;
    unsigned x;
    unsigned y;
    const uint8_t *rgba;
    int bad_magic;

    bad_magic = (n < 8 || memcmp(png, magic, sizeof(magic)) != 0);
    if (!bad_magic) {
        err = lodepng_decode32((unsigned char **)&decoded, &w, &h, png, (size_t)n);
    } else {
        err = 1;
    }
    /* File bytes are done. Free them before the RGB565 slab so both
     * planes are not held with the 672 ARGB decode. */
    psram_free(png);
    if (bad_magic) {
        return -1;
    }
    if (err != 0 || decoded == NULL || decoded->data == NULL || w == 0 || h == 0 ||
        w > MAP_PX || h > MAP_PX) {
        if (decoded != NULL) {
            lv_draw_buf_destroy(decoded);
        }
        return -2;
    }
    if (s_map_px == NULL) {
        s_map_px = psram_malloc((size_t)MAP_PX * MAP_PX * sizeof(uint16_t));
        if (s_map_px == NULL) {
            lv_draw_buf_destroy(decoded);
            return -3;
        }
    }
    rgba = decoded->data;
    stride = decoded->header.stride;
    if (stride < w * 4) {
        stride = w * 4;
    }
    for (y = 0; y < h; y++) {
        const uint8_t *row = rgba + (size_t)y * stride;

        for (x = 0; x < w; x++) {
            uint8_t r = row[x * 4 + 0];
            uint8_t g = row[x * 4 + 1];
            uint8_t b = row[x * 4 + 2];

            s_map_px[(size_t)y * w + x] = lv_color_to_u16(lv_color_make(r, g, b));
        }
    }
    lv_draw_buf_destroy(decoded);
    memset(&s_map_dsc, 0, sizeof(s_map_dsc));
    s_map_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_map_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    s_map_dsc.header.w = w;
    s_map_dsc.header.h = h;
    s_map_dsc.header.stride = w * (uint32_t)sizeof(uint16_t);
    s_map_dsc.data = (const uint8_t *)s_map_px;
    s_map_dsc.data_size = (uint32_t)w * h * sizeof(uint16_t);
    bk_dcache_clean_for_producer(s_map_px, s_map_dsc.data_size);
    bk_dcache_clean_for_producer(&s_map_dsc, sizeof(s_map_dsc));
    return 0;
}

static void map_fail(const char *err)
{
    snprintf(s_map_err, sizeof(s_map_err), "%s", err);
    s_map_ok = 0;
    s_map_seq++;
}

static void map_thread(beken_thread_arg_t arg)
{
    char url[512];
    uint8_t *png = NULL;
    int n = 0;
    int status;
    int dec;

    (void)arg;
    /* Always the HTTP URL at MAP_PX. The saved staticMapUrl is HTTPS and
     * 672px, which is both slower and too large to decode. */
    snprintf(url, sizeof(url),
             "%s?latitude=%.6f&longitude=%.6f&coordtype=gcj02"
             "&width=%d&height=%d&zoom=%d",
             MAP_URL, s_map_job_lat, s_map_job_lon, MAP_PX, MAP_PX,
             s_map_job_zoom);
    LOGI("map get %s\r\n", url);
    status = map_http_get(url, &png, &n);
    LOGI("map http %d bytes %d\r\n", status, n);
    if (status != 200 || png == NULL) {
        char err[32];

        snprintf(err, sizeof(err), status < 0 ? "地图下载失败" : "HTTP %d", status);
        map_fail(err);
        goto done;
    }
    dec = map_png_to_rgb565(png, n);
    png = NULL;
    if (dec != 0) {
        map_fail(dec == -1 ? "地图不是 PNG" : "地图解码失败");
        goto done;
    }
    s_map_err[0] = '\0';
    s_map_ok = 1;
    s_map_seq++;
done:
    s_map_busy = 0;
    rtos_delete_thread(NULL);
}

static int parse_cell(const char *rsp, char *body, int body_sz)
{
    const char *line;
    const char *p;
    char tok[8][24];
    char id[24];
    char bts[96];
    int i;
    unsigned long lac;
    unsigned long ci;
    int rssi;
    int mnc;

    line = find_ci(rsp, "+ECBCINFOSC:");
    if (line == NULL) {
        line = find_ci(rsp, "+ECBCINFO:");
    }
    if (line == NULL) {
        return -1;
    }
    p = strchr(line, ':');
    if (p == NULL) {
        return -2;
    }
    p++;
    for (i = 0; i < 8; i++) {
        if (!next_tok(&p, tok[i], (int)sizeof(tok[i]))) {
            return -2;
        }
    }
    rssi = atoi(tok[2]);
    mnc = atoi(tok[5]);
    ci = strtoul(tok[6], NULL, 16);
    lac = strtoul(tok[7], NULL, 16);
    snprintf(bts, sizeof(bts), "%s,%d,%lu,%lu,%d", tok[4], mnc, lac, ci, rssi);
    fill_id(id, (int)sizeof(id));
    snprintf(body, (size_t)body_sz,
             "{\"deviceId\":\"%s\",\"imei\":\"%s\",\"accesstype\":0,"
             "\"ctime\":\"%ld\",\"bts\":\"%s\",\"network\":\"LTE\","
             "\"cdma\":0,\"coor\":\"GCJ02\",\"needRgc\":\"Y\","
             "\"zoom\":18,\"width\":672,\"height\":672}",
             id, s_imei, (long)time(NULL), bts);
    LOGI("bts %s\r\n", bts);
    return 0;
}

static void ssid_safe(const char *in, char *out, int out_sz)
{
    int n = 0;

    if (in == NULL) {
        in = "";
    }
    while (*in != '\0' && n + 1 < out_sz) {
        char c = *in++;

        if (c == '"' || c == '\\' || c < 0x20) {
            c = ' ';
        }
        out[n++] = c;
    }
    out[n] = '\0';
}

static int build_wifi_body(char *body, int body_sz, ap_t *aps, int n)
{
    char id[24];
    char macs[1500];
    char mmac[160];
    char ssid[33];
    int i;
    int pos = 0;

    if (n <= 0) {
        return -1;
    }
    macs[0] = '\0';
    for (i = 0; i < n && i < AP_N; i++) {
        int wr = snprintf(macs + pos, sizeof(macs) - (size_t)pos, "%s,%d,|",
                          aps[i].mac, aps[i].rssi);

        if (wr < 0 || pos + wr >= (int)sizeof(macs)) {
            break;
        }
        pos += wr;
    }
    ssid_safe(aps[0].ssid, ssid, (int)sizeof(ssid));
    snprintf(mmac, sizeof(mmac), "%s,%d,%s,0", aps[0].mac, aps[0].rssi, ssid);
    fill_id(id, (int)sizeof(id));
    snprintf(body, (size_t)body_sz,
             "{\"deviceId\":\"%s\",\"imei\":\"%s\",\"accesstype\":1,"
             "\"ctime\":\"%ld\",\"macs\":\"%s\",\"mmac\":\"%s\","
             "\"coor\":\"GCJ02\",\"needRgc\":\"Y\",\"zoom\":18,"
             "\"width\":672,\"height\":672}",
             id, s_imei, (long)time(NULL), macs, mmac);
    return 0;
}

static int parse_wifi_at(const char *rsp, ap_t *aps, int maxn)
{
    const char *p = rsp;
    int n = 0;

    if (rsp == NULL) {
        return 0;
    }
    while (n < maxn && (p = find_ci(p, "+ECWIFISCAN:")) != NULL) {
        const char *q = strchr(p, '(');
        char dump[8];
        char rssi[16];
        char ch[8];

        if (q == NULL) {
            break;
        }
        q++;
        if (!next_tok(&q, dump, (int)sizeof(dump)) ||
            !next_tok(&q, aps[n].ssid, (int)sizeof(aps[n].ssid)) ||
            !next_tok(&q, rssi, (int)sizeof(rssi)) ||
            !next_tok(&q, aps[n].mac, (int)sizeof(aps[n].mac)) ||
            !next_tok(&q, ch, (int)sizeof(ch))) {
            p = q;
            continue;
        }
        if (aps[n].mac[0] == '\0') {
            p = q;
            continue;
        }
        aps[n].rssi = atoi(rssi);
        n++;
        p = q;
    }
    return n;
}

static void sort_aps(ap_t *aps, int n)
{
    int i;
    int j;

    for (i = 0; i < n; i++) {
        for (j = i + 1; j < n; j++) {
            if (aps[j].rssi > aps[i].rssi) {
                ap_t tmp = aps[i];

                aps[i] = aps[j];
                aps[j] = tmp;
            }
        }
    }
}

static int local_wifi_scan(ap_t *aps, int maxn)
{
    wifi_scan_result_t res;
    int n = 0;
    int t;

    if (!s_wifi_ready) {
        if (bk_wifi_init() == BK_OK) {
            s_wifi_ready = 1;
        } else {
            return 0;
        }
    }
    memset(&res, 0, sizeof(res));
    if (bk_wifi_scan_start(NULL) != BK_OK) {
        return 0;
    }
    for (t = 0; t < 15; t++) {
        rtos_delay_milliseconds(300);
        memset(&res, 0, sizeof(res));
        if (bk_wifi_scan_get_result(&res) == BK_OK && res.ap_num > 0) {
            break;
        }
        if (res.aps != NULL) {
            bk_wifi_scan_free_result(&res);
        }
        memset(&res, 0, sizeof(res));
    }
    if (res.aps != NULL) {
        int i;

        for (i = 0; i < res.ap_num && n < maxn; i++) {
            int k;
            int dup = 0;

            snprintf(aps[n].mac, sizeof(aps[n].mac),
                     "%02x:%02x:%02x:%02x:%02x:%02x",
                     res.aps[i].bssid[0], res.aps[i].bssid[1],
                     res.aps[i].bssid[2], res.aps[i].bssid[3],
                     res.aps[i].bssid[4], res.aps[i].bssid[5]);
            for (k = 0; k < n; k++) {
                if (strcmp(aps[k].mac, aps[n].mac) == 0) {
                    dup = 1;
                    if (res.aps[i].rssi > aps[k].rssi) {
                        aps[k].rssi = res.aps[i].rssi;
                    }
                    break;
                }
            }
            if (dup) {
                continue;
            }
            res.aps[i].ssid[WIFI_SSID_STR_LEN - 1] = '\0';
            snprintf(aps[n].ssid, sizeof(aps[n].ssid), "%s", res.aps[i].ssid);
            aps[n].rssi = res.aps[i].rssi;
            n++;
        }
        bk_wifi_scan_free_result(&res);
    }
    return n;
}

static void do_cell(void)
{
    char *rsp;
    char *body;
    int pr;

    if (ppp_pause() != 0) {
        finish(MODE_CELL, 0, 0, 0, 0, "未检测到 4G 模块");
        return;
    }
    rsp = psram_malloc(4096);
    body = psram_malloc(1024);
    if (rsp == NULL || body == NULL) {
        ppp_resume();
        finish(MODE_CELL, 0, 0, 0, 0, "内存不足");
        if (rsp) {
            psram_free(rsp);
        }
        if (body) {
            psram_free(body);
        }
        return;
    }
    ensure_imei();
    (void)bk_modem_at_exchange("AT+ECBCINFO\r\n", rsp, 4096, 20000);
    ppp_resume();
    LOGI("cell at: %.180s\r\n", rsp);
    pr = parse_cell(rsp, body, 1024);
    psram_free(rsp);
    if (pr != 0) {
        finish(MODE_CELL, 0, 0, 0, 0,
               pr == -1 ? "未收到基站信息" : "基站信息解析失败");
        psram_free(body);
        return;
    }
    post_and_finish(MODE_CELL, body);
    psram_free(body);
}

static void do_wifi(void)
{
    char *rsp;
    char *body;
    ap_t aps[AP_N];
    int n = 0;

    memset(aps, 0, sizeof(aps));
    if (ppp_pause() == 0) {
        rsp = psram_malloc(8192);
        if (rsp != NULL) {
            ensure_imei();
            (void)bk_modem_at_exchange("AT+ECWIFISCAN\r\n", rsp, 8192, 20000);
            if (find_ci(rsp, "+ECWIFISCAN:") == NULL) {
                rtos_delay_milliseconds(5000);
                (void)bk_modem_at_exchange("AT+ECWIFISCAN\r\n", rsp, 8192, 20000);
            }
            n = parse_wifi_at(rsp, aps, AP_N);
            LOGI("wifi at aps=%d %.120s\r\n", n, rsp);
            psram_free(rsp);
        }
        ppp_resume();
    }
    if (n <= 0) {
        n = local_wifi_scan(aps, AP_N);
        LOGI("wifi local aps=%d\r\n", n);
    }
    if (n <= 0) {
        finish(MODE_WIFI, 0, 0, 0, 0, "WiFi 扫描无结果");
        return;
    }
    sort_aps(aps, n);
    body = psram_malloc(2048);
    if (body == NULL) {
        finish(MODE_WIFI, 0, 0, 0, 0, "内存不足");
        return;
    }
    if (build_wifi_body(body, 2048, aps, n) != 0) {
        finish(MODE_WIFI, 0, 0, 0, 0, "组装请求失败");
        psram_free(body);
        return;
    }
    post_and_finish(MODE_WIFI, body);
    psram_free(body);
}

static void loc_thread(beken_thread_arg_t arg)
{
    int mode = (int)(uintptr_t)arg;

    if (mode == MODE_CELL) {
        do_cell();
    } else if (mode == MODE_WIFI) {
        do_wifi();
    }
    s_busy = 0;
    rtos_delete_thread(NULL);
}

static void badge_set(int mode, const char *text, uint32_t bg)
{
    if (s_ui[mode].badge == NULL || s_ui[mode].badge_lbl == NULL) {
        return;
    }
    lv_label_set_text(s_ui[mode].badge_lbl, text);
    lv_obj_set_style_bg_color(s_ui[mode].badge, lv_color_hex(bg), 0);
}

static void paint_tab(int mode)
{
    char buf[32];
    fix_t fix;

    if (mode < 0 || mode > MODE_CELL || s_ui[mode].lat == NULL) {
        return;
    }
    if (s_lock != NULL) {
        rtos_lock_mutex(&s_lock);
    }
    fix = s_tab[mode];
    if (s_lock != NULL) {
        rtos_unlock_mutex(&s_lock);
    }
    if (!fix.has) {
        lv_label_set_text(s_ui[mode].lat, "--");
        lv_label_set_text(s_ui[mode].lon, "--");
        if (s_ui[mode].acc != NULL) {
            lv_label_set_text(s_ui[mode].acc, "--");
        }
        lv_label_set_text(s_ui[mode].addr,
                          fix.address[0] != '\0' ? fix.address : "--");
        badge_set(mode, fix.fail ? "定位失败" : "未定位",
                  fix.fail ? COL_FAIL : COL_IDLE);
        return;
    }
    snprintf(buf, sizeof(buf), "%.6f", fix.lat);
    lv_label_set_text(s_ui[mode].lat, buf);
    snprintf(buf, sizeof(buf), "%.6f", fix.lon);
    lv_label_set_text(s_ui[mode].lon, buf);
    if (s_ui[mode].acc != NULL) {
        if (fix.acc > 0.0) {
            snprintf(buf, sizeof(buf), "%d m", (int)fix.acc);
        } else {
            snprintf(buf, sizeof(buf), "--");
        }
        lv_label_set_text(s_ui[mode].acc, buf);
    }
    lv_label_set_text(s_ui[mode].addr,
                      fix.address[0] != '\0' ? fix.address : "--");
    badge_set(mode, "已定位", COL_OK);
}

static void map_kick(void);

static void on_timer(lv_timer_t *t)
{
    int seq;
    int mode;

    (void)t;
    if (s_lock != NULL) {
        rtos_lock_mutex(&s_lock);
    }
    seq = s_seq;
    mode = s_last_mode;
    if (s_lock != NULL) {
        rtos_unlock_mutex(&s_lock);
    }
    if (seq != s_seen && s_scr != NULL) {
        s_seen = seq;
        paint_tab(mode);
    }
    if (s_map_seq != s_map_seen && s_map_img != NULL && s_map_status != NULL) {
        char zbuf[16];

        s_map_seen = s_map_seq;
        snprintf(zbuf, sizeof(zbuf), "缩放 %d", s_zoom);
        if (s_zoom_lbl != NULL) {
            lv_label_set_text(s_zoom_lbl, zbuf);
        }
        if (s_map_ok && s_map_dsc.data != NULL && s_zoom == s_map_job_zoom) {
            lv_image_cache_drop(&s_map_dsc);
            lv_image_set_src(s_map_img, &s_map_dsc);
            lv_obj_remove_flag(s_map_img, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(s_map_status, LV_OBJ_FLAG_HIDDEN);
        } else if (!s_map_ok) {
            lv_obj_add_flag(s_map_img, LV_OBJ_FLAG_HIDDEN);
            lv_label_set_text(s_map_status,
                              s_map_err[0] != '\0' ? s_map_err : "地图下载失败");
            lv_obj_remove_flag(s_map_status, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void map_zoom_text(void)
{
    char buf[16];

    if (s_zoom_lbl == NULL) {
        return;
    }
    snprintf(buf, sizeof(buf), "缩放 %d", s_zoom);
    lv_label_set_text(s_zoom_lbl, buf);
}

static void map_kick(void)
{
    beken_thread_t th = NULL;
    fix_t fix;

    if (s_map_busy || s_scr == NULL || s_map_mode < 0 || s_map_mode > MODE_CELL) {
        return;
    }
    if (s_lock != NULL) {
        rtos_lock_mutex(&s_lock);
    }
    fix = s_tab[s_map_mode];
    if (s_lock != NULL) {
        rtos_unlock_mutex(&s_lock);
    }
    if (!fix.has) {
        s_map_job_zoom = s_zoom;
        return;
    }
    s_map_job_zoom = s_zoom;
    s_map_job_lat = fix.lat;
    s_map_job_lon = fix.lon;
    s_map_busy = 1;
    if (s_map_img != NULL) {
        lv_image_cache_drop(&s_map_dsc);
        lv_image_set_src(s_map_img, NULL);
        lv_obj_add_flag(s_map_img, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_map_status != NULL) {
        lv_label_set_text(s_map_status, "加载中");
        lv_obj_remove_flag(s_map_status, LV_OBJ_FLAG_HIDDEN);
    }
    if (rtos_create_psram_thread(&th, 5, "xzh_map", map_thread, 48 * 1024,
                                 NULL) != BK_OK) {
        s_map_busy = 0;
        if (s_map_status != NULL) {
            lv_label_set_text(s_map_status, "地图下载失败");
        }
    }
}

static void kick(int mode)
{
    beken_thread_t th = NULL;

    if (s_busy || s_scr == NULL) {
        return;
    }
    s_busy = 1;
    badge_set(mode, "定位中", COL_WAIT);
    if (s_ui[mode].addr != NULL) {
        lv_label_set_text(s_ui[mode].addr, "定位中");
    }
    if (rtos_create_psram_thread(&th, 5, "xzh_loc", loc_thread, 8192,
                                 (void *)(uintptr_t)mode) != BK_OK) {
        s_busy = 0;
        finish(mode, 0, 0, 0, 0, "定位失败");
    }
}

static void on_fetch(lv_event_t *e)
{
    int mode = (int)(uintptr_t)lv_event_get_user_data(e);

    kick(mode);
}

static void on_map(lv_event_t *e)
{
    int mode = (int)(uintptr_t)lv_event_get_user_data(e);
    fix_t fix;

    if (s_lock != NULL) {
        rtos_lock_mutex(&s_lock);
    }
    fix = s_tab[mode];
    if (s_lock != NULL) {
        rtos_unlock_mutex(&s_lock);
    }
    if (!fix.has) {
        if (s_ui[mode].addr != NULL) {
            lv_label_set_text(s_ui[mode].addr, "请先获取定位");
        }
        return;
    }
    s_map_mode = mode;
    s_zoom = MAP_ZOOM_MAX;
    map_zoom_text();
    lv_obj_remove_flag(s_map, LV_OBJ_FLAG_HIDDEN);
    map_kick();
}

static void on_zoom_out(lv_event_t *e)
{
    (void)e;
    if (s_map_busy || s_zoom <= MAP_ZOOM_MIN) {
        return;
    }
    s_zoom--;
    map_zoom_text();
    map_kick();
}

static void on_zoom_in(lv_event_t *e)
{
    (void)e;
    if (s_map_busy || s_zoom >= MAP_ZOOM_MAX) {
        return;
    }
    s_zoom++;
    map_zoom_text();
    map_kick();
}

static void on_map_back(lv_event_t *e)
{
    (void)e;
    if (s_map != NULL) {
        lv_obj_add_flag(s_map, LV_OBJ_FLAG_HIDDEN);
    }
}

static void on_back(lv_event_t *e)
{
    (void)e;
    xzh_loc_close();
    xzh_home_show();
}

static lv_obj_t *add_row(lv_obj_t *parent, const char *name, lv_obj_t **value,
                         int is_addr)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_t *l;
    lv_obj_t *v;

    chrome(row);
    lv_obj_set_width(row, LV_PCT(100));
    lv_obj_set_height(row, is_addr ? LV_SIZE_CONTENT : 48);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    l = lv_label_create(row);
    style_zh(l, COL_SUB);
    lv_label_set_text(l, name);
    v = lv_label_create(row);
    if (is_addr) {
        style_zh(v, COL_TEXT);
        lv_obj_set_width(v, 420);
        lv_label_set_long_mode(v, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(v, LV_TEXT_ALIGN_RIGHT, 0);
    } else {
        style_num(v);
    }
    lv_label_set_text(v, "--");
    *value = v;
    return row;
}

static void add_badge(lv_obj_t *row, int mode)
{
    lv_obj_t *box = lv_obj_create(row);
    lv_obj_t *lbl;

    lv_obj_set_size(box, LV_SIZE_CONTENT, 36);
    lv_obj_set_style_bg_color(box, lv_color_hex(COL_IDLE), 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(box, 18, 0);
    lv_obj_set_style_border_width(box, 0, 0);
    lv_obj_set_style_pad_hor(box, 14, 0);
    lv_obj_set_style_pad_ver(box, 4, 0);
    lv_obj_set_style_shadow_width(box, 0, 0);
    lbl = lv_label_create(box);
    style_zh(lbl, COL_TEXT);
    lv_label_set_text(lbl, "未定位");
    lv_obj_center(lbl);
    s_ui[mode].badge = box;
    s_ui[mode].badge_lbl = lbl;
}

static lv_obj_t *add_fetch(lv_obj_t *parent, int mode)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_t *lbl;

    lv_obj_set_width(btn, LV_PCT(100));
    lv_obj_set_height(btn, 64);
    lv_obj_set_style_bg_color(btn, lv_color_hex(COL_BTN), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(btn, 12, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_add_event_cb(btn, on_fetch, LV_EVENT_CLICKED, (void *)(uintptr_t)mode);
    lbl = lv_label_create(btn);
    style_zh(lbl, COL_TEXT);
    lv_label_set_text(lbl, "获取定位");
    lv_obj_center(lbl);
    return btn;
}

static void add_map_row(lv_obj_t *parent, int mode)
{
    lv_obj_t *row = lv_button_create(parent);
    lv_obj_t *l;
    lv_obj_t *r;

    lv_obj_set_width(row, LV_PCT(100));
    lv_obj_set_height(row, 64);
    lv_obj_set_style_bg_color(row, lv_color_hex(COL_MAP), 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(row, 12, 0);
    lv_obj_set_style_shadow_width(row, 0, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_add_event_cb(row, on_map, LV_EVENT_CLICKED, (void *)(uintptr_t)mode);
    l = lv_label_create(row);
    style_zh(l, COL_TEXT);
    lv_label_set_text(l, "地图");
    lv_obj_align(l, LV_ALIGN_LEFT_MID, 16, 0);
    r = lv_label_create(row);
    style_zh(r, COL_SUB);
    lv_label_set_text(r, "查看 >");
    lv_obj_align(r, LV_ALIGN_RIGHT_MID, -16, 0);
}

static void build_net_tab(lv_obj_t *tab, int mode, const char *title)
{
    lv_obj_t *card;
    lv_obj_t *head;

    lv_obj_set_style_pad_all(tab, 24, 0);
    lv_obj_set_style_pad_row(tab, 16, 0);
    lv_obj_set_flex_flow(tab, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_bg_color(tab, lv_color_hex(COL_BG), 0);
    lv_obj_set_style_bg_opa(tab, LV_OPA_COVER, 0);

    card = lv_obj_create(tab);
    lv_obj_set_width(card, LV_PCT(100));
    lv_obj_set_height(card, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(card, lv_color_hex(COL_CARD), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 18, 0);
    lv_obj_set_style_border_width(card, 0, 0);
    lv_obj_set_style_pad_all(card, 24, 0);
    lv_obj_set_style_pad_row(card, 8, 0);
    lv_obj_set_style_shadow_width(card, 0, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);

    head = lv_obj_create(card);
    chrome(head);
    lv_obj_set_width(head, LV_PCT(100));
    lv_obj_set_height(head, 48);
    lv_obj_set_flex_flow(head, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(head, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    {
        lv_obj_t *t = lv_label_create(head);

        style_zh(t, COL_TEXT);
        lv_label_set_text(t, title);
    }
    add_badge(head, mode);
    add_row(card, "纬度", &s_ui[mode].lat, 0);
    add_row(card, "经度", &s_ui[mode].lon, 0);
    add_row(card, "精度", &s_ui[mode].acc, 0);
    add_row(card, "地址", &s_ui[mode].addr, 1);
    add_fetch(card, mode);
    add_map_row(tab, mode);
    paint_tab(mode);
}

static lv_obj_t *map_tool_btn(lv_obj_t *parent, const char *text, uint32_t bg,
                              lv_event_cb_t cb, lv_obj_t **lbl_out)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_t *lbl;

    lv_obj_set_height(btn, 48);
    lv_obj_set_width(btn, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(btn, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(btn, 16, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_pad_hor(btn, 16, 0);
    if (cb != NULL) {
        lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    }
    lbl = lv_label_create(btn);
    style_zh(lbl, COL_TEXT);
    lv_label_set_text(lbl, text);
    lv_obj_center(lbl);
    if (lbl_out != NULL) {
        *lbl_out = lbl;
    }
    return btn;
}

static void build_map_layer(void)
{
    lv_obj_t *back;
    lv_obj_t *bl;
    lv_obj_t *title;
    lv_obj_t *tools;
    lv_obj_t *stage;

    s_map = lv_obj_create(s_scr);
    lv_obj_set_size(s_map, PANEL_W, PANEL_H);
    lv_obj_set_style_bg_color(s_map, lv_color_hex(COL_BG), 0);
    lv_obj_set_style_bg_opa(s_map, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_map, 0, 0);
    lv_obj_set_style_pad_all(s_map, 0, 0);
    lv_obj_remove_flag(s_map, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_map, LV_OBJ_FLAG_HIDDEN);

    back = lv_button_create(s_map);
    lv_obj_set_size(back, 72, 72);
    lv_obj_align(back, LV_ALIGN_TOP_LEFT, 16, 12);
    lv_obj_set_style_bg_opa(back, LV_OPA_TRANSP, 0);
    lv_obj_set_style_shadow_width(back, 0, 0);
    lv_obj_set_style_border_width(back, 0, 0);
    lv_obj_add_event_cb(back, on_map_back, LV_EVENT_CLICKED, NULL);
    bl = lv_label_create(back);
    lv_obj_set_style_text_font(bl, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(bl, lv_color_white(), 0);
    lv_label_set_text(bl, LV_SYMBOL_LEFT);
    lv_obj_center(bl);

    title = lv_label_create(s_map);
    style_zh(title, COL_TEXT);
    lv_label_set_text(title, "地图");
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 104, 28);

    tools = lv_obj_create(s_map);
    chrome(tools);
    lv_obj_set_size(tools, 672, 56);
    lv_obj_align(tools, LV_ALIGN_TOP_MID, 0, HEADER_H + 8);
    lv_obj_set_flex_flow(tools, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(tools, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(tools, 12, 0);
    lv_obj_remove_flag(tools, LV_OBJ_FLAG_SCROLLABLE);
    map_tool_btn(tools, "缩放 18", 0x4B5563, NULL, &s_zoom_lbl);
    map_tool_btn(tools, "缩小", 0x4B5563, on_zoom_out, NULL);
    map_tool_btn(tools, "放大", 0x3B82F6, on_zoom_in, NULL);

    stage = lv_obj_create(s_map);
    lv_obj_set_size(stage, MAP_STAGE, MAP_STAGE);
    lv_obj_align(stage, LV_ALIGN_TOP_MID, 0, HEADER_H + 80);
    lv_obj_set_style_bg_color(stage, lv_color_hex(COL_CARD), 0);
    lv_obj_set_style_bg_opa(stage, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(stage, 16, 0);
    lv_obj_set_style_border_width(stage, 0, 0);
    lv_obj_set_style_clip_corner(stage, true, 0);
    lv_obj_set_style_shadow_width(stage, 0, 0);
    lv_obj_remove_flag(stage, LV_OBJ_FLAG_SCROLLABLE);

    s_map_img = lv_image_create(stage);
    lv_obj_set_size(s_map_img, MAP_STAGE, MAP_STAGE);
    lv_image_set_inner_align(s_map_img, LV_IMAGE_ALIGN_CONTAIN);
    lv_obj_center(s_map_img);
    lv_obj_add_flag(s_map_img, LV_OBJ_FLAG_HIDDEN);

    s_map_status = lv_label_create(stage);
    style_zh(s_map_status, COL_TEXT);
    lv_obj_set_width(s_map_status, MAP_STAGE - 40);
    lv_obj_set_style_text_align(s_map_status, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(s_map_status, LV_LABEL_LONG_WRAP);
    lv_label_set_text(s_map_status, "加载中");
    lv_obj_center(s_map_status);
}

void xzh_loc_close(void)
{
    if (s_timer != NULL) {
        lv_timer_delete(s_timer);
        s_timer = NULL;
    }
    if (s_scr != NULL) {
        lv_obj_t *scr = s_scr;

        if (s_map_img != NULL) {
            lv_image_set_src(s_map_img, NULL);
        }
        s_scr = NULL;
        s_map = NULL;
        s_map_img = NULL;
        s_map_status = NULL;
        s_zoom_lbl = NULL;
        memset(s_ui, 0, sizeof(s_ui));
        lv_obj_delete(scr);
    }
}

void xzh_loc_open(void)
{
    lv_obj_t *h;
    lv_obj_t *btn;
    lv_obj_t *lbl;
    lv_obj_t *tv;
    lv_obj_t *bar;
    lv_obj_t *tab;

    xzh_loc_close();
    if (s_lock == NULL && rtos_init_mutex(&s_lock) != kNoErr) {
        s_lock = NULL;
    }
    s_scr = lv_obj_create(NULL);
    chrome(s_scr);
    lv_obj_set_size(s_scr, PANEL_W, PANEL_H);
    lv_obj_set_style_bg_color(s_scr, lv_color_hex(COL_BG), 0);
    lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_scr, LV_OBJ_FLAG_SCROLLABLE);

    h = lv_obj_create(s_scr);
    chrome(h);
    lv_obj_set_size(h, PANEL_W, HEADER_H);
    lv_obj_set_pos(h, 0, 0);

    btn = lv_button_create(h);
    lv_obj_set_size(btn, 72, 72);
    lv_obj_align(btn, LV_ALIGN_LEFT_MID, 16, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_TRANSP, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_add_event_cb(btn, on_back, LV_EVENT_CLICKED, NULL);
    lbl = lv_label_create(btn);
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(lbl, lv_color_white(), 0);
    lv_label_set_text(lbl, LV_SYMBOL_LEFT);
    lv_obj_center(lbl);

    lbl = lv_label_create(h);
    style_zh(lbl, COL_TEXT);
    lv_label_set_text(lbl, "定位");
    lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 104, 0);

    tv = lv_tabview_create(s_scr);
    lv_obj_set_size(tv, PANEL_W, PANEL_H - HEADER_H);
    lv_obj_set_pos(tv, 0, HEADER_H);
    lv_tabview_set_tab_bar_position(tv, LV_DIR_TOP);
    lv_tabview_set_tab_bar_size(tv, TAB_BAR_H);
    lv_obj_set_style_bg_color(tv, lv_color_hex(COL_BG), 0);
    lv_obj_set_style_bg_opa(tv, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(tv, 0, 0);
    bar = lv_tabview_get_tab_bar(tv);
    lv_obj_set_style_bg_color(bar, lv_color_hex(0x1B2030), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(bar, lv_color_hex(COL_TEXT), 0);
    lv_obj_set_style_text_font(bar, xzh_font_zh(), 0);
    lv_obj_set_style_bg_color(bar, lv_color_hex(COL_TAB),
                              LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_text_color(bar, lv_color_white(),
                                LV_PART_ITEMS | LV_STATE_CHECKED);

    tab = lv_tabview_add_tab(tv, "WIFI定位");
    build_net_tab(tab, MODE_WIFI, "WiFi 定位");
    tab = lv_tabview_add_tab(tv, "基站定位");
    build_net_tab(tab, MODE_CELL, "基站定位");

    build_map_layer();
    s_seen = s_seq - 1;
    s_timer = lv_timer_create(on_timer, 300, NULL);
    lv_screen_load(s_scr);
}
