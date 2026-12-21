/*
 * CX25601N charger — C port of xingzhi-ai-395/main/boards/common/cx25601n.cc.
 * I2C 0x6B on the GT911/BQ27220 sw_i2c pair (GPIO45 SCL / GPIO46 SDA).
 * GPIO47 is never driven.
 */
#include "cx25601n.h"

#include <string.h>

#include <components/log.h>
#include <driver/gpio_types.h>
#include <driver/i2c_types.h>
#include <sw_i2c.h>

#define TAG "cx25601n"
#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGW(...) BK_LOGW(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)

#define I2C_SCL          GPIO_45
#define I2C_SDA          GPIO_46
#define I2C_TIMEOUT_MS   100
#define OTG_ENTRY_MS     30

#define REG_ICHG_LO      0x02
#define REG_ICHG_HI      0x03
#define REG_VREG_LO      0x04
#define REG_VREG_HI      0x05
#define REG_IINDPM_LO    0x06
#define REG_IINDPM_HI    0x07
#define REG_IOTG_LO      0x0A
#define REG_IOTG_HI      0x0B
#define REG_VOTG_LO      0x0C
#define REG_VOTG_HI      0x0D
#define REG_IPRECHG_LO   0x10
#define REG_IPRECHG_HI   0x11
#define REG_ITERM_LO     0x12
#define REG_ITERM_HI     0x13
#define REG_CHG_CTRL0    0x14
#define REG_CHG_TMR      0x15
#define REG_CHG_CTRL1    0x16
#define REG_CHG_CTRL3    0x18
#define REG_STATUS1      0x1E
#define REG_PART_INFO    0x38
#define REG_UNLOCK       0x70

static sw_i2c_handle_t *s_bus;
static beken_mutex_t s_lock;
static int s_ready;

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

static bk_err_t read_byte(uint8_t reg, uint8_t *val)
{
    i2c_mem_param_t mem;

    if (s_bus == NULL || val == NULL) {
        return BK_FAIL;
    }
    memset(&mem, 0, sizeof(mem));
    mem.dev_addr = CX25601N_I2C_ADDR;
    mem.mem_addr = reg;
    mem.mem_addr_size = I2C_MEM_ADDR_SIZE_8BIT;
    mem.data = val;
    mem.data_size = 1;
    mem.timeout_ms = I2C_TIMEOUT_MS;
    return sw_i2c_memory_read(s_bus, &mem);
}

static bk_err_t write_byte(uint8_t reg, uint8_t val)
{
    i2c_mem_param_t mem;
    uint8_t data = val;

    if (s_bus == NULL) {
        return BK_FAIL;
    }
    memset(&mem, 0, sizeof(mem));
    mem.dev_addr = CX25601N_I2C_ADDR;
    mem.mem_addr = reg;
    mem.mem_addr_size = I2C_MEM_ADDR_SIZE_8BIT;
    mem.data = &data;
    mem.data_size = 1;
    mem.timeout_ms = I2C_TIMEOUT_MS;
    return sw_i2c_memory_write(s_bus, &mem);
}

static bk_err_t update_bits(uint8_t reg, uint8_t mask, uint8_t shift, uint8_t field)
{
    uint8_t cur = 0;
    uint8_t m;
    bk_err_t err;

    err = read_byte(reg, &cur);
    if (err != BK_OK) {
        return err;
    }
    m = (uint8_t)(mask << shift);
    cur = (uint8_t)((cur & (uint8_t)(~m)) | ((field << shift) & m));
    return write_byte(reg, cur);
}

static bk_err_t read_bits(uint8_t reg, uint8_t mask, uint8_t shift, uint8_t *field)
{
    uint8_t cur = 0;
    bk_err_t err;

    err = read_byte(reg, &cur);
    if (err != BK_OK) {
        return err;
    }
    *field = (uint8_t)((cur >> shift) & mask);
    return BK_OK;
}

