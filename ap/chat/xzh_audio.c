/*
 * BH1098 I2S voice path for the chat page.
 * Same duplex Mode-1 attach as audio_cli: GPIO47 high, I2S0 slave 32-bit
 * @16 kHz, AT+RX=2 / AT+MODE=1 once, PA on BH1098 P25, analog mux P4=1.
 * Mic is I2S slot1 (second 32-bit word, Beken LRLR). ESP32's "left"
 * is this word on BK. Sample sits in bits 31:16: use >>16 (rec s1).
 * Slot0 is the other slot (ESP right / echo reference). Uplink and KWS
 * still get slot1 only. A stereo frame is 8 bytes; RX rp/pause move by
 * 8 only. Both peaks are logged once a second.
 */
#include <stdio.h>
#include <string.h>

#include "xzh_audio.h"
#include "xzh_pwr.h"

#include "os/os.h"
#include "os/mem.h"
#include <components/log.h>
#include <driver/gpio.h>
#include "gpio_driver.h"
#include "bt_gpio_ext.h"

#if CONFIG_I2S
#include <driver/i2s.h>
#include <driver/dma.h>
#include <driver/audio_ring_buff.h>
#include "cache.h"

uint32_t dma_get_src_read_addr(dma_id_t id);
uint32_t dma_get_dest_write_addr(dma_id_t id);
bk_err_t dma_set_src_pause_addr(dma_id_t id, uint32_t addr);
bk_err_t dma_set_dst_pause_addr(dma_id_t id, uint32_t addr);
#endif

#define TAG "xzh_aud"
#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGW(...) BK_LOGW(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)

static int s_mem_i2s_n;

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

#define BH1098_RAIL_GPIO GPIO_47
#define PA_SETTLE_MS     20
#define BT_I2S_RATE      16000
#define BT_TX_RB_SIZE    1280
#define BT_RX_RB_SIZE    (8 * 1024)
#define BT_RX_CHUNK      640
#define BT_TX_CHUNK      64
#define BT_SLOT_BYTES    8u

#if CONFIG_I2S
static uint8_t s_rx_chunk[BT_RX_CHUNK] __attribute__((aligned(8)));
static int32_t s_tx_slot[BT_TX_CHUNK * 2];
#endif

#if CONFIG_I2S
static RingBufferContext s_tx_mem;
static RingBufferContext s_rx_mem;
static RingBufferContext *s_tx;
static RingBufferContext *s_rx;
#endif
static int s_open;
static int s_pa;
static int s_tx_ok = 1;
static int s_vol = 100;
static int s_mode1;
static int s_bh_up;
static beken_mutex_t s_lock;

static void audio_lock(void)
{
    if (s_lock == NULL) {
        if (rtos_init_mutex(&s_lock) != kNoErr) {
            s_lock = NULL;
        }
    }
    if (s_lock != NULL) {
        rtos_lock_mutex(&s_lock);
    }
}

static void audio_unlock(void)
{
    if (s_lock != NULL) {
        rtos_unlock_mutex(&s_lock);
    }
}

static int bh1098_up(void)
{
    int i;

    if (s_bh_up) {
        return 1;
    }
    bk_gpio_enable_output(BH1098_RAIL_GPIO);
    bk_gpio_set_output_high(BH1098_RAIL_GPIO);
    bt_gpio_ext_init();
    for (i = 0; i < 10; i++) {
        if (bt_gpio_ext_ping() == BK_OK) {
            s_bh_up = 1;
            break;
        }
        rtos_delay_milliseconds(100);
    }
    if (!s_bh_up) {
        LOGE("BH1098 not answering\r\n");
        return 0;
    }
    (void)bt_gpio_ext_write_pin(BT_GPIO_EXT_PIN_USB_MUX_SEL,
                                BT_GPIO_EXT_USB_MUX_SAFE_LEVEL);
    return 1;
}

void xzh_audio_pa(int on)
{
    uint8_t level;

    on = on ? 1 : 0;
    if (s_pa == on) {
        return;
    }
    if (!bh1098_up()) {
        return;
    }
    if (on) {
        (void)bt_gpio_ext_write_pin(BT_GPIO_EXT_PIN_AUDIO_MUX_SEL,
                                    BT_GPIO_EXT_AUDIO_MUX_BT_LEVEL);
    }
    level = on ? BT_GPIO_EXT_PA_ON_LEVEL : (BT_GPIO_EXT_PA_ON_LEVEL ? 0 : 1);
    if (bt_gpio_ext_write_pin(BT_GPIO_EXT_PIN_PA_EN, level) != BK_OK) {
        LOGE("PA write fail\r\n");
        return;
    }
    s_pa = on;
}

