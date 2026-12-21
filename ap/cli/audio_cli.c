/*
 * Record-to-SD / play-from-SD audio CLI (PCM16 WAV) for xingzhi-ai-395,
 * plus the BH1098 BT-audio voice link (`audio bt ...`).
 *
 * Hardware (小智AI语音对话开发板-BK7259-AI-3.95寸-V1.0 schematic; CORRECTED
 * 2026-12-01): the board's analog audio frontend lives ENTIRELY on the
 * BH1098 BT audio chip (U100), NOT on the BK7259:
 *   Mic      -> silicon mics on BH1098 MICP/N1-3; MICBIAS ~2.3 V as soon
 *               as the chip is powered. Samples reach us over I2S.
 *   Speaker  -> BH1098 Z_OUTP -> C6/R6 -> NS4150B amp (U5) -> SPK1 header.
 *               Playback reaches the BH1098 over I2S as well.
 *   I2S link -> BK7259 I2S0 SLAVE on GPIO34(WS)/35(BCK)/36(DOUT)/37(DIN)
 *               <-> BH1098 I2S0WS/BCK/DI/DO (it is the master). Wire
 *               format per the ESP32 reference (bt_audio_codec.cc):
 *               Philips, 16 kHz, 32-bit stereo slots; a 16-bit sample is
 *               LEFT-JUSTIFIED in its slot (<<16 on TX, >>16 on RX).
 *               ESP-IDF Read() uses >>12; that shift clips on this wire.
 *               Mic is slot1 (ESP left). Slot0 is the other slot (ESP
 *               right / echo reference). Playback sends the mic to both
 *               TX slots. BK7259 HW constraint: slot width
 *               == data_length (synclen field is 3 bits, PCM modes only),
 *               so data_length MUST be 32 to match the 32-bit slots.
 *   Control  -> UART2 (GPIO53/54, 115200 8N1) shared by the binary GPIO
 *               expander protocol and classic AT text lines. ESP32 sends
 *               AT+RX=2 then 700 ms later AT+MODE=1. Cold boot is not
 *               Mode 1 (phone A2DP still works). rec/play/tone send that
 *               pair once per session. AT+MODE=1 while already Mode 1
 *               reboots the dongle, so it is not repeated until Mode 3
 *               (music) invalidates it or `audio bt mode` forces it.
 *   PA enable-> PA_EN net = BH1098 expander P25 ("1为开，0为关"), driven
 *               over the UART2 expander protocol (bt_gpio_ext), NOT a BK
 *               GPIO -- so audio_play's own pa_ctrl_en stays false.
 *               The BH1098 sits on the GPIO47 shared rail (4G/BT/motor/PA).
 *   Onboard  -> the BK7259's own AUD ADC/DAC pads go NOWHERE on this
 *               board (its DAC is P38/P39 = GPIO38/39, unconnected), so
 *               `audio rec`/`audio play`/`audio mp3` exercise the onboard
 *               streams in software only -- the speaker stays silent.
 *   Console  -> BH1098 P17 = Type-C mux SEL. Cold boot (BH1098 off, QHR2
 *               10K pull-down -> SEL=0) = console alive, so the console
 *               lives on the P17=0 (HUB) side. Once the dongle boots, P17
 *               measures ~2V (not a clean logic level -- suspected dongle
 *               firmware owns the pin, e.g. status-LED PWM and/or P17 in
 *               GPIO_EXT_RESERVED_MASK which rejects WRITE_PIN with
 *               STATUS=05). Our re-assert of BT_GPIO_EXT_USB_MUX_SAFE_LEVEL
 *               at every link-up is kept, plus a forensic dump appended to
 *               /sd0/btgpio.log on every mount / audio bring-up (the only
 *               observability left once the console is dead -- read the
 *               card on a PC).
 *
 * Pipeline setup mirrors the proven audio_record/audio_play usage in the
 * xiaozhi reference project's webrtc_stream.c (start_audio), plus WAV
 * container handling and streaming through the FatFS VFS mount (/sd0).
 *
 * NOTE: this SDK's printf is built without %f, so float values (dB gains,
 * durations) are logged in fixed point (tenths / milliseconds).
 *
 * Commands:
 *   ap_cmd audio rec <file.wav> [seconds] [rate] [ch]  (default: until
 *                     `audio stop`, 16000 Hz, ch 0 = MIC1)
 *   ap_cmd audio stop                                  stop rec or play
 *   ap_cmd audio play <file.wav> [volume_dB]
 *   ap_cmd audio mp3 <name.mp3|name>                   play /sd0/mp3/<name>
 *                     (bare name auto-gets mp3/ prefix and .mp3 suffix;
 *                     needs CONFIG_ADK_MP3_DECODER + CONFIG_ADK_VFS_STREAM)
 *   ap_cmd audio pa on|off                             manual amp control
 *   ap_cmd audio gain <dB>                             rec digital gain
 *   ap_cmd audio vol <dB>                              playback volume
 *   ap_cmd audio info
 *   ap_cmd audio bt mode                               force AT+RX=2 / AT+MODE=1
 *   ap_cmd audio bt tone [ms]                          1 kHz sine -> speaker
 *   ap_cmd audio bt play <file.pcm|.wav>               16 kHz PCM (or WAV) -> speaker
 *   ap_cmd audio bt rec <file.wav> [seconds]           BH1098 I2S -> raw 32-bit WAV
 *   (all BT audio needs CONFIG_I2S=y; `audio stop` stops BT tasks too)
 */
#include <stdlib.h>
#include <stdbool.h>
#include <stdio.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <os/os.h>
#include <os/str.h>
#include <os/mem.h>
#include "cli.h"
#include "xzh_pwr.h"
#include <components/log.h>
#include <common/bk_err.h>

#if (CONFIG_AUDIO_RECORD && CONFIG_AUDIO_PLAY && CONFIG_FATFS && CONFIG_SDCARD)

#include <driver/gpio.h>
#include "gpio_driver.h"
#include "bk_posix.h"
#include "bk_partition.h"
#include <audio_record.h>
#include <audio_play.h>
#include "bt_gpio_ext.h"

#if CONFIG_I2S
#include <driver/i2s.h>
#include <driver/dma.h>
#include <driver/audio_ring_buff.h>
#include "gpio_driver.h"    /* gpio_dev_map/unmap for the I2S0 pin mux */
#include "cache.h"

uint32_t dma_get_src_read_addr(dma_id_t id);
bk_err_t dma_set_src_pause_addr(dma_id_t id, uint32_t addr);
uint32_t bk_dma_get_repeat_rd_pause(dma_id_t id);
uint32_t bk_gpio_get_gpio_func_code(uint32_t gpio_id);

/* BH1098 voice-link constants. DMA rb sizes match SDK i2s_stream
 * (640<<1 = 1280); larger values overflowed the heap in bk_i2s_chl_init. */
#define BT_I2S_RATE         16000
#define BT_TX_RB_SIZE       1280
#define BT_RX_RB_SIZE       1280

/* defined in the BT-audio section below */
static bk_err_t bt_i2s_begin(uint32_t tx_rb_size, uint32_t rx_rb_size);
static void     bt_i2s_end(void);
static void     bt_rx_drain(void);
static void     bt_wait_clocks_ms(uint32_t ms);
static uint32_t bt_tx_fill(void);
static void     bt_tx_diag(const char *where);
#endif

#if CONFIG_ADK_MP3_DECODER
#include <components/bk_audio/audio_pipeline/audio_pipeline.h>
#include <components/bk_audio/audio_pipeline/audio_event_iface.h>
#include <components/bk_audio/audio_streams/vfs_stream.h>
#include <components/bk_audio/audio_streams/onboard_speaker_stream_v2.h>
#include <components/bk_audio/audio_decoders/mp3_decoder.h>
#endif

#define TAG "audio_cli"

#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGW(...) BK_LOGW(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)

#ifndef SEEK_SET
#define SEEK_SET 0
#endif

#define SD_MOUNT_PATH        VFS_SD_0_PATITION_0   /* "/sd0" */

/* 20 ms of 16 kHz / 16-bit / mono PCM. The record pool holds 16 frames
 * (~320 ms) so FatFS/SDIO write latency spikes do not drop audio. */
#define AUD_FRAME_BYTES      640
#define AUD_POOL_FRAMES      16
#define AUD_PLAY_CHUNK       2048

#define AUD_DEFAULT_RATE     16000
#define AUD_DEFAULT_GAIN_DB  16.0f
#define AUD_DEFAULT_VOL_DB   (-7.0f)

#define BH1098_RAIL_GPIO     GPIO_47
#define BH1098_PING_TRIES    10
#define PA_SETTLE_MS         20

extern int cli_app_storage_ensure_mounted(void);
/* P17/mux forensics dump to /sd0/btgpio.log (no-op while SD is unmounted). */
extern void cli_app_storage_btgpio_diag(const char *site);

/* ---------------- shared state ---------------- */

static audio_record_t  *s_rec = NULL;
static beken_thread_t   s_rec_thread = NULL;
static volatile bool    s_rec_stop = false;
static volatile bool    s_rec_active = false;
static float            s_rec_gain_db = AUD_DEFAULT_GAIN_DB;

static audio_play_t    *s_play = NULL;
static beken_thread_t   s_play_thread = NULL;
static volatile bool    s_play_stop = false;
static volatile bool    s_play_active = false;
static float            s_play_vol_db = AUD_DEFAULT_VOL_DB;

static bool s_bh1098_ready = false;
static bool s_pa_on = false;

/* dB as tenths for %d printing ("%.1f" is unavailable in this printf). */
static int db10(float db)
{
    return (int)(db * 10.0f + (db >= 0.0f ? 0.5f : -0.5f));
}

/* "-7.5" style formatting without %f. `out` needs >= 12 bytes. */
static char *fmt_db(float db, char *out)
{
    int v10 = db10(db);
    int a10 = v10 < 0 ? -v10 : v10;
    os_snprintf(out, 12, "%s%d.%d", v10 < 0 ? "-" : "", a10 / 10, a10 % 10);
    return out;
}

/* ---------------- little-endian helpers (WAV is LE) ---------------- */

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

static uint16_t get_le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* ---------------- WAV container ---------------- */

