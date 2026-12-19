/*
 * Page-3 录音. Matched to the ESP32 recording screen:
 * tab 录音 / 列表, Ogg Opus to /sd0/recordings, play and delete.
 * Cloud ASR is not wired. GPIO47 is never driven. KWS is paused
 * while this page owns the BH1098 I2S mic.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <fcntl.h>

#include "lvgl.h"
#include "xzh_rec.h"
#include "xzh_home.h"
#include "xzh_font.h"
#include "xzh_audio.h"
#include "xzh_kws.h"
#include "xzh_factory.h"

#include "os/os.h"
#include "os/mem.h"
#include "bk_posix.h"
#include <components/log.h>
#include <modules/wifi.h>
#include <modules/opus.h>
#include <modules/opus_defines.h>

#define TAG "xzh_rec"
#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)

#define PANEL_W     720
#define PANEL_H     720
#define HEADER_H    90
#define TAB_BAR_H   64
#define BACK_SZ     72
#define REC_DIR     "/sd0/recordings"
#define REC_RATE    16000
#define REC_FRAME_MS 60
#define REC_SAMPLES (REC_RATE * REC_FRAME_MS / 1000)
#define REC_GRANULE (48000 * REC_FRAME_MS / 1000)
#define REC_MAX_SEC (30 * 60)
#define REC_MIN_MS  300
#define REC_MAX_N   80
#define REC_NAME    96
#define REC_PATH    160
#define REC_PKT     400
#define REC_OGG     1024
#define OGG_SERIAL  0x4F505553u
/* Opus encode/decode overflows a 24 KB task stack (UsageFault STKOF
 * on xzh_rec right after voice open). Chat worker uses 32 KB. */
#define REC_STACK   (32 * 1024)
#define PLAY_STACK  (32 * 1024)

#define COL_BG      0x0E1116
#define COL_TAB     0x12151C
#define COL_TEXT    0xFFFFFF
#define COL_SUB     0x9AA3B2
#define COL_ACCENT  0x3B82F6
#define COL_REC     0xDC2626
#define COL_CARD    0x1B2030
#define COL_DANGER  0xEF4444

enum {
    ST_IDLE = 0,
    ST_REC,
    ST_SAVE,
    ST_PLAY,
};

typedef struct {
    char name[REC_NAME];
    char path[REC_PATH];
    int dur_sec;
    uint32_t size;
    int opus;
} rec_file_t;

static lv_obj_t *s_scr;
static lv_obj_t *s_tabview;
static lv_obj_t *s_timer_lbl;
static lv_obj_t *s_status;
static lv_obj_t *s_rec_btn;
static lv_obj_t *s_rec_btn_lbl;
static lv_obj_t *s_list_scroll;
static lv_obj_t *s_list_empty;
static lv_obj_t *s_list_status;
static lv_obj_t *s_detail;
static lv_obj_t *s_detail_title;
static lv_obj_t *s_detail_meta;
static lv_obj_t *s_detail_play_lbl;
static lv_obj_t *s_detail_st;
static lv_timer_t *s_tick;

static volatile int s_page;
static volatile int s_state;
static volatile int s_stop_rec;
static volatile int s_stop_play;
static volatile uint32_t s_rec_t0;
static volatile uint32_t s_rec_frames;
static volatile int s_list_dirty;
static beken_thread_t s_rec_th;
static beken_thread_t s_play_th;
static rec_file_t *s_files;
static int16_t *s_pcm;
static uint8_t *s_pkt;
static uint8_t *s_ogg_page;
static uint32_t *s_ogg_crc;
static void *s_heap;
static int s_nfile;
static int s_detail_idx = -1;
static char s_status_txt[96];
static char s_list_txt[96];
static char s_detail_txt[96];
static char s_play_path[REC_PATH];
static int s_ogg_crc_ok;

static void rebuild_list(void);
static void update_rec_btn(void);
static void hide_detail(void);

static int rec_mem_ensure(void)
{
    if (s_heap != NULL) {
        return 1;
    }
    s_heap = psram_malloc(sizeof(rec_file_t) * REC_MAX_N +
                          REC_SAMPLES * sizeof(int16_t) + REC_PKT + REC_OGG +
                          256 * sizeof(uint32_t) + 32);
    if (s_heap == NULL) {
        return 0;
    }
    memset(s_heap, 0, sizeof(rec_file_t) * REC_MAX_N +
           REC_SAMPLES * sizeof(int16_t) + REC_PKT + REC_OGG +
           256 * sizeof(uint32_t) + 32);
    s_files = (rec_file_t *)s_heap;
    s_pcm = (int16_t *)(s_files + REC_MAX_N);
    s_pkt = (uint8_t *)(s_pcm + REC_SAMPLES);
    s_ogg_page = s_pkt + REC_PKT;
    s_ogg_crc = (uint32_t *)(s_ogg_page + REC_OGG);
    s_ogg_crc_ok = 0;
    return 1;
}

static void rec_mem_free(void)
{
    s_files = NULL;
    s_pcm = NULL;
    s_pkt = NULL;
    s_ogg_page = NULL;
    s_ogg_crc = NULL;
    s_ogg_crc_ok = 0;
    if (s_heap != NULL) {
        psram_free(s_heap);
        s_heap = NULL;
    }
}

static void style_zh(lv_obj_t *obj, uint32_t color)
{
    lv_obj_set_style_text_font(obj, xzh_font_zh(), 0);
    lv_obj_set_style_text_color(obj, lv_color_hex(color), 0);
}

static void chrome(lv_obj_t *obj)
{
    lv_obj_set_style_border_width(obj, 0, 0);
    lv_obj_set_style_pad_all(obj, 0, 0);
    lv_obj_set_style_radius(obj, 0, 0);
    lv_obj_set_style_shadow_width(obj, 0, 0);
}

static void fmt_timer(char *buf, size_t n, int sec)
{
    if (sec < 0) {
        sec = 0;
    }
    snprintf(buf, n, "%02d:%02d", sec / 60, sec % 60);
}

static void fmt_size(char *buf, size_t n, uint32_t bytes)
{
    if (bytes >= 1024u * 1024u) {
        unsigned whole = bytes / (1024u * 1024u);
        unsigned frac = (bytes % (1024u * 1024u)) / (10u * 1024u);

        snprintf(buf, n, "%u.%02u MB", whole, frac);
    } else if (bytes >= 1024u) {
        unsigned whole = bytes / 1024u;
        unsigned frac = ((bytes % 1024u) * 100u) / 1024u;

        snprintf(buf, n, "%u.%02u KB", whole, frac);
    } else {
        snprintf(buf, n, "%lu B", (unsigned long)bytes);
    }
}

