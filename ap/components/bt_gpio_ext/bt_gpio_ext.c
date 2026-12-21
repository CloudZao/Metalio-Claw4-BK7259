/*
 * UART GPIO expander protocol V3.0 client (host side) for the BH1098 BT
 * audio chip (U9) on the xingzhi-ai-395 V1.0 board.
 *
 * Board wiring (V1.0 schematic, confirmed):
 *   BK7259 GPIO53 (UART2_RXD) <- R30(0R) <- net P7 <- BH1098 GPIO7 (its TX)
 *   BK7259 GPIO54 (UART2_TXD) -> R31(0R) -> net P8 -> BH1098 GPIO8 (its RX)
 *   BH1098 power = GPIO47 shared rail (4G/BT/motor/PA), must be high first.
 *
 * Protocol (doc UART_GPIO_Expander_Protocol_V3.0.md):
 *   request : A5 | ADDR | SEQ | CMD      | LEN | PAYLOAD | CRC_H | CRC_L
 *   response: A5 | ADDR | SEQ | CMD|0x80 | STATUS | LEN | PAYLOAD | CRC
 *   event   : A5 | 01   | 00  | C0       | 00  | 02 | PIN MODE | CRC
 *   CRC-16/CCITT-FALSE (init 0xFFFF, poly 0x1021) over ADDR..PAYLOAD.
 *   ADDR=0x01, baud 115200 8N1, no flow control. The BH1098 UART1 also
 *   accepts classic AT text lines; non-0xA5 bytes on RX are skipped here.
 *
 * Commands used: PING(00), WRITE_PIN(01), READ_PIN(02), GET_INFO(04).
 * RESET(05) is intentionally never sent (would drop P24 back to input).
 *
 * CLI: ap_cmd btgpio ping|info|write <pin> <val>|read <pin>
 */
#include <os/os.h>
#include <os/str.h>
#include <os/mem.h>
#include <stdlib.h>
#include "cli.h"
#include <components/log.h>
#include <driver/uart.h>
#include <driver/gpio.h>
#include "gpio_driver.h"

#include "bt_gpio_ext.h"

#define TAG "bt_gpio_ext"
#define EXT_LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define EXT_LOGW(...) BK_LOGW(TAG, ##__VA_ARGS__)
#define EXT_LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)

#define EXT_UART_ID        UART_ID_2
#define EXT_UART_BAUD      115200
#define EXT_RX_PIN_DEFAULT GPIO_53
#define EXT_TX_PIN_DEFAULT GPIO_54

#define EXT_FRAME_SYNC     0xA5
#define EXT_ADDR           0x01
#define EXT_CMD_EVENT      0xC0
#define EXT_MAX_PAYLOAD    8

#define EXT_CMD_PING       0x00
#define EXT_CMD_WRITE_PIN  0x01
#define EXT_CMD_READ_PIN   0x02
#define EXT_CMD_GET_INFO   0x04

/* response wait per attempt and number of attempts (doc: slave answers
 * immediately; 300ms is generous even with a busy UART1) */
#define EXT_RESP_TIMEOUT_MS   300
#define EXT_MAX_ATTEMPTS      3

/* response header after the 0xA5 sync: ADDR SEQ CMD STATUS LEN */
#define EXT_HDR_LEN        5
#define EXT_MAX_FRAME      (1 + EXT_HDR_LEN + EXT_MAX_PAYLOAD + 2)

static bool s_inited = false;
static beken_mutex_t s_lock = NULL;
static uint8_t s_seq = 1;      /* EVENT frames use SEQ=0; keep host seq 1..255 */

/* runtime-selectable pin pair (see btgpio pins / btgpio scan); defaults
 * are the schematic-confirmed GPIO53/54 pair */
static gpio_id_t s_rx_pin = EXT_RX_PIN_DEFAULT;
static gpio_id_t s_tx_pin = EXT_TX_PIN_DEFAULT;

