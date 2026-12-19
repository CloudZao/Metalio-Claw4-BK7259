/*
 * BQ27220 application layer (ported from the xiaozhi reference
 * ap/main/peripherals/bq27220/bq27220_app.c; same semantics as the
 * ESP32 xiaozhi PowerManager: periodic SoC/voltage/charging sampling).
 */
#include <components/log.h>
#include <os/mem.h>
#include <os/os.h>

#include "bq27220_app.h"
#include "bq27220_i2c.h"
#include "bq27220_regs.h"

#define TAG "bq27220"

#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGW(...) BK_LOGW(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)

#ifndef BQ27220_SAMPLE_MS
#define BQ27220_SAMPLE_MS 2000 // 手册：标准命令不宜超过约 2 次/秒
#endif

#ifndef BQ27220_CHG_CURR_MA
#define BQ27220_CHG_CURR_MA 75 // TRM 4.9.57 Chg Current Threshold 默认
#endif

#ifndef BQ27220_DSG_CURR_MA
#define BQ27220_DSG_CURR_MA 75 // 平均电流 ≤ -此值视为明确放电
#endif

#define BAT_EMPTY_MV  3300u
#define BAT_FULL_MV   4200u
#define BAT_FILT_N    60

static bool s_inited;
static bool s_log_enable;
static beken_timer_t s_timer;
static bq27220_sample_t s_latest; // 周期采样缓存
static bool s_latest_valid;
static uint16_t s_filt[BAT_FILT_N];
static uint32_t s_filt_sum;
static int s_filt_i;
static int s_filt_on;

/* Uncalibrated BQ27220 RelativeStateOfCharge is unusable. ESP maps
 * Voltage() 3.3 V → 0%, 4.2 V → 100%, then a 60-sample moving average. */
static int voltage_percent(uint16_t mv)
{
    if (mv >= BAT_FULL_MV) {
        return 100;
    }
    if (mv <= BAT_EMPTY_MV) {
        return 0;
    }
    return (int)(((uint32_t)(mv - BAT_EMPTY_MV) * 100u) /
                 (BAT_FULL_MV - BAT_EMPTY_MV));
}

static uint8_t filt_push(int pct)
{
    int i;

    if (pct < 0) {
        pct = 0;
    } else if (pct > 100) {
        pct = 100;
    }
    if (!s_filt_on) {
        for (i = 0; i < BAT_FILT_N; i++) {
            s_filt[i] = (uint16_t)pct;
        }
        s_filt_sum = (uint32_t)pct * (uint32_t)BAT_FILT_N;
        s_filt_i = 0;
        s_filt_on = 1;
        return (uint8_t)pct;
    }
    s_filt_sum -= s_filt[s_filt_i];
    s_filt[s_filt_i] = (uint16_t)pct;
    s_filt_sum += (uint16_t)pct;
    s_filt_i = (s_filt_i + 1) % BAT_FILT_N;
    return (uint8_t)(s_filt_sum / (uint32_t)BAT_FILT_N);
}

void bq27220_set_log_enable(bool enable)
{
    s_log_enable = enable;
}

static int16_t bq27220_temp_to_c_x10(uint16_t temp_01k)
{
    /* Temperature(): 0.1 K → 0.1 °C = 0.1K - 2731.5 ≈ temp - 2732 */
    return (int16_t)((int32_t)temp_01k - 2732);
}

