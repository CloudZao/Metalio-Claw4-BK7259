/*
 * CX2271 battery gauge, schematic U3 "电量计1": I2C 0x18 on IIC1
 * (GPIO45 SCL / GPIO46 SDA), 10 mOhm sense resistor BR7.
 */
#pragma once

#include <stdint.h>
#include <common/bk_err.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CX2271_I2C_ADDR         0x18
#define CX2271_SENSE_MOHM       10

typedef struct {
    uint16_t voltage_mv;
    int16_t  current_ma;    /* > 0 charging, < 0 discharging */
    uint8_t  ui_percent;    /* 3.3-4.2 V linear, 60-sample average */
} cx2271_sample_t;

/* BK_OK when the chip identifies itself; sampling then runs every 2 s.
 * BK_FAIL when there is no CX2271 on the bus. */
bk_err_t cx2271_init(void);

/* Last good sample. Fails until one exists and after repeated bad reads. */
bk_err_t cx2271_get_latest(cx2271_sample_t *out);

#ifdef __cplusplus
}
#endif