static void ext_map_pins(gpio_id_t rx, gpio_id_t tx)
{
    /* release old pins unless they keep a role in the new pair (two pads
     * mapped to the same output function would both drive the line) */
    if (s_rx_pin != rx && s_rx_pin != tx) {
        gpio_dev_unmap(s_rx_pin);
    }
    if (s_tx_pin != rx && s_tx_pin != tx) {
        gpio_dev_unmap(s_tx_pin);
    }
    gpio_dev_unmap(rx);
    gpio_dev_unmap(tx);
    gpio_dev_map(rx, GPIO_DEV_UART2_RXD);
    gpio_dev_map(tx, GPIO_DEV_UART2_TXD);
    bk_gpio_pull_up(rx);
    bk_gpio_pull_up(tx);
    s_rx_pin = rx;
    s_tx_pin = tx;
}

/* ------------------------------------------------------------------ */
/* CRC-16/CCITT-FALSE                                                  */
/* ------------------------------------------------------------------ */
static uint16_t ext_crc16_update(uint16_t crc, const uint8_t *data, uint32_t len)
{
    while (len--) {
        crc ^= (uint16_t)(*data++) << 8;
        for (int i = 0; i < 8; i++) {
            crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021)
                                 : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

static uint16_t ext_crc16(const uint8_t *data, uint32_t len)
{
    return ext_crc16_update(0xFFFF, data, len);
}

/* ------------------------------------------------------------------ */
/* RX stream parser: skips AT text, decodes one binary frame at a time */
/* ------------------------------------------------------------------ */
typedef enum {
    RX_ST_SYNC = 0,   /* hunting for 0xA5                       */
    RX_ST_HDR,        /* collecting ADDR SEQ CMD STATUS LEN     */
    RX_ST_BODY,       /* collecting PAYLOAD[len] + CRC_H CRC_L  */
} rx_state_t;

typedef struct {
    rx_state_t state;
    uint8_t hdr[EXT_HDR_LEN];
    uint8_t hdr_len;
    uint8_t body[EXT_MAX_PAYLOAD + 2];
    uint8_t body_len;
    uint8_t body_need;
    uint32_t skipped;          /* non-frame bytes dropped while hunting */
} rx_parser_t;

static void rx_parser_reset(rx_parser_t *p)
{
    p->state = RX_ST_SYNC;
    p->hdr_len = 0;
    p->body_len = 0;
    p->body_need = 0;
}

/* Feed one byte. Returns true when a complete frame is available:
 * hdr[] = ADDR SEQ CMD STATUS LEN, body[0..len-1] = payload. CRC already
 * verified; false-CRC frames are reported as complete with crc_ok=false. */
static bool rx_parser_feed(rx_parser_t *p, uint8_t b, bool *crc_ok)
{
    switch (p->state) {
    case RX_ST_SYNC:
        if (b == EXT_FRAME_SYNC) {
            p->state = RX_ST_HDR;
            p->hdr_len = 0;
        } else {
            p->skipped++;
        }
        return false;

    case RX_ST_HDR:
        p->hdr[p->hdr_len++] = b;
        if (p->hdr_len == 1 && p->hdr[0] != EXT_ADDR) {
            /* wrong address: silent per protocol; if this byte is itself a
             * sync keep it, else go back to hunting */
            p->state = (b == EXT_FRAME_SYNC) ? RX_ST_HDR : RX_ST_SYNC;
            if (b == EXT_FRAME_SYNC) {
                p->hdr_len = 0;
            }
            return false;
        }
        if (p->hdr_len < EXT_HDR_LEN) {
            return false;
        }
        if (p->hdr[4] > EXT_MAX_PAYLOAD) {
            EXT_LOGW("rx: bogus LEN=%u, resync\r\n", (unsigned)p->hdr[4]);
            rx_parser_reset(p);
            return false;
        }
        p->body_need = p->hdr[4] + 2;   /* payload + CRC_H CRC_L */
        p->body_len = 0;
        p->state = (p->body_need > 0) ? RX_ST_BODY : RX_ST_SYNC;
        return false;

    case RX_ST_BODY:
        p->body[p->body_len++] = b;
        if (p->body_len < p->body_need) {
            return false;
        }
        {
            uint8_t plen = p->hdr[4];
            uint16_t want = ((uint16_t)p->body[plen] << 8) | p->body[plen + 1];
            uint16_t got = ext_crc16_update(0xFFFF, p->hdr, EXT_HDR_LEN);
            got = ext_crc16_update(got, p->body, plen);
            *crc_ok = (got == want);
        }
        p->state = RX_ST_SYNC;
        return true;

    default:
        rx_parser_reset(p);
        return false;
    }
}

/* ------------------------------------------------------------------ */
/* UART plumbing                                                       */
/* ------------------------------------------------------------------ */
static void ext_rx_isr(uart_id_t id, void *param)
{
    (void)id;
    (void)param;
    /* notification only; reception is polled via bk_uart_read_bytes() */
}

static void ext_rx_flush(void)
{
    uint8_t dump[32];
    int n;

    do {
        n = bk_uart_read_bytes(EXT_UART_ID, dump, sizeof(dump), 0);
    } while (n > 0);
}

bk_err_t bt_gpio_ext_init(void)
{
    bk_err_t ret;

    if (s_inited) {
        return BK_OK;
    }

    uart_config_t config = {
        .baud_rate = EXT_UART_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_NONE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_FLOWCTRL_DISABLE,
        .src_clk = UART_SCLK_XTAL_26M,
        .rx_dma_en = UART_DMA_DISABLE,
        .tx_dma_en = UART_DMA_DISABLE,
        .rx_dma_rewind_when_fifo_empty = 0,
    };

    ret = bk_uart_init(EXT_UART_ID, &config);
    if (ret != BK_OK) {
        EXT_LOGE("uart%u init failed: %d\r\n", (unsigned)EXT_UART_ID, ret);
        return ret;
    }

    /* table already maps GPIO7/8 to UART2; re-assert explicitly so this also
     * works with a stale usr_gpio_cfg */
    ext_map_pins(s_rx_pin, s_tx_pin);

    bk_uart_register_rx_isr(EXT_UART_ID, ext_rx_isr, NULL);
    bk_uart_enable_rx_interrupt(EXT_UART_ID);

    if (s_lock == NULL) {
        ret = rtos_init_mutex(&s_lock);
        if (ret != BK_OK) {
            EXT_LOGE("mutex init failed: %d\r\n", ret);
            return ret;
        }
    }

    ext_rx_flush();
    s_inited = true;
    EXT_LOGI("uart%u up @%u 8N1 (RX=GPIO%u TX=GPIO%u)\r\n",
             (unsigned)EXT_UART_ID, (unsigned)EXT_UART_BAUD,
             (unsigned)s_rx_pin, (unsigned)s_tx_pin);
    return BK_OK;
}

/* ------------------------------------------------------------------ */
/* one request/response transaction (locked)                           */
/* ------------------------------------------------------------------ */
static bk_err_t ext_transact(uint8_t cmd, const uint8_t *payload, uint8_t len,
                             uint8_t *status, uint8_t *resp, uint8_t *resp_len)
{
    uint8_t frame[1 + 4 + EXT_MAX_PAYLOAD + 2];   /* request has no STATUS */
    uint8_t want_cmd = cmd | 0x80;

    if (!s_inited) {
        EXT_LOGE("not inited\r\n");
        return BK_ERR_NOT_INIT;
    }
    if (len > EXT_MAX_PAYLOAD) {
        return BK_ERR_PARAM;
    }

    rtos_lock_mutex(&s_lock);

    bk_err_t result = BK_ERR_TIMEOUT;

    for (int attempt = 0; attempt < EXT_MAX_ATTEMPTS; attempt++) {
        uint8_t seq = s_seq++;
        if (s_seq == 0) {          /* SEQ=0 is reserved for EVENT frames */
            s_seq = 1;
        }

        /* build request: A5 ADDR SEQ CMD LEN PAYLOAD CRC */
        uint32_t n = 0;
        frame[n++] = EXT_FRAME_SYNC;
        frame[n++] = EXT_ADDR;
        frame[n++] = seq;
        frame[n++] = cmd;
        frame[n++] = len;
        for (uint8_t i = 0; i < len; i++) {
            frame[n++] = payload[i];
        }
        uint16_t crc = ext_crc16(&frame[1], 4 + len);
        frame[n++] = (uint8_t)(crc >> 8);
        frame[n++] = (uint8_t)(crc & 0xFF);

        if (attempt == 0) {
            ext_rx_flush();        /* drop stale EVENTs / AT text */
        }

        /* NOTE: bk_uart_write_bytes returns bk_err_t (BK_OK == 0), NOT the
         * number of bytes written (uart_driver.c:2396). */
        bk_err_t wr = bk_uart_write_bytes(EXT_UART_ID, frame, n);
        if (wr != BK_OK) {
            EXT_LOGE("tx cmd=0x%02X seq=%u write err %d\r\n", cmd, seq, wr);
            result = BK_FAIL;
            break;
        }
        EXT_LOGI("tx cmd=0x%02X seq=%u len=%u (try %d)\r\n",
                 cmd, seq, len, attempt + 1);

        rx_parser_t parser;
        os_memset(&parser, 0, sizeof(parser));
        rx_parser_reset(&parser);

        uint32_t deadline = rtos_get_time() + EXT_RESP_TIMEOUT_MS;

        while ((int32_t)(rtos_get_time() - deadline) < 0) {
            uint8_t buf[16];
            uint32_t left = deadline - rtos_get_time();
            int rd = bk_uart_read_bytes(EXT_UART_ID, buf, sizeof(buf), left);
            if (rd <= 0) {
                break;             /* timeout waiting for more bytes */
            }
            for (int i = 0; i < rd; i++) {
                bool crc_ok = false;

                if (!rx_parser_feed(&parser, buf[i], &crc_ok)) {
                    continue;
                }

                uint8_t rcmd = parser.hdr[2];
                uint8_t rseq = parser.hdr[1];
                uint8_t rstatus = parser.hdr[3];
                uint8_t rlen = parser.hdr[4];

                if (rcmd == EXT_CMD_EVENT) {
                    EXT_LOGI("rx EVENT pin=%u mode=%u (ignored)\r\n",
                             rlen >= 1 ? parser.body[0] : 0xFF,
                             rlen >= 2 ? parser.body[1] : 0xFF);
                    continue;
                }
                if (!crc_ok) {
                    EXT_LOGW("rx cmd=0x%02X seq=%u CRC bad, dropped\r\n",
                             rcmd, rseq);
                    continue;
                }
                if (rcmd != want_cmd || rseq != seq) {
                    EXT_LOGW("rx stray cmd=0x%02X seq=%u (want 0x%02X/%u)\r\n",
                             rcmd, rseq, want_cmd, seq);
                    continue;
                }

                if (parser.skipped) {
                    EXT_LOGI("rx: skipped %lu non-frame bytes (AT text?)\r\n",
                             (unsigned long)parser.skipped);
                }
                *status = rstatus;
                if (rstatus == 0) {
                    if (resp && resp_len) {
                        os_memcpy(resp, parser.body, rlen);
                        *resp_len = rlen;
                    }
                    result = BK_OK;
                } else {
                    EXT_LOGE("cmd=0x%02X status=0x%02X\r\n", cmd, rstatus);
                    result = BK_FAIL;
                }
                goto out;
            }
        }
        EXT_LOGW("cmd=0x%02X seq=%u no response (try %d/%d)\r\n",
                 cmd, seq, attempt + 1, EXT_MAX_ATTEMPTS);
        rtos_delay_milliseconds(20);
    }

out:
    rtos_unlock_mutex(&s_lock);
    return result;
}

/* ------------------------------------------------------------------ */
/* public API                                                          */
/* ------------------------------------------------------------------ */
bk_err_t bt_gpio_ext_ping(void)
{
    uint8_t status = 0xFF;

    return ext_transact(EXT_CMD_PING, NULL, 0, &status, NULL, NULL);
}

bk_err_t bt_gpio_ext_get_info(uint8_t *ver, uint8_t *gpio_count, uint8_t *flags)
{
    uint8_t status = 0xFF;
    uint8_t resp[EXT_MAX_PAYLOAD] = {0};
    uint8_t resp_len = 0;

    bk_err_t ret = ext_transact(EXT_CMD_GET_INFO, NULL, 0, &status, resp, &resp_len);
    if (ret != BK_OK) {
        return ret;
    }
    if (resp_len < 3) {
        EXT_LOGE("GET_INFO short payload %u\r\n", resp_len);
        return BK_FAIL;
    }
    *ver = resp[0];
    *gpio_count = resp[1];
    *flags = resp[2];
    return BK_OK;
}

bk_err_t bt_gpio_ext_write_pin(uint8_t pin, uint8_t val)
{
    uint8_t status = 0xFF;
    uint8_t req[2] = {pin, val ? 1 : 0};
    uint8_t resp[EXT_MAX_PAYLOAD] = {0};
    uint8_t resp_len = 0;

    bk_err_t ret = ext_transact(EXT_CMD_WRITE_PIN, req, 2, &status, resp, &resp_len);
    if (ret == BK_OK) {
        if (resp_len < 2 || resp[0] != pin || resp[1] != (val ? 1 : 0)) {
            EXT_LOGW("WRITE_PIN echo mismatch pin=%u val=%u\r\n",
                     resp_len >= 1 ? resp[0] : 0xFF,
                     resp_len >= 2 ? resp[1] : 0xFF);
        }
        EXT_LOGI("WRITE_PIN pin=%u val=%u ok\r\n", pin, val ? 1 : 0);
    }
    return ret;
}

bk_err_t bt_gpio_ext_read_pin(uint8_t pin, uint8_t *val)
{
    uint8_t status = 0xFF;
    uint8_t resp[EXT_MAX_PAYLOAD] = {0};
    uint8_t resp_len = 0;

    bk_err_t ret = ext_transact(EXT_CMD_READ_PIN, &pin, 1, &status, resp, &resp_len);
    if (ret != BK_OK) {
        return ret;
    }
    if (resp_len < 1) {
        return BK_FAIL;
    }
    *val = resp[0];
    return BK_OK;
}

/* send raw bytes and report how many came back within listen_ms */
static uint32_t bt_gpio_ext_raw_exchange(const uint8_t *data, uint32_t len,
                                         uint32_t listen_ms, bool dump)
{
    uint32_t total = 0;

    ext_rx_flush();
    if (bk_uart_write_bytes(EXT_UART_ID, data, len) != BK_OK) {
        return 0;
    }
    if (dump) {
        EXT_LOGI("raw tx %lu bytes, listening %lu ms...\r\n",
                 (unsigned long)len, (unsigned long)listen_ms);
    }

    uint32_t deadline = rtos_get_time() + listen_ms;
    while ((int32_t)(rtos_get_time() - deadline) < 0) {
        uint8_t buf[32];
        uint32_t left = deadline - rtos_get_time();
        int rd = bk_uart_read_bytes(EXT_UART_ID, buf, sizeof(buf), left);

        if (rd <= 0) {
            break;
        }
        total += (uint32_t)rd;
        if (dump) {
            for (int i = 0; i < rd; i += 16) {
                char hex[3 * 16 + 1] = {0};
                char asc[16 + 1] = {0};
                int cnt = (rd - i < 16) ? (rd - i) : 16;

                for (int k = 0; k < cnt; k++) {
                    uint8_t b = buf[i + k];
                    os_snprintf(&hex[k * 3], 4, "%02X ", b);
                    asc[k] = (b >= 0x20 && b < 0x7F) ? (char)b : '.';
                }
                EXT_LOGI("rx %04lx: %s | %s\r\n",
                         (unsigned long)(total - rd + i), hex, asc);
            }
        }
    }
    return total;
}

static void bt_gpio_ext_raw_probe(const uint8_t *data, uint32_t len, uint32_t listen_ms)
{
    if (!s_inited) {
        EXT_LOGE("not inited\r\n");
        return;
    }

    rtos_lock_mutex(&s_lock);
    uint32_t total = bt_gpio_ext_raw_exchange(data, len, listen_ms, true);

    if (total == 0) {
        EXT_LOGE("raw probe: NOTHING received (power? wiring? baud?)\r\n");
    } else {
        EXT_LOGI("raw probe: %lu bytes total\r\n", (unsigned long)total);
    }
    rtos_unlock_mutex(&s_lock);
}

/* Brute-force the BT UART pin pair: for every (rx,tx) combo of candidate
 * GPIOs, remap UART2, send "AT\r" and watch for any reply. Restores the
 * configured pair at the end. */
static void bt_gpio_ext_pin_scan(void)
{
    /* free-ish candidates near the BT schematic annotation; deliberately
     * excludes pins owned by modem/touch/LCD/SDIO/console/SCCB. 53/54 are
     * the schematic-confirmed pair, kept in the list as a self-check. */
    static const uint8_t cands[] = {53, 54, 7, 8, 9};
    static const char at[] = "AT\r";

    if (!s_inited) {
        EXT_LOGE("not inited\r\n");
        return;
    }

    rtos_lock_mutex(&s_lock);
    gpio_id_t saved_rx = s_rx_pin;
    gpio_id_t saved_tx = s_tx_pin;

    EXT_LOGI("scanning %u candidate pins, sending 'AT\\r' on each pair...\r\n",
             (unsigned)sizeof(cands));

    int hits = 0;
    for (uint32_t r = 0; r < sizeof(cands); r++) {
        for (uint32_t t = 0; t < sizeof(cands); t++) {
            if (cands[r] == cands[t]) {
                continue;
            }
            ext_map_pins((gpio_id_t)cands[r], (gpio_id_t)cands[t]);
            uint32_t n = bt_gpio_ext_raw_exchange((const uint8_t *)at, 2, 150, false);
            if (n > 0) {
                EXT_LOGI("*** HIT: RX=GPIO%u TX=GPIO%u -> %lu bytes ***\r\n",
                         (unsigned)cands[r], (unsigned)cands[t], (unsigned long)n);
                hits++;
            }
        }
    }

    /* restore the pair that was active before the scan */
    ext_map_pins(saved_rx, saved_tx);
    if (hits == 0) {
        EXT_LOGE("scan: no pair answered (power? rail GPIO47? baud? chip fw?)\r\n");
    } else {
        EXT_LOGI("scan done: %d pair(s) answered; use 'btgpio pins <rx> <tx>' to select\r\n", hits);
    }
    rtos_unlock_mutex(&s_lock);
}

bk_err_t bt_gpio_ext_send_at(const char *line)
{
    if (!s_inited) {
        EXT_LOGE("not inited\r\n");
        return BK_ERR_NOT_INIT;
    }
    if (!line || !line[0]) {
        return BK_ERR_PARAM;
    }

    char buf[96];
    int n = os_snprintf(buf, sizeof(buf), "%s\r\n", line);
    if (n <= 0) {
        return BK_ERR_PARAM;
    }

    rtos_lock_mutex(&s_lock);
    bk_err_t ret = bk_uart_write_bytes(EXT_UART_ID, (const uint8_t *)buf, (uint32_t)n);
    if (ret != BK_OK) {
        EXT_LOGE("at tx failed: %d\r\n", ret);
        rtos_unlock_mutex(&s_lock);
        return ret;
    }
    EXT_LOGI("at tx: %s\r\n", line);

    /* drain whatever the chip prints back (AT replies are text). Window
     * matches `btgpio at` (800 ms): BH1098 answers AT+MODE=1 in two
     * phases ("SET MODE 1" then the async "AT+SAMPLE=..."), and the
     * first phase alone can exceed 200 ms when the mode is already
     * active. */
    uint32_t deadline = rtos_get_time() + 800;
    while ((int32_t)(rtos_get_time() - deadline) < 0) {
        uint8_t rbuf[32];
        uint32_t left = deadline - rtos_get_time();
        int rd = bk_uart_read_bytes(EXT_UART_ID, rbuf, sizeof(rbuf) - 1, left);
        if (rd <= 0) {
            break;
        }
        rbuf[rd] = '\0';
        EXT_LOGI("at rx: %s\r\n", rbuf);
    }
    rtos_unlock_mutex(&s_lock);
    return BK_OK;
}

/* ------------------------------------------------------------------ */
/* CLI: ap_cmd btgpio ping|info|write|read|at|pins|scan                */
/* ------------------------------------------------------------------ */
static void cli_btgpio_help(void)
{
    EXT_LOGI("ap_cmd btgpio ping            - PING the BH1098 expander\r\n");
    EXT_LOGI("ap_cmd btgpio info            - GET_INFO (expect VER=3 CNT=32)\r\n");
    EXT_LOGI("ap_cmd btgpio write <pin> <v> - WRITE_PIN (24 = camera LDO EN)\r\n");
    EXT_LOGI("ap_cmd btgpio read <pin>      - READ_PIN level\r\n");
    EXT_LOGI("ap_cmd btgpio at <text>       - send text + \\r, dump rx (try: at AT+GVER)\r\n");
    EXT_LOGI("ap_cmd btgpio pins <rx> <tx>  - remap UART2 pins (default 53 54)\r\n");
    EXT_LOGI("ap_cmd btgpio scan            - brute-force AT probe of candidate pin pairs\r\n");
}

static void cli_btgpio_cmd(char *pcWriteBuffer, int xWriteBufferLen, int argc, char **argv)
{
    (void)pcWriteBuffer;
    (void)xWriteBufferLen;

    if (argc < 2) {
        cli_btgpio_help();
        return;
    }

    if (bt_gpio_ext_init() != BK_OK) {
        EXT_LOGE("bt_gpio_ext_init failed\r\n");
        return;
    }

    if (os_strcmp(argv[1], "ping") == 0) {
        if (bt_gpio_ext_ping() == BK_OK) {
            EXT_LOGI("PING ok\r\n");
        } else {
            EXT_LOGE("PING failed (BT chip powered? GPIO47 rail on?)\r\n");
        }
        return;
    }

    if (os_strcmp(argv[1], "info") == 0) {
        uint8_t ver = 0, cnt = 0, flags = 0;

        if (bt_gpio_ext_get_info(&ver, &cnt, &flags) == BK_OK) {
            EXT_LOGI("GET_INFO: VER=%u GPIO_COUNT=%u FLAGS=0x%02X\r\n",
                     ver, cnt, flags);
            if (ver != 3 || cnt != 32) {
                EXT_LOGW("unexpected info (doc: VER=3, BH1098 GPIO_COUNT=32)\r\n");
            }
        } else {
            EXT_LOGE("GET_INFO failed\r\n");
        }
        return;
    }

    if (os_strcmp(argv[1], "write") == 0 && argc >= 4) {
        uint8_t pin = (uint8_t)strtoul(argv[2], NULL, 0);
        uint8_t val = (uint8_t)strtoul(argv[3], NULL, 0);

        if (bt_gpio_ext_write_pin(pin, val) == BK_OK) {
            EXT_LOGI("write pin=%u val=%u ok\r\n", pin, val ? 1 : 0);
        } else {
            EXT_LOGE("write pin=%u failed\r\n", pin);
        }
        return;
    }

    if (os_strcmp(argv[1], "read") == 0 && argc >= 3) {
        uint8_t pin = (uint8_t)strtoul(argv[2], NULL, 0);
        uint8_t val = 0;

        if (bt_gpio_ext_read_pin(pin, &val) == BK_OK) {
            EXT_LOGI("read pin=%u -> %u\r\n", pin, val);
        } else {
            EXT_LOGE("read pin=%u failed\r\n", pin);
        }
        return;
    }

    /* at <text...>: classic AT probe, e.g. ap_cmd btgpio at AT+GVER */
    if (os_strcmp(argv[1], "at") == 0 && argc >= 3) {
        char line[80];
        uint32_t n = 0;

        for (int i = 2; i < argc && n < sizeof(line) - 3; i++) {
            int w = os_snprintf(&line[n], sizeof(line) - n, "%s%s",
                                (i > 2) ? " " : "", argv[i]);
            if (w > 0) {
                n += (uint32_t)w;
            }
        }
        line[n++] = '\r';      /* BH1098 AT parser wants CRLF: '\r'-only  */
        line[n++] = '\n';      /* lines are silently never executed       */
        bt_gpio_ext_raw_probe((const uint8_t *)line, n, 800);
        return;
    }

    /* pins <rx> <tx>: remap UART2 pins, e.g. ap_cmd btgpio pins 7 9 */
    if (os_strcmp(argv[1], "pins") == 0 && argc >= 4) {
        uint8_t rx = (uint8_t)strtoul(argv[2], NULL, 0);
        uint8_t tx = (uint8_t)strtoul(argv[3], NULL, 0);

        rtos_lock_mutex(&s_lock);
        ext_map_pins((gpio_id_t)rx, (gpio_id_t)tx);
        rtos_unlock_mutex(&s_lock);
        EXT_LOGI("UART2 pins now RX=GPIO%u TX=GPIO%u\r\n", rx, tx);
        return;
    }

    if (os_strcmp(argv[1], "scan") == 0) {
        bt_gpio_ext_pin_scan();
        return;
    }

    cli_btgpio_help();
}

#define BTGPIO_CMD_CNT (sizeof(s_btgpio_commands) / sizeof(struct cli_command))
static const struct cli_command s_btgpio_commands[] = {
    {"btgpio", "ap_cmd btgpio ping|info|write <pin> <val>|read <pin>|at <text>|pins <rx> <tx>|scan", cli_btgpio_cmd},
};

int cli_app_btgpio_init(void)
{
    return cli_register_commands(s_btgpio_commands, BTGPIO_CMD_CNT);
}
