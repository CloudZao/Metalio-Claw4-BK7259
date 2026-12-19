#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* Page-1 网络配置 (ESP NetworkScreen layout). Call on the LVGL thread. */
void xzh_net_open(void);
void xzh_net_close(void);

/* Restore WiFi STA or PPP 4G from EasyFlash. Call after flash/env is ready. */
void xzh_net_boot_apply(void);

/* 1 when the saved mode is 4G, 0 when it is WiFi. */
int xzh_net_is_cell(void);

/* 0 = external SIM socket, 1 = soldered internal card. */
int xzh_net_sim_slot(void);

#ifdef __cplusplus
}
#endif