bk_err_t bq27220_read_sample(bq27220_sample_t *out)
{
    uint16_t u16;
    bk_err_t ret;

    if (out == NULL) {
        return BK_ERR_PARAM;
    }
    os_memset(out, 0, sizeof(*out));

    ret = bq27220_i2c_read_u16(BQ27220_CMD_VOLTAGE, &u16);
    if (ret != BK_OK) {
        return ret;
    }
    out->voltage_mv = u16;

    ret = bq27220_i2c_read_u16(BQ27220_CMD_CURRENT, &u16);
    if (ret != BK_OK) {
        return ret;
    }
    out->current_ma = (int16_t)u16;

    ret = bq27220_i2c_read_u16(BQ27220_CMD_AVERAGE_CURRENT, &u16);
    if (ret != BK_OK) {
        return ret;
    }
    out->avg_current_ma = (int16_t)u16;

    ret = bq27220_i2c_read_u16(BQ27220_CMD_STATE_OF_CHARGE, &u16);
    if (ret != BK_OK) {
        return ret;
    }
    out->soc_percent = u16;

    ret = bq27220_i2c_read_u16(BQ27220_CMD_STATE_OF_HEALTH, &u16);
    if (ret != BK_OK) {
        return ret;
    }
    out->soh_percent = u16 & 0xff; // low byte = %

    ret = bq27220_i2c_read_u16(BQ27220_CMD_REMAINING_CAPACITY, &u16);
    if (ret != BK_OK) {
        return ret;
    }
    out->remain_mah = u16;

    ret = bq27220_i2c_read_u16(BQ27220_CMD_FULL_CHARGE_CAP, &u16);
    if (ret != BK_OK) {
        return ret;
    }
    out->full_mah = u16;

    ret = bq27220_i2c_read_u16(BQ27220_CMD_DESIGN_CAPACITY, &u16);
    if (ret != BK_OK) {
        return ret;
    }
    out->design_mah = u16;

    ret = bq27220_i2c_read_u16(BQ27220_CMD_CYCLE_COUNT, &u16);
    if (ret != BK_OK) {
        return ret;
    }
    out->cycle_count = u16;

    ret = bq27220_i2c_read_u16(BQ27220_CMD_TEMPERATURE, &u16);
    if (ret != BK_OK) {
        return ret;
    }
    out->temperature_c_x10 = bq27220_temp_to_c_x10(u16);

    ret = bq27220_i2c_read_u16(BQ27220_CMD_BATTERY_STATUS, &u16);
    if (ret != BK_OK) {
        return ret;
    }
    out->battery_status = u16;

    return BK_OK;
}

/* 周期采样：少读命令，贴近数据手册「标准命令不宜过密」 */
static bk_err_t bq27220_read_sample_light(bq27220_sample_t *out)
{
    uint16_t u16;
    bk_err_t ret;

    if (out == NULL) {
        return BK_ERR_PARAM;
    }
    os_memset(out, 0, sizeof(*out));

    ret = bq27220_i2c_read_u16(BQ27220_CMD_VOLTAGE, &u16);
    if (ret != BK_OK) {
        return ret;
    }
    out->voltage_mv = u16;

    ret = bq27220_i2c_read_u16(BQ27220_CMD_AVERAGE_CURRENT, &u16);
    if (ret != BK_OK) {
        return ret;
    }
    out->avg_current_ma = (int16_t)u16;
    out->current_ma = out->avg_current_ma;

    ret = bq27220_i2c_read_u16(BQ27220_CMD_STATE_OF_CHARGE, &u16);
    if (ret != BK_OK) {
        return ret;
    }
    out->soc_percent = u16;

    ret = bq27220_i2c_read_u16(BQ27220_CMD_BATTERY_STATUS, &u16);
    if (ret != BK_OK) {
        return ret;
    }
    out->battery_status = u16;

    return BK_OK;
}

bk_err_t bq27220_get_latest(bq27220_sample_t *out)
{
    if (out == NULL || !s_latest_valid) {
        return BK_FAIL;
    }
    *out = s_latest;
    return BK_OK;
}

bool bq27220_is_full(const bq27220_sample_t *s)
{
    bq27220_sample_t local;

    if (s == NULL) {
        if (bq27220_get_latest(&local) != BK_OK) {
            return false;
        }
        s = &local;
    }
    return ((s->battery_status & BQ27220_BS_FC) != 0) || (s->soc_percent >= 100);
}

bool bq27220_is_charging(const bq27220_sample_t *s)
{
    bq27220_sample_t local;
    int16_t avg;

    if (s == NULL) {
        if (bq27220_get_latest(&local) != BK_OK) {
            return false;
        }
        s = &local;
    }
    avg = s->avg_current_ma;

    /* 放电态或明显负电流 → 未在充 */
    if ((s->battery_status & BQ27220_BS_DSG) != 0) {
        return false;
    }
    if (avg <= -(int16_t)BQ27220_DSG_CURR_MA) {
        return false;
    }
    /* TRM：Current() > Chg Current Threshold → 进入 CHARGE */
    if (avg > (int16_t)BQ27220_CHG_CURR_MA) {
        return true;
    }
    /*
     * 满充后涓流/浮充常低于入充阈值（台架常见 avg≈0~十几 mA）。
     * 仍视为在充，直到 DSG 或明显负电流（拔线后系统取电）。
     */
    if (bq27220_is_full(s) && avg >= 0) {
        return true;
    }
    return false;
}

