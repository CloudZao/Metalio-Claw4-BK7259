
#ifndef _BK_MODEM_AT_H_
#define _BK_MODEM_AT_H_

#define ATD						"ATD\r\n"
#define ATO						"ATO\r\n"
#define ATH						"ATH\r\n"
#define AT_C					"AT&C\r\n"
#define AT_D					"AT&D\r\n"
#define AT_W					"AT&W\r\n"
#define AT_CONNECT_CMD			"ATD*99#\r\n"
#define AT_CHANGE_TO_AT_MODE	"+++"

#define AT						"AT\r\n"
#define AT_COPS					"AT+COPS?\r\n"
#define AT_CPIN					"AT+CPIN?\r\n"
#define AT_CSQ					"AT+CSQ\r\n"
#define AT_CGDCONT				"AT+CGDCONT?\r\n"
#define AT_CFUN_0				"AT+CFUN=0\r\n"
#define AT_CFUN_1				"AT+CFUN=1\r\n"
/* NT26 dual SIM: 0 = external socket, 1 = soldered internal card. */
#define AT_ECSIMCFG_Q			"AT+ECSIMCFG?\r\n"
#define AT_ECSIMCFG_SLOT0		"AT+ECSIMCFG=SimSlot,0\r\n"
#define AT_ECSIMCFG_SLOT1		"AT+ECSIMCFG=SimSlot,1\r\n"
#define AT_CEREG				"AT+CEREG?\r\n"
#define AT_CEREG_1				"AT+CEREG=1\r\n"
#define AT_CEREG_2				"AT+CEREG=2\r\n"

#define AT_RSP_OK				"OK"
#define AT_RSP_ERROR			"ERROR"
#define AT_RSP_CONNECT			"CONNECT"
#define AT_RSP_CPIN				"+CPIN: READY"
#define AT_RSP_CEREG1			"+CEREG: 0,1"
#define AT_RSP_CEREG5			"+CEREG: 0,5"


///ec at begin
#define AT_ECPCFG 				"AT+ECPCFG=\"usbCtrl\",1\r\n"
#define AT_ECNETCFG_Q			"AT+ECNETCFG?\r\n"
#define AT_ECNETCFG_S			"AT+ECNETCFG=\"nat\",1,\"192.168.10.2\"\r\n"
#define AT_ECNETCFG_ETH_TX_CONCAT_OFF	"AT+ECNETCFG=\"ethTxConcat\",0\r\n"
#define AT_ECNETDEVCTL			"AT+ECNETDEVCTL=2,1,1\r\n"
#define AT_ECRST				"AT+ECRST\r\n"
#define AT_ECSCLKEX             "AT+ECSCLKEX=1,3,30\r\n"
///ec at end

//AT
bk_err_t bk_modem_at_ready(void);
// Short AT probe used by baud-rate detection (tries AT\r / AT\r\n / AT)
bk_err_t bk_modem_at_probe(void);
// AT+IPR=<baud>
bk_err_t bk_modem_at_ipr(uint32_t baud);
// AT+XJCFG=netPortBaudRate,<baud>
bk_err_t bk_modem_at_xjcfg_set_baud(uint32_t baud);
//AT_COPS
bk_err_t bk_modem_at_get_operator_name(void);
//AT_CPIN
bk_err_t bk_modem_at_cpin(void);
/* slot 0 = external socket, 1 = soldered internal card. */
bk_err_t bk_modem_at_select_sim(uint8_t slot);
/* Slot used by the next modem check. Default is the soldered card (1). */
void bk_modem_at_set_boot_slot(uint8_t slot);
uint8_t bk_modem_at_boot_slot(void);
/* Select the soldered internal SIM (SimSlot 1) before CPIN. */
bk_err_t bk_modem_at_select_internal_sim(void);
/* Pause DCE MODEM_CHECK so factory dual-SIM AT is not forced back to slot 1. */
void bk_modem_at_factory_hold(int enable);
int bk_modem_at_factory_held(void);
//AT_CSQ
bk_err_t bk_modem_at_csq(void);
/* Last CSQ rssi from dial (0-31, 99 unknown). -1 if AT+CSQ has not answered. */
int bk_modem_at_csq_value(void);
//AT_CGDCONT
bk_err_t bk_modem_at_cgdcont(uint8_t cid,char *type,char *apn);
//AT_CGDCONT?
bk_err_t bk_modem_at_cgdcont_check(void);
//+++
bk_err_t bk_modem_at_enter_cmd_mode(void);
// PPP connect
bk_err_t bk_modem_at_ppp_connect(void);
//AT_ECPCFG
bk_err_t bk_modem_at_set_plat_configure(void);
//AT_ECNETCFG
bk_err_t bk_modem_at_set_network_adapter_parameter_configuration(void);
//AT_ECNETDEVCTL
bk_err_t bk_modem_at_set_data_path_control(void);
//ATD
bk_err_t bk_modem_at_atd(void);
//ATO
bk_err_t bk_modem_at_get_dce_data_state(void);
//ATH
bk_err_t bk_modem_at_disconnect(void);
//AT_C
bk_err_t bk_modem_at_control_dcd(void);
//AT_D
bk_err_t bk_modem_at_change_ue_resp_mode(void);
//AT_W
bk_err_t bk_modem_at_save_settings(void);
//AT_CEREG_1
bk_err_t bk_modem_at_cereg_enable(void);
//AT_CEREG_2
bk_err_t bk_modem_at_cereg_enable_with_loc(void);

// receive at command responce
void bk_modem_at_rcv_resp(const char *resp,uint32_t len);
/* Send one AT line and collect the raw reply into out (NUL terminated).
 * Waits until OK / ERROR / CONNECT, or timeout_ms. The 256-byte modem
 * buffer is not used. Caller passes the terminator ("AT+ECBCINFO\r\n",
 * or "+++" with no CRLF). */
bk_err_t bk_modem_at_exchange(const char *cmd, char *out, uint32_t out_sz,
                              uint32_t timeout_ms);
bk_err_t bk_modem_at_init(void);
bk_err_t bk_modem_at_dinit(void);
bk_err_t bk_modem_at_cfun(uint8_t value);
bk_err_t bk_modem_at_get_ps_reg(void);
bk_err_t bk_modem_ec_at_check_nat(void);
bk_err_t bk_modem_ec_at_set_nat(void);
bk_err_t bk_modem_ec_at_disable_eth_tx_concat(void);
bk_err_t bk_modem_ec_at_close_rndis(void);
bk_err_t bk_modem_ec_at_open_datapath(void);
bk_err_t bk_modem_ec_at_rst(void);
bk_err_t bk_modem_ec_at_sclkex_set(void);
#endif
