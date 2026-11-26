/**
 ****************************************************************************************
 *
 * @file bk_modem_dce.c
 *
 * @brief 4G Modem Related Processes.
 *
 ****************************************************************************************
 */
#include <common/bk_include.h>
#include "bk_modem_dce.h"
#include "bk_modem_at_cmd.h"
#include "bk_modem_dte.h"
#include "bk_modem_main.h"
#include "bk_modem_uart.h"
#include "os/os.h"

// Probe AT baud: 115200..9600; on match, AT+IPR to BK_MODEM_UART_AT_BAUD if needed
static bool bk_modem_dce_detect_baud_ppp(void)
{
    static const uint32_t baud_rates[] = { BK_MODEM_PPP_BAUD_PROBE_LIST };
    static const uint8_t crlf[] = { '\r', '\n' };
    const uint32_t target = BK_MODEM_UART_AT_BAUD;
    size_t i;

    BK_MODEM_LOGI("Detecting baud rate (PPP)...\r\n");
    for (i = 0; i < (sizeof(baud_rates) / sizeof(baud_rates[0])); i++)
    {
        BK_MODEM_LOGI("Trying baud rate: %u\r\n", (unsigned)baud_rates[i]);
        if (bk_modem_uart_set_baud_rate(baud_rates[i]) != BK_OK)
        {
            continue;
        }

        // Flush and send CRLF to clear any incomplete command on modem side
        bk_modem_uart_rx_flush();
        bk_modem_dte_send_data_uart(sizeof(crlf), (uint8_t *)crlf, AT_CMD_MODE);
        rtos_delay_milliseconds(50);
        bk_modem_uart_rx_flush();

        if (BK_OK != bk_modem_at_probe())
        {
            continue;
        }

        BK_MODEM_LOGI("Detected baud rate: %u\r\n", (unsigned)baud_rates[i]);
        if (baud_rates[i] == target)
        {
            return true;
        }

        // Switch modem and MCU to target baud via AT+IPR
        if (BK_OK != bk_modem_at_ipr(target))
        {
            BK_MODEM_LOGW("AT+IPR=%u fail\r\n", (unsigned)target);
            return false;
        }
        rtos_delay_milliseconds(50);
        if (bk_modem_uart_set_baud_rate(target) != BK_OK)
        {
            return false;
        }
        rtos_delay_milliseconds(50);
        bk_modem_uart_rx_flush();
        if (BK_OK != bk_modem_at_ready())
        {
            BK_MODEM_LOGW("AT fail after IPR to %u\r\n", (unsigned)target);
            return false;
        }
        BK_MODEM_LOGI("Set baud rate to %u\r\n", (unsigned)target);
        return true;
    }

    BK_MODEM_LOGE("Baud rate detection failed\r\n");
    return false;
}

/*
 * Fallback only: modem still on bare AT. hemi high-speed modem already framed —
 * PPP firmware AT dead is the proof; do NOT put bare bootstrap first.
 */
static bool bk_modem_dce_nic_bare_bootstrap(void)
{
    enum bk_modem_comm_proto_e saved = bk_modem_env.comm_proto;
    const uint32_t target = BK_MODEM_UART_NIC_BAUD;

    BK_MODEM_LOGI("NIC bootstrap(fallback): bare AT -> XJCFG %u -> ECRST...\r\n",
                  (unsigned)target);

    bk_modem_env.comm_proto = PPP_MODE;

    if (!bk_modem_dce_detect_baud_ppp())
    {
        BK_MODEM_LOGW("NIC bootstrap: bare AT detect fail\r\n");
        bk_modem_env.comm_proto = saved;
        return false;
    }

    if (BK_OK != bk_modem_at_xjcfg_set_baud(target))
    {
        BK_MODEM_LOGE("NIC bootstrap: AT+XJCFG=netPortBaudRate,%u fail\r\n",
                      (unsigned)target);
        bk_modem_env.comm_proto = saved;
        return false;
    }

    (void)bk_modem_dce_ec_rst();
    if (bk_modem_uart_set_baud_rate(target) != BK_OK)
    {
        bk_modem_env.comm_proto = saved;
        return false;
    }
    rtos_delay_milliseconds(1500);
    bk_modem_uart_rx_flush();

    bk_modem_env.comm_proto = saved;
    BK_MODEM_LOGI("NIC bootstrap: done, host @%u framed next\r\n", (unsigned)target);
    return true;
}

/* Framed AT probe at current baud, then NIC probe list. Returns detected baud or 0. */
static uint32_t bk_modem_dce_nic_framed_probe(void)
{
    static const uint32_t baud_rates[] = { BK_MODEM_NIC_BAUD_PROBE_LIST };
    size_t i;

    if (BK_OK == bk_modem_at_probe())
    {
        uint32_t detected = bk_modem_uart_get_baud_rate();
        BK_MODEM_LOGI("Detected baud rate: %u (current)\r\n", (unsigned)detected);
        return detected;
    }

    for (i = 0; i < (sizeof(baud_rates) / sizeof(baud_rates[0])); i++)
    {
        BK_MODEM_LOGI("Trying baud rate: %u\r\n", (unsigned)baud_rates[i]);
        if (bk_modem_uart_set_baud_rate(baud_rates[i]) != BK_OK)
        {
            continue;
        }
        bk_modem_uart_rx_flush();
        rtos_delay_milliseconds(20);

        if (BK_OK == bk_modem_at_probe())
        {
            BK_MODEM_LOGI("Detected baud rate: %u\r\n", (unsigned)baud_rates[i]);
            return baud_rates[i];
        }
    }
    return 0;
}

