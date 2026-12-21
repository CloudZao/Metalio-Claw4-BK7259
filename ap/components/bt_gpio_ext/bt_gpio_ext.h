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

/* BH1098 P5 = SD-card slot power rail SD1_VDD. SCHEMATIC SAYS "P5：1为开，
 * 0为关" but the board EMPIRICALLY INVERTS it (measured 2026-11-30: card
 * VDD comes up when P5=0; the D13 diode path conducts low). Under-voltage
 * from the wrong polarity also explains the earlier CMD7 R1b failures. */
#define BT_GPIO_EXT_SD_POWER_ON_LEVEL  0
#define BT_GPIO_EXT_PIN_SD_POWER       5

/* Type-C mux SEL level that keeps the debug console reachable on this
 * board: P17=0 routes Type-C to the HUB side (CH340 console behind it) --
 * proven by cold boot (BH1098 off, QHR2 10K pull-down -> SEL=0 -> console
 * alive). The dongle drives P17 to ~2V at boot (not a logic level) and our
 * writes do NOT move it (2026-12-01: still ~2V with SAFE_LEVEL=0), so the
 * pin is probably owned by the dongle firmware (status-LED PWM and/or
 * GPIO_EXT_RESERVED_MASK rejection) -- under forensic logging via
 * /sd0/btgpio.log. */
#define BT_GPIO_EXT_USB_MUX_SAFE_LEVEL 0

/* BH1098 P17 = FSW7227 Type-C mux SEL: routes the Type-C D+/D- between
 * the CH340 debug UART (power-on default) and the BK7259 USB device.
 * Polarity is empirical: 1 first (BK USB); if the PC enumerates nothing,
 * flip with `usb sel 0`. */
#define BT_GPIO_EXT_PIN_USB_MUX_SEL   17

/* BH1098 P25 = PA_EN net -> NS4150B audio-amp CTRL pin (U5, drives the
 * speaker connector from the SoC Z_OUTP/N DAC outputs).
 * Schematic note: "P25：1为开，0为关". The BH1098 itself sits on the
 * GPIO47 shared rail (same rail as 4G/BT/motor). */
#define BT_GPIO_EXT_PIN_PA_EN         25
#define BT_GPIO_EXT_PA_ON_LEVEL       1

/* BH1098 P4 = FSUSB42 (XYU1) SEL, schematic "差分声音输入切换".
 * Routes analog audio into the speaker amp:
 *   P4=1 -> BH1098 Z_OUTP/N (local / BT A2DP)
 *   P4=0 -> 4G_OUTP/N (ES8311 / modem)
 * Same role as ESP32 metalio-claw-4 PA_SWITCH=1 at boot. Empirically
 * (2026-12-02) speaker is silent until this pin is driven high. */
#define BT_GPIO_EXT_PIN_AUDIO_MUX_SEL 4
#define BT_GPIO_EXT_AUDIO_MUX_BT_LEVEL 1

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

/* Send one classic AT text line ("AT+..." without terminator; "\r\n" is
 * appended -- the BH1098 AT parser ignores '\r'-only lines) on the same
 * UART1 the binary protocol uses -- the BH1098
 * treats non-0xA5 bytes as AT text. Any reply text received within a
 * short window is logged for visibility. Fire-and-forget: returns BK_OK
 * if the bytes were written, regardless of the AT result. */
bk_err_t bt_gpio_ext_send_at(const char *line);

#ifdef __cplusplus
}
#endif
