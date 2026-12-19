#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* Third-page 测试. Call on the LVGL thread. */
void xzh_test_open(void);
/* Page-2 引脚测试. Same card as the auto-test pin section. */
void xzh_pin_open(void);
void xzh_pin_close(void);

#ifdef __cplusplus
}
#endif
