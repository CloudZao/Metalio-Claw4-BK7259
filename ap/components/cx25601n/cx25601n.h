/*
 * CX25601N charger (I2C 0x6B). Port of the ESP32 xingzhi-ai-395 driver.
 * Shares GPIO45/46 sw_i2c with GT911 and BQ27220. GPIO47 is never driven.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <os/os.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CX25601N_I2C_ADDR           0x6B

#define CX25601N_ICHG_MIN_MA        80
#define CX25601N_ICHG_MAX_MA        3040
#define CX25601N_ICHG_STEP_MA       80

#define CX25601N_IINDPM_MIN_MA      100
#define CX25601N_IINDPM_MAX_MA      3000
#define CX25601N_IINDPM_STEP_MA     20

#define CX25601N_VREG_MIN_MV        3840
#define CX25601N_VREG_MAX_MV        4800
#define CX25601N_VREG_STEP_MV       10

#define CX25601N_VOTG_MIN_MV        3840
#define CX25601N_VOTG_MAX_MV        5280
#define CX25601N_VOTG_STEP_MV       80

#define CX25601N_IOTG_MIN_MA        100
#define CX25601N_IOTG_MAX_MA        1200
#define CX25601N_IOTG_STEP_MA       20

#define CX25601N_OTG_DEFAULT_MV     5040
#define CX25601N_OTG_DEFAULT_MA     1000

#define CX25601N_CHG_STAT_NOT       0
#define CX25601N_CHG_STAT_CC        1
#define CX25601N_CHG_STAT_CV        2
#define CX25601N_CHG_STAT_TOPOFF    3

bk_err_t cx25601n_init(void);
bool cx25601n_is_ready(void);

bk_err_t cx25601n_enable_charge(bool enable);
bk_err_t cx25601n_is_charge_enabled(bool *enabled);

bk_err_t cx25601n_enable_otg(bool enable);
bk_err_t cx25601n_is_otg_enabled(bool *enabled);

bk_err_t cx25601n_set_ichg_ma(uint32_t ma);
bk_err_t cx25601n_get_ichg_ma(uint32_t *ma);

bk_err_t cx25601n_set_iindpm_ma(uint32_t ma);
bk_err_t cx25601n_get_iindpm_ma(uint32_t *ma);

bk_err_t cx25601n_set_vreg_mv(uint32_t mv);
bk_err_t cx25601n_get_vreg_mv(uint32_t *mv);

bk_err_t cx25601n_get_chrg_stat(uint8_t *stat);
bk_err_t cx25601n_get_vbus_stat(uint8_t *stat);
bk_err_t cx25601n_read_reg(uint8_t reg, uint8_t *val);

const char *cx25601n_chrg_stat_str(uint8_t stat);
const char *cx25601n_vbus_stat_str(uint8_t stat);

#ifdef __cplusplus
}
#endif
