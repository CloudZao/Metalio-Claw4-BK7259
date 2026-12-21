/*
 * NT26 4G modem bring-up CLI for xingzhi-ai-395 (BK7259).
 *
 * Ported from the xingzhi-ai-bk7259 reference project
 * (ap/main/cli/cli_net/cli_app_modem.c) with board pins adapted to
 * 小智AI语音对话开发板-BK7259-AI-3.95寸-V1.0:
 *   NT26_PWR   = GPIO47   HIGH = rail on
 *              (schematic page "控制蓝牙、4G、马达、功放":
 *               GPIO47 -> ER7 1K -> QQ4 SS8050 NPN -> QQ3 SK2301AAT P-MOS
 *               -> HJ_VOUT / LY_VOUT. Annotation: "GPIO47：1为开，0为关".
 *               Shared rail: 4G + BT + motor + PA.
 *               The ESP32-P4 reference drives the same ECNET NIC scheme at
 *               fixed 2M via UartEthModem -> use "ap_cmd modem init nic".)
 *   NT26_RST   = GPIO21 (4G_RST -> module RESET_N pin 15)  LOW = reset
 *              Held low across rail-up, then released HIGH. Boot map also
 *              drives it HIGH (PULL_UP_EN) so it is not stuck in reset.
 *   UART1      MCU RX = GPIO42 (module TXD net), MCU TX = GPIO43 (module RXD net)
 *   MRDY       = GPIO41 (BK -> module ready)   [hemi V1.4 uses 40/41 swapped]
 *   SRDY       = GPIO40 (module -> BK ready)   [per our netlist]
 *
 * Usage:
 *   ap_cmd modem init        low-speed PPP  (probes classic AT bauds only)
 *   ap_cmd modem init nic    high-speed UART_NIC / ECNET (probes 2M/3M/5.2M,
 *                            matches the ESP32-P4 reference driver)
 *   ap_cmd modem init ppp    same as "init"
 *   ap_cmd modem deinit
 *   ap_cmd modem power on|off
 */
#include <os/os.h>
#include <os/str.h>
#include <driver/gpio.h>
#include "gpio_driver.h"
#include "cli.h"
#include <components/log.h>

#include <components/modem_driver.h>

#define TAG "xzh_modem"
#define MODEM_LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define MODEM_LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)

/* Board pins (schematic). GPIO47 is the shared rail enable
 * (4G + BT + motor + PA), active HIGH ("GPIO47：1为开，0为关"). */
#define NT26_PWR_GPIO           GPIO_47
#define NT26_PWR_ON_LEVEL       1   /* 1 = power on with pin HIGH */

/* RESET_N is active low. Pulse while VBAT is already up, then release. */
#define NT26_RST_GPIO           GPIO_21
#define NT26_RST_PULSE_MS       100

#define NT26_TXD_GPIO           GPIO_42  /* module TX -> UART1 RXD */
#define NT26_RXD_GPIO           GPIO_43  /* module RX <- UART1 TXD */

#define NT26_MRDY_GPIO          GPIO_41  /* BK -> module, idle high */
#define NT26_SRDY_GPIO          GPIO_40  /* module -> BK, input pull-up */

static void nt26_pwr_gpio_config(void)
{
    gpio_dev_unmap(NT26_PWR_GPIO);
    bk_gpio_disable_pull(NT26_PWR_GPIO);
    bk_gpio_enable_output(NT26_PWR_GPIO);
}

/* RESET_N output. Level is driven explicitly; no pull fighting the pin. */
static void nt26_rst_gpio_config(void)
{
    gpio_dev_unmap(NT26_RST_GPIO);
    bk_gpio_disable_pull(NT26_RST_GPIO);
    bk_gpio_enable_output(NT26_RST_GPIO);
}

static void nt26_reset_assert(void)
{
    nt26_rst_gpio_config();
    bk_gpio_set_output_low(NT26_RST_GPIO);
}

static void nt26_reset_release(void)
{
    nt26_rst_gpio_config();
    bk_gpio_set_output_high(NT26_RST_GPIO);
}

/* SRDY must be an input before touching PWR, never drive it as output */
static void nt26_srdy_gpio_input(void)
{
    gpio_config_t cfg;

    gpio_dev_unmap(NT26_SRDY_GPIO);
    cfg.func_mode = GPIO_SECOND_FUNC_DISABLE;
    cfg.io_mode = GPIO_INPUT_ENABLE;
    cfg.pull_mode = GPIO_PULL_UP_EN;
    bk_gpio_set_config(NT26_SRDY_GPIO, &cfg);
}

/* UART1: MCU RX=GPIO42 <- module TX, MCU TX=GPIO43 -> module RX */
static void nt26_uart_gpio_config(void)
{
    gpio_dev_unmap(NT26_TXD_GPIO);
    gpio_dev_unmap(NT26_RXD_GPIO);
    gpio_dev_map(NT26_TXD_GPIO, GPIO_DEV_UART1_RXD);
    gpio_dev_map(NT26_RXD_GPIO, GPIO_DEV_UART1_TXD);
    bk_gpio_pull_up(NT26_TXD_GPIO);
    bk_gpio_pull_up(NT26_RXD_GPIO);
    MODEM_LOGI("UART1 map: MCU_RX=GPIO_%u MCU_TX=GPIO_%u\r\n",
               (unsigned)NT26_TXD_GPIO, (unsigned)NT26_RXD_GPIO);
}

/* NIC flow pins before modem power-on (avoid boot pull-down on MRDY).
 * MRDY output High(idle); SRDY input pull-up. */