/* Canonical 44-byte PCM RIFF header. */
static void wav_build_header(uint8_t h[44], uint32_t data_bytes,
                             uint32_t rate, uint16_t chans, uint16_t bits)
{
    os_memcpy(h + 0, "RIFF", 4);
    put_le32(h + 4, 36 + data_bytes);          /* RIFF chunk size */
    os_memcpy(h + 8, "WAVE", 4);
    os_memcpy(h + 12, "fmt ", 4);
    put_le32(h + 16, 16);                      /* fmt chunk size */
    put_le16(h + 20, 1);                       /* PCM */
    put_le16(h + 22, chans);
    put_le32(h + 24, rate);
    put_le32(h + 28, rate * chans * bits / 8); /* byte rate */
    put_le16(h + 32, (uint16_t)(chans * bits / 8)); /* block align */
    put_le16(h + 34, bits);
    os_memcpy(h + 36, "data", 4);
    put_le32(h + 40, data_bytes);
}

/* Parse a WAV file: walk RIFF chunks, find "fmt " and "data".
 * Returns BK_OK and fills rate/chans/bits/data_off/data_bytes. */
static bk_err_t wav_parse(int fd, uint32_t *rate, uint16_t *chans,
                          uint16_t *bits, uint32_t *data_off, uint32_t *data_bytes)
{
    uint8_t h[12];
    if (bk_vfs_read(fd, h, 12) != 12 ||
        os_memcmp(h, "RIFF", 4) != 0 || os_memcmp(h + 8, "WAVE", 4) != 0) {
        LOGE("not a RIFF/WAVE file\r\n");
        return BK_FAIL;
    }

    bool have_fmt = false, have_data = false;
    uint32_t off = 12;
    uint8_t ch[8];
    while (bk_vfs_lseek(fd, (off_t)off, SEEK_SET) == (off_t)off &&
           bk_vfs_read(fd, ch, 8) == 8) {
        uint32_t csize = get_le32(ch + 4);
        if (os_memcmp(ch, "fmt ", 4) == 0) {
            uint8_t fmt[16];
            if (csize < 16 || bk_vfs_read(fd, fmt, 16) != 16) {
                LOGE("bad fmt chunk\r\n");
                return BK_FAIL;
            }
            if (get_le16(fmt + 0) != 1) {
                LOGE("not PCM (format tag %u) - only PCM WAV supported\r\n",
                     get_le16(fmt + 0));
                return BK_FAIL;
            }
            *chans = get_le16(fmt + 2);
            *rate  = get_le32(fmt + 4);
            *bits  = get_le16(fmt + 14);
            have_fmt = true;
        } else if (os_memcmp(ch, "data", 4) == 0) {
            *data_off   = off + 8;
            *data_bytes = csize;
            have_data = true;
        }
        /* chunks are padded to even sizes */
        off += 8 + ((csize + 1) & ~1u);
        if (have_fmt && have_data) {
            break;
        }
    }

    if (!have_fmt || !have_data) {
        LOGE("WAV missing %s chunk\r\n", have_fmt ? "data" : "fmt ");
        return BK_FAIL;
    }
    if (*chans == 0 || *chans > 2 ||
        (*bits != 8 && *bits != 16 && *bits != 32) ||
        *rate < 8000 || *rate > 48000) {
        LOGE("unsupported WAV format: %lu Hz %u ch %u bit\r\n",
             (unsigned long)*rate, *chans, *bits);
        return BK_FAIL;
    }
    return BK_OK;
}

static bool path_is_pcm(const char *path)
{
    uint32_t n;

    if (path == NULL) {
        return false;
    }
    n = (uint32_t)os_strlen(path);
    return n >= 4 && os_strcasecmp(path + n - 4, ".pcm") == 0;
}

/* ---------------- BH1098 / PA ---------------- */

/* GPIO47 shared rail + UART2 expander link, idempotent. Same bring-up
 * sequence as storage_cli/camera_cli (rail first, PING until BT boots). */
static bool audio_bh1098_up(void)
{
    if (!s_bh1098_ready) {
        BK_LOG_ON_ERR(bk_gpio_enable_output(BH1098_RAIL_GPIO));
        BK_LOG_ON_ERR(bk_gpio_set_output_high(BH1098_RAIL_GPIO));
        bt_gpio_ext_init();
        for (int i = 0; i < BH1098_PING_TRIES; i++) {
            if (bt_gpio_ext_ping() == BK_OK) {
                s_bh1098_ready = true;
                LOGI("BH1098 link up (GPIO47 rail on)\r\n");
                break;
            }
            rtos_delay_milliseconds(100);
        }
        if (!s_bh1098_ready) {
            LOGE("BH1098 not answering UART2\r\n");
            return false;
        }
    }

    /* Console insurance: the dongle drives P17 (Type-C mux SEL) LOW at
     * boot, which drops the Type-C console until the next power cycle.
     * Re-assert the console-safe level on every bring-up -- idempotent,
     * one expander frame, and self-healing if anything ever flips it. */
    bk_err_t err = bt_gpio_ext_write_pin(BT_GPIO_EXT_PIN_USB_MUX_SEL,
                                         BT_GPIO_EXT_USB_MUX_SAFE_LEVEL);
    if (err != BK_OK) {
        LOGW("mux SEL (P%u) write failed (%d) - console may drop\r\n",
             BT_GPIO_EXT_PIN_USB_MUX_SEL, err);
    }

    /* I2S is NOT started here. Each `audio bt` command attaches duplex
     * (ESP32 Mode 1) after this returns and drains RX while pumping. */

    /* Forensics: read/write/read P17 + GET_INFO -> /sd0/btgpio.log. */
    cli_app_storage_btgpio_diag("audio_up");
    return true;
}

static void audio_pa_set(bool on)
{
    if (!audio_bh1098_up()) {
        return;
    }
    /* P4 must select the BH1098 analog path before the amp can hear it
     * (FSUSB42 SEL; default after dongle boot is the 4G side). */
    if (on) {
        bk_err_t mux = bt_gpio_ext_write_pin(BT_GPIO_EXT_PIN_AUDIO_MUX_SEL,
                                             BT_GPIO_EXT_AUDIO_MUX_BT_LEVEL);
        if (mux != BK_OK) {
            LOGW("audio mux SEL (P%u=1) write failed (%d)\r\n",
                 BT_GPIO_EXT_PIN_AUDIO_MUX_SEL, mux);
        }
    }
    uint8_t level = on ? BT_GPIO_EXT_PA_ON_LEVEL
                       : (BT_GPIO_EXT_PA_ON_LEVEL ? 0 : 1);
    bk_err_t err = bt_gpio_ext_write_pin(BT_GPIO_EXT_PIN_PA_EN, level);
    if (err != BK_OK) {
        LOGE("PA %s: BH1098 P%u write failed (%d)\r\n",
             on ? "ON" : "OFF", BT_GPIO_EXT_PIN_PA_EN, err);
        return;
    }
    s_pa_on = on;
    LOGI("PA %s (BH1098 P%u=%u, mux P%u=%u)\r\n", on ? "ON" : "OFF",
         BT_GPIO_EXT_PIN_PA_EN, level,
         BT_GPIO_EXT_PIN_AUDIO_MUX_SEL, BT_GPIO_EXT_AUDIO_MUX_BT_LEVEL);
}

/* ---------------- recorder ---------------- */

typedef struct {
    int      fd;
    uint32_t rate;
    uint16_t chans;
    uint32_t max_bytes;          /* 0 = until `audio stop` */
    char     path[96];
} rec_job_t;

static void audio_rec_task(void *arg)
{
    rec_job_t *job = (rec_job_t *)arg;
    char *buf = os_malloc(AUD_FRAME_BYTES);
    uint8_t hdr[44];
    uint32_t data_bytes = 0;

    if (buf == NULL) {
        LOGE("rec buf alloc failed\r\n");
        goto out;
    }

    /* placeholder header, patched with real sizes on stop */
    wav_build_header(hdr, 0, job->rate, job->chans, 16);
    if (bk_vfs_write(job->fd, hdr, 44) != 44) {
        LOGE("header write failed\r\n");
        goto out;
    }

    char db_str[12];
    LOGI("recording -> %s (%lu Hz, gain %s dB)%s\r\n", job->path,
         (unsigned long)job->rate, fmt_db(s_rec_gain_db, db_str),
         job->max_bytes ? "" : " - `audio stop` to finish");

    /* NOTE: audio_record_read_data() returns BYTES READ (raw_stream_read),
     * not BK_OK -- the header comment in audio_record.h is wrong. */
    while (!s_rec_stop) {
        int n = audio_record_read_data(s_rec, buf, AUD_FRAME_BYTES);
        if (n <= 0) {
            if (!s_rec_stop) {
                LOGW("record read %d\r\n", n);
                rtos_delay_milliseconds(5);   /* don't spin on a dead ADC */
            }
            continue;
        }
        int w = bk_vfs_write(job->fd, buf, (uint32_t)n);
        if (w != n) {
            LOGE("SD write failed (%d/%d) - aborting\r\n", w, n);
            break;
        }
        data_bytes += (uint32_t)w;
        if (job->max_bytes && data_bytes >= job->max_bytes) {
            break;
        }
    }

    /* final header with the real data size */
    wav_build_header(hdr, data_bytes, job->rate, job->chans, 16);
    if (bk_vfs_lseek(job->fd, 0, SEEK_SET) == 0) {
        (void)bk_vfs_write(job->fd, hdr, 44);
    } else {
        LOGW("header patch lseek failed - header sizes stay 0\r\n");
    }
    LOGI("recorded %lu bytes (%lu ms) -> %s\r\n", (unsigned long)data_bytes,
         (unsigned long)(data_bytes * 10 / (job->rate * job->chans * 2 / 100)),
         job->path);

out:
    if (buf) {
        os_free(buf);
    }
    if (job->fd >= 0) {
        bk_vfs_close(job->fd);
    }
    if (s_rec) {
        (void)audio_record_close(s_rec);
        (void)audio_record_destroy(s_rec);
        s_rec = NULL;
    }
    os_free(job);
    s_rec_active = false;
    s_rec_thread = NULL;
    rtos_delete_thread(NULL);
}