static void unlock_private(int enable)
{
    int i;

    if (!enable) {
        (void)write_byte(REG_UNLOCK, 0x00);
        return;
    }
    for (i = 0; i < 10; i++) {
        uint8_t v = 0;

        (void)write_byte(REG_UNLOCK, 0x00);
        (void)write_byte(REG_UNLOCK, 0x50);
        (void)write_byte(REG_UNLOCK, 0x57);
        (void)write_byte(REG_UNLOCK, 0x44);
        if (read_byte(REG_UNLOCK, &v) == BK_OK && v == 0x03) {
            return;
        }
    }
    LOGW("private register unlock failed\r\n");
}

static bk_err_t set_dis_dpdm(int disable)
{
    return update_bits(REG_CHG_TMR, 0x01, 6, disable ? 0 : 1);
}

static bk_err_t set_iindpm_ma_nolock(uint32_t ma)
{
    uint32_t code;
    bk_err_t err;

    if (ma < CX25601N_IINDPM_MIN_MA) {
        ma = CX25601N_IINDPM_MIN_MA;
    }
    if (ma > CX25601N_IINDPM_MAX_MA) {
        ma = CX25601N_IINDPM_MAX_MA;
    }
    code = ma / CX25601N_IINDPM_STEP_MA;
    if (code < 5) {
        code = 5;
    }
    if (code > 150) {
        code = 150;
    }
    err = update_bits(REG_IINDPM_LO, 0x0F, 4, (uint8_t)(code & 0x0F));
    if (err == BK_OK) {
        err = update_bits(REG_IINDPM_HI, 0x0F, 0, (uint8_t)((code >> 4) & 0x0F));
    }
    if (err == BK_OK) {
        LOGI("set IINDPM=%u mA (code=%u)\r\n",
             (unsigned)(code * CX25601N_IINDPM_STEP_MA), (unsigned)code);
    }
    return err;
}

static bk_err_t set_votg_mv_nolock(uint32_t mv)
{
    uint32_t code;
    bk_err_t err;

    if (mv < CX25601N_VOTG_MIN_MV) {
        mv = CX25601N_VOTG_MIN_MV;
    }
    if (mv > CX25601N_VOTG_MAX_MV) {
        mv = CX25601N_VOTG_MAX_MV;
    }
    code = mv / CX25601N_VOTG_STEP_MV;
    if (code < 0x30) {
        code = 0x30;
    }
    if (code > 0x42) {
        code = 0x42;
    }
    err = update_bits(REG_VOTG_LO, 0x03, 6, (uint8_t)(code & 0x03));
    if (err == BK_OK) {
        err = update_bits(REG_VOTG_HI, 0x1F, 0, (uint8_t)((code >> 2) & 0x1F));
    }
    return err;
}

static bk_err_t set_iotg_ma_nolock(uint32_t ma)
{
    uint32_t code;
    bk_err_t err;

    if (ma < CX25601N_IOTG_MIN_MA) {
        ma = CX25601N_IOTG_MIN_MA;
    }
    if (ma > CX25601N_IOTG_MAX_MA) {
        ma = CX25601N_IOTG_MAX_MA;
    }
    code = ma / CX25601N_IOTG_STEP_MA;
    if (code < 5) {
        code = 5;
    }
    if (code > 60) {
        code = 60;
    }
    err = update_bits(REG_IOTG_LO, 0x0F, 4, (uint8_t)(code & 0x0F));
    if (err == BK_OK) {
        err = update_bits(REG_IOTG_HI, 0x0F, 0, (uint8_t)((code >> 4) & 0x0F));
    }
    return err;
}

