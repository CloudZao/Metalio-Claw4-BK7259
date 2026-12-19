/**
 ****************************************************************************************
 *
 * @file bk_modem_at_cmd.c
 *
 * @brief AT Command Processing Module
 *        This module implements the AT command processing functionality for communication
 *        with the modem, including command sending, response parsing, and timeout handling.
 *
 ****************************************************************************************
 */
#include <os/mem.h>
#include "sys_rtos.h"
#include <os/os.h>
#include <common/bk_kernel_err.h>
#include "bk_sys_ctrl.h"
#include <os/str.h>
#include <stdio.h>
#include <stdarg.h>
#include "bk_modem_main.h"
#include "bk_modem_at_cmd.h"
#include "bk_modem_dte.h"

/* Maximum length definitions for AT command and response buffers */
#define AT_CMD_LEN_MAX (128)        /* Maximum length of AT command buffer */
#define AT_RSP_LEN_MAX (256)        /* Maximum length of AT response buffer */

/* AT command response timeout configurations */
#define AT_RSP_TIMER_MS_ONCE (200)   /* Time interval for each timeout check (in milliseconds) */
#define AT_RSP_TIMER_MS_TOTAL (5000)/* Total timeout duration for AT command response (in milliseconds) */

/* Global variables for AT command processing */
static beken_semaphore_t g_modem_at_semaphore = NULL;  /* Semaphore for AT command synchronization */
beken2_timer_t func_proc = {0};                       /* Timer for AT command timeout handling */
uint8_t g_modem_at_cmd_buf[AT_CMD_LEN_MAX];           /* Buffer for storing AT commands */
uint8_t g_modem_at_rsp_buf[AT_RSP_LEN_MAX];           /* Buffer for storing AT command responses */
uint8_t g_modem_at_rsp_segment_cnt = 0;               /* Counter for response segments */
uint32_t g_modem_at_rsp_len = 0;                      /* Length of received response */
uint32_t g_modem_at_rsp_timer_ms_to = AT_RSP_TIMER_MS_TOTAL; /* Current timeout value */
static volatile int s_at_factory_hold;
/* 0 = external socket, 1 = soldered card. App sets this before modem init. */
static volatile uint8_t s_boot_sim_slot = 1;

/* Side buffer for location AT (WiFi scan does not fit in 256 bytes and
 * arrives in more than 3 UART chunks). Filled only while s_cap_on.
 * PPP echo frames still arrive on this UART after +++. They contain
 * 0x00, and a C-string search would stop before OK / +ECBCINFO. */
#define AT_CAP_MAX 8192
static char *s_cap;
static volatile uint32_t s_cap_len;
static volatile int s_cap_on;
static volatile int s_csq = -1;

void bk_modem_at_factory_hold(int enable)
{
	s_at_factory_hold = enable ? 1 : 0;
}

int bk_modem_at_factory_held(void)
{
	return s_at_factory_hold;
}

void bk_modem_at_set_boot_slot(uint8_t slot)
{
	if (slot > 1) {
		return;
	}
	s_boot_sim_slot = slot;
}

uint8_t bk_modem_at_boot_slot(void)
{
	return s_boot_sim_slot;
}

/**
 * @brief Parse arguments from AT command response
 * @param rsp_buf Pointer to the response buffer
 * @param resp_expr Format string for parsing
 * @return Number of successfully parsed arguments
 *        This function uses vsscanf to parse arguments from the AT command response
 *        according to the specified format string.
 */
int bk_modem_at_rsp_parse_args(char *rsp_buf, const char *resp_expr, ...)
{
	va_list args;
	int resp_args_num = 0;
	va_start(args, resp_expr);
	resp_args_num = vsscanf(rsp_buf, resp_expr, args);
	va_end(args);

	return resp_args_num;
}

/**
 * @brief Analyze AT command response
 * @param cmd Pointer to the AT command sent
 * @param resp Pointer to the received response
 * @return BK_OK if response indicates success, BK_FAIL otherwise
 *        This function checks if the AT command response contains an OK or ERROR indication,
 *        with special handling for certain commands like CONNECT and ATO.
 */
static bk_err_t bk_modem_at_rsp_analysis(uint8_t *cmd,uint8_t *resp)
{
	if (NULL != os_strstr((const char *)resp, AT_RSP_OK))
	{
		if (0 == os_strcmp((const char *)cmd, AT_CEREG))
		{
			if (!((NULL != os_strstr((const char *)resp, AT_RSP_CEREG1))
				|| (NULL != os_strstr((const char *)resp, AT_RSP_CEREG5))))
			{
				BK_MODEM_LOGI("at_rsp_analysis: rsp is fail, resp %s\r\n", resp);
				return BK_FAIL;
			}
		}
		BK_MODEM_LOGI("at_rsp_analysis: rsp is ok, cmd %s\r\n", cmd);
		return BK_OK;
	}
	else
	{
		if(((0 == os_strcmp((const char *)cmd, AT_CONNECT_CMD)) && (NULL != os_strstr((const char *)resp, AT_RSP_CONNECT)))||
			((0 == os_strcmp((const char *)cmd, ATO)) && (NULL != os_strstr((const char *)resp, AT_RSP_CONNECT))))
		{
			return BK_OK;
		}
		BK_MODEM_LOGI("at_rsp_analysis: rsp is fail, resp %s\r\n", resp);
		return BK_FAIL;
	}
}

