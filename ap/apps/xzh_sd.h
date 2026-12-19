#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* Page-2 SD 卡. Call on the LVGL thread. */
void xzh_sd_open(void);
void xzh_sd_close(void);

#ifdef __cplusplus
}
#endif