static bk_err_t hw_init_defaults(void)
{
    bk_err_t err;

    err = set_dis_dpdm(1);
    if (err != BK_OK) {
        return err;
    }
    err = update_bits(REG_CHG_CTRL1, 0x01, 4, 0);
    if (err != BK_OK) {
        return err;
    }
    err = update_bits(REG_CHG_CTRL1, 0x03, 0, 0);
    if (err != BK_OK) {
        return err;
    }
    err = update_bits(REG_IPRECHG_LO, 0x0F, 4, 0x0C);
    if (err != BK_OK) {
        return err;
    }
    err = update_bits(REG_IPRECHG_HI, 0x01, 0, 0x00);
    if (err != BK_OK) {
        return err;
    }
    err = update_bits(REG_ITERM_LO, 0x1F, 3, 0x12);
    if (err != BK_OK) {
        return err;
    }
    err = update_bits(REG_ITERM_HI, 0x01, 0, 0x00);
    if (err != BK_OK) {
        return err;
    }
    err = cx25601n_set_vreg_mv(4200);
    if (err != BK_OK) {
        return err;
    }
    err = cx25601n_set_ichg_ma(1000);
    if (err != BK_OK) {
        return err;
    }

    unlock_private(1);
    (void)write_byte(0x86, 0x06);
    (void)write_byte(0x3A, 0x10);
    (void)write_byte(0x46, 0x20);
    unlock_private(0);

    (void)update_bits(REG_CHG_CTRL0, 0x01, 0, 1);
    (void)update_bits(REG_CHG_CTRL3, 0x01, 2, 0);
    (void)update_bits(0x1A, 0x01, 7, 1);
    (void)update_bits(0x23, 0x07, 2, 0x07);
    (void)update_bits(0x24, 0x01, 3, 1);

    LOGI("hw defaults applied\r\n");
    return BK_OK;
}

bk_err_t cx25601n_init(void)
{
    sw_i2c_config_t cfg;
    uint8_t part = 0;
    bk_err_t err;

    if (s_ready) {
        return BK_OK;
    }
    if (s_lock == NULL && rtos_init_mutex(&s_lock) != kNoErr) {
        s_lock = NULL;
        return BK_FAIL;
    }
    if (s_bus == NULL) {
        cfg.sda_pin = I2C_SDA;
        cfg.scl_pin = I2C_SCL;
        s_bus = sw_i2c_init(&cfg);
        if (s_bus == NULL) {
            LOGE("sw_i2c init fail\r\n");
            return BK_FAIL;
        }
    }

    err = read_byte(REG_PART_INFO, &part);
    if (err != BK_OK) {
        LOGI("not found at 0x%02X, skip\r\n", CX25601N_I2C_ADDR);
        sw_i2c_deinit(s_bus);
        s_bus = NULL;
        return BK_FAIL;
    }
    LOGI("PART_INFO=0x%02X @0x%02X\r\n", part, CX25601N_I2C_ADDR);

    err = hw_init_defaults();
    if (err != BK_OK) {
        LOGE("hw defaults fail\r\n");
        return err;
    }
    s_ready = 1;
    return BK_OK;
}

bool cx25601n_is_ready(void)
{
    return s_ready != 0;
}

bk_err_t cx25601n_read_reg(uint8_t reg, uint8_t *val)
{
    bk_err_t err;

    if (!s_ready || val == NULL) {
        return BK_FAIL;
    }
    lock();
    err = read_byte(reg, val);
    unlock();
    return err;
}

bk_err_t cx25601n_enable_charge(bool enable)
{
    bk_err_t err;

    if (!s_ready) {
        return BK_FAIL;
    }
    lock();
    if (enable) {
        err = update_bits(REG_CHG_CTRL1, 0x01, 4, 0);
        if (err == BK_OK) {
            err = update_bits(REG_CHG_CTRL1, 0x01, 5, 1);
        }
    } else {
        err = update_bits(REG_CHG_CTRL1, 0x01, 5, 0);
    }
    unlock();
    LOGI("charge %s\r\n", enable ? "ON" : "OFF");
    return err;
}

bk_err_t cx25601n_is_charge_enabled(bool *enabled)
{
    uint8_t bit = 0;
    bk_err_t err;

    if (!s_ready || enabled == NULL) {
        return BK_FAIL;
    }
    lock();
    err = read_bits(REG_CHG_CTRL1, 0x01, 5, &bit);
    unlock();
    if (err == BK_OK) {
        *enabled = bit != 0;
    }
    return err;
}