/**
 * @brief AT command timeout callback function
 * @param larg Left argument (unused)
 * @param rarg Right argument (unused)
 *        This function is called periodically to check if an AT command response
 *        has been received within the timeout period. If the timeout is reached,
 *        it signals the semaphore to unblock the command sender.
 */
static void bk_modem_at_timeout_cb(void* larg, void* rarg)
{
	static uint8_t timer_cnt = 0;

	if (timer_cnt * AT_RSP_TIMER_MS_ONCE >= g_modem_at_rsp_timer_ms_to)
		BK_MODEM_LOGI("AT command_timer is too long\r\n");

	if (g_modem_at_semaphore == NULL)
	{
		BK_MODEM_LOGI("at_semaphore is deinited.\r\n");
		timer_cnt = 0;
		return;
	}

	if ((g_modem_at_rsp_segment_cnt < 1) && (timer_cnt * AT_RSP_TIMER_MS_ONCE < g_modem_at_rsp_timer_ms_to))
	{
		timer_cnt ++;
		rtos_start_oneshot_timer(&func_proc);
		return;
	}

	timer_cnt = 0;

	int ret = rtos_set_semaphore(&g_modem_at_semaphore);
	if (ret)
	{
		BK_MODEM_LOGI("rtos_set_semaphore fail\r\n");
	}
	return;
}

/**
 * @brief Receive AT command response data
 * @param resp Pointer to the received response data
 * @param len Length of the response data
 *        This function accumulates received AT command response segments
 *        into the global response buffer, with bounds checking to prevent overflow.
 */
static const char *cap_find(const char *hay, uint32_t hay_len, const char *needle)
{
	uint32_t nlen;
	uint32_t i;

	if (hay == NULL || needle == NULL)
	{
		return NULL;
	}
	nlen = os_strlen(needle);
	if (nlen == 0 || hay_len < nlen)
	{
		return NULL;
	}
	for (i = 0; i + nlen <= hay_len; i++)
	{
		if (os_memcmp(hay + i, needle, nlen) == 0)
		{
			return hay + i;
		}
	}
	return NULL;
}

/* Copy AT text. A 0x7E ... 0x7E span is one PPP frame and is dropped.
 * Bare 0x00 bytes are skipped so the buffer stays a C string. */
static void cap_append(const uint8_t *p, uint32_t len)
{
	uint32_t i = 0;

	while (i < len && s_cap_len + 1 < AT_CAP_MAX)
	{
		uint32_t start;
		uint32_t n;
		uint32_t room;

		if (p[i] == 0x7E)
		{
			uint32_t j = i + 1;

			while (j < len && p[j] != 0x7E)
			{
				j++;
			}
			if (j >= len)
			{
				break;
			}
			i = j + 1;
			continue;
		}
		if (p[i] == 0x00)
		{
			i++;
			continue;
		}
		start = i;
		while (i < len && p[i] != 0x7E && p[i] != 0x00)
		{
			i++;
		}
		n = i - start;
		room = AT_CAP_MAX - 1 - s_cap_len;
		if (n > room)
		{
			n = room;
		}
		if (n > 0)
		{
			os_memcpy(s_cap + s_cap_len, p + start, n);
			s_cap_len += n;
			s_cap[s_cap_len] = '\0';
		}
	}
}

void bk_modem_at_rcv_resp(const char *resp,uint32_t len)
{
	if (s_cap_on && s_cap != NULL && resp != NULL && len > 0)
	{
		cap_append((const uint8_t *)resp, len);
		return;
	}

	if(len>=AT_RSP_LEN_MAX)
	{
		BK_MODEM_LOGI("rcv len err len %\r\n",len);
		return;
	}

	if (g_modem_at_rsp_segment_cnt > 3)
	{
		BK_MODEM_LOGI("rcv cnt is more than 3. len is %d, %d \r\n", g_modem_at_rsp_len, len);
		return;
	}

	if (g_modem_at_rsp_len + len > AT_RSP_LEN_MAX)
	{
		BK_MODEM_LOGI("len is %d now, rcv len %d, total len is more than 256. cnt is %d \r\n",
			g_modem_at_rsp_len, len, g_modem_at_rsp_segment_cnt);
		return;
	}

	g_modem_at_rsp_segment_cnt ++;
	os_memcpy(g_modem_at_rsp_buf+g_modem_at_rsp_len,resp,len);
	g_modem_at_rsp_len += len;
}

/**
 * @brief Send AT command to modem
 * @param cmd AT command string to send
 * @param max_retry Maximum number of retry attempts
 * @param timeout Timeout duration in milliseconds
 * @return BK_OK if command sent successfully and response received, BK_FAIL otherwise
 *        This function sends an AT command to the modem, waits for a response
 *        with timeout handling, and retries up to max_retry times if necessary.
 */