void xzh_audio_allow_tx(int on)
{
    s_tx_ok = on ? 1 : 0;
    if (!s_tx_ok) {
        xzh_audio_pa(0);
    }
}

#if CONFIG_I2S
static void i2s_gpio_map(void)
{
    gpio_dev_unmap(GPIO_9);
    gpio_dev_unmap(GPIO_34);
    gpio_dev_map(GPIO_34, GPIO_DEV_I2S0_SYNC);
    gpio_dev_unmap(GPIO_35);
    gpio_dev_map(GPIO_35, GPIO_DEV_I2S0_CLK);
    gpio_dev_unmap(GPIO_36);
    gpio_dev_map(GPIO_36, GPIO_DEV_I2S0_DOUT);
    bk_gpio_set_capacity(GPIO_36, GPIO_DRIVER_CAPACITY_3);
    gpio_dev_unmap(GPIO_37);
    gpio_dev_map(GPIO_37, GPIO_DEV_I2S0_DIN);
}

static uint32_t sram_cpu(uint32_t addr)
{
    uint32_t top = addr & 0xFF000000u;

    if (top == 0x28000000u || top == 0x38000000u) {
        return addr | 0x04000000u;
    }
    return addr;
}

static void tx_sync_rp(void)
{
    dma_id_t id;
    uint32_t src, base, cap, off;

    if (s_tx == NULL) {
        return;
    }
    id = s_tx->dma_id;
    if (id == DMA_ID_MAX || !bk_dma_get_enable_status(id)) {
        return;
    }
    src = sram_cpu(dma_get_src_read_addr(id));
    base = (uint32_t)s_tx->address;
    cap = s_tx->capacity;
    if (src >= base && (off = src - base) < cap) {
        s_tx->rp = off;
    }
}

static uint32_t tx_write(uint8_t *data, uint32_t len)
{
    dma_id_t id;
    uint32_t n;

    if (s_tx == NULL) {
        return 0;
    }
    id = s_tx->dma_id;
    tx_sync_rp();
    s_tx->dma_id = DMA_ID_MAX;
    n = ring_buffer_write(s_tx, data, len);
    s_tx->dma_id = id;
    if (n > 0) {
        flush_dcache(s_tx->address, (long)s_tx->capacity);
        if (id != DMA_ID_MAX) {
            dma_set_src_pause_addr(id, (uint32_t)&s_tx->address[s_tx->wp]);
        }
    }
    return n;
}

/* SDK ring_buffer_read treats DMA_WRITE wp==rp as full. Empty RX then
 * dumps the whole ring of unwritten SRAM as PCM (~360 fps, peak=32768).
 * Dest addr may also be the 0x28 SRAM alias; match TX and use sram_cpu. */
static uint32_t rx_filled(void)
{
    dma_id_t id;
    uint32_t dest_raw, dest, base, cap, wp, rp;
    static uint32_t s_bad_ms;

    if (s_rx == NULL) {
        return 0;
    }
    id = s_rx->dma_id;
    cap = s_rx->capacity;
    rp = s_rx->rp;
    if (id == DMA_ID_MAX || !bk_dma_get_enable_status(id)) {
        wp = s_rx->wp;
    } else {
        dest_raw = dma_get_dest_write_addr(id);
        dest = sram_cpu(dest_raw);
        base = (uint32_t)s_rx->address;
        if (dest < base) {
            uint32_t now = rtos_get_time();

            if (s_bad_ms == 0 || (now - s_bad_ms) >= 1000) {
                LOGW("i2s dest=0x%x cpu=0x%x base=0x%x en=%d\r\n",
                     dest_raw, dest, base, (int)bk_dma_get_enable_status(id));
                s_bad_ms = now;
            }
            return 0;
        }
        wp = dest - base;
        if (wp == cap) {
            wp = 0;
        }
        if (wp > cap) {
            return 0;
        }
        s_rx->wp = wp;
    }
    if (wp == rp) {
        return 0;
    }
    return (wp > rp) ? (wp - rp) : (cap - rp + wp);
}

