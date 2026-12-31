/*
 * CX2271 battery gauge on the software I2C pair shared with GT911, CX25601N
 * and the sensors. Only sw_i2c_memory_read/write are used: they report a NACK.
 */
#include "cx2271.h"

#include <stdbool.h>
#include <string.h>

#include <components/log.h>
#include <driver/gpio_types.h>
#include <driver/i2c_types.h>
#include <os/os.h>
#include <sw_i2c.h>

#define TAG "cx2271"
#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGW(...) BK_LOGW(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)

#define I2C_SCL             GPIO_45
#define I2C_SDA             GPIO_46
#define I2C_TIMEOUT_MS      100

#define REG_ID              0x00
#define REG_VCELL           0x02    /* big-endian, low 14 bits, 0.73242 mV */
#define REG_MODE            0x08
#define REG_STATUS          0x09
#define REG_CURRENT         0x0E    /* big-endian, signed, 3.662 uV */
#define REG_UNLOCK_A        0x90
#define REG_UNLOCK_B        0x91

#define CHIP_ID             0x01
#define ST_SHUTDOWN         0x02
#define ST_ACTIVE           0x08
#define ST_SLEEP            0x10

#define SAMPLE_MS           2000
#define FAIL_MAX            3       /* bad samples before the cache is dropped */
#define BAT_VALID_MIN_MV    2000
#define BAT_VALID_MAX_MV    5000
#define BAT_EMPTY_MV        3300    /* same scale as the BQ27220 path */
#define BAT_FULL_MV         4200
#define BAT_FILT_N          60

static sw_i2c_handle_t *s_bus;
static beken_timer_t s_timer;
static bool s_inited;
static cx2271_sample_t s_latest;
static volatile bool s_latest_valid;
static int s_fail_n;
static uint8_t s_filt[BAT_FILT_N];
static uint32_t s_filt_sum;
static int s_filt_i;
static bool s_filt_on;

static bk_err_t read_regs(uint8_t reg, uint8_t *buf, uint32_t len)
{
    i2c_mem_param_t mem;

    memset(&mem, 0, sizeof(mem));
    mem.dev_addr = CX2271_I2C_ADDR;
    mem.mem_addr = reg;
    mem.mem_addr_size = I2C_MEM_ADDR_SIZE_8BIT;
    mem.data = buf;
    mem.data_size = len;
    mem.timeout_ms = I2C_TIMEOUT_MS;
    return sw_i2c_memory_read(s_bus, &mem);
}

static bk_err_t write_reg(uint8_t reg, uint8_t val)
{
    i2c_mem_param_t mem;

    memset(&mem, 0, sizeof(mem));
    mem.dev_addr = CX2271_I2C_ADDR;
    mem.mem_addr = reg;
    mem.mem_addr_size = I2C_MEM_ADDR_SIZE_8BIT;
    mem.data = &val;
    mem.data_size = 1;
    mem.timeout_ms = I2C_TIMEOUT_MS;
    return sw_i2c_memory_write(s_bus, &mem);
}

static bool can_sample(uint8_t state)
{
    return state == ST_ACTIVE || state == ST_SLEEP;
}

static uint8_t filt_push(int mv)
{
    int pct = (mv - BAT_EMPTY_MV) * 100 / (BAT_FULL_MV - BAT_EMPTY_MV);

    if (pct < 0) {
        pct = 0;
    } else if (pct > 100) {
        pct = 100;
    }
    if (!s_filt_on) {
        memset(s_filt, pct, sizeof(s_filt));
        s_filt_sum = (uint32_t)pct * BAT_FILT_N;
        s_filt_i = 0;
        s_filt_on = true;
        return (uint8_t)pct;
    }
    s_filt_sum -= s_filt[s_filt_i];
    s_filt[s_filt_i] = (uint8_t)pct;
    s_filt_sum += (uint32_t)pct;
    s_filt_i = (s_filt_i + 1) % BAT_FILT_N;
    return (uint8_t)(s_filt_sum / BAT_FILT_N);
}

