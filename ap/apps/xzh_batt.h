/*
 * Battery reading for the UI, from whichever gauge the board carries:
 * CX2271 (0x18) if it identifies itself, otherwise BQ27220 (0x55).
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <common/bk_err.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint16_t voltage_mv;
    int16_t  current_ma;    /* > 0 charging, < 0 discharging */
    uint8_t  percent;
    bool     charging;
} xzh_batt_t;

void xzh_batt_init(void);
const char *xzh_batt_name(void);

/* Cached, never touches I2C. Fails when there is no plausible reading. */
bk_err_t xzh_batt_get(xzh_batt_t *out);

#ifdef __cplusplus
}
#endif