static void rx_align_rp(void)
{
    uint32_t cap, rp, mis, skip;

    cap = s_rx->capacity;
    rp = s_rx->rp;
    mis = rp % BT_SLOT_BYTES;
    if (mis == 0) {
        return;
    }
    skip = BT_SLOT_BYTES - mis;
    s_rx->rp = (rp + skip) % cap;
    LOGW("i2s rp %u skip=%u -> %u\r\n", rp, skip, s_rx->rp);
}

static void rx_set_pause(void)
{
    dma_id_t id;
    uint32_t cap, rp, wp, pause;

    id = s_rx->dma_id;
    if (id == DMA_ID_MAX) {
        return;
    }
    cap = s_rx->capacity;
    rp = s_rx->rp;
    wp = s_rx->wp;
    if (rp == wp) {
        pause = (rp + cap - BT_SLOT_BYTES) % cap;
    } else {
        pause = rp;
    }
    dma_set_dst_pause_addr(id, (uint32_t)&s_rx->address[pause]);
}

/* Pause is one stereo frame (8 bytes) before rp. Never 4: that swaps L/R. */
static void rx_kick_locked(const char *why)
{
    dma_id_t id;
    uint32_t dest_raw = 0, dest = 0, base = 0, cap, wp, rp, fill, pause;
    int en = 0;

    if (s_rx == NULL) {
        return;
    }
    rx_align_rp();
    id = s_rx->dma_id;
    cap = s_rx->capacity;
    rp = s_rx->rp;
    fill = rx_filled();
    wp = s_rx->wp;
    if (id != DMA_ID_MAX) {
        dest_raw = dma_get_dest_write_addr(id);
        dest = sram_cpu(dest_raw);
        en = (int)bk_dma_get_enable_status(id);
    }
    base = (uint32_t)s_rx->address;
    pause = (rp + cap - BT_SLOT_BYTES) % cap;
    if (id != DMA_ID_MAX) {
        dma_set_dst_pause_addr(id, (uint32_t)&s_rx->address[pause]);
    }
    (void)bk_i2s_start();
    LOGW("i2s kick %s dest=0x%x cpu=0x%x base=0x%x wp=%u rp=%u fill=%u cap=%u en=%d pause=%u al=%u\r\n",
         why != NULL ? why : "?", dest_raw, dest, base, wp, rp, fill, cap, en,
         pause, rp % BT_SLOT_BYTES);
}

static uint32_t rx_read(uint8_t *dst, uint32_t len)
{
    uint32_t avail, rp, cap, first, n;

    if (s_rx == NULL || dst == NULL || len < BT_SLOT_BYTES) {
        return 0;
    }
    rx_align_rp();
    avail = rx_filled();
    avail -= avail % BT_SLOT_BYTES;
    len -= len % BT_SLOT_BYTES;
    if (avail == 0 || len == 0) {
        return 0;
    }
    if (len > avail) {
        len = avail;
    }
    rp = s_rx->rp;
    cap = s_rx->capacity;
    first = cap - rp;
    if (len <= first) {
        flush_dcache(&s_rx->address[rp], (long)len);
        memcpy(dst, &s_rx->address[rp], len);
        s_rx->rp = (rp + len) % cap;
    } else {
        flush_dcache(&s_rx->address[rp], (long)first);
        memcpy(dst, &s_rx->address[rp], first);
        n = len - first;
        flush_dcache(s_rx->address, (long)n);
        memcpy(dst + first, s_rx->address, n);
        s_rx->rp = n;
    }
    rx_set_pause();
    return len;
}

static void i2s_end(void)
{
    if (s_tx == NULL && s_rx == NULL) {
        return;
    }
    bk_i2s_stop();
    if (s_rx) {
        bk_i2s_chl_deinit(I2S_CHANNEL_1, I2S_TXRX_TYPE_RX);
    }
    bk_i2s_chl_deinit(I2S_CHANNEL_1, I2S_TXRX_TYPE_TX);
    bk_i2s_deinit();
    bk_i2s_driver_deinit();
    s_tx = s_rx = NULL;
}