static bk_err_t bk_modem_at_cmd_send_internal(const char *cmd, uint8_t max_retry, uint32_t timeout, bool keep_raw)
{
	bk_err_t ret = BK_FAIL;
	bk_err_t ret_value  = BK_FAIL;
	uint32_t len = 0;
	uint8_t retry = max_retry;

	if ((NULL == cmd) || (max_retry == 0))
	{
		BK_MODEM_LOGI("cmd pointer is null!\r\n");
		return BK_FAIL;
	}

	uint8_t at_cmd_buf[AT_CMD_LEN_MAX];
	len = os_strlen(cmd);
	if (len >= AT_CMD_LEN_MAX)
	{
		BK_MODEM_LOGI("cmd too long!\r\n");
		return BK_FAIL;
	}
	os_memset(at_cmd_buf, 0x0, sizeof(at_cmd_buf));
	os_memcpy(at_cmd_buf, cmd, len);

	// UART_NIC default: framed AT payload uses CR only; probe may keep raw endings
	if ((!keep_raw) && (bk_modem_env.comm_if == UART_IF) && (bk_modem_env.comm_proto == UART_NIC_MODE))
	{
		uint32_t i, j = 0;

		for (i = 0; i < len; i++)
		{
			if (at_cmd_buf[i] != '\n')
			{
				at_cmd_buf[j++] = at_cmd_buf[i];
			}
		}
		if ((j == 0) || (at_cmd_buf[j - 1] != '\r'))
		{
			if (j + 1 >= AT_CMD_LEN_MAX)
			{
				BK_MODEM_LOGI("cmd too long after NIC normalize!\r\n");
				return BK_FAIL;
			}
			at_cmd_buf[j++] = '\r';
		}
		at_cmd_buf[j] = 0;
		len = j;
	}

	BK_MODEM_LOGI("at cmd send: len=%d, cmd=%s\r\n", len, at_cmd_buf);

	while (retry--)
	{
		BK_MODEM_LOGI("modem_device_write: %d, %d\r\n", retry, bk_modem_env.comm_if);
		os_memset(g_modem_at_rsp_buf, 0x0, sizeof(g_modem_at_rsp_buf));
		g_modem_at_rsp_segment_cnt = 0;
		g_modem_at_rsp_len = 0;

		g_modem_at_rsp_timer_ms_to = timeout;
		rtos_start_oneshot_timer(&func_proc);

		if (bk_modem_env.comm_if == USB_IF)
		{
			bk_modem_dte_send_data(len, at_cmd_buf, PPP_CMD_MODE);
		}
		else if (bk_modem_env.comm_if == UART_IF)
		{
			bk_modem_dte_send_data_uart(len, at_cmd_buf, AT_CMD_MODE);
		}

		ret = rtos_get_semaphore(&g_modem_at_semaphore, BEKEN_WAIT_FOREVER);
		if (ret)
		{
			BK_MODEM_LOGI("semaphore failed\r\n");
			break;
		}
		if (g_modem_at_rsp_len == 0)
		{
			BK_MODEM_LOGI("len is 0, no handle\r\n");
			continue;
		}

		if (BK_OK == ret)
		{
			if (BK_OK == bk_modem_at_rsp_analysis(at_cmd_buf, g_modem_at_rsp_buf))
			{
				ret_value = BK_OK;
				break;
			}
			else
			{
				BK_MODEM_LOGI("at rsp analysis fail!\r\n");
				continue;
			}
		}
		else
		{
			BK_MODEM_LOGI("recv fail[%d]!\r\n", ret);
			continue;
		}
	}

	BK_MODEM_LOGI("at_cmd_send end, retry=%d, ret_value=%d!\r\n", retry, ret_value);
	return ret_value;
}

bk_err_t bk_modem_at_cmd_send(const char *cmd, uint8_t max_retry, uint32_t timeout)
{
	return bk_modem_at_cmd_send_internal(cmd, max_retry, timeout, false);
}

