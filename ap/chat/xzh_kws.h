#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* Beken on-device KWS (你好博通). Models: /sd0/tflite/bk_kws_{wakeup,commands}.tflite */
void xzh_kws_start(void);
void xzh_kws_stop(void);
void xzh_kws_pause(int on);
int xzh_kws_owns_mic(void);

void xzh_kws_npu_hold(void);
int xzh_kws_npu_rebind(void);
void xzh_kws_npu_release(void);

#ifdef __cplusplus
}
#endif