static void i2s_fail_keep_drv(void)
{
    /* A failed chl_init leaves rb == NULL. chl_deinit() would clear that
     * NULL ring, and bk_i2s_deinit() drops the global drv pointer before
     * chl_deinit() reads it (MemFault at drv->chl1_cfg). Drop only a
     * channel that finished init. */
    if (s_tx != NULL) {
        bk_i2s_chl_deinit(I2S_CHANNEL_1, I2S_TXRX_TYPE_TX);
        s_tx = NULL;
    }
    s_rx = NULL;
}

static bk_err_t i2s_prime_tx(void)
{
    uint8_t z[256];
    uint32_t filled = 0;
    uint32_t cap = BT_TX_RB_SIZE / 2;
    bk_err_t ret;

    os_memset(z, 0, sizeof(z));
    while (filled < cap) {
        uint32_t w = ring_buffer_write(s_tx, z, sizeof(z));

        if (w == 0) {
            break;
        }
        filled += w;
    }
    flush_dcache(s_tx->address, (long)s_tx->capacity);
    ret = bk_i2s_start();
    if (ret != BK_OK) {
        return ret;
    }
    dma_set_src_pause_addr(s_tx->dma_id, (uint32_t)&s_tx->address[s_tx->wp]);
    return BK_OK;
}

static bk_err_t i2s_begin(int with_rx)
{
    bk_err_t ret;

    if (s_tx != NULL && (s_rx != NULL || !with_rx)) {
        if (s_rx != NULL) {
            rx_kick_locked("begin");
        }
        return bk_i2s_start();
    }
    if (s_tx != NULL || s_rx != NULL) {
        i2s_end();
    }

    i2s_gpio_map();
    ret = bk_i2s_driver_init();
    if (ret != BK_OK) {
        return ret;
    }

    {
        i2s_config_t cfg = DEFAULT_I2S_CONFIG();

        cfg.role = I2S_ROLE_SLAVE;
        cfg.work_mode = I2S_WORK_MODE_I2S;
        cfg.sync_length = 0;
        cfg.data_length = 32;
        cfg.store_mode = I2S_LRCOM_STORE_LRLR;
        cfg.samp_rate = I2S_SAMP_RATE_16000;
        cfg.pcm_chl_num = 2;
        ret = bk_i2s_init(I2S_GPIO_GROUP_0, &cfg);
        if (ret != BK_OK) {
            bk_i2s_driver_deinit();
            return ret;
        }
    }
    gpio_dev_unmap(GPIO_28);
    i2s_gpio_map();
    xzh_pwr_rearm();

    {
        int dump = (s_mem_i2s_n < 4);

        if (dump) {
            s_mem_i2s_n++;
            mem_dump("i2s_tx_before");
        }
        ret = bk_i2s_chl_init(I2S_CHANNEL_1, I2S_TXRX_TYPE_TX,
                              BT_TX_RB_SIZE, NULL, &s_tx);
        if (ret != BK_OK || s_tx == NULL) {
            if (dump) {
                mem_dump("i2s_tx_fail");
            }
            s_tx = NULL;
            i2s_fail_keep_drv();
            return (ret != BK_OK) ? ret : BK_FAIL;
        }
        s_tx_mem = *s_tx;
        s_tx = &s_tx_mem;
        if (with_rx) {
            if (dump) {
                mem_dump("i2s_rx_before");
            }
            ret = bk_i2s_chl_init(I2S_CHANNEL_1, I2S_TXRX_TYPE_RX,
                                  BT_RX_RB_SIZE, NULL, &s_rx);
            if (ret != BK_OK || s_rx == NULL) {
                if (dump) {
                    mem_dump("i2s_rx_fail");
                }
                s_rx = NULL;
                i2s_fail_keep_drv();
                return (ret != BK_OK) ? ret : BK_FAIL;
            }
            s_rx_mem = *s_rx;
            s_rx = &s_rx_mem;
            os_memset(s_rx->address, 0, s_rx->capacity);
            flush_dcache(s_rx->address, (long)s_rx->capacity);
        } else {
            s_rx = NULL;
        }
    }

    ret = i2s_prime_tx();
    if (ret != BK_OK) {
        i2s_end();
    }
    return ret;
}

static void drain_ms(uint32_t ms)
{
    uint8_t dump[256];
    uint32_t t = 0;

    while (t < ms) {
        int spins = 0;

        while (s_rx && spins++ < 32 &&
               rx_read(dump, sizeof(dump)) > 0) {
        }
        rtos_delay_milliseconds(5);
        t += 5;
    }
}