bk_err_t bk_modem_at_exchange(const char *cmd, char *out, uint32_t out_sz,
                              uint32_t timeout_ms)
{
	uint32_t waited = 0;
	uint32_t n;
	const char *hit = NULL;

	if (cmd == NULL || out == NULL || out_sz < 2)
	{
		return BK_FAIL;
	}
	out[0] = '\0';
	if (s_cap == NULL)
	{
		s_cap = (char *)os_malloc(AT_CAP_MAX);
		if (s_cap == NULL)
		{
			return BK_FAIL;
		}
	}
	s_cap_len = 0;
	s_cap[0] = '\0';
	s_cap_on = 1;
	bk_modem_dte_send_data_uart((uint32_t)os_strlen(cmd), (uint8_t *)cmd, AT_CMD_MODE);
	while (waited < timeout_ms)
	{
		rtos_delay_milliseconds(100);
		waited += 100;
		if (s_cap_len == 0)
		{
			continue;
		}
		hit = cap_find(s_cap, s_cap_len, "OK");
		if (hit == NULL)
		{
			hit = cap_find(s_cap, s_cap_len, "ERROR");
		}
		if (hit == NULL)
		{
			hit = cap_find(s_cap, s_cap_len, "CONNECT");
		}
		if (hit == NULL)
		{
			hit = cap_find(s_cap, s_cap_len, "NO CARRIER");
		}
		if (hit == NULL)
		{
			hit = cap_find(s_cap, s_cap_len, "BUSY");
		}
		if (hit == NULL)
		{
			hit = cap_find(s_cap, s_cap_len, "NO ANSWER");
		}
		if (hit != NULL)
		{
			rtos_delay_milliseconds(200);
			break;
		}
	}
	s_cap_on = 0;
	rtos_delay_milliseconds(20);
	n = s_cap_len;
	if (n >= out_sz)
	{
		n = out_sz - 1;
	}
	if (n > 0)
	{
		os_memcpy(out, s_cap, n);
	}
	out[n] = '\0';
	if (cap_find(out, n, "OK") != NULL || cap_find(out, n, "CONNECT") != NULL ||
	    cap_find(out, n, "+EC") != NULL)
	{
		return BK_OK;
	}
	return BK_FAIL;
}

/**
 * @brief Check if modem is ready by sending AT command
 * @return BK_OK if modem responds, BK_FAIL otherwise
 *        This command is used to check if the modem is ready to receive commands.
 */
bk_err_t bk_modem_at_ready(void)
{
	if (BK_OK == bk_modem_at_cmd_send(AT, 3, 5000))
	{
		BK_MODEM_LOGI("AT, rsp:%s\r\n",g_modem_at_rsp_buf);
		return BK_OK;
	}
	else
	{
		BK_MODEM_LOGI("at_cmd_send fail!,AT\r\n");
		return BK_FAIL;
	}
}

// Probe AT endings: "AT\r", "AT\r\n", "AT" (raw, no NIC normalize)
bk_err_t bk_modem_at_probe(void)
{
	static const char *formats[] = { "AT\r", "AT\r\n", "AT" };
	size_t i;

	for (i = 0; i < (sizeof(formats) / sizeof(formats[0])); i++)
	{
		BK_MODEM_LOGI("AT probe format[%u] len=%u\r\n",
			(unsigned)i, (unsigned)os_strlen(formats[i]));
		if (BK_OK == bk_modem_at_cmd_send_internal(formats[i], 2, 500, true))
		{
			BK_MODEM_LOGI("AT probe ok with format[%u]\r\n", (unsigned)i);
			return BK_OK;
		}
	}

	return BK_FAIL;
}

// Set modem UART baud rate via AT+IPR
bk_err_t bk_modem_at_ipr(uint32_t baud)
{
	char command[AT_CMD_LEN_MAX];

	sprintf(command, "AT+IPR=%u\r\n", (unsigned)baud);
	if (BK_OK == bk_modem_at_cmd_send(command, 3, 3000))
	{
		BK_MODEM_LOGI("AT+IPR=%u, rsp:%s\r\n", (unsigned)baud, g_modem_at_rsp_buf);
		return BK_OK;
	}

	BK_MODEM_LOGI("at_cmd_send fail!, AT+IPR=%u\r\n", (unsigned)baud);
	return BK_FAIL;
}

/**
 * @brief Get packet service registration status
 * @return BK_OK if command succeeds, BK_FAIL otherwise
 *        This function sends the AT+CGREG command to check the network registration status.
 */
bk_err_t bk_modem_at_get_ps_reg(void)
{
	if (BK_OK == bk_modem_at_cmd_send(AT_CEREG, 3, 5000))
	{
		BK_MODEM_LOGI("AT_CGREG, rsp:%s\r\n",g_modem_at_rsp_buf);
		//bk_modem_at_rsp_parse_args
		return BK_OK;
	}
	else
	{
		BK_MODEM_LOGI("at_cmd_send fail!,AT\r\n");
		return BK_FAIL;
	}
}

/**
 * @brief Get current operator name
 * @return BK_OK if command succeeds, BK_FAIL otherwise
 *        This function sends the AT+COPS command to retrieve the current mobile network operator name.
 */
bk_err_t bk_modem_at_get_operator_name(void)
{
	if (BK_OK == bk_modem_at_cmd_send(AT_COPS, 3, 5000))
	{
		BK_MODEM_LOGI("AT_COPS, rsp:%s\r\n",g_modem_at_rsp_buf);
		//bk_modem_at_rsp_parse_args
		return BK_OK;
	}
	else
	{
		BK_MODEM_LOGI("at_cmd_send fail!,AT\r\n");
		return BK_FAIL;
	}
}

/**
 * @brief Check SIM card PIN status
 * @return BK_OK if SIM is ready (no PIN required or PIN entered), BK_FAIL otherwise
 *        This function checks if the module waits for entering the PIN code.
 */
static int at_buf_has_ok(const char *rsp)
{
	return (rsp != NULL) && (os_strstr(rsp, "OK") != NULL);
}