static int has_ext(const char *name, const char *ext)
{
    size_t n;
    size_t e;
    size_t i;

    if (name == NULL || ext == NULL) {
        return 0;
    }
    n = strlen(name);
    e = strlen(ext);
    if (n < e) {
        return 0;
    }
    for (i = 0; i < e; i++) {
        char a = name[n - e + i];
        char b = ext[i];

        if (a >= 'A' && a <= 'Z') {
            a = (char)(a - 'A' + 'a');
        }
        if (a != b) {
            return 0;
        }
    }
    return 1;
}

static void set_status(char *dst, size_t n, const char *txt)
{
    if (txt == NULL) {
        dst[0] = '\0';
        return;
    }
    snprintf(dst, n, "%s", txt);
}

static void put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)(v >> 8);
}

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
    p[2] = (uint8_t)((v >> 16) & 0xff);
    p[3] = (uint8_t)((v >> 24) & 0xff);
}

static void put_le64(uint8_t *p, int64_t v)
{
    uint64_t u = (uint64_t)v;
    int i;

    for (i = 0; i < 8; i++) {
        p[i] = (uint8_t)((u >> (8 * i)) & 0xff);
    }
}

static uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void ogg_crc_init(void)
{
    uint32_t i;
    int j;

    if (s_ogg_crc_ok || s_ogg_crc == NULL) {
        return;
    }
    for (i = 0; i < 256; i++) {
        uint32_t r = i << 24;

        for (j = 0; j < 8; j++) {
            r = (r & 0x80000000u) ? ((r << 1) ^ 0x04c11db7u) : (r << 1);
        }
        s_ogg_crc[i] = r;
    }
    s_ogg_crc_ok = 1;
}

static uint32_t ogg_crc(const uint8_t *data, size_t len)
{
    uint32_t crc = 0;
    size_t i;

    if (s_ogg_crc == NULL) {
        return 0;
    }
    ogg_crc_init();
    for (i = 0; i < len; i++) {
        crc = (crc << 8) ^ s_ogg_crc[((crc >> 24) & 0xffu) ^ data[i]];
    }
    return crc;
}

static int ogg_write(int fd, uint8_t htype, int64_t granule, uint32_t seq,
                     const uint8_t *body, size_t body_len)
{
    uint8_t segs[8];
    uint8_t nseg = 0;
    size_t rem = body_len;
    size_t hdr_len;
    uint32_t crc;

    if (body_len == 0) {
        segs[nseg++] = 0;
    } else {
        while (rem >= 255 && nseg < 7) {
            segs[nseg++] = 255;
            rem -= 255;
        }
        segs[nseg++] = (uint8_t)rem;
    }
    hdr_len = 27 + nseg;
    if (s_ogg_page == NULL || hdr_len + body_len > REC_OGG) {
        return 0;
    }
    memcpy(s_ogg_page, "OggS", 4);
    s_ogg_page[4] = 0;
    s_ogg_page[5] = htype;
    put_le64(s_ogg_page + 6, granule);
    put_le32(s_ogg_page + 14, OGG_SERIAL);
    put_le32(s_ogg_page + 18, seq);
    put_le32(s_ogg_page + 22, 0);
    s_ogg_page[26] = nseg;
    memcpy(s_ogg_page + 27, segs, nseg);
    if (body_len > 0) {
        memcpy(s_ogg_page + hdr_len, body, body_len);
    }
    crc = ogg_crc(s_ogg_page, hdr_len + body_len);
    put_le32(s_ogg_page + 22, crc);
    return bk_vfs_write(fd, s_ogg_page, hdr_len + body_len) ==
           (int)(hdr_len + body_len);
}

static int ogg_headers(int fd, uint32_t *seq)
{
    uint8_t head[19];
    uint8_t tags[32];
    const char *vendor = "xingzhi-ai";
    uint32_t vlen = (uint32_t)strlen(vendor);

    memset(head, 0, sizeof(head));
    memcpy(head, "OpusHead", 8);
    head[8] = 1;
    head[9] = 1;
    put_le16(head + 10, 0);
    put_le32(head + 12, REC_RATE);
    put_le16(head + 16, 0);
    head[18] = 0;
    if (!ogg_write(fd, 0x02, 0, (*seq)++, head, sizeof(head))) {
        return 0;
    }
    memcpy(tags, "OpusTags", 8);
    put_le32(tags + 8, vlen);
    memcpy(tags + 12, vendor, vlen);
    put_le32(tags + 12 + vlen, 0);
    return ogg_write(fd, 0x00, 0, (*seq)++, tags, 12 + vlen + 4);
}

static int ensure_dir(void)
{
    DIR *d = bk_vfs_opendir(REC_DIR);

    if (d != NULL) {
        bk_vfs_closedir(d);
        return 1;
    }
    return bk_vfs_mkdir(REC_DIR, 0777) == 0;
}

static void dur_path(char *out, size_t n, const char *opus)
{
    snprintf(out, n, "%s.dur", opus);
}

static void write_dur(const char *opus, int sec)
{
    char path[REC_PATH + 8];
    char buf[16];
    int fd;

    dur_path(path, sizeof(path), opus);
    fd = bk_vfs_open(path, O_CREAT | O_WRONLY | O_TRUNC);
    if (fd < 0) {
        return;
    }
    snprintf(buf, sizeof(buf), "%d\n", sec);
    (void)bk_vfs_write(fd, buf, (int)strlen(buf));
    bk_vfs_close(fd);
}

static int read_dur(const char *opus)
{
    char path[REC_PATH + 8];
    char buf[16];
    int fd;
    int n;
    int sec = -1;

    dur_path(path, sizeof(path), opus);
    fd = bk_vfs_open(path, O_RDONLY);
    if (fd < 0) {
        return -1;
    }
    n = bk_vfs_read(fd, buf, (int)sizeof(buf) - 1);
    bk_vfs_close(fd);
    if (n <= 0) {
        return -1;
    }
    buf[n] = '\0';
    if (sscanf(buf, "%d", &sec) != 1 || sec < 0) {
        return -1;
    }
    return sec;
}