bk_err_t cx25601n_enable_otg(bool enable)
{
    bk_err_t err = BK_OK;

    if (!s_ready) {
        return BK_FAIL;
    }
    lock();
    if (enable) {
        err = update_bits(REG_CHG_CTRL1, 0x01, 5, 0);
        if (err == BK_OK) {
            err = update_bits(REG_CHG_CTRL1, 0x01, 4, 0);
        }
        if (err == BK_OK) {
            err = set_votg_mv_nolock(CX25601N_OTG_DEFAULT_MV);
        }
        if (err == BK_OK) {
            err = set_iotg_ma_nolock(CX25601N_OTG_DEFAULT_MA);
        }
        if (err == BK_OK) {
            err = update_bits(REG_CHG_CTRL3, 0x01, 6, 1);
        }
        unlock();
        if (err == BK_OK) {
            rtos_delay_milliseconds(OTG_ENTRY_MS);
            LOGI("OTG ON\r\n");
        }
        return err;
    }
    err = update_bits(REG_CHG_CTRL3, 0x01, 6, 0);
    if (err == BK_OK) {
        err = update_bits(REG_CHG_CTRL1, 0x01, 5, 1);
    }
    unlock();
    if (err == BK_OK) {
        LOGI("OTG OFF (charge restored)\r\n");
    }
    return err;
}

bk_err_t cx25601n_is_otg_enabled(bool *enabled)
{
    uint8_t bit = 0;
    bk_err_t err;

    if (!s_ready || enabled == NULL) {
        return BK_FAIL;
    }
    lock();
    err = read_bits(REG_CHG_CTRL3, 0x01, 6, &bit);
    unlock();
    if (err == BK_OK) {
        *enabled = bit != 0;
    }
    return err;
}

bk_err_t cx25601n_set_iindpm_ma(uint32_t ma)
{
    bk_err_t err;

    if (s_bus == NULL) {
        return BK_FAIL;
    }
    lock();
    err = set_iindpm_ma_nolock(ma);
    unlock();
    return err;
}

bk_err_t cx25601n_get_iindpm_ma(uint32_t *ma)
{
    uint8_t lo = 0;
    uint8_t hi = 0;
    bk_err_t err;

    if (!s_ready || ma == NULL) {
        return BK_FAIL;
    }
    lock();
    err = read_bits(REG_IINDPM_LO, 0x0F, 4, &lo);
    if (err == BK_OK) {
        err = read_bits(REG_IINDPM_HI, 0x0F, 0, &hi);
    }
    unlock();
    if (err != BK_OK) {
        return err;
    }
    *ma = ((uint32_t)lo | ((uint32_t)hi << 4)) * CX25601N_IINDPM_STEP_MA;
    return BK_OK;
}

bk_err_t cx25601n_set_ichg_ma(uint32_t ma)
{
    uint32_t code;
    uint32_t applied;
    bk_err_t err;

    if (s_bus == NULL) {
        return BK_FAIL;
    }
    if (ma < CX25601N_ICHG_MIN_MA) {
        ma = CX25601N_ICHG_MIN_MA;
    }
    if (ma > CX25601N_ICHG_MAX_MA) {
        ma = CX25601N_ICHG_MAX_MA;
    }
    code = ma / CX25601N_ICHG_STEP_MA;
    if (code < 1) {
        code = 1;
    }
    if (code > 38) {
        code = 38;
    }
    applied = code * CX25601N_ICHG_STEP_MA;

    lock();
    err = set_dis_dpdm(1);
    if (err == BK_OK) {
        err = update_bits(REG_ICHG_LO, 0x03, 6, (uint8_t)(code & 0x03));
    }
    if (err == BK_OK) {
        err = update_bits(REG_ICHG_HI, 0x0F, 0, (uint8_t)((code >> 2) & 0x0F));
    }
    if (err == BK_OK) {
        err = set_iindpm_ma_nolock(applied);
    }
    unlock();
    LOGI("set ICHG=%u mA (code=%u)\r\n", (unsigned)applied, (unsigned)code);
    return err;
}