// UART_NIC: framed probe first; bare bootstrap only if framed fails.
// Target baud = BK_MODEM_UART_NIC_BAUD (2M, align bk7258_aidk).
static bool bk_modem_dce_detect_baud_nic(void)
{
    const uint32_t target = BK_MODEM_UART_NIC_BAUD;
    uint32_t detected = 0;
    bool baud_changed;

    BK_MODEM_LOGI("Detecting baud rate (UART_NIC, framed AT first)...\r\n");

    detected = bk_modem_dce_nic_framed_probe();
    if (detected == 0)
    {
        BK_MODEM_LOGW("Framed probe fail, try bare bootstrap fallback...\r\n");
        if (bk_modem_dce_nic_bare_bootstrap())
        {
            detected = bk_modem_dce_nic_framed_probe();
        }
    }

    if (detected == 0)
    {
        BK_MODEM_LOGE("Baud rate detection failed (UART_NIC)\r\n");
        return false;
    }

    baud_changed = (detected != target);
    if (!baud_changed)
    {
        return true;
    }

    // Write target high-speed baud to modem, then reset (framed AT)
    BK_MODEM_LOGI("Setting baud rate to configured value: %u\r\n", (unsigned)target);
    if (BK_OK != bk_modem_at_xjcfg_set_baud(target))
    {
        BK_MODEM_LOGW("AT+XJCFG=netPortBaudRate,%u fail\r\n", (unsigned)target);
        return false;
    }

    bk_modem_dce_ec_rst();
    if (bk_modem_uart_set_baud_rate(target) != BK_OK)
    {
        return false;
    }
    rtos_delay_milliseconds(1500);
    bk_modem_uart_rx_flush();

    if (BK_OK != bk_modem_at_probe())
    {
        if (BK_OK != bk_modem_at_ready())
        {
            BK_MODEM_LOGE("Modem not responding after baud reset\r\n");
            return false;
        }
    }

    BK_MODEM_LOGI("Set baud rate to %u\r\n", (unsigned)target);
    return true;
}

bool bk_modem_dce_send_at(void)
{
    // USB: send AT directly
    if (bk_modem_env.comm_if != UART_IF)
    {
        return (BK_OK == bk_modem_at_ready());
    }

    // PPP: bare AT baud probe; UART_NIC: framed-AT baud probe (coexist by protocol)
    if (bk_modem_env.comm_proto == PPP_MODE)
    {
        return bk_modem_dce_detect_baud_ppp();
    }

    if (bk_modem_env.comm_proto == UART_NIC_MODE)
    {
        return bk_modem_dce_detect_baud_nic();
    }

    return (BK_OK == bk_modem_at_ready());
}

bool bk_modem_dce_check_sim(void)
{
    /* This board is brought up on the soldered card (SimSlot 1).
     * External socket is SimSlot 0 and answers CME ERROR 10 when empty. */
    if (BK_OK != bk_modem_at_select_internal_sim())
    {
        return false;
    }
    return (BK_OK == bk_modem_at_cpin());
}

bool bk_modem_dce_check_signal(void)
{
    return (BK_OK == bk_modem_at_csq());
}

bool bk_modem_dce_check_register(void)
{
    return (BK_OK == bk_modem_at_get_operator_name());
}

bool bk_modem_dce_set_apn(void)
{
    return (BK_OK == bk_modem_at_cgdcont(1,"ipv4v6",""));
}

bool bk_modem_dce_save_settings(void)
{
    return (BK_OK == bk_modem_at_save_settings());
}

bool bk_modem_dce_check_attach(void)
{
    return (BK_OK == bk_modem_at_get_ps_reg());
}

bool bk_modem_dce_cereg_enable(void)
{
    return (BK_OK == bk_modem_at_cereg_enable());
}

bool bk_modem_dce_cereg_enable_with_loc(void)
{
    return (BK_OK == bk_modem_at_cereg_enable_with_loc());
}

bool bk_modem_dce_start_ppp(void)
{
    return (BK_OK == bk_modem_at_ppp_connect());
}

bool bk_modem_dce_enter_cmd_mode(void)
{
    return (BK_OK == bk_modem_at_enter_cmd_mode());
}

bool bk_modem_dce_stop_ppp(void)
{
    return (BK_OK == bk_modem_at_disconnect());
}

bool bk_modem_dce_enter_flight_mode(void)
{
    return (BK_OK == bk_modem_at_cfun(0));
}

bool bk_modem_dce_exit_flight_mode(void)
{
    return (BK_OK == bk_modem_at_cfun(1));
}

/// ec own at cmd
bool bk_modem_dce_ec_check_nat(void)
{
    return (BK_OK == bk_modem_ec_at_check_nat());
}

bool bk_modem_dce_ec_close_rndis(void)
{
    return (BK_OK == bk_modem_ec_at_close_rndis());
}

bool bk_modem_dce_ec_open_datapath(void)
{
    return (BK_OK == bk_modem_ec_at_open_datapath());
}

bool bk_modem_dce_ec_set_nat(void)
{
    return (BK_OK == bk_modem_ec_at_set_nat());
}

bool bk_modem_dce_ec_disable_eth_tx_concat(void)
{
    return (BK_OK == bk_modem_ec_at_disable_eth_tx_concat());
}

bool bk_modem_dce_ec_rst(void)
{
    return (BK_OK == bk_modem_ec_at_rst());
}

bool bk_modem_dce_ec_sclkex_set(void)
{
    return (BK_OK == bk_modem_ec_at_sclkex_set());
}