static void nt26_flow_gpio_config(void)
{
    gpio_config_t cfg;

    nt26_srdy_gpio_input();

    gpio_dev_unmap(NT26_MRDY_GPIO);
    cfg.func_mode = GPIO_SECOND_FUNC_DISABLE;
    cfg.io_mode = GPIO_OUTPUT_ENABLE;
    cfg.pull_mode = GPIO_PULL_DISABLE;
    bk_gpio_set_config(NT26_MRDY_GPIO, &cfg);
    bk_gpio_set_output_high(NT26_MRDY_GPIO);

    MODEM_LOGI("flow: MRDY=GPIO_%u out=%u SRDY=GPIO_%u in=%u\r\n",
               (unsigned)NT26_MRDY_GPIO, (unsigned)bk_gpio_get_output(NT26_MRDY_GPIO),
               (unsigned)NT26_SRDY_GPIO, (unsigned)bk_gpio_get_input(NT26_SRDY_GPIO));
}

/* Rail up with RESET_N held, then release so the module boots from a
 * stable VBAT. RESET_N idle level is HIGH. */
static void nt26_power_on(void)
{
    nt26_srdy_gpio_input();
    nt26_reset_assert();
    nt26_pwr_gpio_config();
    if (NT26_PWR_ON_LEVEL == 0) {
        bk_gpio_set_output_low(NT26_PWR_GPIO);
    } else {
        bk_gpio_set_output_high(NT26_PWR_GPIO);
    }
    MODEM_LOGI("power on: GPIO_%u -> %d, RESET_N low\r\n",
               (unsigned)NT26_PWR_GPIO, NT26_PWR_ON_LEVEL);
    rtos_delay_milliseconds(50);
    rtos_delay_milliseconds(NT26_RST_PULSE_MS);
    nt26_reset_release();
    MODEM_LOGI("reset release: GPIO_%u -> 1\r\n", (unsigned)NT26_RST_GPIO);
}

static void nt26_power_off(void)
{
    nt26_srdy_gpio_input();
    nt26_reset_assert();
    nt26_pwr_gpio_config();
    if (NT26_PWR_ON_LEVEL == 0) {
        bk_gpio_set_output_high(NT26_PWR_GPIO);
    } else {
        bk_gpio_set_output_low(NT26_PWR_GPIO);
    }
    MODEM_LOGI("power off: GPIO_%u -> %d, RESET_N low\r\n",
               (unsigned)NT26_PWR_GPIO, !NT26_PWR_ON_LEVEL);
}

static void cli_modem_help(void)
{
    MODEM_LOGI("usage:\r\n");
    MODEM_LOGI("  ap_cmd modem init          low-speed PPP\r\n");
    MODEM_LOGI("  ap_cmd modem init nic      high-speed UART_NIC / ECNET (2M, matches reference)\r\n");
    MODEM_LOGI("  ap_cmd modem deinit\r\n");
    MODEM_LOGI("  ap_cmd modem power on|off\r\n");
}

/* PPP and UART_NIC share the same UART1; switch mode via deinit then init */
static bk_err_t modem_cli_start(bk_modem_comm_proto proto)
{
    bk_err_t ret;

    /* Allow PPP <-> NIC switch without manual deinit */
    bk_modem_deinit();
    rtos_delay_milliseconds(100);

    nt26_flow_gpio_config();
    nt26_uart_gpio_config();
    nt26_power_on();
    rtos_delay_milliseconds(2000);
    MODEM_LOGI("pins after power-on: MRDY out=%u SRDY in=%u\r\n",
               (unsigned)bk_gpio_get_output(NT26_MRDY_GPIO),
               (unsigned)bk_gpio_get_input(NT26_SRDY_GPIO));

    ret = bk_modem_init(proto, UART_IF);
    if (ret == BK_OK) {
        MODEM_LOGI("modem init ok (%s)\r\n",
                   (proto == PPP_MODE) ? "PPP low-speed" : "UART_NIC/ECNET high-speed");
    } else {
        MODEM_LOGE("modem init failed, ret=%d\r\n", ret);
    }
    return ret;
}

static void cli_modem_cmd(char *pcWriteBuffer, int xWriteBufferLen, int argc, char **argv)
{
    (void)pcWriteBuffer;
    (void)xWriteBufferLen;

    if (argc == 1 || (argc == 2 && os_strcmp(argv[1], "help") == 0)) {
        cli_modem_help();
        return;
    }

    if (os_strcmp(argv[1], "power") == 0 && argc >= 3) {
        if (os_strcmp(argv[2], "on") == 0) {
            nt26_power_on();
            return;
        }
        if (os_strcmp(argv[2], "off") == 0) {
            nt26_power_off();
            return;
        }
    }

    if (os_strcmp(argv[1], "init") == 0) {
        bk_modem_comm_proto proto = PPP_MODE;

        if (argc >= 3) {
            if (os_strcmp(argv[2], "nic") == 0) {
                proto = UART_NIC_MODE;
            } else if (os_strcmp(argv[2], "ppp") == 0) {
                proto = PPP_MODE;
            } else {
                cli_modem_help();
                return;
            }
        }
        modem_cli_start(proto);
        return;
    }

    if (os_strcmp(argv[1], "deinit") == 0) {
        bk_err_t ret = bk_modem_deinit();

        if (ret == BK_OK) {
            MODEM_LOGI("modem deinit ok\r\n");
        } else {
            MODEM_LOGE("modem deinit failed, ret=%d\r\n", ret);
        }
        return;
    }

    cli_modem_help();
}

#define MODEM_CMD_CNT (sizeof(s_modem_commands) / sizeof(struct cli_command))
static const struct cli_command s_modem_commands[] = {
    {"modem", "ap_cmd modem init|init nic|deinit|power on|off", cli_modem_cmd},
};

int cli_app_modem_init(void)
{
    return cli_register_commands(s_modem_commands, MODEM_CMD_CNT);
}