static void audio_do_rec(const char *name, uint32_t seconds, uint32_t rate,
                         uint32_t ch)
{
    if (s_rec_active || s_play_active) {
        LOGE("busy - `audio stop` first\r\n");
        return;
    }
    if (ch > 2) {
        LOGE("ch must be 0..2 (MIC1..MIC3)\r\n");
        return;
    }
    if (rate < 8000 || rate > 48000) {
        LOGE("rate must be 8000..48000\r\n");
        return;
    }
    if (cli_app_storage_ensure_mounted() != (int)BK_OK) {
        LOGE("SD not mounted (MSC up? `msc off`)\r\n");
        return;
    }

    rec_job_t *job = os_zalloc(sizeof(rec_job_t));
    if (job == NULL) {
        return;
    }
    os_snprintf(job->path, sizeof(job->path), SD_MOUNT_PATH "/%s", name);
    job->fd = bk_vfs_open(job->path, O_WRONLY | O_CREAT | O_TRUNC);
    if (job->fd < 0) {
        LOGE("open %s failed\r\n", job->path);
        os_free(job);
        return;
    }
    job->rate  = rate;
    job->chans = 1;
    job->max_bytes = seconds ? seconds * rate * 2 /* 16-bit mono */ : 0;

    audio_record_cfg_t cfg = DEFAULT_AUDIO_RECORD_CONFIG();
    cfg.sampRate      = rate;
    cfg.nChans        = 1;
    cfg.bitsPerSample = 16;
    cfg.adc_gain      = s_rec_gain_db;
    cfg.frame_size    = AUD_FRAME_BYTES;
    cfg.pool_size     = AUD_FRAME_BYTES * AUD_POOL_FRAMES;
    cfg.encoder_type  = AUDIO_RECORD_ENCODER_PCM;
    cfg.ch_bitmap     = ONBOARD_MIC_ADC_ACTIVE_CH_0_BIT << ch;

    s_rec = audio_record_create(AUDIO_RECORD_ONBOARD_MIC, &cfg);
    if (s_rec == NULL || audio_record_open(s_rec) != BK_OK) {
        LOGE("mic open failed (ADC busy?)\r\n");
        if (s_rec) {
            (void)audio_record_destroy(s_rec);
            s_rec = NULL;
        }
        bk_vfs_close(job->fd);
        os_free(job);
        return;
    }

    s_rec_stop   = false;
    s_rec_active = true;
    bk_err_t err = rtos_create_thread(&s_rec_thread, 5, "aud_rec",
                                      audio_rec_task, 4096, job);
    if (err != BK_OK) {
        LOGE("rec task create failed: %d\r\n", err);
        (void)audio_record_close(s_rec);
        (void)audio_record_destroy(s_rec);
        s_rec = NULL;
        bk_vfs_close(job->fd);
        os_free(job);
        s_rec_active = false;
    }
}

/* ---------------- player ---------------- */

typedef struct {
    char path[96];
} play_job_t;

static void audio_play_task(void *arg)
{
    play_job_t *job = (play_job_t *)arg;
    int fd = -1;
    char *buf = NULL;
    uint32_t rate = 0, data_off = 0, data_bytes = 0;
    uint16_t chans = 0, bits = 0;
    uint32_t pool_size = AUD_FRAME_BYTES * AUD_POOL_FRAMES;

    fd = bk_vfs_open(job->path, O_RDONLY);
    if (fd < 0) {
        LOGE("open %s failed\r\n", job->path);
        goto out;
    }
    if (wav_parse(fd, &rate, &chans, &bits, &data_off, &data_bytes) != BK_OK) {
        goto out;
    }
    if (bits != 16 && bits != 8) {
        LOGE("onboard play: need 8/16-bit WAV, got %u bit (use `audio bt play` for rec dumps)\r\n",
             bits);
        goto out;
    }
    LOGI("playing %s: %lu Hz %u ch %u bit, %lu bytes (%lu ms)\r\n", job->path,
         (unsigned long)rate, chans, bits, (unsigned long)data_bytes,
         (unsigned long)(data_bytes * 10 / (rate * chans * (bits / 8) / 100)));

    audio_play_cfg_t cfg = DEFAULT_AUDIO_PLAY_CONFIG();
    cfg.sampRate      = rate;
    cfg.nChans        = (uint8_t)chans;
    cfg.bitsPerSample = (uint8_t)bits;
    cfg.volume        = s_play_vol_db;
    cfg.frame_size    = AUD_FRAME_BYTES;
    cfg.pool_size     = pool_size;
    cfg.decoder_type  = AUDIO_PLAY_DECODER_PCM;
    cfg.pa_ctrl_en    = false;   /* PA is BH1098 P25, not a BK GPIO */

    audio_pa_set(true);
    rtos_delay_milliseconds(PA_SETTLE_MS);

    s_play = audio_play_create(AUDIO_PLAY_ONBOARD_SPEAKER, &cfg);
    if (s_play == NULL || audio_play_open(s_play) != BK_OK) {
        LOGE("speaker open failed (DAC busy?)\r\n");
        if (s_play) {
            (void)audio_play_destroy(s_play);
            s_play = NULL;
        }
        audio_pa_set(false);
        goto out;
    }

    buf = os_malloc(AUD_PLAY_CHUNK);
    if (buf == NULL) {
        LOGE("play buf alloc failed\r\n");
        goto out_close;
    }
    if (bk_vfs_lseek(fd, (off_t)data_off, SEEK_SET) != (off_t)data_off) {
        LOGE("seek to data failed\r\n");
        goto out_close;
    }

    /* NOTE: audio_play_write_data() returns BYTES WRITTEN (raw_stream_write),
     * not BK_OK -- same wrong header comment as the record side. */
    uint32_t left = data_bytes;
    while (left > 0 && !s_play_stop) {
        uint32_t want = left < AUD_PLAY_CHUNK ? left : AUD_PLAY_CHUNK;
        int n = bk_vfs_read(fd, buf, want);
        if (n <= 0) {
            LOGE("SD read failed (%d)\r\n", n);
            break;
        }
        int off = 0;
        while (off < n && !s_play_stop) {
            int w = audio_play_write_data(s_play, buf + off, (uint32_t)(n - off));
            if (w <= 0) {
                LOGE("play write %d\r\n", w);
                break;
            }
            off += w;
        }
        if (off < n) {
            break;            /* write error or stopped mid-chunk */
        }
        left -= (uint32_t)n;
    }
    (void)audio_play_write_eos(s_play);

    /* let the pool drain: at most pool_size bytes are still queued */
    uint32_t byte_rate = rate * chans * (bits / 8);
    uint32_t drain_ms  = pool_size * 1000 / byte_rate + 300;
    LOGI("eos, draining %lu ms\r\n", (unsigned long)drain_ms);
    rtos_delay_milliseconds(drain_ms);

out_close:
    if (buf) {
        os_free(buf);
    }
    if (s_play) {
        (void)audio_play_close(s_play);
        (void)audio_play_destroy(s_play);
        s_play = NULL;
    }
    audio_pa_set(false);
out:
    if (fd >= 0) {
        bk_vfs_close(fd);
    }
    os_free(job);
    s_play_active = false;
    s_play_thread = NULL;
    LOGI("play done\r\n");
    rtos_delete_thread(NULL);
}

static void audio_do_play(const char *name)
{
    if (s_rec_active || s_play_active) {
        LOGE("busy - `audio stop` first\r\n");
        return;
    }
    if (cli_app_storage_ensure_mounted() != (int)BK_OK) {
        LOGE("SD not mounted (MSC up? `msc off`)\r\n");
        return;
    }

    play_job_t *job = os_zalloc(sizeof(play_job_t));
    if (job == NULL) {
        return;
    }
    os_snprintf(job->path, sizeof(job->path), SD_MOUNT_PATH "/%s", name);

    s_play_stop   = false;
    s_play_active = true;
    bk_err_t err = rtos_create_thread(&s_play_thread, 5, "aud_play",
                                      audio_play_task, 4096, job);
    if (err != BK_OK) {
        LOGE("play task create failed: %d\r\n", err);
        os_free(job);
        s_play_active = false;
    }
}

/* ---------------- mp3 player (vfs -> mp3_dec -> speaker pipeline) ---------------- */

#if CONFIG_ADK_MP3_DECODER

/* Initial speaker format is a placeholder; REPORT_MUSIC_INFO re-params it
 * with the real rate/bits/ch as soon as the decoder parses the first
 * frame. Pattern mirrors the proven adk_mp3_decoder_test_case_1() and
 * beken_robot demo music.c (bk_player_service is avoided on purpose: it
 * forces chl_num=1 and hangs on stereo MP3). */
#define MP3_INIT_RATE 44100
#define MP3_INIT_BITS 16
#define MP3_INIT_CH   2

