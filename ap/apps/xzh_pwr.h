#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* GPIO28 KEY2: idle high, pressed low. Short ≤500 ms, long ≥1500 ms. */
void xzh_pwr_start(void);
void xzh_pwr_rearm(void);

void xzh_pwr_load(const char *name);
void xzh_pwr_unload(const char *name);
void xzh_pwr_enter_app(const char *name);
const char *xzh_pwr_active(void);

void xzh_pwr_show_standby(void);

/* LVGL thread only. Same GPIO38 pulse as the power-dialog 关机 button. */
void xzh_pwr_request_shutdown(const char *reason);

#ifdef __cplusplus
}
#endif
