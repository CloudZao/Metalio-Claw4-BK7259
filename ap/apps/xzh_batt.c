#include "xzh_batt.h"

#include <stddef.h>

#include "cx2271.h"
#if CONFIG_XIAOZHI_BQ27220
#include "bq27220_app.h"
#endif

/* One Li-ion cell. The BQ27220 path can return garbage when nobody ACKs. */
#define BATT_MV_MIN     2000u
#define BATT_MV_MAX     5000u
/* The charger status register reads "charging" even with no VBUS, so the
 * direction of the measured battery current decides. */
#define BATT_CHG_MA     20

static bool s_cx2271;

void xzh_batt_init(void)
{
    s_cx2271 = (cx2271_init() == BK_OK);
#if CONFIG_XIAOZHI_BQ27220
    if (!s_cx2271) {
        (void)bq27220_init();
    }
#endif
}

const char *xzh_batt_name(void)
{
    return s_cx2271 ? "CX2271" : "BQ27220";
}

bk_err_t xzh_batt_get(xzh_batt_t *out)
{
    if (out == NULL) {
        return BK_FAIL;
    }
    if (s_cx2271) {
        cx2271_sample_t s;

        if (cx2271_get_latest(&s) != BK_OK) {
            return BK_FAIL;
        }
        out->voltage_mv = s.voltage_mv;
        out->current_ma = s.current_ma;
        out->percent = s.ui_percent;
        out->charging = s.current_ma > BATT_CHG_MA;
        return BK_OK;
    }
#if CONFIG_XIAOZHI_BQ27220
    {
        bq27220_sample_t s;

        if (bq27220_get_latest(&s) != BK_OK ||
            s.voltage_mv < BATT_MV_MIN || s.voltage_mv > BATT_MV_MAX) {
            return BK_FAIL;
        }
        out->voltage_mv = s.voltage_mv;
        out->current_ma = s.avg_current_ma;
        out->percent = s.ui_percent;
        out->charging = bq27220_is_charging(&s);
        return BK_OK;
    }
#else
    return BK_FAIL;
#endif
}