static void audio_mp3_task(void *arg)
{
    play_job_t *job = (play_job_t *)arg;
    audio_pipeline_handle_t pipeline = NULL;
    audio_element_handle_t vfs = NULL, dec = NULL, spk = NULL;
    audio_event_iface_handle_t evt = NULL;

    LOGI("mp3: playing %s\r\n", job->path);

    audio_pipeline_cfg_t pl_cfg = DEFAULT_AUDIO_PIPELINE_CONFIG();
    pipeline = audio_pipeline_init(&pl_cfg);
    if (pipeline == NULL) {
        LOGE("mp3: pipeline init failed\r\n");
        goto out;
    }

    vfs_stream_cfg_t vfs_cfg = DEFAULT_VFS_STREAM_CONFIG();
    vfs_cfg.type           = AUDIO_STREAM_READER;
    vfs_cfg.buf_sz         = 8192;
    vfs_cfg.out_block_size = MP3_DECODER_MAIN_BUFF_SIZE;
    vfs = vfs_stream_init(&vfs_cfg);
    if (vfs == NULL || audio_element_set_uri(vfs, job->path) != BK_OK) {
        LOGE("mp3: vfs stream init / set_uri failed\r\n");
        goto out;
    }

    mp3_decoder_cfg_t mp3_cfg = DEFAULT_MP3_DECODER_CONFIG();
    dec = mp3_decoder_init(&mp3_cfg);
    if (dec == NULL) {
        LOGE("mp3: decoder init failed\r\n");
        goto out;
    }

    onboard_speaker_stream_cfg_t spk_cfg = DEFAULT_ONBOARD_SPEAKER_STREAM_CONFIG();
#if CONFIG_ADK_ONBOARD_SPEAKER_STREAM_V2
    /* Only the A2DP source supports 44.1k passthrough; CALL/HINT channels
     * are capped to 8k/16k/48k by aud_dac_driver (bk_aud_dac_set_sample_rate
     * returns BK_FAIL for anything else). Narrow the bitmap to A2DP only --
     * same fix as beken_robot music.c. REPORT_MUSIC_INFO re-params this
     * source with the real MP3 format once the decoder parses it. */
    spk_cfg.dac_source_bitmap = ONBOARD_SPEAKER_STREAM_DAC_SOURCE_A2DP_BIT;
    spk_cfg.main_dac_source   = AUD_DAC_SOURCE_A2DP;
    spk_cfg.sample_rate[AUD_DAC_SOURCE_A2DP] = MP3_INIT_RATE;
    spk_cfg.frame_size[AUD_DAC_SOURCE_A2DP]  = 320;
#else
    spk_cfg.sample_rate = MP3_INIT_RATE;
#endif
    spk_cfg.chl_num = MP3_INIT_CH;
    spk_cfg.bits    = MP3_INIT_BITS;
    spk = onboard_speaker_stream_init(&spk_cfg);
    if (spk == NULL) {
        LOGE("mp3: speaker stream init failed\r\n");
        goto out;
    }

    if (audio_pipeline_register(pipeline, vfs, "vfs") != BK_OK ||
        audio_pipeline_register(pipeline, dec, "mp3_dec") != BK_OK ||
        audio_pipeline_register(pipeline, spk, "speaker") != BK_OK ||
        audio_pipeline_link(pipeline,
                            (const char *[]){"vfs", "mp3_dec", "speaker"}, 3) != BK_OK) {
        LOGE("mp3: pipeline register/link failed\r\n");
        goto out;
    }

    audio_event_iface_cfg_t evt_cfg = AUDIO_EVENT_IFACE_DEFAULT_CFG();
    evt = audio_event_iface_init(&evt_cfg);
    if (evt == NULL || audio_pipeline_set_listener(pipeline, evt) != BK_OK) {
        LOGE("mp3: event listener init failed\r\n");
        goto out;
    }

    audio_pa_set(true);
    rtos_delay_milliseconds(PA_SETTLE_MS);

    if (audio_pipeline_run(pipeline) != BK_OK) {
        LOGE("mp3: pipeline run failed\r\n");
        goto out;
    }

    while (!s_play_stop) {
        audio_event_iface_msg_t msg;
        if (audio_event_iface_listen(evt, &msg, 200 / portTICK_RATE_MS) != BK_OK) {
            continue;
        }
        if (msg.source == (void *)dec && msg.cmd == AEL_MSG_CMD_REPORT_MUSIC_INFO) {
            audio_element_info_t info = {0};
            (void)audio_element_getinfo(dec, &info);
            LOGI("mp3: format %d Hz %d bit %d ch\r\n",
                 (int)info.sample_rates, (int)info.bits, (int)info.channels);
            /* A2DP DAC channel only takes the 44.1k/48k family
             * (bk_aud_dac_set_sample_rate); low-rate files (16k/24k xiaozhi
             * prompt tones) would play at the initial 44.1k = wrong speed. */
            switch (info.sample_rates) {
            case 44100: case 48000: case 88200: case 96000:
            case 176400: case 192000: case 352800: case 384000:
                break;
            default:
                LOGW("mp3: rate %d NOT in the DAC 44.1k/48k family -\r\n"
                     "     playback stays at %d Hz (wrong speed). Use a\r\n"
                     "     44.1kHz/48kHz MP3 for a proper test.\r\n",
                     (int)info.sample_rates, MP3_INIT_RATE);
                break;
            }
#if CONFIG_ADK_ONBOARD_SPEAKER_STREAM_V2
            bk_err_t sp = onboard_speaker_stream_set_param(spk, info.sample_rates,
                                                           info.bits, info.channels,
                                                           AUD_DAC_SOURCE_A2DP);
#else
            bk_err_t sp = onboard_speaker_stream_set_param(spk, info.sample_rates,
                                                           info.bits, info.channels);
#endif
            if (sp != BK_OK) {
                LOGW("mp3: speaker set_param failed (%d)\r\n", (int)sp);
            }
            continue;
        }
        if (msg.cmd == AEL_MSG_CMD_REPORT_STATUS) {
            int st = (int)msg.data;
            /* vfs FINISHED = file fully read, NOT playback over: the
             * decoder/speaker are still draining, keep waiting. */
            if (msg.source == (void *)vfs && st == AEL_STATUS_STATE_FINISHED) {
                continue;
            }
            if (st == AEL_STATUS_STATE_STOPPED || st == AEL_STATUS_STATE_FINISHED) {
                break;
            }
            if (st == AEL_STATUS_ERROR_INPUT || st == AEL_STATUS_ERROR_OUTPUT ||
                st == AEL_STATUS_ERROR_PROCESS || st == AEL_STATUS_ERROR_OPEN) {
                /* SDK flaw (see beken_robot music.c): on ERROR the upstream
                 * element never flags its output rb done, so the downstream
                 * blocks forever on input timeouts -- propagate EOF manually. */
                LOGE("mp3: element error status %d -> force EOF\r\n", st);
                if (msg.source == (void *)vfs) {
                    (void)audio_element_set_port_done(vfs);
                } else if (msg.source == (void *)dec) {
                    (void)audio_element_set_port_done(dec);
                }
                break;
            }
        }
    }
    if (s_play_stop) {
        LOGI("mp3: stopped\r\n");
    }

out:
    if (pipeline) {
        (void)audio_pipeline_stop(pipeline);
        (void)audio_pipeline_wait_for_stop(pipeline);
        (void)audio_pipeline_terminate(pipeline);
        if (vfs) {
            (void)audio_pipeline_unregister(pipeline, vfs);
        }
        if (dec) {
            (void)audio_pipeline_unregister(pipeline, dec);
        }
        if (spk) {
            (void)audio_pipeline_unregister(pipeline, spk);
        }
        if (evt) {
            (void)audio_pipeline_remove_listener(pipeline);
            (void)audio_event_iface_destroy(evt);
        }
        (void)audio_pipeline_deinit(pipeline);
    }
    if (vfs) {
        (void)audio_element_deinit(vfs);
    }
    if (dec) {
        (void)audio_element_deinit(dec);
    }
    if (spk) {
        (void)audio_element_deinit(spk);
    }
    audio_pa_set(false);
    os_free(job);
    s_play_active = false;
    s_play_thread = NULL;
    LOGI("mp3 play done\r\n");
    rtos_delete_thread(NULL);
}

static void audio_do_mp3(const char *name)
{
    if (s_rec_active || s_play_active) {
        LOGE("busy - `audio stop` first\r\n");
        return;
    }
    if (cli_app_storage_ensure_mounted() != (int)BK_OK) {
        LOGE("SD not mounted (MSC up? `msc off`)\r\n");
        return;
    }

    play_job_t *job = os_zalloc(sizeof(play_job_t));
    if (job == NULL) {
        return;
    }
    /* bare name -> /sd0/mp3/<name>[.mp3]; path with '/' -> /sd0/<path> */
    if (os_strchr(name, '/') != NULL) {
        os_snprintf(job->path, sizeof(job->path), SD_MOUNT_PATH "/%s", name);
    } else if (os_strchr(name, '.') != NULL) {
        os_snprintf(job->path, sizeof(job->path), SD_MOUNT_PATH "/mp3/%s", name);
    } else {
        os_snprintf(job->path, sizeof(job->path), SD_MOUNT_PATH "/mp3/%s.mp3", name);
    }

    s_play_stop   = false;
    s_play_active = true;
    bk_err_t err = rtos_create_thread(&s_play_thread, 5, "aud_mp3",
                                      audio_mp3_task, 4096, job);
    if (err != BK_OK) {
        LOGE("mp3 task create failed: %d\r\n", err);
        os_free(job);
        s_play_active = false;
    }
}

/* Power-on speaker self-test: after MP3_AUTOTEST_DELAY_MS, mount the SD
 * card and play the first *.mp3 found in /sd0/mp3/. This is currently the
 * ONLY way to verify the speaker: mounting the SD card boots the BH1098,
 * which kills the Type-C console (P17 issue), so there is no way to TYPE
 * `audio mp3` afterwards. Set APP_AUDIO_MP3_AUTOTEST to 0 to disable. */
#define APP_AUDIO_MP3_AUTOTEST  0
#define MP3_AUTOTEST_DELAY_MS   8000

static void audio_mp3_autotest_task(void *arg)
{
    (void)arg;
    rtos_delay_milliseconds(MP3_AUTOTEST_DELAY_MS);

    if (s_rec_active || s_play_active) {
        LOGI("mp3 autotest: audio busy, skipped\r\n");
        goto out;
    }
    LOGI("mp3 autotest: mounting SD, scanning /mp3 ...\r\n");
    if (cli_app_storage_ensure_mounted() != (int)BK_OK) {
        LOGW("mp3 autotest: SD mount failed\r\n");
        goto out;
    }
    DIR *dir = bk_vfs_opendir(SD_MOUNT_PATH "/mp3");
    if (dir == NULL) {
        LOGW("mp3 autotest: no /mp3 directory on SD\r\n");
        goto out;
    }
    char name[96];
    name[0] = '\0';
    struct dirent *ent;
    while ((ent = bk_vfs_readdir(dir)) != NULL) {
        if (ent->d_type == DT_DIR) {
            continue;
        }
        int len = os_strlen(ent->d_name);
        if (len > 4 && os_strcasecmp(ent->d_name + len - 4, ".mp3") == 0) {
            os_snprintf(name, sizeof(name), "%s", ent->d_name);
            break;
        }
    }
    bk_vfs_closedir(dir);

    if (name[0] == '\0') {
        LOGW("mp3 autotest: no .mp3 file in /mp3\r\n");
        goto out;
    }
    LOGI("mp3 autotest: playing mp3/%s\r\n", name);
    audio_do_mp3(name);   /* contains a dot -> resolves to /sd0/mp3/<name> */

out:
    rtos_delete_thread(NULL);
}

#endif /* CONFIG_ADK_MP3_DECODER */

/* ---------------- BT audio over I2S0 (BH1098 voice link) ---------------- */
#if CONFIG_I2S

/* BH1098 is the I2S MASTER and owns the board's analog audio (see file
 * header). BK7259 is the slave. Wire format mirrors the ESP32 reference
 * bt_audio_codec.cc: Philips, 16 kHz WS, 32-bit stereo slots, 16-bit
 * sample left-justified in its slot; downlink L=mic + R=AEC reference.
 * BT_I2S_RATE / BT_TX_RB_SIZE / BT_RX_RB_SIZE live near the includes. */
#define BT_TX_CHUNK_FRAMES  64                    /* 512 B stereo 32-bit */
#define BT_RX_CHUNK         640
#define BT_TONE_HZ          1000
#define BT_TONE_AMP         12000                 /* ~ -8.7 dBFS        */