static void make_path(char *path, size_t n)
{
    uint8_t mac[6] = {0};
    char serial[8] = "0000";
    time_t now;
    struct tm tm_info;

    (void)bk_wifi_sta_get_mac(mac);
    snprintf(serial, sizeof(serial), "%02X%02X", mac[4], mac[5]);
    now = time(NULL);
    if (localtime_r(&now, &tm_info) != NULL && tm_info.tm_year > 70) {
        snprintf(path, n, "%s/REC_%s_%04d%02d%02d_%02d%02d%02d.opus",
                 REC_DIR, serial, tm_info.tm_year + 1900, tm_info.tm_mon + 1,
                 tm_info.tm_mday, tm_info.tm_hour, tm_info.tm_min,
                 tm_info.tm_sec);
        return;
    }
    snprintf(path, n, "%s/REC_%s_%lu.opus", REC_DIR, serial,
             (unsigned long)rtos_get_time());
}

static int file_cmp(const void *a, const void *b)
{
    const rec_file_t *fa = (const rec_file_t *)a;
    const rec_file_t *fb = (const rec_file_t *)b;

    return strcmp(fb->name, fa->name);
}

static void collect_files(void)
{
    DIR *dir;
    struct dirent *ent;

    s_nfile = 0;
    if (s_files == NULL) {
        return;
    }
    dir = bk_vfs_opendir(REC_DIR);
    if (dir == NULL) {
        return;
    }
    while ((ent = bk_vfs_readdir(dir)) != NULL && s_nfile < REC_MAX_N) {
        rec_file_t *row;
        int fd;
        off_t sz;

        if (ent->d_name[0] == '.' || ent->d_type == DT_DIR) {
            continue;
        }
        if (!has_ext(ent->d_name, ".opus") && !has_ext(ent->d_name, ".wav")) {
            continue;
        }
        if (strlen(ent->d_name) >= REC_NAME) {
            continue;
        }
        row = &s_files[s_nfile];
        memset(row, 0, sizeof(*row));
        snprintf(row->name, sizeof(row->name), "%s", ent->d_name);
        snprintf(row->path, sizeof(row->path), "%s/%s", REC_DIR, ent->d_name);
        row->opus = has_ext(row->name, ".opus");
        fd = bk_vfs_open(row->path, O_RDONLY);
        if (fd < 0) {
            continue;
        }
        sz = bk_vfs_lseek(fd, 0, SEEK_END);
        bk_vfs_close(fd);
        row->size = (sz > 0) ? (uint32_t)sz : 0;
        if (row->opus) {
            int d = read_dur(row->path);

            row->dur_sec = (d >= 0) ? d : 0;
        } else if (row->size > 44) {
            row->dur_sec = (int)((row->size - 44) / (REC_RATE * 2));
        }
        s_nfile++;
    }
    bk_vfs_closedir(dir);
    if (s_nfile > 1) {
        qsort(s_files, (size_t)s_nfile, sizeof(rec_file_t), file_cmp);
    }
}

