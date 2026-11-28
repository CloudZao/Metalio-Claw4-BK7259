/*
 * UART GPIO expander protocol V3.0 client (host side) for the BH1098 BT
 * audio chip (U9) on the xingzhi-ai-395 V1.0 board.
 *
 * Link: BK7259 UART2 (GPIO7 RX / GPIO8 TX), 115200 8N1, no flow control.
 * The BH1098 shares UART1 between classic AT commands and this binary
 * protocol; frames starting with 0xA5 are binary, everything else is text.
 *
 * Used on this board to drive net P24 (camera DVDD_1V8/AVDD_1V5 LDO enable),
 * which is a BH1098 pin, not a BK7259 GPIO (GR901 0R not fitted).
 */
#pragma once

#include <common/bk_err.h>

#ifdef __cplusplus
extern "C" {
#endif

/* BH1098 pin used as camera LDO enable on this board ("P24：1为开，0为关"). */
#define BT_GPIO_EXT_PIN_CAM_LDO_EN    24

/* BH1098 P5 drives the vibration-motor switch ("P5：1为开，0为关", page
 * "控制蓝牙、4G、马达、功放"). Unlike P24 (100K pull-down) it floats active
 * after the BH1098 boots, so the motor buzzes whenever the shared rail is
 * up -- anything that powers the BH1098 must explicitly drive P5 low. */
#define BT_GPIO_EXT_PIN_MOTOR_EN      5

/* Init UART2 + protocol state. Idempotent. */
bk_err_t bt_gpio_ext_init(void);

/* PING: BK_OK if the expander answered. */
bk_err_t bt_gpio_ext_ping(void);

/* GET_INFO: protocol version (expect 3), gpio count (BH1098 = 32), flags. */
bk_err_t bt_gpio_ext_get_info(uint8_t *ver, uint8_t *gpio_count, uint8_t *flags);

/* WRITE_PIN: set pin as output and drive val (0/1). */
bk_err_t bt_gpio_ext_write_pin(uint8_t pin, uint8_t val);

/* READ_PIN: read current level without changing direction. */
bk_err_t bt_gpio_ext_read_pin(uint8_t pin, uint8_t *val);

#ifdef __cplusplus
}
#endif