bk_err_t cx25601n_get_ichg_ma(uint32_t *ma)
{
    uint8_t lo = 0;
    uint8_t hi = 0;
    bk_err_t err;

    if (!s_ready || ma == NULL) {
        return BK_FAIL;
    }
    lock();
    err = read_bits(REG_ICHG_LO, 0x03, 6, &lo);
    if (err == BK_OK) {
        err = read_bits(REG_ICHG_HI, 0x0F, 0, &hi);
    }
    unlock();
    if (err != BK_OK) {
        return err;
    }
    *ma = ((uint32_t)lo | ((uint32_t)hi << 2)) * CX25601N_ICHG_STEP_MA;
    return BK_OK;
}

bk_err_t cx25601n_set_vreg_mv(uint32_t mv)
{
    uint32_t code;
    bk_err_t err;

    if (s_bus == NULL) {
        return BK_FAIL;
    }
    if (mv < CX25601N_VREG_MIN_MV) {
        mv = CX25601N_VREG_MIN_MV;
    }
    if (mv > CX25601N_VREG_MAX_MV) {
        mv = CX25601N_VREG_MAX_MV;
    }
    code = mv / CX25601N_VREG_STEP_MV;

    lock();
    err = update_bits(REG_VREG_LO, 0x1F, 3, (uint8_t)(code & 0x1F));
    if (err == BK_OK) {
        err = update_bits(REG_VREG_HI, 0x0F, 0, (uint8_t)((code >> 5) & 0x0F));
    }
    unlock();
    LOGI("set VREG=%u mV (code=%u)\r\n",
         (unsigned)(code * CX25601N_VREG_STEP_MV), (unsigned)code);
    return err;
}

bk_err_t cx25601n_get_vreg_mv(uint32_t *mv)
{
    uint8_t lo = 0;
    uint8_t hi = 0;
    bk_err_t err;

    if (!s_ready || mv == NULL) {
        return BK_FAIL;
    }
    lock();
    err = read_bits(REG_VREG_LO, 0x1F, 3, &lo);
    if (err == BK_OK) {
        err = read_bits(REG_VREG_HI, 0x0F, 0, &hi);
    }
    unlock();
    if (err != BK_OK) {
        return err;
    }
    *mv = ((uint32_t)lo | ((uint32_t)hi << 5)) * CX25601N_VREG_STEP_MV;
    return BK_OK;
}

bk_err_t cx25601n_get_chrg_stat(uint8_t *stat)
{
    bk_err_t err;

    if (!s_ready || stat == NULL) {
        return BK_FAIL;
    }
    lock();
    err = read_bits(REG_STATUS1, 0x03, 3, stat);
    unlock();
    return err;
}

bk_err_t cx25601n_get_vbus_stat(uint8_t *stat)
{
    bk_err_t err;

    if (!s_ready || stat == NULL) {
        return BK_FAIL;
    }
    lock();
    err = read_bits(REG_STATUS1, 0x07, 0, stat);
    unlock();
    return err;
}

const char *cx25601n_chrg_stat_str(uint8_t stat)
{
    switch (stat) {
    case CX25601N_CHG_STAT_NOT:
        return "未充电/已满";
    case CX25601N_CHG_STAT_CC:
        return "涓流/预充/CC";
    case CX25601N_CHG_STAT_CV:
        return "恒压降流";
    case CX25601N_CHG_STAT_TOPOFF:
        return "Top-off";
    default:
        return "未知";
    }
}

const char *cx25601n_vbus_stat_str(uint8_t stat)
{
    switch (stat) {
    case 0:
        return "无输入";
    case 1:
        return "USB SDP";
    case 2:
        return "USB CDP";
    case 3:
        return "USB DCP";
    case 4:
        return "未知适配器";
    case 5:
        return "非标适配器";
    case 7:
        return "OTG";
    default:
        return "适配器";
    }
}