static RingBufferContext  s_bt_tx_rb_mem;
static RingBufferContext  s_bt_rx_rb_mem;
static RingBufferContext *s_bt_tx_rb = NULL;
static RingBufferContext *s_bt_rx_rb = NULL;
static bool               s_bt_voice_mode = false;
static bool               s_bt_at_mode1 = false;

/* 1 kHz sine table: 16 samples/period @16 kHz, amplitude BT_TONE_AMP. */
static const int16_t s_sine1k[16] = {
    0, 4592, 8485, 11087, 12000, 11087, 8485, 4592,
    0, -4592, -8485, -11087, -12000, -11087, -8485, -4592,
};

/* BH1098 voice-mode handshake, split around the I2S bring-up:
 *
 *   audio_bt_voice_prepare():  GPIO47 + I2S duplex
 *   audio_bt_voice_commit():   AT+RX=2 / AT+MODE=1 once, then wait clocks
 *
 * UART2 is shared with the expander protocol; every AT phase re-verifies
 * the link and re-asserts the console-safe P17 level. */
static void bt_console_guard(const char *where)
{
    if (bt_gpio_ext_ping() != BK_OK) {
        LOGW("bt: expander PING failed %s\r\n", where);
    }
    bk_err_t err = bt_gpio_ext_write_pin(BT_GPIO_EXT_PIN_USB_MUX_SEL,
                                         BT_GPIO_EXT_USB_MUX_SAFE_LEVEL);
    if (err != BK_OK) {
        LOGW("bt: mux SEL re-assert failed %s (%d) - console may drop\r\n",
             where, err);
    }
}

static void audio_bt_send_mode1_at(void)
{
    if (s_bt_at_mode1) {
        return;
    }
    LOGI("bt: AT+RX=2 / AT+MODE=1 (I2S voice)\r\n");
    bt_gpio_ext_send_at("AT+RX=2");
    bt_wait_clocks_ms(700);
    bt_console_guard("after AT+RX=2");
    bt_gpio_ext_send_at("AT+MODE=1");
    bt_wait_clocks_ms(200);
    bt_console_guard("after AT+MODE=1");
    s_bt_at_mode1 = true;
}

static bool audio_bt_voice_prepare(void)
{
    if (s_bt_voice_mode) {
        return true;
    }
    if (!audio_bh1098_up()) {
        return false;
    }
    /* Slave on the bus before BH1098 is treated as clocking (ESP32 order).
     * Drain RX so the 1280-byte ring cannot overrun while we wait. */
    if (bt_i2s_begin(BT_TX_RB_SIZE, BT_RX_RB_SIZE) != BK_OK) {
        return false;
    }
    LOGI("bt: voice prepare\r\n");
    bt_console_guard("after I2S attach");
    return true;
}

static bool audio_bt_voice_commit(void)
{
    if (s_bt_voice_mode) {
        return true;
    }
    audio_bt_send_mode1_at();
    bt_wait_clocks_ms(200);
    s_bt_voice_mode = true;
    return true;
}

static void bt_i2s_gpio_map(void)
{
    /* re-assert explicitly (same pattern as the UART2 pins in bt_gpio_ext):
     * works even with a stale usr_gpio_cfg. Schematic nets:
     * GPIO34=I2S_WS, 35=I2S_BCK (BH1098 master, we are slave inputs),
     * GPIO36=I2S_DO/NLI2S0DO -> I2S0_DOUT, GPIO37=I2S_DI/NLI2S0DI -> I2S0_DIN.
     *
     * bk_i2s_init() calls gpio_dev_map_by_func(I2S0_DOUT), which walks
     * usr_gpio_cfg in order and used to hit GPIO9 (SDK default group-0
     * leftover) before GPIO36. Rec still worked (DIN is only on 37);
     * speaker I2S never left the SoC. Unmap 9 then force 34-37. */
    gpio_dev_unmap(GPIO_9);
    gpio_dev_unmap(GPIO_34);
    gpio_dev_map(GPIO_34, GPIO_DEV_I2S0_SYNC);
    gpio_dev_unmap(GPIO_35);
    gpio_dev_map(GPIO_35, GPIO_DEV_I2S0_CLK);
    gpio_dev_unmap(GPIO_36);
    gpio_dev_map(GPIO_36, GPIO_DEV_I2S0_DOUT);
    /* unmap resets the pad to GPIO_REG_DEFAULT_VALUE, which drops the
     * usr_gpio CAPACITY_3. Restore it so DOUT can drive BH1098 DIN. */
    bk_gpio_set_capacity(GPIO_36, GPIO_DRIVER_CAPACITY_3);
    gpio_dev_unmap(GPIO_37);
    gpio_dev_map(GPIO_37, GPIO_DEV_I2S0_DIN);
    LOGI("bt: gpio I2S func 36=%lu 37=%lu 9=%lu (DOUT expect 10)\r\n",
         (unsigned long)bk_gpio_get_gpio_func_code(GPIO_36),
         (unsigned long)bk_gpio_get_gpio_func_code(GPIO_37),
         (unsigned long)bk_gpio_get_gpio_func_code(GPIO_9));
}

/* I2S_CHANNEL_1 on DIN/DOUT. Mode 1 is always duplex (ESP32 / protocol).
 * DMA callback is NULL: we poll the ring. */
static bk_err_t bt_i2s_begin(uint32_t tx_rb_size, uint32_t rx_rb_size)
{
    bk_err_t ret;
    bool want_rx = (rx_rb_size != 0);

    if (s_bt_tx_rb != NULL &&
        (want_rx ? (s_bt_rx_rb != NULL) : (s_bt_rx_rb == NULL))) {
        return bk_i2s_start();
    }
    if (s_bt_tx_rb != NULL || s_bt_rx_rb != NULL) {
        LOGE("bt: i2s already up in a different config\r\n");
        return BK_FAIL;
    }

    bt_i2s_gpio_map();

    ret = bk_i2s_driver_init();
    if (ret != BK_OK) {
        LOGE("bt: i2s driver init failed %d\r\n", ret);
        return ret;
    }

    i2s_config_t cfg = DEFAULT_I2S_CONFIG();
    cfg.role        = I2S_ROLE_SLAVE;
    cfg.work_mode   = I2S_WORK_MODE_I2S;
    cfg.sync_length = 0;
    cfg.data_length = 32;
    cfg.store_mode  = I2S_LRCOM_STORE_LRLR;
    cfg.samp_rate   = I2S_SAMP_RATE_16000;
    cfg.pcm_chl_num = 2;
    ret = bk_i2s_init(I2S_GPIO_GROUP_0, &cfg);
    if (ret != BK_OK) {
        LOGE("bt: i2s init failed %d\r\n", ret);
        bk_i2s_driver_deinit();
        return ret;
    }
    gpio_dev_unmap(GPIO_28);
    bt_i2s_gpio_map();
    xzh_pwr_rearm();

    ret = bk_i2s_chl_init(I2S_CHANNEL_1, I2S_TXRX_TYPE_TX,
                          tx_rb_size, NULL, &s_bt_tx_rb);
    if (ret != BK_OK || s_bt_tx_rb == NULL) {
        LOGE("bt: i2s chl1 TX init failed %d\r\n", ret);
        goto fail;
    }
    if (want_rx) {
        ret = bk_i2s_chl_init(I2S_CHANNEL_1, I2S_TXRX_TYPE_RX,
                              rx_rb_size, NULL, &s_bt_rx_rb);
        if (ret != BK_OK || s_bt_rx_rb == NULL) {
            LOGE("bt: i2s chl1 RX init failed %d\r\n", ret);
            goto fail;
        }
    }

    /* Driver mallocs RingBufferContext next to the DMA buffer. After
     * MODE=1 the heap object is overwritten with PCM (MMFAR=sample).
     * Keep the working copy in .bss. */
    s_bt_tx_rb_mem = *s_bt_tx_rb;
    s_bt_tx_rb = &s_bt_tx_rb_mem;
    if (want_rx) {
        s_bt_rx_rb_mem = *s_bt_rx_rb;
        s_bt_rx_rb = &s_bt_rx_rb_mem;
    }

    {
        uint8_t z[256];
        uint32_t filled = 0;
        uint32_t cap = tx_rb_size / 2;

        os_memset(z, 0, sizeof(z));
        while (filled < cap) {
            uint32_t w = ring_buffer_write(s_bt_tx_rb, z, sizeof(z));
            if (w == 0) {
                break;
            }
            filled += w;
        }
        /* DMA reads the 0x28 peri window. Without a flush, the preload
         * zeros stay in cache and DMA streams 0xFF -> DOUT stuck high. */
        flush_dcache(s_bt_tx_rb->address, (long)s_bt_tx_rb->capacity);
    }

    ret = bk_i2s_start();
    if (ret != BK_OK) {
        LOGE("bt: i2s start failed %d\r\n", ret);
        goto fail;
    }
    /* HAL maps 0x2C -> 0x28; pass the CPU pointer. */
    dma_set_src_pause_addr(s_bt_tx_rb->dma_id,
        (uint32_t)&s_bt_tx_rb->address[s_bt_tx_rb->wp]);
    LOGI("bt: i2s up TX%s\r\n", want_rx ? "+RX" : "-only");
    return BK_OK;

fail:
    bk_i2s_chl_deinit(I2S_CHANNEL_1, I2S_TXRX_TYPE_TX);
    if (want_rx) {
        bk_i2s_chl_deinit(I2S_CHANNEL_1, I2S_TXRX_TYPE_RX);
    }
    bk_i2s_deinit();
    bk_i2s_driver_deinit();
    s_bt_tx_rb = s_bt_rx_rb = NULL;
    return (ret != BK_OK) ? ret : BK_FAIL;
}

static void bt_i2s_end(void)
{
    if (s_bt_tx_rb == NULL && s_bt_rx_rb == NULL) {
        return;
    }
    bk_i2s_stop();
    /* SDK bug workaround: bk_i2s_deinit() clears i2s_drv_info=NULL BEFORE
     * calling bk_i2s_chl_deinit(), which then re-reads the NULL global and
     * dereferences NULL->chl_cfg (MemFault at [NULL+0x30], MMFAR=0x30).
     * Deinit the channels explicitly while the global is still valid, so
     * deinit()'s internal chl cleanup becomes a no-op. */
    /* TX-only sessions never init RX. Deinit TX first would free chl1_cfg
     * (both tx/rx NULL), then a unconditional RX deinit hits
     * drv_info->chl1_cfg->tx_cfg at i2s_driver.c:2207 (MMFAR=0). */
    if (s_bt_rx_rb) {
        bk_i2s_chl_deinit(I2S_CHANNEL_1, I2S_TXRX_TYPE_RX);
    }
    bk_i2s_chl_deinit(I2S_CHANNEL_1, I2S_TXRX_TYPE_TX);
    bk_i2s_deinit();
    bk_i2s_driver_deinit();
    s_bt_tx_rb = s_bt_rx_rb = NULL;
}