static bool bk_modem_rsp_is_sim_slot_buf(const char *rsp, uint8_t slot)
{
	char key[20];
	char key_sp[20];

	if (rsp == NULL || slot > 1) {
		return false;
	}
	os_snprintf(key, sizeof(key), "\"SimSlot\",%u", (unsigned)slot);
	os_snprintf(key_sp, sizeof(key_sp), "\"SimSlot\", %u", (unsigned)slot);
	return (os_strstr(rsp, key) != NULL) || (os_strstr(rsp, key_sp) != NULL);
}

/* PPP data on this UART poisons the 256-byte cmd_send parser (OK is in
 * the stream, but the C-string view is garbage). Use exchange so CFUN /
 * SimSlot actually get sent and OK is found in the 8KB side buffer.
 * Reference (ESP32-P4 cell_4g_test): radio down around the slot change.
 *   AT+CFUN=0
 *   AT+ECSIMCFG=SimSlot,X
 *   AT+CFUN=1
 * 0 = external socket, 1 = soldered internal card. */
bk_err_t bk_modem_at_select_sim(uint8_t slot)
{
	char rsp[1024];
	const char *set_cmd;

	if (slot > 1) {
		return BK_FAIL;
	}
	set_cmd = (slot == 0) ? AT_ECSIMCFG_SLOT0 : AT_ECSIMCFG_SLOT1;
	os_memset(rsp, 0, sizeof(rsp));

	if (bk_modem_at_exchange(AT_ECSIMCFG_Q, rsp, sizeof(rsp), 5000) == BK_OK)
	{
		BK_MODEM_LOGI("ECSIMCFG?, rsp:%s\r\n", rsp);
		if (bk_modem_rsp_is_sim_slot_buf(rsp, slot))
		{
			return BK_OK;
		}
	}

	BK_MODEM_LOGI("select SIM: CFUN=0 -> SimSlot,%u -> CFUN=1\r\n",
	              (unsigned)slot);

	os_memset(rsp, 0, sizeof(rsp));
	if (bk_modem_at_exchange(AT_CFUN_0, rsp, sizeof(rsp), 8000) != BK_OK &&
	    !at_buf_has_ok(rsp))
	{
		BK_MODEM_LOGI("AT+CFUN=0 fail, rsp:%s\r\n", rsp);
		return BK_FAIL;
	}
	rtos_delay_milliseconds(500);

	os_memset(rsp, 0, sizeof(rsp));
	if (bk_modem_at_exchange(set_cmd, rsp, sizeof(rsp), 5000) != BK_OK &&
	    !at_buf_has_ok(rsp))
	{
		BK_MODEM_LOGI("AT+ECSIMCFG=SimSlot,%u fail, rsp:%s\r\n",
		              (unsigned)slot, rsp);
		(void)bk_modem_at_exchange(AT_CFUN_1, rsp, sizeof(rsp), 15000);
		return BK_FAIL;
	}
	rtos_delay_milliseconds(500);

	os_memset(rsp, 0, sizeof(rsp));
	if (bk_modem_at_exchange(AT_CFUN_1, rsp, sizeof(rsp), 15000) != BK_OK &&
	    !at_buf_has_ok(rsp))
	{
		BK_MODEM_LOGI("AT+CFUN=1 fail, rsp:%s\r\n", rsp);
	}
	rtos_delay_milliseconds(2000);
	return BK_OK;
}

bk_err_t bk_modem_at_select_internal_sim(void)
{
	return bk_modem_at_select_sim(1);
}

bk_err_t bk_modem_at_cpin(void)
{
	if (BK_OK == bk_modem_at_cmd_send(AT_CPIN, 3, 5000))
	{
		BK_MODEM_LOGI("AT_CPIN, rsp:%s\r\n",g_modem_at_rsp_buf);
		if (NULL != os_strstr((const char *)g_modem_at_rsp_buf, AT_RSP_CPIN))
			return BK_OK;
		else
			return BK_FAIL;
	}
	else
	{
		BK_MODEM_LOGI("at_cmd_send fail!,AT\r\n");
		return BK_FAIL;
	}
}

/**
 * @brief Get signal strength
 * @return BK_OK if command succeeds, BK_FAIL otherwise
 *        This function sends the AT+CSQ command to retrieve the current signal strength indicator (RSSI) and bit error rate (BER).
 */
int bk_modem_at_csq_value(void)
{
	return s_csq;
}

bk_err_t bk_modem_at_csq(void)
{
	if (BK_OK == bk_modem_at_cmd_send(AT_CSQ, 3, 5000))
	{
		const char *p = os_strstr((char *)g_modem_at_rsp_buf, "+CSQ:");
		int rssi = 99;
		int ber = 0;

		BK_MODEM_LOGI("AT_CSQ, rsp:%s\r\n", g_modem_at_rsp_buf);
		if (p != NULL && sscanf(p, "+CSQ: %d,%d", &rssi, &ber) >= 1)
		{
			s_csq = rssi;
			BK_MODEM_LOGI("CSQ: rssi=%d, ber=%d.\r\n", rssi, ber);
		}
		return BK_OK;
	}
	else
	{
		BK_MODEM_LOGI("at_cmd_send fail!,AT\r\n");
		return BK_FAIL;
	}
}