static void send_mode1(void)
{
    if (s_mode1) {
        return;
    }
    LOGI("AT+RX=2 / AT+MODE=1\r\n");
    bt_gpio_ext_send_at("AT+RX=2");
    drain_ms(700);
    (void)bt_gpio_ext_write_pin(BT_GPIO_EXT_PIN_USB_MUX_SEL,
                                BT_GPIO_EXT_USB_MUX_SAFE_LEVEL);
    bt_gpio_ext_send_at("AT+MODE=1");
    drain_ms(200);
    (void)bt_gpio_ext_write_pin(BT_GPIO_EXT_PIN_USB_MUX_SEL,
                                BT_GPIO_EXT_USB_MUX_SAFE_LEVEL);
    s_mode1 = 1;
}
static int audio_open_locked(int with_rx)
{
    if (s_open && s_tx != NULL && (s_rx != NULL || !with_rx)) {
        if (s_rx != NULL) {
            rx_kick_locked("reopen");
        } else {
            (void)bk_i2s_start();
        }
        return 0;
    }
    if (!bh1098_up()) {
        return -1;
    }
    if (i2s_begin(with_rx) != BK_OK) {
        return -1;
    }
    send_mode1();
    /* Dongle is master; clocks appear after MODE=1. Restart in case the
     * first start ran before WS/BCK, or a duplicate MODE=1 reset the link. */
    (void)bk_i2s_start();
    drain_ms(200);
    s_open = 1;
    LOGI("%s\r\n", with_rx ? "voice open" : "play open");
    return 0;
}

#endif /* CONFIG_I2S */

int xzh_audio_open(void)
{
#if !CONFIG_I2S
    return -1;
#else
    int ret;

    audio_lock();
    ret = audio_open_locked(1);
    audio_unlock();
    return ret;
#endif
}

int xzh_audio_open_play(void)
{
#if !CONFIG_I2S
    return -1;
#else
    int ret;

    audio_lock();
    ret = audio_open_locked(0);
    audio_unlock();
    return ret;
#endif
}

void xzh_audio_close(void)
{
    audio_lock();
#if CONFIG_I2S
    xzh_audio_pa(0);
    i2s_end();
#endif
    s_open = 0;
    audio_unlock();
}

int xzh_audio_is_open(void)
{
    return s_open;
}

void xzh_audio_drain(void)
{
#if CONFIG_I2S
    uint8_t dump[256];
    int spins = 0;
    int n = 0;
    static uint32_t s_drain_ms;

    if (s_rx == NULL) {
        return;
    }
    while (spins++ < 64 && rx_read(dump, sizeof(dump)) > 0) {
        n++;
    }
    if (n > 0) {
        uint32_t now = rtos_get_time();

        if (s_drain_ms == 0 || (now - s_drain_ms) >= 1000) {
            LOGW("i2s drain chunks=%d\r\n", n);
            s_drain_ms = now;
        }
    }
#endif
}

void xzh_audio_rx_kick(void)
{
#if CONFIG_I2S
    static uint32_t s_kick_ms;
    uint32_t now = rtos_get_time();

    audio_lock();
    if (s_rx != NULL && (s_kick_ms == 0 || (now - s_kick_ms) >= 500)) {
        rx_kick_locked("api");
        s_kick_ms = now;
    }
    audio_unlock();
#else
    return;
#endif
}

#if CONFIG_I2S
static int pcm16_clamp(int32_t v)
{
    if (v > 32767) {
        return 32767;
    }
    if (v < -32768) {
        return -32768;
    }
    return (int)v;
}
#endif