static void bt_rx_drain(void)
{
    uint8_t dump[256];
    int spins = 0;

    if (s_bt_rx_rb == NULL) {
        return;
    }
    while (spins++ < 64 && ring_buffer_read(s_bt_rx_rb, dump, sizeof(dump)) > 0) {
    }
}

static void bt_wait_clocks_ms(uint32_t ms)
{
    uint32_t t = 0;

    while (t < ms) {
        bt_rx_drain();
        rtos_delay_milliseconds(5);
        t += 5;
    }
}

/* CPU SRAM is 0x2C/0x3C; DMA engine reports 0x28/0x38 (bit26). */
static uint32_t bt_sram_cpu(uint32_t addr)
{
    uint32_t top = addr & 0xFF000000u;

    if (top == 0x28000000u || top == 0x38000000u) {
        return addr | 0x04000000u;
    }
    return addr;
}

/* Pull rb->rp from the DMA src pointer, correcting the 0x28/0x2C alias.
 * The SDK does `dma_src - cpu_ptr` and underflows (~4 GB), so the ring
 * either looks permanently full (dma_id=MAX, never drains) or permanently
 * empty. That was the silent-speaker + 10 ms click. */
static void bt_tx_sync_rp(void)
{
    dma_id_t id;
    uint32_t src, base, cap, off;

    if (s_bt_tx_rb == NULL) {
        return;
    }
    id = s_bt_tx_rb->dma_id;
    if (id == DMA_ID_MAX || !bk_dma_get_enable_status(id)) {
        return;
    }
    src  = bt_sram_cpu(dma_get_src_read_addr(id));
    base = (uint32_t)s_bt_tx_rb->address;
    cap  = s_bt_tx_rb->capacity;
    if (src >= base && (off = src - base) < cap) {
        s_bt_tx_rb->rp = off;
    }
}

static uint32_t bt_tx_fill(void)
{
    uint32_t wp, rp, cap;

    if (s_bt_tx_rb == NULL) {
        return 0;
    }
    bt_tx_sync_rp();
    wp  = s_bt_tx_rb->wp;
    rp  = s_bt_tx_rb->rp;
    cap = s_bt_tx_rb->capacity;
    return wp >= rp ? wp - rp : cap - rp + wp;
}

static void bt_tx_diag(const char *where)
{
    dma_id_t id;
    uint32_t src = 0, en = 0, pause = 0;

    if (s_bt_tx_rb == NULL) {
        LOGI("bt dma %s: rb null\r\n", where);
        return;
    }
    id = s_bt_tx_rb->dma_id;
    if (id != DMA_ID_MAX) {
        en    = bk_dma_get_enable_status(id);
        src   = dma_get_src_read_addr(id);
        pause = bk_dma_get_repeat_rd_pause(id);
    }
    bt_tx_sync_rp();
    LOGI("bt dma %s: id=%d en=%lu pause=%lu src=0x%lx cpu=0x%lx buf=0x%lx cap=%lu wp=%lu rp=%lu fill=%lu\r\n",
         where, (int)id, (unsigned long)en, (unsigned long)pause,
         (unsigned long)src, (unsigned long)bt_sram_cpu(src),
         (unsigned long)(uint32_t)s_bt_tx_rb->address,
         (unsigned long)s_bt_tx_rb->capacity,
         (unsigned long)s_bt_tx_rb->wp,
         (unsigned long)s_bt_tx_rb->rp,
         (unsigned long)bt_tx_fill());
}

static uint32_t bt_tx_write(uint8_t *data, uint32_t len)
{
    dma_id_t id = s_bt_tx_rb->dma_id;
    uint32_t n;

    /* Sync rp ourselves, then write as a software ring so the SDK does
     * not recompute rp as (0x28 src) - (0x2C ptr). */
    bt_tx_sync_rp();
    s_bt_tx_rb->dma_id = DMA_ID_MAX;
    n = ring_buffer_write(s_bt_tx_rb, data, len);
    s_bt_tx_rb->dma_id = id;
    if (n > 0) {
        flush_dcache(s_bt_tx_rb->address, (long)s_bt_tx_rb->capacity);
        if (id != DMA_ID_MAX) {
            dma_set_src_pause_addr(id,
                (uint32_t)&s_bt_tx_rb->address[s_bt_tx_rb->wp]);
        }
    }
    return n;
}

/* Push `len` bytes into the TX DMA rb, tolerating partial writes while the
 * DMA drains at 128 KB/s. Returns false when stopped via `audio stop`. */
static bool bt_tx_push(const uint8_t *data, uint32_t len, uint32_t *stalls)
{
    uint32_t off = 0;

    while (off < len && !s_play_stop) {
        uint32_t w = bt_tx_write((uint8_t *)data + off, len - off);
        if (w == 0) {
            (*stalls)++;
            bt_rx_drain();
            rtos_delay_milliseconds(1);
            continue;
        }
        off += w;
        bt_rx_drain();
    }
    return off == len;
}

static void audio_bt_tone_task(void *arg)
{
    uint32_t ms = (uint32_t)arg;
    uint32_t total_frames = BT_I2S_RATE * ms / 1000;
    uint32_t done_frames = 0, stalls = 0;
    int32_t buf[BT_TX_CHUNK_FRAMES * 2];

    LOGI("bt tone: %lu ms of %u Hz sine -> I2S0 -> BH1098 -> speaker\r\n",
         (unsigned long)ms, BT_TONE_HZ);

    bt_i2s_end();
    s_bt_voice_mode = false;

    if (!audio_bt_voice_prepare()) {
        goto out;
    }
    audio_pa_set(true);
    rtos_delay_milliseconds(PA_SETTLE_MS);

    if (bt_i2s_begin(BT_TX_RB_SIZE, BT_RX_RB_SIZE) != BK_OK) {
        audio_pa_set(false);
        goto out;
    }
    if (!audio_bt_voice_commit()) {
        bk_i2s_stop();
        audio_pa_set(false);
        goto out;
    }
    bt_tx_diag("after attach");

    uint32_t last_sec = 0;
    while (done_frames < total_frames && !s_play_stop) {
        uint32_t n = total_frames - done_frames;
        if (n > BT_TX_CHUNK_FRAMES) {
            n = BT_TX_CHUNK_FRAMES;
        }
        for (uint32_t i = 0; i < n; i++) {
            int32_t v = ((int32_t)s_sine1k[(done_frames + i) & 15]) << 16;
            buf[i * 2]     = v;
            buf[i * 2 + 1] = v;
        }
        if (!bt_tx_push((const uint8_t *)buf, n * 8, &stalls)) {
            break;
        }
        done_frames += n;
        if (done_frames / BT_I2S_RATE > last_sec) {
            last_sec = done_frames / BT_I2S_RATE;
            LOGI("bt tone %lu ms: fill=%lu stalls=%lu\r\n",
                 (unsigned long)(done_frames / (BT_I2S_RATE / 1000)),
                 (unsigned long)bt_tx_fill(),
                 (unsigned long)stalls);
            bt_tx_diag("tone");
        }
    }

    for (uint32_t t = 0; t < 300; t++) {
        bt_rx_drain();
        if (s_play_stop || bt_tx_fill() == 0) {
            break;
        }
        rtos_delay_milliseconds(10);
    }
    /* ESP32 style: stop the data flow but KEEP the I2S duplex attached
     * (bk_i2s_stop only halts the DMA + disables the interface; the
     * channels/buffers stay allocated for the next bt command). Full
     * teardown only happens via `audio bt off`. */
    bk_i2s_stop();
    audio_pa_set(false);
    LOGI("bt tone done: %lu/%lu frames, %lu stalls\r\n",
         (unsigned long)done_frames, (unsigned long)total_frames,
         (unsigned long)stalls);

out:
    s_play_active = false;
    s_play_thread = NULL;
    rtos_delete_thread(NULL);
}

static void audio_do_bt_tone(uint32_t ms)
{
    if (s_rec_active || s_play_active) {
        LOGE("busy - `audio stop` first\r\n");
        return;
    }
    s_play_stop   = false;
    s_play_active = true;
    bk_err_t err = rtos_create_thread(&s_play_thread, 5, "bt_tone",
                                      audio_bt_tone_task, 4096, (void *)ms);
    if (err != BK_OK) {
        LOGE("bt tone task create failed: %d\r\n", err);
        s_play_active = false;
    }
}

