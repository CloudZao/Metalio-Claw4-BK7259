/*
 * Page-2 天气. Same endpoint as the ESP32 weather screen:
 *   http://claw.cloudzao.cn/api/v1/weather/district?dataType=all&districtId=
 * Default district is 440306 (宝安), the ESP default. The full province
 * picker is not ported. GPIO47 is not touched.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lvgl.h"
#include "xzh_weather.h"
#include "xzh_home.h"
#include "xzh_font.h"

#include "os/os.h"
#include "os/mem.h"
#include <components/webclient.h>
#include "cJSON.h"

#define BODY_MAX (64 * 1024)
#define DAY_N 5
#define WX_URL \
    "http://claw.cloudzao.cn/api/v1/weather/district?dataType=all&districtId=440306"

typedef struct {
    char week[16];
    char text[24];
    int lo;
    int hi;
} day_t;

typedef struct {
    int ok;
    char err[48];
    char place[96];
    char text[32];
    int temp;
    int feel;
    int rh;
    int aqi;
    int pm25;
    int pres;
    int uvi;
    char wind[64];
    int nday;
    day_t day[DAY_N];
} snap_t;

static lv_obj_t *s_scr;
static lv_obj_t *s_status;
static lv_obj_t *s_place;
static lv_obj_t *s_temp;
static lv_obj_t *s_feel;
static lv_obj_t *s_wind;
static lv_obj_t *s_detail;
static lv_obj_t *s_days[DAY_N];
static lv_timer_t *s_timer;
static snap_t s_snap;
static volatile int s_seq;
static int s_seen;
static volatile int s_busy;
static volatile int s_alive;
static int s_want;

static void jstr(cJSON *obj, const char *key, char *dst, int n)
{
    cJSON *it = cJSON_GetObjectItem(obj, key);

    dst[0] = '\0';
    if (cJSON_IsString(it) && it->valuestring != NULL) {
        snprintf(dst, (size_t)n, "%s", it->valuestring);
    }
}

static int jint(cJSON *obj, const char *key)
{
    cJSON *it = cJSON_GetObjectItem(obj, key);

    if (cJSON_IsNumber(it)) {
        return (int)it->valuedouble;
    }
    if (cJSON_IsString(it) && it->valuestring != NULL) {
        return atoi(it->valuestring);
    }
    return 0;
}

static int code_ok(cJSON *code)
{
    if (cJSON_IsNumber(code) && code->valuedouble == 0.0) {
        return 1;
    }
    if (cJSON_IsString(code) && code->valuestring != NULL &&
        strcmp(code->valuestring, "0") == 0) {
        return 1;
    }
    return 0;
}

static int http_get(const char *url, char *buf, int cap)
{
    struct webclient_session *ss;
    int status;
    int total = 0;
    int clen = -1;

    ss = webclient_session_create(2048);
    if (ss == NULL) {
        return -1;
    }
    webclient_header_fields_add(ss, "Accept: application/json\r\n");
    webclient_header_fields_add(ss, "Connection: close\r\n");
    status = webclient_get(ss, url);
    if (status == 200) {
        clen = webclient_content_length_get(ss);
    }
    while (status == 200 && total < cap - 1) {
        int n = webclient_read(ss, buf + total, (size_t)(cap - 1 - total));

        if (n <= 0) {
            break;
        }
        total += n;
        if (clen > 0 && total >= clen) {
            break;
        }
    }
    webclient_close(ss);
    buf[total] = '\0';
    if (status != 200) {
        return status > 0 ? status : -1;
    }
    return total > 0 ? 200 : -1;
}

static void parse_body(const char *body, snap_t *out)
{
    cJSON *root;
    cJSON *code;
    cJSON *data;
    cJSON *days;
    char province[32];
    char city[32];
    char district[32];
    char wind_dir[24];
    char wind_class[24];
    int n;
    int i;
    int start;

    memset(out, 0, sizeof(*out));
    root = cJSON_Parse(body);
    if (root == NULL) {
        snprintf(out->err, sizeof(out->err), "响应解析失败");
        return;
    }
    code = cJSON_GetObjectItem(root, "code");
    data = cJSON_GetObjectItem(root, "data");
    if (!code_ok(code) || !cJSON_IsObject(data)) {
        snprintf(out->err, sizeof(out->err), "天气服务拒绝");
        cJSON_Delete(root);
        return;
    }
    jstr(data, "province", province, sizeof(province));
    jstr(data, "city", city, sizeof(city));
    jstr(data, "district", district, sizeof(district));
    snprintf(out->place, sizeof(out->place), "%s %s %s", province, city, district);
    jstr(data, "text", out->text, sizeof(out->text));
    out->temp = jint(data, "temp");
    out->feel = jint(data, "feelsLike");
    out->rh = jint(data, "rh");
    out->aqi = jint(data, "aqi");
    out->pm25 = jint(data, "pm25");
    out->pres = jint(data, "pressure");
    out->uvi = jint(data, "uvi");
    jstr(data, "windDir", wind_dir, sizeof(wind_dir));
    jstr(data, "windClass", wind_class, sizeof(wind_class));
    snprintf(out->wind, sizeof(out->wind), "%s %s  风向角 %d°",
             wind_dir, wind_class, jint(data, "windAngle"));

    days = cJSON_GetObjectItem(data, "forecasts");
    n = cJSON_IsArray(days) ? cJSON_GetArraySize(days) : 0;
    start = n > 1 ? 1 : 0;
    for (i = start; i < n && out->nday < DAY_N; i++) {
        cJSON *item = cJSON_GetArrayItem(days, i);
        day_t *d;

        if (!cJSON_IsObject(item)) {
            continue;
        }
        d = &out->day[out->nday++];
        jstr(item, "week", d->week, sizeof(d->week));
        jstr(item, "textDay", d->text, sizeof(d->text));
        d->hi = jint(item, "high");
        d->lo = jint(item, "low");
    }
    if (out->text[0] == '\0' && out->nday == 0) {
        snprintf(out->err, sizeof(out->err), "没有天气数据");
    } else {
        out->ok = 1;
    }
    cJSON_Delete(root);
}

static void wx_thread(void *arg)
{
    char *body;
    snap_t snap;
    int status;

    (void)arg;
    memset(&snap, 0, sizeof(snap));
    body = psram_malloc(BODY_MAX);
    if (body == NULL) {
        snprintf(snap.err, sizeof(snap.err), "内存不足");
    } else {
        status = http_get(WX_URL, body, BODY_MAX);
        if (status != 200) {
            if (status < 0) {
                snprintf(snap.err, sizeof(snap.err), "网络不可用");
            } else {
                snprintf(snap.err, sizeof(snap.err), "HTTP %d", status);
            }
        } else {
            parse_body(body, &snap);
        }
        psram_free(body);
    }
    s_snap = snap;
    __sync_synchronize();
    if (s_alive) {
        s_seq++;
    }
    s_busy = 0;
    rtos_delete_thread(NULL);
}

static int kick(void)
{
    beken_thread_t th = NULL;

    if (s_busy) {
        return -1;
    }
    s_busy = 1;
    if (rtos_create_psram_thread(&th, 5, "xzh_wth", wx_thread, 16 * 1024, NULL) != BK_OK) {
        s_busy = 0;
        return -1;
    }
    return 0;
}

static void paint(const snap_t *s)
{
    char buf[96];
    int i;

    if (s_status == NULL) {
        return;
    }
    if (!s->ok) {
        lv_label_set_text(s_status, s->err[0] ? s->err : "获取失败");
        return;
    }
    lv_label_set_text(s_status, "已更新");
    lv_label_set_text(s_place, s->place);
    snprintf(buf, sizeof(buf), "%d°  %s", s->temp, s->text);
    lv_label_set_text(s_temp, buf);
    snprintf(buf, sizeof(buf), "体感 %d°   湿度 %d%%", s->feel, s->rh);
    lv_label_set_text(s_feel, buf);
    lv_label_set_text(s_wind, s->wind);
    snprintf(buf, sizeof(buf), "AQI %d    PM2.5 %d\n气压 %d hPa    紫外线 %d",
             s->aqi, s->pm25, s->pres, s->uvi);
    lv_label_set_text(s_detail, buf);
    for (i = 0; i < DAY_N; i++) {
        if (i < s->nday) {
            snprintf(buf, sizeof(buf), "%s   %s   %d~%d°",
                     s->day[i].week, s->day[i].text, s->day[i].lo, s->day[i].hi);
            lv_label_set_text(s_days[i], buf);
            lv_obj_remove_flag(s_days[i], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_days[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void on_tick(lv_timer_t *t)
{
    int seq;

    (void)t;
    if (s_status == NULL) {
        return;
    }
    seq = s_seq;
    __sync_synchronize();
    if (seq != s_seen) {
        s_seen = seq;
        s_want = 0;
        paint(&s_snap);
        return;
    }
    if (s_want && !s_busy) {
        (void)kick();
    }
}

static void on_refresh(lv_event_t *e)
{
    (void)e;
    s_want = 1;
    if (s_status != NULL) {
        lv_label_set_text(s_status, "正在获取");
    }
    (void)kick();
}

static void on_back(lv_event_t *e)
{
    (void)e;
    xzh_weather_close();
    xzh_home_show();
}

static lv_obj_t *zh_label(lv_obj_t *parent, const char *text, uint32_t color)
{
    lv_obj_t *lbl = lv_label_create(parent);

    lv_label_set_text(lbl, text);
    lv_obj_set_width(lbl, 640);
    lv_obj_set_style_text_font(lbl, xzh_font_zh(), LV_PART_MAIN);
    lv_obj_set_style_text_color(lbl, lv_color_hex(color), LV_PART_MAIN);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
    return lbl;
}

void xzh_weather_close(void)
{
    s_alive = 0;
    s_want = 0;
    if (s_timer != NULL) {
        lv_timer_delete(s_timer);
        s_timer = NULL;
    }
    if (s_scr != NULL) {
        lv_obj_t *scr = s_scr;

        s_scr = NULL;
        s_status = NULL;
        s_place = NULL;
        s_temp = NULL;
        s_feel = NULL;
        s_wind = NULL;
        s_detail = NULL;
        lv_obj_delete(scr);
    }
}

void xzh_weather_open(void)
{
    lv_obj_t *back;
    lv_obj_t *title;
    lv_obj_t *btn;
    lv_obj_t *lbl;
    lv_obj_t *list;
    int i;

    xzh_weather_close();
    s_alive = 1;
    s_scr = lv_obj_create(NULL);
    lv_obj_remove_flag(s_scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_scr, lv_color_hex(0x0E1116), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_scr, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_scr, 0, LV_PART_MAIN);

    back = lv_button_create(s_scr);
    lv_obj_set_size(back, 72, 72);
    lv_obj_set_pos(back, 16, 8);
    lv_obj_set_style_bg_opa(back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_shadow_width(back, 0, LV_PART_MAIN);
    lv_obj_add_event_cb(back, on_back, LV_EVENT_CLICKED, NULL);
    lbl = lv_label_create(back);
    lv_label_set_text(lbl, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_24, LV_PART_MAIN);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xFFFFFF), LV_PART_MAIN);
    lv_obj_center(lbl);

    title = lv_label_create(s_scr);
    lv_label_set_text(title, "天气");
    lv_obj_set_style_text_font(title, xzh_font_zh(), LV_PART_MAIN);
    lv_obj_set_style_text_color(title, lv_color_hex(0xFFFFFF), LV_PART_MAIN);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 24);

    btn = lv_button_create(s_scr);
    lv_obj_set_size(btn, 120, 56);
    lv_obj_align(btn, LV_ALIGN_TOP_RIGHT, -24, 16);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x1B2030), LV_PART_MAIN);
    lv_obj_set_style_radius(btn, 16, LV_PART_MAIN);
    lv_obj_set_style_shadow_width(btn, 0, LV_PART_MAIN);
    lv_obj_add_event_cb(btn, on_refresh, LV_EVENT_CLICKED, NULL);
    lbl = lv_label_create(btn);
    lv_label_set_text(lbl, "刷新");
    lv_obj_set_style_text_font(lbl, xzh_font_zh(), LV_PART_MAIN);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0x60A5FA), LV_PART_MAIN);
    lv_obj_center(lbl);

    list = lv_obj_create(s_scr);
    lv_obj_set_size(list, 680, 600);
    lv_obj_set_pos(list, 20, 100);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(list, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(list, 8, LV_PART_MAIN);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(list, 10, LV_PART_MAIN);

    s_status = zh_label(list, "正在获取 宝安", 0x9AA3B2);
    s_place = zh_label(list, "广东 深圳 宝安", 0xFFFFFF);
    s_temp = zh_label(list, "--°", 0x60A5FA);
    s_feel = zh_label(list, "体感 --   湿度 --", 0x9AA3B2);
    s_wind = zh_label(list, "", 0x9AA3B2);
    zh_label(list, "实况详情", 0xFFFFFF);
    s_detail = zh_label(list, "AQI --    PM2.5 --\n气压 --    紫外线 --", 0xC7CDD9);
    zh_label(list, "预报", 0xFFFFFF);
    for (i = 0; i < DAY_N; i++) {
        s_days[i] = zh_label(list, "", 0xC7CDD9);
        lv_obj_add_flag(s_days[i], LV_OBJ_FLAG_HIDDEN);
    }

    lv_screen_load(s_scr);
    s_timer = lv_timer_create(on_tick, 200, NULL);
    if (s_snap.ok) {
        paint(&s_snap);
        s_seen = s_seq;
    }
    s_want = 1;
    (void)kick();
}