/**
 * @brief Define PDP context
 * @param cid Context ID
 * @param type PDP type (e.g., "IP")
 * @param apn Access Point Name
 * @return BK_OK if command succeeds, BK_FAIL otherwise
 *        This function configures a Packet Data Protocol (PDP) context with the specified parameters.
 */
bk_err_t bk_modem_at_cgdcont(uint8_t cid,char *type,char *apn)
{
	char command[AT_CMD_LEN_MAX];
	sprintf(command,"AT+CGDCONT=%d,\"%s\",\"%s\"\r\n", cid, type, apn);
	if (BK_OK == bk_modem_at_cmd_send(command, 3, 5000))
	{
		BK_MODEM_LOGI("AT+CGDCONT, rsp:%s\r\n",g_modem_at_rsp_buf);
		return BK_OK;
	}
	else
	{
		BK_MODEM_LOGI("at_cmd_send fail!,AT+CGDCONT\r\n");
		return BK_FAIL;
	}
}

/**
 * @brief Check PDP context configuration
 * @return BK_OK if command succeeds, BK_FAIL otherwise
 *        This function queries the current PDP context configuration.
 */
bk_err_t bk_modem_at_cgdcont_check(void)
{
	if (BK_OK == bk_modem_at_cmd_send(AT_CGDCONT, 3, 5000))
	{
		BK_MODEM_LOGI("AT+CGDCONT, rsp:%s\r\n",g_modem_at_rsp_buf);
		return BK_OK;
	}
	else
	{
		BK_MODEM_LOGI("at_cmd_send fail!,AT+CGDCONT\r\n");
		return BK_FAIL;
	}
}

/**
 * @brief Enter command mode from data mode
 * @return BK_OK if command succeeds, BK_FAIL otherwise
 *        This function sends the escape sequence to switch from data mode to command mode.
 */
bk_err_t bk_modem_at_enter_cmd_mode(void)
{
	if (BK_OK == bk_modem_at_cmd_send(AT_CHANGE_TO_AT_MODE, 3, 5000))
	{
		BK_MODEM_LOGI("+++, rsp:%s\r\n",g_modem_at_rsp_buf);
		return BK_OK;
	}
	else
	{
		BK_MODEM_LOGI("at_cmd_send fail!,+++\r\n");
		return BK_FAIL;
	}
}

/**
 * @brief Establish PPP connection
 * @return BK_OK if connection established, BK_FAIL otherwise
 *        This function sends the ATD*99# command to establish a PPP data connection.
 */
bk_err_t bk_modem_at_ppp_connect(void)
{
	if (BK_OK == bk_modem_at_cmd_send(AT_CONNECT_CMD, 3, 5000))
	{
		BK_MODEM_LOGI("ATD*99#, rsp:%s\r\n",g_modem_at_rsp_buf);
		return BK_OK;
	}
	else
	{
		BK_MODEM_LOGI("at_cmd_send fail!,ATD*99#\r\n");
		return BK_FAIL;
	}
}

/**
 * @brief Save current configuration profile to non-volatile memory
 * @return BK_OK if command succeeds, BK_FAIL otherwise
 *        This function sends the AT&W command to store the active profile
 *        (user-defined S-register values and settings) to NVM so that they are
 *        preserved across power cycles.
 */
bk_err_t bk_modem_at_save_settings(void)
{
	if (BK_OK == bk_modem_at_cmd_send(AT_W, 3, 5000))
	{
		BK_MODEM_LOGI("AT_W, rsp:%s\r\n",g_modem_at_rsp_buf);
		return BK_OK;
	}
	else
	{
		BK_MODEM_LOGI("at_cmd_send fail!, AT_W\r\n");
		return BK_FAIL;
	}
}

/**
 * @brief Enable network registration unsolicited result code
 * @return BK_OK if command succeeds, BK_FAIL otherwise
 *        This function sends AT+CEREG=1 to enable network registration URC
 *        (+CEREG: <stat>) reported by the modem when registration state changes.
 */
bk_err_t bk_modem_at_cereg_enable(void)
{
	if (BK_OK == bk_modem_at_cmd_send(AT_CEREG_1, 3, 5000))
	{
		BK_MODEM_LOGI("AT_CEREG_1, rsp:%s\r\n",g_modem_at_rsp_buf);
		return BK_OK;
	}
	else
	{
		BK_MODEM_LOGI("at_cmd_send fail!, AT_CEREG_1\r\n");
		return BK_FAIL;
	}
}

/**
 * @brief Enable network registration URC with location information
 * @return BK_OK if command succeeds, BK_FAIL otherwise
 *        This function sends AT+CEREG=2 to enable network registration URC with
 *        location information (+CEREG: <stat>[,<tac>,<ci>[,<AcT>]]) reported by
 *        the modem when registration state changes.
 */