static void audio_bt_play_task(void *arg)
{
    play_job_t *job = (play_job_t *)arg;
    int fd = -1;
    uint8_t *in = NULL;
    int32_t *out = NULL;
    uint32_t rate = 0, data_off = 0, data_bytes = 0;
    uint16_t chans = 0, bits = 0;
    uint32_t stalls = 0, played = 0;
    uint32_t in_bpc;                               /* bytes per input sample */

    fd = bk_vfs_open(job->path, O_RDONLY);
    if (fd < 0) {
        LOGE("bt play: open %s failed\r\n", job->path);
        goto out;
    }
    /* .pcm is raw s16le stereo @ 16 kHz (no RIFF). WAV still used for rec dumps. */
    if (path_is_pcm(job->path)) {
        off_t sz = bk_vfs_lseek(fd, 0, SEEK_END);
        if (sz <= 0) {
            LOGE("bt play: empty pcm %s\r\n", job->path);
            goto out;
        }
        rate = BT_I2S_RATE;
        chans = 2;
        bits = 16;
        data_off = 0;
        data_bytes = (uint32_t)sz;
        data_bytes -= data_bytes % 4u;
    } else if (wav_parse(fd, &rate, &chans, &bits, &data_off, &data_bytes) != BK_OK) {
        goto out;
    }
    if (rate != BT_I2S_RATE || (bits != 16 && bits != 32)) {
        LOGE("bt play: need %u Hz 16/32-bit PCM (BH1098 voice link), "
             "got %lu Hz %u bit\r\n",
             BT_I2S_RATE, (unsigned long)rate, bits);
        goto out;
    }
    in_bpc = bits / 8;
    LOGI("bt play %s: %u Hz %u ch %u bit, %lu bytes%s\r\n",
         job->path, rate, chans, bits, (unsigned long)data_bytes,
         path_is_pcm(job->path) ? " (raw pcm)" : "");

    bt_i2s_end();
    s_bt_voice_mode = false;

    if (!audio_bt_voice_prepare()) {
        goto out;
    }
    audio_pa_set(true);                     /* P4=1 analog mux + P25 PA */
    rtos_delay_milliseconds(PA_SETTLE_MS);

    if (bt_i2s_begin(BT_TX_RB_SIZE, BT_RX_RB_SIZE) != BK_OK) {
        audio_pa_set(false);
        goto out;
    }
    if (!audio_bt_voice_commit()) {
        bt_i2s_end();
        audio_pa_set(false);
        goto out;
    }
    bt_tx_diag("play after attach");

    in  = os_malloc(BT_TX_CHUNK_FRAMES * 2 * in_bpc);
    out = os_malloc(BT_TX_CHUNK_FRAMES * 2 * 4);
    if (!in || !out) {
        LOGE("bt play: buf alloc failed\r\n");
        goto out_i2s;
    }
    if (bk_vfs_lseek(fd, (off_t)data_off, SEEK_SET) != (off_t)data_off) {
        LOGE("bt play: seek to data failed\r\n");
        goto out_i2s;
    }

    uint32_t left = data_bytes;
    uint32_t frame_in = chans * in_bpc;
    uint32_t sec_frames = 0;
    int32_t mic_pk = 0;
    int32_t ref_pk = 0;
    while (left > 0 && !s_play_stop) {
        uint32_t want = left < (uint32_t)(BT_TX_CHUNK_FRAMES * frame_in)
                        ? left : (uint32_t)(BT_TX_CHUNK_FRAMES * frame_in);
        want -= want % frame_in;
        if (want == 0) {
            break;
        }
        int n = bk_vfs_read(fd, in, want);
        if (n <= 0) {
            LOGE("bt play: SD read %d\r\n", n);
            break;
        }
        uint32_t frames = (uint32_t)n / frame_in;
        if (bits == 32) {
            const int32_t *src = (const int32_t *)in;
            for (uint32_t i = 0; i < frames; i++) {
                /* Mic is slot1, >>16. Slot0 is the reference, logged only. */
                int32_t mic = (chans == 2) ? src[i * 2 + 1] : src[i];
                int32_t ref = (chans == 2) ? src[i * 2] : 0;
                int32_t pcm = mic >> 16;
                int32_t r16 = ref >> 16;
                int am;
                int ar;

                if (pcm > 32767) {
                    pcm = 32767;
                } else if (pcm < -32768) {
                    pcm = -32768;
                }
                if (r16 > 32767) {
                    r16 = 32767;
                } else if (r16 < -32768) {
                    r16 = -32768;
                }
                am = (int)pcm;
                ar = (int)r16;
                if (am < 0) {
                    am = -am;
                }
                if (ar < 0) {
                    ar = -ar;
                }
                if (am > mic_pk) {
                    mic_pk = am;
                }
                if (ar > ref_pk) {
                    ref_pk = ar;
                }
                pcm <<= 16;
                out[i * 2]     = pcm;
                out[i * 2 + 1] = pcm;
            }
        } else {
            const int16_t *src = (const int16_t *)in;
            for (uint32_t i = 0; i < frames; i++) {
                if (chans == 2) {
                    out[i * 2]     = ((int32_t)src[i * 2])     << 16;
                    out[i * 2 + 1] = ((int32_t)src[i * 2 + 1]) << 16;
                } else {
                    int32_t v = ((int32_t)src[i]) << 16;
                    out[i * 2]     = v;
                    out[i * 2 + 1] = v;
                }
            }
        }
        if (!bt_tx_push((const uint8_t *)out, frames * 8, &stalls)) {
            break;
        }
        played += frames;
        left -= (uint32_t)n;
        if (bits == 32) {
            sec_frames += frames;
            if (sec_frames >= BT_I2S_RATE) {
                LOGI("bt play mic=%ld ref=%ld frames=%lu\r\n",
                     (long)mic_pk, (long)ref_pk, (unsigned long)sec_frames);
                sec_frames = 0;
                mic_pk = 0;
                ref_pk = 0;
            }
        }
    }
    LOGI("bt play: %lu frames pumped, %lu stalls, draining...\r\n",
         (unsigned long)played, (unsigned long)stalls);

    for (uint32_t t = 0; t < 300; t++) {
        bt_rx_drain();
        if (s_play_stop || bt_tx_fill() == 0) {
            break;
        }
        rtos_delay_milliseconds(10);
    }

out_i2s:
    bk_i2s_stop();              /* keep the duplex attached, stop the DMA */
    audio_pa_set(false);
    if (in) {
        os_free(in);
    }
    if (out) {
        os_free(out);
    }
out:
    if (fd >= 0) {
        bk_vfs_close(fd);
    }
    os_free(job);
    s_play_active = false;
    s_play_thread = NULL;
    LOGI("bt play done\r\n");
    rtos_delete_thread(NULL);
}

static void audio_do_bt_play(const char *name)
{
    if (s_rec_active || s_play_active) {
        LOGE("busy - `audio stop` first\r\n");
        return;
    }
    if (cli_app_storage_ensure_mounted() != (int)BK_OK) {
        LOGE("SD not mounted (MSC up? `msc off`)\r\n");
        return;
    }

    play_job_t *job = os_zalloc(sizeof(play_job_t));
    if (job == NULL) {
        return;
    }
    os_snprintf(job->path, sizeof(job->path), SD_MOUNT_PATH "/%s", name);

    s_play_stop   = false;
    s_play_active = true;
    bk_err_t err = rtos_create_thread(&s_play_thread, 5, "bt_play",
                                      audio_bt_play_task, 4096, job);
    if (err != BK_OK) {
        LOGE("bt play task create failed: %d\r\n", err);
        os_free(job);
        s_play_active = false;
    }
}

typedef struct {
    int      fd;
    uint32_t max_bytes;          /* 0 = until `audio stop` */
    char     path[96];
} bt_rec_job_t;

static void audio_bt_rec_task(void *arg)
{
    bt_rec_job_t *job = (bt_rec_job_t *)arg;
    uint8_t hdr[44];
    uint8_t *buf = NULL;
    uint32_t data_bytes = 0;
    uint32_t sec_frames = 0;
    int32_t peak0_12 = 0, peak1_12 = 0;
    int32_t peak0_16 = 0, peak1_16 = 0;

    /* raw 32-bit stereo dump: slot0/slot1 straight off the wire, so the
     * exact wire format can be inspected on a PC (Audacity opens 32-bit
     * PCM WAV fine). */
    wav_build_header(hdr, 0, BT_I2S_RATE, 2, 32);
    if (bk_vfs_write(job->fd, hdr, 44) != 44) {
        LOGE("bt rec: header write failed\r\n");
        goto out;
    }

    /* Rec is Mode 1 I2S. Drop any session left by `audio pa on` / MODE=3
     * so we never reuse a poisoned DMA ring. Chip is already Mode 1. */
    bt_i2s_end();
    s_bt_voice_mode = false;

    if (!audio_bt_voice_prepare()) {
        goto out;
    }
    if (bt_i2s_begin(BT_TX_RB_SIZE, BT_RX_RB_SIZE) != BK_OK) {
        goto out;
    }
    if (!audio_bt_voice_commit()) {
        bt_i2s_end();
        goto out;
    }
    bt_wait_clocks_ms(400);                 /* lock to Mode-1 BCK/WS */ 

    buf = os_malloc(BT_RX_CHUNK);
    if (!buf) {
        LOGE("bt rec: buf alloc failed\r\n");
        goto out_i2s;
    }

    LOGI("bt rec -> %s (16 kHz 32-bit stereo raw, mode 1)%s\r\n", job->path,
         job->max_bytes ? "" : " - `audio stop` to finish");

    while (!s_rec_stop && (job->max_bytes == 0 || data_bytes < job->max_bytes)) {
        uint32_t n = ring_buffer_read(s_bt_rx_rb, buf, BT_RX_CHUNK);
        if (n == 0) {
            rtos_delay_milliseconds(2);
            continue;
        }
        n -= n % 8;                               /* whole stereo frames */
        int w = bk_vfs_write(job->fd, buf, n);
        if (w != (int)n) {
            LOGE("bt rec: SD write %d/%lu - abort\r\n", w, (unsigned long)n);
            break;
        }
        /* Mic is slot1 >>16. Slot0 >>16 is the reference. >>12 is logged
         * only to show the 16x clip. */
        const int32_t *w32 = (const int32_t *)buf;
        for (uint32_t i = 0; i < n / 8; i++) {
            int32_t a12 = w32[i * 2]     >> 12;
            int32_t b12 = w32[i * 2 + 1] >> 12;
            int32_t a16 = w32[i * 2]     >> 16;
            int32_t b16 = w32[i * 2 + 1] >> 16;
            if (a12 < 0) { a12 = -a12; }
            if (b12 < 0) { b12 = -b12; }
            if (a16 < 0) { a16 = -a16; }
            if (b16 < 0) { b16 = -b16; }
            if (a12 > peak0_12) { peak0_12 = a12; }
            if (b12 > peak1_12) { peak1_12 = b12; }
            if (a16 > peak0_16) { peak0_16 = a16; }
            if (b16 > peak1_16) { peak1_16 = b16; }
        }
        data_bytes += n;
        sec_frames += n / 8;
        if (sec_frames >= BT_I2S_RATE) {
            /* slot1 >>16 = mic, slot0 >>16 = reference. >>12 kept so a
             * clip (about 16x the >>16 peak) is still visible. */
            LOGI("bt rec %3lu s: mic=%ld ref=%ld frames=%lu  >>12 s0=%ld s1=%ld\r\n",
                 (unsigned long)(data_bytes / (BT_I2S_RATE * 8)),
                 (long)peak1_16, (long)peak0_16, (unsigned long)sec_frames,
                 (long)peak0_12, (long)peak1_12);
            sec_frames = 0;
            peak0_12 = peak1_12 = peak0_16 = peak1_16 = 0;
        }
    }

    /* final header with the real data size */
    wav_build_header(hdr, data_bytes, BT_I2S_RATE, 2, 32);
    if (bk_vfs_lseek(job->fd, 0, SEEK_SET) == 0) {
        (void)bk_vfs_write(job->fd, hdr, 44);
    } else {
        LOGW("bt rec: header patch lseek failed\r\n");
    }
    LOGI("bt rec: %lu bytes (%lu ms) -> %s\r\n", (unsigned long)data_bytes,
         (unsigned long)(data_bytes / (BT_I2S_RATE * 8 / 1000)), job->path);

out_i2s:
    bk_i2s_stop();              /* keep the duplex attached, stop the DMA */
    if (buf) {
        os_free(buf);
    }
out:
    if (job->fd >= 0) {
        bk_vfs_close(job->fd);
    }
    os_free(job);
    s_rec_active = false;
    s_rec_thread = NULL;
    rtos_delete_thread(NULL);
}