/* Only a gauge in shutdown needs this. Takes up to 1 s, so init only. */
static void wake_if_shutdown(void)
{
    static const uint8_t seq[][2] = {
        {REG_UNLOCK_A, 0x00},
        {REG_UNLOCK_B, 0x55},
        {REG_MODE, 0x26},
        {REG_MODE, 0x06},
    };
    uint8_t state = 0;
    unsigned i;

    if (read_regs(REG_STATUS, &state, 1) != BK_OK || state != ST_SHUTDOWN) {
        return;
    }
    LOGI("in shutdown, waking\r\n");
    for (i = 0; i < sizeof(seq) / sizeof(seq[0]); i++) {
        if (write_reg(seq[i][0], seq[i][1]) != BK_OK) {
            LOGE("wake write 0x%02x fail\r\n", seq[i][0]);
            return;
        }
    }
    for (i = 0; i < 2; i++) {
        rtos_delay_milliseconds(500);
        if (read_regs(REG_STATUS, &state, 1) == BK_OK && can_sample(state)) {
            return;
        }
    }
    LOGE("still not ready, state=0x%02x\r\n", state);
}

static bk_err_t read_sample(int *mv, int *ma)
{
    uint8_t state = 0;
    uint8_t v[2] = {0};
    uint8_t c[2] = {0};

    if (read_regs(REG_STATUS, &state, 1) != BK_OK || !can_sample(state) ||
        read_regs(REG_VCELL, v, 2) != BK_OK ||
        read_regs(REG_CURRENT, c, 2) != BK_OK) {
        return BK_FAIL;
    }
    *mv = (int)(((((uint32_t)(v[0] & 0x3F) << 8) | v[1]) * 73242u + 50000u) / 100000u);
    *ma = (int)(int16_t)(((uint16_t)c[0] << 8) | c[1]) * 3662 / (CX2271_SENSE_MOHM * 1000);
    if (*mv < BAT_VALID_MIN_MV || *mv > BAT_VALID_MAX_MV) {
        return BK_FAIL;
    }
    return BK_OK;
}

static void sample_cb(void *arg)
{
    cx2271_sample_t s;
    int mv = 0;
    int ma = 0;

    (void)arg;
    if (read_sample(&mv, &ma) != BK_OK) {
        if (s_fail_n < FAIL_MAX && ++s_fail_n == FAIL_MAX) {
            s_latest_valid = false;
            s_filt_on = false;
            LOGE("no valid reading\r\n");
        }
        return;
    }
    if (s_fail_n >= FAIL_MAX) {
        LOGI("reading recovered, v=%dmV\r\n", mv);
    }
    s_fail_n = 0;

    s.voltage_mv = (uint16_t)mv;
    s.current_ma = (int16_t)ma;
    s.ui_percent = filt_push(mv);
    s_latest = s;
    s_latest_valid = true;
}

bk_err_t cx2271_get_latest(cx2271_sample_t *out)
{
    if (out == NULL || !s_latest_valid) {
        return BK_FAIL;
    }
    *out = s_latest;
    return BK_OK;
}

bk_err_t cx2271_init(void)
{
    sw_i2c_config_t cfg;
    uint8_t id = 0;
    bk_err_t err = BK_FAIL;
    int i;

    if (s_inited) {
        return BK_OK;
    }

    memset(&cfg, 0, sizeof(cfg));
    cfg.scl_pin = I2C_SCL;
    cfg.sda_pin = I2C_SDA;
    s_bus = sw_i2c_init(&cfg);
    if (s_bus == NULL) {
        LOGE("sw_i2c init fail\r\n");
        return BK_FAIL;
    }

    for (i = 0; i < 5; i++) {
        err = read_regs(REG_ID, &id, 1);
        if (err == BK_OK) {
            break;
        }
        rtos_delay_milliseconds(20);
    }
    if (err != BK_OK || id != CHIP_ID) {
        LOGW("not found at 0x%02x (%s, id=0x%02x)\r\n", CX2271_I2C_ADDR,
             err == BK_OK ? "ack" : "no ack", id);
        goto fail;
    }

    wake_if_shutdown();
    sample_cb(NULL);

    err = rtos_init_timer(&s_timer, SAMPLE_MS, sample_cb, NULL);
    if (err != BK_OK) {
        LOGE("timer init fail %d\r\n", (int)err);
        goto fail;
    }
    err = rtos_start_timer(&s_timer);
    if (err != BK_OK) {
        LOGE("timer start fail %d\r\n", (int)err);
        rtos_deinit_timer(&s_timer);
        goto fail;
    }
    s_inited = true;

    if (s_latest_valid) {
        LOGI("id=0x%02x v=%umV i=%dmA ui=%u%%\r\n", id,
             (unsigned)s_latest.voltage_mv, (int)s_latest.current_ma,
             (unsigned)s_latest.ui_percent);
    } else {
        LOGW("id=0x%02x but first sample failed, polling\r\n", id);
    }
    return BK_OK;

fail:
    s_latest_valid = false;
    sw_i2c_deinit(s_bus);
    s_bus = NULL;
    return BK_FAIL;
}