int xzh_audio_read_pcm(int16_t *pcm, int samples)
{
#if !CONFIG_I2S
    (void)pcm;
    (void)samples;
    return 0;
#else
    int got = 0;
    static int s_mic_pk;
    static int s_ref_pk;
    static int s_frames;
    static uint32_t s_log_ms;
    static uint32_t s_empty_ms;
    static uint32_t s_kick_ms;
    uint32_t now;
    uint32_t fill;

    if (!s_open || s_rx == NULL || pcm == NULL || samples <= 0) {
        return 0;
    }
    while (got < samples) {
        uint32_t n, i, frames, want;
        const int32_t *w32;

        want = (uint32_t)(samples - got) * 8u;
        if (want > sizeof(s_rx_chunk)) {
            want = sizeof(s_rx_chunk);
        }
        n = rx_read(s_rx_chunk, want);
        if (n < BT_SLOT_BYTES) {
            break;
        }
        frames = n / BT_SLOT_BYTES;
        w32 = (const int32_t *)s_rx_chunk;
        for (i = 0; i < frames; i++) {
            int mic = pcm16_clamp(w32[i * 2 + 1] >> 16);
            int ref = pcm16_clamp(w32[i * 2] >> 16);
            int am = mic < 0 ? -mic : mic;
            int ar = ref < 0 ? -ref : ref;

            pcm[got + (int)i] = (int16_t)mic;
            if (am > s_mic_pk) {
                s_mic_pk = am;
            }
            if (ar > s_ref_pk) {
                s_ref_pk = ar;
            }
        }
        got += (int)frames;
        s_frames += (int)frames;
    }
    now = rtos_get_time();
    if (got > 0) {
        s_empty_ms = 0;
    } else if (s_empty_ms == 0) {
        s_empty_ms = now;
    } else if ((now - s_empty_ms) >= 250 &&
               (s_kick_ms == 0 || (now - s_kick_ms) >= 500)) {
        audio_lock();
        rx_kick_locked("empty");
        audio_unlock();
        s_kick_ms = now;
        s_empty_ms = now;
    }
    fill = rx_filled();
    if (s_log_ms == 0) {
        s_log_ms = now;
    } else if ((now - s_log_ms) >= 1000) {
        dma_id_t id = s_rx->dma_id;
        uint32_t wp = s_rx->wp;
        uint32_t rp = s_rx->rp;
        int en = 0;

        if (id != DMA_ID_MAX) {
            en = (int)bk_dma_get_enable_status(id);
        }
        LOGI("i2s mic=%d ref=%d frames=%d fill=%u en=%d wp=%u rp=%u al=%u\r\n",
             s_mic_pk, s_ref_pk, s_frames, fill, en, wp, rp, rp % BT_SLOT_BYTES);
        s_log_ms = now;
        s_mic_pk = 0;
        s_ref_pk = 0;
        s_frames = 0;
    }
    return got;
#endif
}

void xzh_audio_set_volume(int pct)
{
    if (pct < 0) {
        pct = 0;
    } else if (pct > 100) {
        pct = 100;
    }
    s_vol = pct;
}

int xzh_audio_get_volume(void)
{
    return s_vol;
}

int xzh_audio_write_pcm(const int16_t *pcm, int samples)
{
#if !CONFIG_I2S
    (void)pcm;
    (void)samples;
    return 0;
#else
    int done = 0;

    if (!s_open || s_tx == NULL || pcm == NULL || samples <= 0) {
        return 0;
    }
    if (!s_tx_ok) {
        return 0;
    }
    if (!s_pa) {
        xzh_audio_pa(1);
        rtos_delay_milliseconds(PA_SETTLE_MS);
    }
    while (done < samples) {
        int n;
        int i;
        uint32_t off = 0;
        uint32_t bytes;

        if (!s_tx_ok) {
            xzh_audio_pa(0);
            break;
        }
        n = samples - done;

        if (n > BT_TX_CHUNK) {
            n = BT_TX_CHUNK;
        }
        for (i = 0; i < n; i++) {
            int32_t v = (((int32_t)pcm[done + i]) * s_vol / 100) << 16;

            s_tx_slot[i * 2] = v;
            s_tx_slot[i * 2 + 1] = v;
        }
        bytes = (uint32_t)n * 8;
        while (off < bytes) {
            uint32_t w = tx_write((uint8_t *)s_tx_slot + off, bytes - off);

            if (w == 0) {
                rtos_delay_milliseconds(1);
                continue;
            }
            off += w;
        }
        done += n;
    }
    {
        static uint32_t s_tx_ms;
        static int s_tx_frames;
        uint32_t now;

        s_tx_frames += done;
        now = rtos_get_time();
        if (s_tx_ms == 0) {
            s_tx_ms = now;
        } else if ((now - s_tx_ms) >= 1000) {
            LOGI("i2s tx frames=%d pa=%d\r\n", s_tx_frames, s_pa);
            s_tx_ms = now;
            s_tx_frames = 0;
        }
    }
    return done;
#endif
}