bk_err_t bk_modem_at_cereg_enable_with_loc(void)
{
	if (BK_OK == bk_modem_at_cmd_send(AT_CEREG_2, 3, 5000))
	{
		BK_MODEM_LOGI("AT_CEREG_2, rsp:%s\r\n",g_modem_at_rsp_buf);
		return BK_OK;
	}
	else
	{
		BK_MODEM_LOGI("at_cmd_send fail!, AT_CEREG_2\r\n");
		return BK_FAIL;
	}
}

/**
 * @brief Disconnect the current call
 * @return BK_OK if disconnection succeeds, BK_FAIL otherwise
 *        This command instructs the DCE to disconnect from the line and terminate any call in progress.
 */
bk_err_t bk_modem_at_disconnect(void)
{
	if (BK_OK == bk_modem_at_cmd_send(ATH, 3, 5000))
	{
		BK_MODEM_LOGI("ATH, rsp:%s\r\n",g_modem_at_rsp_buf);
		return BK_OK;
	}
	else
	{
		BK_MODEM_LOGI("at_cmd_send fail!, ATH\r\n");
		return BK_FAIL;
	}
}

/**
 * @brief Set mobile functionality level
 * @param value Functionality level (0: minimum functionality, 1: full functionality)
 * @return BK_OK if command succeeds, BK_FAIL otherwise
 *        This function sets the mobile equipment's functionality level.
 */
bk_err_t bk_modem_at_cfun(uint8_t value)
{
	char *cmd;
	if (value == 0)
		cmd = AT_CFUN_0;
	else if (value == 1)
		cmd = AT_CFUN_1;
	else
		return BK_FAIL;

	if (BK_OK == bk_modem_at_cmd_send(cmd, 3, 5000))
	{
		BK_MODEM_LOGI("%s, rsp:%s\r\n",cmd,g_modem_at_rsp_buf);
		return BK_OK;
	}
	else
	{
		BK_MODEM_LOGI("at_cmd_send fail!, %s\r\n",cmd);
		return BK_FAIL;
	}
    
	return BK_FAIL;
}


/**
 * @brief Initialize AT command processing module
 * @return BK_OK if initialization succeeds, BK_FAIL otherwise
 *        This function initializes the semaphore and timer for AT command processing.
 */
bk_err_t bk_modem_at_init(void)
{
	bk_err_t ret = BK_FAIL;
	if (g_modem_at_semaphore != NULL)
	{
		BK_MODEM_LOGI("sem already exist\r\n");
		return BK_FAIL;
	}
	ret = rtos_init_semaphore(&g_modem_at_semaphore, 32);
	if (kNoErr != ret)
	{
		BK_MODEM_LOGI("sem init fail[%d]!\r\n", ret);
		return BK_FAIL;
	}

	ret = rtos_init_oneshot_timer(&func_proc,AT_RSP_TIMER_MS_ONCE,bk_modem_at_timeout_cb,NULL,NULL);
	if(ret != BK_OK){
		BK_MODEM_LOGI("init timer failed\r\n");
		return BK_FAIL;
	}
	return ret;
}

/**
 * @brief Deinitialize AT command processing module
 * @return BK_OK if deinitialization succeeds, BK_FAIL otherwise
 *        This function cleans up the semaphore and timer used for AT command processing.
 */
bk_err_t bk_modem_at_dinit(void)
{
	bk_err_t ret = BK_FAIL;
	s_at_factory_hold = 0;
	if (g_modem_at_semaphore != NULL)
	{
		ret = rtos_deinit_semaphore(&g_modem_at_semaphore);
		g_modem_at_semaphore = NULL;
		if (kNoErr != ret)
		{
			BK_MODEM_LOGI("sem dinit fail[%d]!\r\n", ret);
			return BK_FAIL;
		}
	}

	if(rtos_is_oneshot_timer_init(&func_proc))
	{
		ret = rtos_stop_oneshot_timer(&func_proc);
		if(ret!=0)
		{
			BK_MODEM_LOGE("AT stop timer failed\r\n");
		}

		ret = rtos_deinit_oneshot_timer(&func_proc);
		if(ret!=0)
		{
			BK_MODEM_LOGE("AT deinit timer failed\r\n");
		}
	}
	return ret;
}
  
/**
 * @brief Check NAT configuration in EC mode
 * @return BK_OK if command succeeds, BK_FAIL otherwise
 *        This function checks the current NAT (Network Address Translation) configuration.
 */
bk_err_t bk_modem_ec_at_check_nat(void)
{
	if (BK_OK == bk_modem_at_cmd_send(AT_ECNETCFG_Q, 3, 5000))
	{
		BK_MODEM_LOGI("rsp:%s\r\n",g_modem_at_rsp_buf);
		/* Align aidk: only ready when NAT enabled (+ECNETCFG: "nat",1,...) */
		if (os_strstr((char *)g_modem_at_rsp_buf, "\"nat\",1") != NULL) {
			return BK_OK;
		}
		BK_MODEM_LOGI("NAT not enabled (need \"nat\",1)\r\n");
		return BK_FAIL;
	}
	else
	{
		BK_MODEM_LOGI("at_cmd_send fail!, AT_ECNETCFG_Q\r\n");
		return BK_FAIL;
	}
}