static void rec_task(void *arg)
{
    char path[REC_PATH];
    OpusEncoder *enc = NULL;
    int fd = -1;
    uint32_t frames = 0;
    uint32_t seq = 0;
    int err = OPUS_OK;
    int ok = 0;
    int hit_max = 0;
    int n;

    (void)arg;
    path[0] = '\0';
    xzh_kws_pause(1);
    if (s_pcm == NULL || s_pkt == NULL) {
        set_status(s_status_txt, sizeof(s_status_txt), "内存不足");
        goto done;
    }
    if (xzh_audio_open() != 0) {
        set_status(s_status_txt, sizeof(s_status_txt), "音频未就绪");
        goto done;
    }
    xzh_audio_rx_kick();
    if (!ensure_dir()) {
        set_status(s_status_txt, sizeof(s_status_txt), "无法创建录音目录");
        goto done;
    }
    make_path(path, sizeof(path));
    fd = bk_vfs_open(path, O_CREAT | O_WRONLY | O_TRUNC);
    if (fd < 0) {
        set_status(s_status_txt, sizeof(s_status_txt), "写入失败，未保存");
        goto done;
    }
    enc = opus_encoder_create(REC_RATE, 1, OPUS_APPLICATION_VOIP, &err);
    if (enc == NULL || err != OPUS_OK) {
        set_status(s_status_txt, sizeof(s_status_txt), "录音任务启动失败");
        goto done;
    }
    opus_encoder_ctl(enc, OPUS_SET_BITRATE(16000));
    opus_encoder_ctl(enc, OPUS_SET_COMPLEXITY(0));
    opus_encoder_ctl(enc, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
    if (!ogg_headers(fd, &seq)) {
        set_status(s_status_txt, sizeof(s_status_txt), "写入失败，未保存");
        goto done;
    }
    s_rec_t0 = rtos_get_time();
    s_rec_frames = 0;
    while (!s_stop_rec && s_page) {
        int got = 0;
        uint32_t t0 = rtos_get_time();

        while (got < REC_SAMPLES && !s_stop_rec && s_page) {
            n = xzh_audio_read_pcm(s_pcm + got, REC_SAMPLES - got);
            if (n > 0) {
                got += n;
                continue;
            }
            if ((rtos_get_time() - t0) >= 100) {
                break;
            }
            rtos_delay_milliseconds(2);
        }
        if (got < REC_SAMPLES) {
            rtos_delay_milliseconds(5);
            continue;
        }
        n = opus_encode(enc, s_pcm, REC_SAMPLES, s_pkt, REC_PKT);
        if (n <= 0) {
            continue;
        }
        frames++;
        if (!ogg_write(fd, 0x00, (int64_t)frames * REC_GRANULE, seq++, s_pkt,
                       (size_t)n)) {
            set_status(s_status_txt, sizeof(s_status_txt), "写入失败，未保存");
            goto done;
        }
        s_rec_frames = frames;
        if ((rtos_get_time() - s_rec_t0) >= (uint32_t)REC_MAX_SEC * 1000u) {
            hit_max = 1;
            break;
        }
    }
    if (frames > 0) {
        (void)ogg_write(fd, 0x04, (int64_t)frames * REC_GRANULE, seq++, NULL, 0);
    }
    if ((rtos_get_time() - s_rec_t0) < REC_MIN_MS || frames < 5) {
        bk_vfs_close(fd);
        fd = -1;
        (void)bk_vfs_unlink(path);
        set_status(s_status_txt, sizeof(s_status_txt), "录音太短，再试一次");
        goto done;
    }
    bk_vfs_close(fd);
    fd = -1;
    write_dur(path, (int)(frames * REC_FRAME_MS / 1000));
    ok = 1;
    LOGI("saved %s frames=%u\r\n", path, (unsigned)frames);
    if (hit_max) {
        set_status(s_status_txt, sizeof(s_status_txt), "已达最长 30 分钟，已自动保存");
    } else {
        set_status(s_status_txt, sizeof(s_status_txt), "已保存到 SD 卡");
    }

done:
    if (fd >= 0) {
        bk_vfs_close(fd);
        if (!ok && path[0] != '\0') {
            (void)bk_vfs_unlink(path);
        }
    }
    if (enc != NULL) {
        opus_encoder_destroy(enc);
    }
    s_state = ST_IDLE;
    if (ok) {
        s_list_dirty = 1;
    }
    s_rec_th = NULL;
    rtos_delete_thread(NULL);
}

static int play_opus(int fd)
{
    OpusDecoder *dec;
    int err = OPUS_OK;
    uint8_t hdr[27];
    uint8_t segs[255];
    int seen_head = 0;
    int seen_tags = 0;

    if (s_pcm == NULL || s_ogg_page == NULL) {
        set_status(s_detail_txt, sizeof(s_detail_txt), "内存不足");
        return 0;
    }
    dec = opus_decoder_create(REC_RATE, 1, &err);
    if (dec == NULL || err != OPUS_OK) {
        return 0;
    }
    set_status(s_detail_txt, sizeof(s_detail_txt), "播放中…");
    while (!s_stop_play && s_page) {
        uint8_t nseg;
        size_t body_size = 0;
        size_t body_off = 0;
        uint8_t i;
        size_t seg_idx;

        if (bk_vfs_read(fd, hdr, 27) != 27) {
            break;
        }
        if (memcmp(hdr, "OggS", 4) != 0) {
            set_status(s_detail_txt, sizeof(s_detail_txt), "录音文件损坏");
            opus_decoder_destroy(dec);
            return 0;
        }
        nseg = hdr[26];
        if (nseg == 0 || bk_vfs_read(fd, segs, nseg) != nseg) {
            break;
        }
        for (i = 0; i < nseg; i++) {
            body_size += segs[i];
        }
        if (s_ogg_page == NULL || body_size > REC_OGG) {
            break;
        }
        if (body_size > 0 &&
            bk_vfs_read(fd, s_ogg_page, (int)body_size) != (int)body_size) {
            break;
        }
        seg_idx = 0;
        while (seg_idx < nseg && !s_stop_play && s_page) {
            size_t pkt_len = 0;
            size_t pkt_start = body_off;
            int cont;
            int got;

            do {
                uint8_t l = segs[seg_idx++];

                pkt_len += l;
                body_off += l;
                cont = (l == 255);
            } while (cont && seg_idx < nseg);
            if (pkt_len == 0) {
                continue;
            }
            if (!seen_head) {
                if (pkt_len >= 19 &&
                    memcmp(s_ogg_page + pkt_start, "OpusHead", 8) == 0) {
                    seen_head = 1;
                }
                continue;
            }
            if (!seen_tags) {
                if (pkt_len >= 8 &&
                    memcmp(s_ogg_page + pkt_start, "OpusTags", 8) == 0) {
                    seen_tags = 1;
                }
                continue;
            }
            got = opus_decode(dec, s_ogg_page + pkt_start, (opus_int32)pkt_len,
                              s_pcm, REC_SAMPLES, 0);
            if (got > 0) {
                xzh_audio_write_pcm(s_pcm, got);
            }
        }
        if (hdr[5] & 0x04) {
            break;
        }
    }
    opus_decoder_destroy(dec);
    return 1;
}

static int play_wav(int fd)
{
    uint8_t hdr[44];

    if (s_pcm == NULL) {
        set_status(s_detail_txt, sizeof(s_detail_txt), "内存不足");
        return 0;
    }
    if (bk_vfs_read(fd, hdr, 44) != 44 || memcmp(hdr, "RIFF", 4) != 0) {
        set_status(s_detail_txt, sizeof(s_detail_txt), "录音文件损坏");
        return 0;
    }
    set_status(s_detail_txt, sizeof(s_detail_txt), "播放中…");
    while (!s_stop_play && s_page) {
        int n = bk_vfs_read(fd, s_pcm, (int)(REC_SAMPLES * sizeof(int16_t)));

        if (n < 2) {
            break;
        }
        xzh_audio_write_pcm(s_pcm, n / 2);
    }
    return 1;
}

static void play_task(void *arg)
{
    char path[REC_PATH];
    int fd;
    int opus;
    int ok = 0;

    snprintf(path, sizeof(path), "%s", (char *)arg);
    os_free(arg);
    opus = has_ext(path, ".opus");
    if (xzh_audio_open() != 0) {
        set_status(s_detail_txt, sizeof(s_detail_txt), "音频未就绪");
        goto done;
    }
    fd = bk_vfs_open(path, O_RDONLY);
    if (fd < 0) {
        set_status(s_detail_txt, sizeof(s_detail_txt), "无法打开录音文件");
        goto done;
    }
    ok = opus ? play_opus(fd) : play_wav(fd);
    bk_vfs_close(fd);
    xzh_audio_pa(0);
    if (ok && !s_stop_play) {
        set_status(s_detail_txt, sizeof(s_detail_txt), "播放结束");
    } else if (s_stop_play) {
        set_status(s_detail_txt, sizeof(s_detail_txt), "已停止播放");
    }

done:
    s_play_path[0] = '\0';
    s_state = ST_IDLE;
    s_play_th = NULL;
    rtos_delete_thread(NULL);
}

static void stop_play(void)
{
    int i;

    if (s_play_th == NULL && s_state != ST_PLAY) {
        return;
    }
    s_stop_play = 1;
    for (i = 0; i < 20 && s_play_th != NULL; i++) {
        rtos_delay_milliseconds(20);
    }
    s_stop_play = 0;
    s_play_path[0] = '\0';
    if (s_state == ST_PLAY && s_play_th == NULL) {
        s_state = ST_IDLE;
    }
}

static void start_play(const char *path)
{
    char *copy;

    if (path == NULL || path[0] == '\0') {
        return;
    }
    if (s_state == ST_REC || s_state == ST_SAVE) {
        set_status(s_detail_txt, sizeof(s_detail_txt), "请先结束录音");
        return;
    }
    stop_play();
    if (s_play_th != NULL) {
        set_status(s_detail_txt, sizeof(s_detail_txt), "请稍候");
        return;
    }
    copy = os_malloc(strlen(path) + 1);
    if (copy == NULL) {
        set_status(s_detail_txt, sizeof(s_detail_txt), "内存不足");
        return;
    }
    strcpy(copy, path);
    snprintf(s_play_path, sizeof(s_play_path), "%s", path);
    s_stop_play = 0;
    s_state = ST_PLAY;
    update_rec_btn();
    if (s_detail_play_lbl != NULL) {
        lv_label_set_text(s_detail_play_lbl, "停止");
    }
    if (rtos_create_psram_thread(&s_play_th, 5, "xzh_rplay", play_task,
                                 PLAY_STACK, copy) != BK_OK) {
        os_free(copy);
        s_play_th = NULL;
        s_play_path[0] = '\0';
        s_state = ST_IDLE;
        set_status(s_detail_txt, sizeof(s_detail_txt), "播放任务启动失败");
        update_rec_btn();
    }
}

static void start_rec(void)
{
    if (cli_app_storage_ensure_mounted() != 0) {
        set_status(s_status_txt, sizeof(s_status_txt), "请插入 SD 卡");
        if (s_status != NULL) {
            lv_label_set_text(s_status, s_status_txt);
        }
        return;
    }
    if (s_pcm == NULL || s_pkt == NULL) {
        set_status(s_status_txt, sizeof(s_status_txt), "内存不足");
        if (s_status != NULL) {
            lv_label_set_text(s_status, s_status_txt);
        }
        return;
    }
    if (s_state != ST_IDLE || s_rec_th != NULL) {
        return;
    }
    stop_play();
    s_stop_rec = 0;
    s_state = ST_REC;
    s_rec_t0 = rtos_get_time();
    s_rec_frames = 0;
    if (s_timer_lbl != NULL) {
        lv_label_set_text(s_timer_lbl, "00:00");
    }
    set_status(s_status_txt, sizeof(s_status_txt), "正在录音…（最长 30 分钟）");
    if (s_status != NULL) {
        lv_label_set_text(s_status, s_status_txt);
    }
    update_rec_btn();
    if (rtos_create_psram_thread(&s_rec_th, 5, "xzh_rec", rec_task,
                                 REC_STACK, NULL) != BK_OK) {
        s_rec_th = NULL;
        s_state = ST_IDLE;
        set_status(s_status_txt, sizeof(s_status_txt), "录音任务启动失败");
        if (s_status != NULL) {
            lv_label_set_text(s_status, s_status_txt);
        }
        update_rec_btn();
    }
}

static void stop_rec(void)
{
    if (s_state != ST_REC) {
        return;
    }
    s_stop_rec = 1;
    s_state = ST_SAVE;
    update_rec_btn();
    set_status(s_status_txt, sizeof(s_status_txt), "保存中…");
    if (s_status != NULL) {
        lv_label_set_text(s_status, s_status_txt);
    }
}

static void update_rec_btn(void)
{
    if (s_rec_btn == NULL || s_rec_btn_lbl == NULL) {
        return;
    }
    if (s_state == ST_IDLE) {
        lv_obj_set_style_bg_color(s_rec_btn, lv_color_hex(COL_REC), 0);
        lv_label_set_text(s_rec_btn_lbl, "开始录音");
        lv_obj_add_flag(s_rec_btn, LV_OBJ_FLAG_CLICKABLE);
    } else if (s_state == ST_REC) {
        lv_obj_set_style_bg_color(s_rec_btn, lv_color_hex(0x4B5563), 0);
        lv_label_set_text(s_rec_btn_lbl, "结束录音");
        lv_obj_add_flag(s_rec_btn, LV_OBJ_FLAG_CLICKABLE);
    } else if (s_state == ST_SAVE) {
        lv_obj_set_style_bg_color(s_rec_btn, lv_color_hex(0x4B5563), 0);
        lv_label_set_text(s_rec_btn_lbl, "保存中…");
        lv_obj_remove_flag(s_rec_btn, LV_OBJ_FLAG_CLICKABLE);
    } else {
        lv_obj_set_style_bg_color(s_rec_btn, lv_color_hex(COL_REC), 0);
        lv_label_set_text(s_rec_btn_lbl, "开始录音");
        lv_obj_remove_flag(s_rec_btn, LV_OBJ_FLAG_CLICKABLE);
    }
}

static void on_rec_btn(lv_event_t *e)
{
    (void)e;
    if (s_state == ST_IDLE) {
        start_rec();
    } else if (s_state == ST_REC) {
        stop_rec();
    }
}

static void show_detail(int idx)
{
    rec_file_t *row;
    char dur[16];
    char sz[24];
    char meta[80];

    if (idx < 0 || idx >= s_nfile || s_detail == NULL) {
        return;
    }
    row = &s_files[idx];
    s_detail_idx = idx;
    lv_label_set_text(s_detail_title, row->name);
    fmt_timer(dur, sizeof(dur), row->dur_sec);
    fmt_size(sz, sizeof(sz), row->size);
    snprintf(meta, sizeof(meta), "时长 %s · %s", dur, sz);
    lv_label_set_text(s_detail_meta, meta);
    s_detail_txt[0] = '\0';
    if (s_detail_st != NULL) {
        lv_label_set_text(s_detail_st, "");
    }
    if (s_detail_play_lbl != NULL) {
        lv_label_set_text(s_detail_play_lbl,
                          (s_state == ST_PLAY) ? "停止" : "播放");
    }
    lv_obj_remove_flag(s_detail, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_detail);
}

static void hide_detail(void)
{
    if (s_detail_idx < 0) {
        return;
    }
    if (s_state == ST_PLAY && s_detail_idx >= 0 &&
        s_detail_idx < s_nfile &&
        strcmp(s_play_path, s_files[s_detail_idx].path) == 0) {
        stop_play();
    }
    s_detail_idx = -1;
    if (s_detail != NULL) {
        lv_obj_add_flag(s_detail, LV_OBJ_FLAG_HIDDEN);
    }
}

static void on_row(lv_event_t *e)
{
    int idx = (int)(uintptr_t)lv_event_get_user_data(e);

    show_detail(idx);
}

static void on_del(lv_event_t *e)
{
    int idx = (int)(uintptr_t)lv_event_get_user_data(e);
    rec_file_t *row;
    char durp[REC_PATH + 8];

    lv_event_stop_bubbling(e);
    if (idx < 0 || idx >= s_nfile) {
        return;
    }
    row = &s_files[idx];
    if (s_state == ST_PLAY && strcmp(s_play_path, row->path) == 0) {
        stop_play();
    }
    if (bk_vfs_unlink(row->path) != 0) {
        set_status(s_list_txt, sizeof(s_list_txt), "删除失败");
        if (s_list_status != NULL) {
            lv_label_set_text(s_list_status, s_list_txt);
        }
        return;
    }
    if (row->opus) {
        dur_path(durp, sizeof(durp), row->path);
        (void)bk_vfs_unlink(durp);
    }
    set_status(s_list_txt, sizeof(s_list_txt), "已删除");
    if (s_list_status != NULL) {
        lv_label_set_text(s_list_status, s_list_txt);
    }
    if (s_detail_idx == idx) {
        hide_detail();
    }
    rebuild_list();
}

static void on_detail_play(lv_event_t *e)
{
    (void)e;
    if (s_detail_idx < 0 || s_detail_idx >= s_nfile) {
        return;
    }
    if (s_state == ST_PLAY) {
        stop_play();
        if (s_detail_play_lbl != NULL) {
            lv_label_set_text(s_detail_play_lbl, "播放");
        }
        return;
    }
    start_play(s_files[s_detail_idx].path);
}

static void on_detail_back(lv_event_t *e)
{
    (void)e;
    hide_detail();
}

static void rebuild_list(void)
{
    int i;

    if (s_list_scroll == NULL) {
        return;
    }
    collect_files();
    lv_obj_clean(s_list_scroll);
    if (s_nfile == 0) {
        if (s_list_empty != NULL) {
            lv_obj_remove_flag(s_list_empty, LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }
    if (s_list_empty != NULL) {
        lv_obj_add_flag(s_list_empty, LV_OBJ_FLAG_HIDDEN);
    }
    for (i = 0; i < s_nfile; i++) {
        lv_obj_t *row;
        lv_obj_t *name;
        lv_obj_t *hint;
        lv_obj_t *del;
        lv_obj_t *dlbl;
        char dur[16];
        char sz[24];
        char line[72];
        void *ud = (void *)(uintptr_t)i;

        row = lv_obj_create(s_list_scroll);
        chrome(row);
        lv_obj_set_size(row, 680, 88);
        lv_obj_set_style_bg_color(row, lv_color_hex(COL_CARD), 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(row, 16, 0);
        lv_obj_set_style_pad_hor(row, 16, 0);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(row, on_row, LV_EVENT_CLICKED, ud);

        name = lv_label_create(row);
        lv_label_set_text(name, s_files[i].name);
        lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
        lv_obj_set_width(name, 420);
        style_zh(name, COL_TEXT);
        lv_obj_align(name, LV_ALIGN_LEFT_MID, 0, -12);

        hint = lv_label_create(row);
        fmt_timer(dur, sizeof(dur), s_files[i].dur_sec);
        fmt_size(sz, sizeof(sz), s_files[i].size);
        snprintf(line, sizeof(line), "时长 %s · %s · 点击查看", dur, sz);
        lv_label_set_text(hint, line);
        lv_label_set_long_mode(hint, LV_LABEL_LONG_DOT);
        lv_obj_set_width(hint, 420);
        style_zh(hint, COL_SUB);
        lv_obj_align(hint, LV_ALIGN_LEFT_MID, 0, 16);

        del = lv_obj_create(row);
        chrome(del);
        lv_obj_set_size(del, 96, 56);
        lv_obj_align(del, LV_ALIGN_RIGHT_MID, 0, 0);
        lv_obj_set_style_radius(del, 14, 0);
        lv_obj_set_style_bg_color(del, lv_color_hex(COL_DANGER), 0);
        lv_obj_set_style_bg_opa(del, LV_OPA_COVER, 0);
        lv_obj_add_flag(del, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(del, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_event_cb(del, on_del, LV_EVENT_CLICKED, ud);
        dlbl = lv_label_create(del);
        lv_label_set_text(dlbl, "删除");
        style_zh(dlbl, COL_TEXT);
        lv_obj_center(dlbl);
    }
}

static void on_tab(lv_event_t *e)
{
    (void)e;
    if (s_tabview == NULL) {
        return;
    }
    if (lv_tabview_get_tab_active(s_tabview) == 1) {
        rebuild_list();
    }
}

static void on_tick(lv_timer_t *t)
{
    (void)t;
    if (!s_page) {
        return;
    }
    if (s_state == ST_REC && s_timer_lbl != NULL) {
        char buf[16];
        int sec = (int)((rtos_get_time() - s_rec_t0) / 1000);

        fmt_timer(buf, sizeof(buf), sec);
        lv_label_set_text(s_timer_lbl, buf);
    }
    if (s_status != NULL && s_status_txt[0] != '\0') {
        lv_label_set_text(s_status, s_status_txt);
    }
    if (s_list_status != NULL && s_list_txt[0] != '\0') {
        lv_label_set_text(s_list_status, s_list_txt);
    }
    if (s_detail_st != NULL && s_detail_txt[0] != '\0' && s_detail_idx >= 0) {
        lv_label_set_text(s_detail_st, s_detail_txt);
    }
    if (s_list_dirty) {
        s_list_dirty = 0;
        rebuild_list();
        update_rec_btn();
    }
    if (s_detail_play_lbl != NULL && s_detail_idx >= 0) {
        lv_label_set_text(s_detail_play_lbl,
                          (s_state == ST_PLAY) ? "停止" : "播放");
    }
    if (s_state == ST_IDLE) {
        update_rec_btn();
    }
}

static lv_obj_t *make_back(lv_obj_t *parent, lv_event_cb_t cb)
{
    lv_obj_t *back = lv_obj_create(parent);
    lv_obj_t *sym;

    lv_obj_set_size(back, BACK_SZ, BACK_SZ);
    lv_obj_align(back, LV_ALIGN_LEFT_MID, 16, 0);
    lv_obj_set_style_bg_opa(back, LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_color(back, lv_color_hex(0xFFFFFF), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(back, LV_OPA_20, LV_STATE_PRESSED);
    lv_obj_set_style_radius(back, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(back, 0, 0);
    lv_obj_remove_flag(back, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(back, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(back, cb, LV_EVENT_CLICKED, NULL);
    sym = lv_label_create(back);
    lv_label_set_text(sym, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(sym, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(sym, lv_color_hex(0xFFFFFF), 0);
    lv_obj_center(sym);
    return back;
}

static void build_record_tab(lv_obj_t *tab)
{
    lv_obj_t *card;
    lv_obj_t *tip;

    lv_obj_set_style_bg_opa(tab, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(tab, 0, 0);
    lv_obj_remove_flag(tab, LV_OBJ_FLAG_SCROLLABLE);

    card = lv_obj_create(tab);
    chrome(card);
    lv_obj_set_size(card, 640, 220);
    lv_obj_align(card, LV_ALIGN_TOP_MID, 0, 40);
    lv_obj_set_style_bg_color(card, lv_color_hex(COL_CARD), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 28, 0);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    s_timer_lbl = lv_label_create(card);
    lv_label_set_text(s_timer_lbl, "00:00");
    lv_obj_set_style_text_color(s_timer_lbl, lv_color_hex(0xF87171), 0);
    lv_obj_set_style_text_font(s_timer_lbl, xzh_font_zh_bold(), 0);
    lv_obj_align(s_timer_lbl, LV_ALIGN_CENTER, 0, -16);

    s_status = lv_label_create(card);
    lv_label_set_text(s_status, "点击下方按钮开始录音（最长 30 分钟）");
    style_zh(s_status, COL_SUB);
    lv_label_set_long_mode(s_status, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_status, 560);
    lv_obj_set_style_text_align(s_status, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_status, LV_ALIGN_BOTTOM_MID, 0, -24);

    s_rec_btn = lv_obj_create(tab);
    chrome(s_rec_btn);
    lv_obj_set_size(s_rec_btn, 360, 88);
    lv_obj_align(s_rec_btn, LV_ALIGN_TOP_MID, 0, 320);
    lv_obj_set_style_radius(s_rec_btn, 44, 0);
    lv_obj_set_style_bg_color(s_rec_btn, lv_color_hex(COL_REC), 0);
    lv_obj_set_style_bg_opa(s_rec_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_rec_btn, lv_color_hex(0xB91C1C),
                              LV_STATE_PRESSED);
    lv_obj_add_flag(s_rec_btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_rec_btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_rec_btn, on_rec_btn, LV_EVENT_CLICKED, NULL);
    s_rec_btn_lbl = lv_label_create(s_rec_btn);
    lv_label_set_text(s_rec_btn_lbl, "开始录音");
    style_zh(s_rec_btn_lbl, COL_TEXT);
    lv_obj_center(s_rec_btn_lbl);

    tip = lv_label_create(tab);
    lv_label_set_text(tip, "单次最长 30 分钟 · Opus：/sd0/recordings");
    style_zh(tip, COL_SUB);
    lv_obj_align(tip, LV_ALIGN_TOP_MID, 0, 440);
}

static void build_list_tab(lv_obj_t *tab)
{
    lv_obj_set_style_bg_opa(tab, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(tab, 0, 0);
    lv_obj_remove_flag(tab, LV_OBJ_FLAG_SCROLLABLE);

    s_list_status = lv_label_create(tab);
    lv_label_set_text(s_list_status, "");
    lv_obj_set_width(s_list_status, PANEL_W - 48);
    lv_label_set_long_mode(s_list_status, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(s_list_status, LV_TEXT_ALIGN_CENTER, 0);
    style_zh(s_list_status, COL_SUB);
    lv_obj_align(s_list_status, LV_ALIGN_BOTTOM_MID, 0, -12);

    s_list_empty = lv_label_create(tab);
    lv_label_set_text(s_list_empty, "暂无录音");
    style_zh(s_list_empty, COL_SUB);
    lv_obj_align(s_list_empty, LV_ALIGN_CENTER, 0, 0);

    s_list_scroll = lv_obj_create(tab);
    chrome(s_list_scroll);
    lv_obj_set_size(s_list_scroll, PANEL_W - 40, PANEL_H - HEADER_H - TAB_BAR_H - 56);
    lv_obj_align(s_list_scroll, LV_ALIGN_TOP_MID, 0, 12);
    lv_obj_set_style_bg_opa(s_list_scroll, LV_OPA_TRANSP, 0);
    lv_obj_set_flex_flow(s_list_scroll, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_list_scroll, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(s_list_scroll, 12, 0);
    lv_obj_set_scrollbar_mode(s_list_scroll, LV_SCROLLBAR_MODE_AUTO);
}

static void build_detail(lv_obj_t *parent)
{
    lv_obj_t *hdr;
    lv_obj_t *play;

    s_detail = lv_obj_create(parent);
    chrome(s_detail);
    lv_obj_set_size(s_detail, PANEL_W, PANEL_H);
    lv_obj_set_pos(s_detail, 0, 0);
    lv_obj_set_style_bg_color(s_detail, lv_color_hex(COL_BG), 0);
    lv_obj_set_style_bg_opa(s_detail, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_detail, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_detail, LV_OBJ_FLAG_HIDDEN);

    hdr = lv_obj_create(s_detail);
    chrome(hdr);
    lv_obj_set_size(hdr, PANEL_W, HEADER_H);
    lv_obj_set_style_bg_opa(hdr, LV_OPA_TRANSP, 0);
    lv_obj_remove_flag(hdr, LV_OBJ_FLAG_SCROLLABLE);
    (void)make_back(hdr, on_detail_back);

    s_detail_title = lv_label_create(hdr);
    lv_label_set_text(s_detail_title, "");
    lv_label_set_long_mode(s_detail_title, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_detail_title, PANEL_W - 16 - BACK_SZ - 40);
    style_zh(s_detail_title, COL_TEXT);
    lv_obj_align(s_detail_title, LV_ALIGN_LEFT_MID, 16 + BACK_SZ + 8, 0);

    s_detail_meta = lv_label_create(s_detail);
    lv_label_set_text(s_detail_meta, "");
    style_zh(s_detail_meta, COL_SUB);
    lv_obj_align(s_detail_meta, LV_ALIGN_TOP_MID, 0, HEADER_H + 8);

    play = lv_obj_create(s_detail);
    chrome(play);
    lv_obj_set_size(play, 360, 88);
    lv_obj_align(play, LV_ALIGN_TOP_MID, 0, HEADER_H + 80);
    lv_obj_set_style_radius(play, 44, 0);
    lv_obj_set_style_bg_color(play, lv_color_hex(COL_ACCENT), 0);
    lv_obj_set_style_bg_opa(play, LV_OPA_COVER, 0);
    lv_obj_add_flag(play, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(play, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(play, on_detail_play, LV_EVENT_CLICKED, NULL);
    s_detail_play_lbl = lv_label_create(play);
    lv_label_set_text(s_detail_play_lbl, "播放");
    style_zh(s_detail_play_lbl, COL_TEXT);
    lv_obj_center(s_detail_play_lbl);

    s_detail_st = lv_label_create(s_detail);
    lv_label_set_text(s_detail_st, "");
    style_zh(s_detail_st, COL_SUB);
    lv_obj_align(s_detail_st, LV_ALIGN_TOP_MID, 0, HEADER_H + 190);
}

static void on_back(lv_event_t *e)
{
    (void)e;
    if (s_detail_idx >= 0) {
        hide_detail();
        return;
    }
    if (s_state == ST_REC) {
        stop_rec();
    }
    xzh_rec_close();
    xzh_home_show();
}

void xzh_rec_close(void)
{
    int i;
    int opened = s_page || s_scr != NULL;

    s_page = 0;
    s_stop_rec = 1;
    s_stop_play = 1;
    if (s_tick != NULL) {
        lv_timer_delete(s_tick);
        s_tick = NULL;
    }
    for (i = 0; i < 40 && (s_rec_th != NULL || s_play_th != NULL); i++) {
        rtos_delay_milliseconds(20);
    }
    s_timer_lbl = NULL;
    s_status = NULL;
    s_rec_btn = NULL;
    s_rec_btn_lbl = NULL;
    s_list_scroll = NULL;
    s_list_empty = NULL;
    s_list_status = NULL;
    s_detail = NULL;
    s_detail_title = NULL;
    s_detail_meta = NULL;
    s_detail_play_lbl = NULL;
    s_detail_st = NULL;
    s_tabview = NULL;
    s_detail_idx = -1;
    s_state = ST_IDLE;
    if (s_scr != NULL) {
        lv_obj_t *scr = s_scr;

        s_scr = NULL;
        lv_obj_delete(scr);
    }
    rec_mem_free();
    if (opened) {
        xzh_audio_close();
        xzh_kws_pause(0);
    }
}

void xzh_rec_open(void)
{
    lv_obj_t *hdr;
    lv_obj_t *title;
    lv_obj_t *tv;
    lv_obj_t *bar;
    int sd_ok;

    if (s_scr != NULL) {
        s_page = 1;
        xzh_kws_pause(1);
        lv_screen_load(s_scr);
        return;
    }
    xzh_kws_pause(1);
    s_page = 1;
    s_state = ST_IDLE;
    s_detail_idx = -1;
    s_status_txt[0] = '\0';
    s_list_txt[0] = '\0';
    s_detail_txt[0] = '\0';
    sd_ok = (cli_app_storage_ensure_mounted() == 0);
    if (!rec_mem_ensure()) {
        set_status(s_status_txt, sizeof(s_status_txt), "内存不足");
    }

    s_scr = lv_obj_create(NULL);
    lv_obj_remove_flag(s_scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_scr, lv_color_hex(COL_BG), 0);
    lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, 0);
    chrome(s_scr);

    hdr = lv_obj_create(s_scr);
    chrome(hdr);
    lv_obj_set_size(hdr, PANEL_W, HEADER_H);
    lv_obj_set_style_bg_opa(hdr, LV_OPA_TRANSP, 0);
    lv_obj_remove_flag(hdr, LV_OBJ_FLAG_SCROLLABLE);
    (void)make_back(hdr, on_back);
    title = lv_label_create(hdr);
    lv_label_set_text(title, "录音");
    style_zh(title, COL_TEXT);
    lv_obj_align(title, LV_ALIGN_LEFT_MID, 16 + BACK_SZ + 16, 0);

    if (!sd_ok) {
        lv_obj_t *hint = lv_label_create(s_scr);

        lv_label_set_text(hint, "未检测到 SD 卡\n\n请插入 SD 卡后再使用录音功能");
        lv_obj_set_width(hint, PANEL_W - 80);
        lv_label_set_long_mode(hint, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
        style_zh(hint, COL_SUB);
        lv_obj_align(hint, LV_ALIGN_CENTER, 0, 20);
        lv_screen_load(s_scr);
        return;
    }
    (void)ensure_dir();

    tv = lv_tabview_create(s_scr);
    s_tabview = tv;
    lv_obj_set_size(tv, PANEL_W, PANEL_H - HEADER_H);
    lv_obj_set_pos(tv, 0, HEADER_H);
    lv_tabview_set_tab_bar_position(tv, LV_DIR_TOP);
    lv_tabview_set_tab_bar_size(tv, TAB_BAR_H);
    lv_obj_set_style_bg_color(tv, lv_color_hex(COL_BG), 0);
    lv_obj_set_style_bg_opa(tv, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(tv, 0, 0);
    bar = lv_tabview_get_tab_bar(tv);
    lv_obj_set_style_bg_color(bar, lv_color_hex(COL_TAB), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(bar, lv_color_hex(COL_TEXT), 0);
    lv_obj_set_style_text_font(bar, xzh_font_zh(), 0);
    lv_obj_set_style_bg_color(bar, lv_color_hex(COL_ACCENT),
                              LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_text_color(bar, lv_color_white(),
                                LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_add_event_cb(tv, on_tab, LV_EVENT_VALUE_CHANGED, NULL);
    build_record_tab(lv_tabview_add_tab(tv, "录音"));
    build_list_tab(lv_tabview_add_tab(tv, "列表"));
    build_detail(s_scr);
    rebuild_list();
    s_tick = lv_timer_create(on_tick, 200, NULL);
    lv_screen_load(s_scr);
}