static void audio_do_bt_rec(const char *name, uint32_t seconds)
{
    if (s_rec_active || s_play_active) {
        LOGE("busy - `audio stop` first\r\n");
        return;
    }
    if (cli_app_storage_ensure_mounted() != (int)BK_OK) {
        LOGE("SD not mounted (MSC up? `msc off`)\r\n");
        return;
    }

    bt_rec_job_t *job = os_zalloc(sizeof(bt_rec_job_t));
    if (job == NULL) {
        return;
    }
    os_snprintf(job->path, sizeof(job->path), SD_MOUNT_PATH "/%s", name);
    job->fd = bk_vfs_open(job->path, O_WRONLY | O_CREAT | O_TRUNC);
    if (job->fd < 0) {
        LOGE("open %s failed\r\n", job->path);
        os_free(job);
        return;
    }
    job->max_bytes = seconds ? seconds * (BT_I2S_RATE * 2 * 4) : 0;

    s_rec_stop   = false;
    s_rec_active = true;
    bk_err_t err = rtos_create_thread(&s_rec_thread, 5, "bt_rec",
                                      audio_bt_rec_task, 4096, job);
    if (err != BK_OK) {
        LOGE("bt rec task create failed: %d\r\n", err);
        bk_vfs_close(job->fd);
        os_free(job);
        s_rec_active = false;
    }
}

#endif /* CONFIG_I2S */

/* ---------------- CLI ---------------- */

static void audio_cmd(char *pcWriteBuffer, int xWriteBufferLen, int argc, char **argv)
{
    (void)pcWriteBuffer;
    (void)xWriteBufferLen;

    if (argc < 2) {
        goto help;
    }

    if (os_strcmp(argv[1], "rec") == 0 && argc >= 3) {
        uint32_t seconds = argc >= 4 ? os_strtoul(argv[3], NULL, 0) : 0;
        uint32_t rate    = argc >= 5 ? os_strtoul(argv[4], NULL, 0) : AUD_DEFAULT_RATE;
        uint32_t ch      = argc >= 6 ? os_strtoul(argv[5], NULL, 0) : 0;
        audio_do_rec(argv[2], seconds, rate, ch);
        return;
    }
    if (os_strcmp(argv[1], "stop") == 0) {
        if (!s_rec_active && !s_play_active) {
            LOGI("nothing running\r\n");
            return;
        }
        s_rec_stop  = true;
        s_play_stop = true;
        LOGI("stop requested\r\n");
        return;
    }
    if (os_strcmp(argv[1], "play") == 0 && argc >= 3) {
        if (argc >= 4) {
            s_play_vol_db = (float)strtod(argv[3], NULL);
        }
        audio_do_play(argv[2]);
        return;
    }
    if (os_strcmp(argv[1], "mp3") == 0 && argc >= 3) {
#if CONFIG_ADK_MP3_DECODER
        audio_do_mp3(argv[2]);
#else
        LOGE("mp3 support not compiled (CONFIG_ADK_MP3_DECODER=n)\r\n");
#endif
        return;
    }
    if (os_strcmp(argv[1], "pa") == 0 && argc >= 3) {
        if (os_strcmp(argv[2], "on") == 0) {
            audio_pa_set(true);
            return;
        }
        if (os_strcmp(argv[2], "off") == 0) {
            audio_pa_set(false);
            return;
        }
    }
    if (os_strcmp(argv[1], "gain") == 0 && argc >= 3) {
        s_rec_gain_db = (float)strtod(argv[2], NULL);
        if (s_rec_active && s_rec) {
            (void)audio_record_set_adc_gain(s_rec, s_rec_gain_db);
        }
        char db_str[12];
        LOGI("rec adc gain = %s dB\r\n", fmt_db(s_rec_gain_db, db_str));
        return;
    }
    if (os_strcmp(argv[1], "vol") == 0 && argc >= 3) {
        s_play_vol_db = (float)strtod(argv[2], NULL);
        if (s_play_active && s_play) {
            (void)audio_play_set_volume(s_play, s_play_vol_db);
        }
        char db_str[12];
        LOGI("play volume = %s dB\r\n", fmt_db(s_play_vol_db, db_str));
        return;
    }
    if (os_strcmp(argv[1], "bt") == 0 && argc >= 3) {
#if CONFIG_I2S
        if (os_strcmp(argv[2], "mode") == 0) {
            s_bt_at_mode1 = false;
            s_bt_voice_mode = false;
            bt_i2s_end();
            if (!audio_bh1098_up() ||
                bt_i2s_begin(BT_TX_RB_SIZE, BT_RX_RB_SIZE) != BK_OK) {
                LOGE("bt voice mode entry failed\r\n");
                return;
            }
            audio_bt_send_mode1_at();
            s_bt_voice_mode = true;
            LOGI("bt voice mode entered (I2S TX+RX, AT forced)\r\n");
            return;
        }
        if (os_strcmp(argv[2], "off") == 0) {
            /* full teardown: stop DMA, release channels/buffers/driver */
            bt_i2s_end();
            s_bt_voice_mode = false;
            LOGI("bt I2S released\r\n");
            return;
        }
        if (os_strcmp(argv[2], "tone") == 0) {
            uint32_t ms = 3000;
            if (argc >= 4) {
                ms = os_strtoul(argv[3], NULL, 10);
                if (ms == 0 || ms > 60000) {
                    LOGE("ms 1..60000\r\n");
                    return;
                }
            }
            audio_do_bt_tone(ms);
            return;
        }
        if (os_strcmp(argv[2], "play") == 0 && argc >= 4) {
            audio_do_bt_play(argv[3]);
            return;
        }
        if (os_strcmp(argv[2], "rec") == 0 && argc >= 4) {
            uint32_t sec = 0;
            if (argc >= 5) {
                sec = os_strtoul(argv[4], NULL, 10);
            }
            audio_do_bt_rec(argv[3], sec);
            return;
        }
        LOGE("usage: audio bt mode | tone [ms] | play <pcm|wav> | rec <wav> [sec]\r\n");
#else
        LOGE("bt audio not compiled (CONFIG_I2S=n)\r\n");
#endif
        return;
    }

    if (os_strcmp(argv[1], "info") == 0) {
        LOGI("rec: %s, play: %s, PA: %s, BH1098: %s\r\n",
             s_rec_active ? "RECORDING" : "idle",
             s_play_active ? "PLAYING" : "idle",
             s_pa_on ? "on" : "off",
             s_bh1098_ready ? "linked" : "not probed");
        char gain_str[12], vol_str[12];
        LOGI("gain %s dB, vol %s dB, frame %u B, pool %u B\r\n",
             fmt_db(s_rec_gain_db, gain_str), fmt_db(s_play_vol_db, vol_str),
             AUD_FRAME_BYTES, AUD_FRAME_BYTES * AUD_POOL_FRAMES);
        return;
    }

help:
    LOGI("usage:\r\n"
         "  audio rec <file.wav> [seconds] [rate] [ch]  (0=until stop, 16000, MIC1)\r\n"
         "  audio stop\r\n"
         "  audio play <file.wav> [volume_dB]\r\n"
         "  audio mp3 <name>  (plays /sd0/mp3/<name>, .mp3 auto-appended)\r\n"
         "  audio pa on|off\r\n"
         "  audio gain <dB> | audio vol <dB> | audio info\r\n"
         "  audio bt mode              force AT+RX=2 / AT+MODE=1 (reboots if already Mode 1)\r\n"
         "  audio bt off               full I2S teardown (rarely needed)\r\n"
         "  audio bt tone [ms]         1 kHz sine -> BH1098 -> speaker (no SD needed)\r\n"
         "  audio bt play <f.pcm|.wav> 16 kHz s16le stereo PCM (or WAV) -> speaker\r\n"
         "  audio bt rec <f.wav> [s]   BH1098 I2S mic -> raw 32-bit stereo WAV\r\n");
}

static const struct cli_command s_audio_commands[] = {
    {"audio", "audio rec|stop|play|mp3|bt|pa|gain|vol|info", audio_cmd},
};

int cli_app_audio_init(void)
{
#if CONFIG_ADK_MP3_DECODER && APP_AUDIO_MP3_AUTOTEST
    beken_thread_t autotest = NULL;
    if (rtos_create_thread(&autotest, 4, "mp3_auto",
                           audio_mp3_autotest_task, 2048, NULL) != BK_OK) {
        LOGW("mp3 autotest task create failed\r\n");
    }
#endif
    return cli_register_commands(s_audio_commands,
                                 sizeof(s_audio_commands) / sizeof(s_audio_commands[0]));
}

int cli_app_audio_bt_rec(const char *name, uint32_t seconds)
{
#if CONFIG_I2S
    audio_do_bt_rec(name, seconds);
    return s_rec_active ? 0 : -1;
#else
    (void)name;
    (void)seconds;
    return -1;
#endif
}

int cli_app_audio_bt_play(const char *name)
{
#if CONFIG_I2S
    audio_do_bt_play(name);
    return s_play_active ? 0 : -1;
#else
    (void)name;
    return -1;
#endif
}

bool cli_app_audio_bt_busy(void)
{
    return s_rec_active || s_play_active;
}

void cli_app_audio_bt_stop(void)
{
    s_rec_stop  = true;
    s_play_stop = true;
}

void cli_app_audio_bt_invalidate_mode(void)
{
#if CONFIG_I2S
    s_bt_at_mode1 = false;
    s_bt_voice_mode = false;
#endif
}

#else /* !(CONFIG_AUDIO_RECORD && CONFIG_AUDIO_PLAY && ...) */

int cli_app_audio_init(void)
{
    return 0;
}

int cli_app_audio_bt_rec(const char *name, uint32_t seconds)
{
    (void)name;
    (void)seconds;
    return -1;
}

int cli_app_audio_bt_play(const char *name)
{
    (void)name;
    return -1;
}

bool cli_app_audio_bt_busy(void)
{
    return false;
}

void cli_app_audio_bt_stop(void)
{
}

void cli_app_audio_bt_invalidate_mode(void)
{
}

#endif