/**
 * @brief Set NAT configuration in EC mode
 * @return BK_OK if command succeeds, BK_FAIL otherwise
 *        This function configures the NAT (Network Address Translation) settings.
 */
bk_err_t bk_modem_ec_at_set_nat(void)
{
	if (BK_OK == bk_modem_at_cmd_send(AT_ECNETCFG_S, 3, 5000))
	{
		BK_MODEM_LOGI("rsp:%s\r\n",g_modem_at_rsp_buf);
		return BK_OK;
	}
	else
	{
		BK_MODEM_LOGI("at_cmd_send fail!, AT_ECNETCFG_S\r\n");
		return BK_FAIL;
	}
}

bk_err_t bk_modem_ec_at_disable_eth_tx_concat(void)
{
	if (BK_OK == bk_modem_at_cmd_send(AT_ECNETCFG_ETH_TX_CONCAT_OFF, 3, 5000))
	{
		BK_MODEM_LOGI("AT+ECNETCFG=\"ethTxConcat\",0 rsp:%s\r\n", g_modem_at_rsp_buf);
		return BK_OK;
	}
	BK_MODEM_LOGI("at_cmd_send fail!, AT+ECNETCFG=\"ethTxConcat\",0\r\n");
	return BK_FAIL;
}

/**
 * @brief Close RNDIS interface in EC mode
 * @return BK_OK if command succeeds, BK_FAIL otherwise
 *        This function disables the RNDIS network interface.
 */
bk_err_t bk_modem_ec_at_close_rndis(void)
{
	if (BK_OK == bk_modem_at_cmd_send(AT_ECPCFG, 3, 5000))
	{
		BK_MODEM_LOGI("rsp:%s\r\n",g_modem_at_rsp_buf);
		return BK_OK;
	}
	else
	{
		BK_MODEM_LOGI("at_cmd_send fail!, AT_ECPCFG\r\n");
		return BK_FAIL;
	}
    
	return BK_FAIL;
}

/**
 * @brief Open data path in EC mode
 * @return BK_OK if command succeeds, BK_FAIL otherwise
 *        This function establishes the data path for network communication.
 */
bk_err_t bk_modem_ec_at_open_datapath(void)
{
	if (BK_OK == bk_modem_at_cmd_send(AT_ECNETDEVCTL, 3, 5000))
	{
		BK_MODEM_LOGI("rsp:%s\r\n",g_modem_at_rsp_buf);
		return BK_OK;
	}
	else
	{
		BK_MODEM_LOGI("at_cmd_send fail!, AT_ECNETDEVCTL\r\n");
		return BK_FAIL;
	}
    
	return BK_FAIL;
}

/**
 * @brief Reset EC module
 * @return BK_OK if command succeeds, BK_FAIL otherwise
 *        This function sends a reset command to the EC module.
 */
bk_err_t bk_modem_ec_at_rst(void)
{
	if (BK_OK == bk_modem_at_cmd_send(AT_ECRST, 1, 5000))
	{
		BK_MODEM_LOGI("rsp:%s\r\n",g_modem_at_rsp_buf);
		return BK_OK;
	}
	else
	{
		BK_MODEM_LOGI("at_cmd_send fail!, AT_ECRST\r\n");
		return BK_FAIL;
	}
    
	return BK_OK;
}

/**
 * @brief Configure sleep clock in EC mode
 * @return BK_OK if command succeeds, BK_FAIL otherwise
 *        This function sends AT+ECSCLKEX=1,15000,30 to enable the extended sleep
 *        clock with the configured inactivity timeout and wake-up margin.
 */
bk_err_t bk_modem_ec_at_sclkex_set(void)
{
	if (BK_OK == bk_modem_at_cmd_send(AT_ECSCLKEX, 3, 5000))
	{
		BK_MODEM_LOGI("rsp:%s\r\n",g_modem_at_rsp_buf);
		return BK_OK;
	}
	else
	{
		BK_MODEM_LOGI("at_cmd_send fail!, AT_ECSCLKEX\r\n");
		return BK_FAIL;
	}

	return BK_FAIL;
}

/**
 * @brief Set modem UART baud rate via AT+XJCFG=netPortBaudRate
 * @param baud Target baud rate
 * @return BK_OK if response contains OK, BK_FAIL otherwise
 */
bk_err_t bk_modem_at_xjcfg_set_baud(uint32_t baud)
{
	char command[AT_CMD_LEN_MAX];

	sprintf(command, "AT+XJCFG=netPortBaudRate,%u\r\n", (unsigned)baud);
	if (BK_OK == bk_modem_at_cmd_send(command, 3, 5000))
	{
		BK_MODEM_LOGI("AT+XJCFG=netPortBaudRate,%u rsp:%s\r\n", (unsigned)baud, g_modem_at_rsp_buf);
		return BK_OK;
	}

	BK_MODEM_LOGI("at_cmd_send fail!, AT+XJCFG=netPortBaudRate,%u\r\n", (unsigned)baud);
	return BK_FAIL;
}