void bq27220_log_sample(const bq27220_sample_t *s)
{
    if (s == NULL) {
        return;
    }
    LOGI("soc=%u%% soh=%u%% v=%umV i=%dmA avg_i=%dmA "
         "rm=%umAh fcc=%umAh des=%umAh cycle=%u t=%d.%dC "
         "st=0x%04x chg=%d full=%d\r\n",
         (unsigned)s->soc_percent,
         (unsigned)s->soh_percent,
         (unsigned)s->voltage_mv,
         (int)s->current_ma,
         (int)s->avg_current_ma,
         (unsigned)s->remain_mah,
         (unsigned)s->full_mah,
         (unsigned)s->design_mah,
         (unsigned)s->cycle_count,
         (int)(s->temperature_c_x10 / 10),
         (int)((s->temperature_c_x10 < 0 ? -s->temperature_c_x10 : s->temperature_c_x10) % 10),
         (unsigned)s->battery_status,
         bq27220_is_charging(s) ? 1 : 0,
         bq27220_is_full(s) ? 1 : 0);
}

static void bq27220_timer_cb(void *arg)
{
    bq27220_sample_t s;
    bk_err_t ret;

    (void)arg;

    /* log on：完整采样，与 status 同内容；平时轻量采样 */
    ret = s_log_enable ? bq27220_read_sample(&s) : bq27220_read_sample_light(&s);
    if (ret != BK_OK) {
        if (s_log_enable) {
            LOGE("sample fail %d\r\n", (int)ret);
        }
        return;
    }

    s.ui_percent = filt_push(voltage_percent(s.voltage_mv));
    s_latest = s;
    s_latest_valid = true;

    if (s_log_enable) {
        bq27220_log_sample(&s);
    }
}

static bk_err_t bq27220_probe(void)
{
    uint16_t voltage_mv = 0;
    uint16_t device_type = 0;
    bk_err_t ret = BK_FAIL;
    int i;

    /*
     * Use Voltage() for bring-up: standard read-only command, no Control
     * write. Retry a few times -- the bus is shared with the GT911 touch.
     */
    for (i = 0; i < 5; i++) {
        ret = bq27220_i2c_read_u16(BQ27220_CMD_VOLTAGE, &voltage_mv);
        if (ret == BK_OK) {
            break;
        }
        rtos_delay_milliseconds(20);
    }
    if (ret != BK_OK) {
        LOGE("Voltage() read fail %d\r\n", (int)ret);
        return ret;
    }
    LOGI("Voltage=%umV\r\n", (unsigned)voltage_mv);

    /* Optional DEVICE_TYPE via MAC; do not fail init if it NACKs. */
    if (bq27220_i2c_control(BQ27220_CTRL_DEVICE_TYPE, &device_type) == BK_OK) {
        if (device_type == BQ27220_DEVICE_TYPE_EXPECT) {
            LOGI("DEVICE_TYPE 0x%04x ok\r\n", (unsigned)device_type);
        } else {
            LOGW("DEVICE_TYPE 0x%04x (expect 0x%04x)\r\n",
                 (unsigned)device_type, (unsigned)BQ27220_DEVICE_TYPE_EXPECT);
        }
    } else {
        LOGW("DEVICE_TYPE skip (Control NACK on shared bus)\r\n");
    }

    return BK_OK;
}

bk_err_t bq27220_init(void)
{
    bk_err_t ret;

    if (s_inited) {
        return BK_OK;
    }

    ret = bq27220_i2c_open();
    if (ret != BK_OK) {
        return ret;
    }

    rtos_delay_milliseconds(50);   /* bus settle after the TP driver's init */

    ret = bq27220_probe();
    if (ret != BK_OK) {
        bq27220_i2c_close();
        return ret;
    }

    ret = rtos_init_timer(&s_timer, BQ27220_SAMPLE_MS,
                          bq27220_timer_cb, NULL);
    if (ret != BK_OK) {
        LOGE("timer init fail %d\r\n", (int)ret);
        bq27220_i2c_close();
        return ret;
    }

    ret = rtos_start_timer(&s_timer);
    if (ret != BK_OK) {
        LOGE("timer start fail %d\r\n", (int)ret);
        rtos_deinit_timer(&s_timer);
        bq27220_i2c_close();
        return ret;
    }

    s_inited = true;
    bq27220_timer_cb(NULL);
    LOGI("started, addr=0x%02x period=%dms\r\n",
         (unsigned)BQ27220_I2C_ADDR_7BIT, BQ27220_SAMPLE_MS);
    return BK_OK;
}

void bq27220_deinit(void)
{
    if (!s_inited) {
        return;
    }

    if (rtos_is_timer_running(&s_timer)) {
        rtos_stop_timer(&s_timer);
    }
    rtos_deinit_timer(&s_timer);
    bq27220_i2c_close();
    s_latest_valid = false;
    s_filt_on = 0;
    s_inited = false;
}
