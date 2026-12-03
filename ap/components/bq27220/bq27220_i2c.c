/*
 * BQ27220 transport over the SDK shared sw_i2c bus (project-local port of
 * the xiaozhi reference ap/main/peripherals/bq27220/bq27220_i2c.c).
 *
 * Why sw_i2c works here while the reference needed a private open-drain
 * bitbang: the reference's shared sw_i2c drove SCL push-pull and ignored
 * clock stretching. Our avdk_utils copy (same-name component override)
 * releases SCL open-drain and waits out a stretching slave (up to 10ms,
 * BQ27220 stretches ~4ms), so the gauge can be just another user of the
 * GT911-shared pin pair (GPIO45/46) with bus mutex + ref-count free.
 */
#include <components/log.h>
#include <os/os.h>
#include <os/mem.h>

#include <driver/gpio_types.h>
#include <sw_i2c.h>

#include "bq27220_i2c.h"
#include "bq27220_regs.h"

#define TAG "bq27220_i2c"

#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGW(...) BK_LOGW(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)

#define BQ27220_MAC_CMD          0x3E // MACData() block start

static sw_i2c_handle_t *s_handle;

bk_err_t bq27220_i2c_open(void)
{
	sw_i2c_config_t cfg;

	if (s_handle) {
		return BK_OK;
	}

	cfg.sda_pin = BQ27220_I2C_SDA_GPIO;
	cfg.scl_pin = BQ27220_I2C_SCL_GPIO;
	s_handle = sw_i2c_init(&cfg);
	if (s_handle == NULL) {
		LOGE("sw_i2c init failed (SCL=GPIO%u SDA=GPIO%u)\r\n",
			 (unsigned)BQ27220_I2C_SCL_GPIO,
			 (unsigned)BQ27220_I2C_SDA_GPIO);
		return BK_FAIL;
	}

	LOGI("sw_i2c ready SCL=GPIO_%u SDA=GPIO_%u addr=0x%02x\r\n",
		 (unsigned)BQ27220_I2C_SCL_GPIO, (unsigned)BQ27220_I2C_SDA_GPIO,
		 (unsigned)BQ27220_I2C_ADDR_7BIT);
	return BK_OK;
}

void bq27220_i2c_close(void)
{
	if (!s_handle) {
		return;
	}
	sw_i2c_deinit(s_handle);
	s_handle = NULL;
}

bk_err_t bq27220_i2c_write_reg(uint8_t reg, uint8_t len, const uint8_t *buf)
{
	uint8_t frame[BQ27220_I2C_MAX_FRAME];
	bk_err_t ret;

	if (!s_handle || buf == NULL || len == 0 ||
		len > sizeof(frame) - 1) {
		return BK_ERR_PARAM;
	}

	frame[0] = reg;
	os_memcpy(&frame[1], buf, len);

	/* one frame: addr+W, reg, data... (sw_i2c wraps START/STOP) */
	ret = sw_i2c_master_write(s_handle, BQ27220_I2C_ADDR_7BIT,
							  frame, len + 1, BQ27220_I2C_TIMEOUT_MS);
	rtos_delay_milliseconds(BQ27220_I2C_GAP_MS);
	return ret;
}

bk_err_t bq27220_i2c_read_reg(uint8_t reg, uint8_t len, uint8_t *buf)
{
	bk_err_t ret;

	if (!s_handle || buf == NULL || len == 0) {
		return BK_ERR_PARAM;
	}

	/* Write command byte (addr+W, reg, STOP), tBUF gap, then read:
	 * safer than repeated-START on this gauge (reference's finding). */
	ret = sw_i2c_master_write(s_handle, BQ27220_I2C_ADDR_7BIT,
							  &reg, 1, BQ27220_I2C_TIMEOUT_MS);
	if (ret != BK_OK) {
		return ret;
	}
	rtos_delay_milliseconds(BQ27220_I2C_GAP_MS);

	ret = sw_i2c_master_read(s_handle, BQ27220_I2C_ADDR_7BIT,
							 buf, len, BQ27220_I2C_TIMEOUT_MS);
	rtos_delay_milliseconds(BQ27220_I2C_GAP_MS);
	return ret;
}

bk_err_t bq27220_i2c_read_u16(uint8_t cmd, uint16_t *val)
{
	uint8_t buf[2];
	bk_err_t ret = BK_FAIL;
	int i;

	if (val == NULL) {
		return BK_ERR_PARAM;
	}

	for (i = 0; i < 3; i++) {
		ret = bq27220_i2c_read_reg(cmd, 2, buf);
		if (ret == BK_OK) {
			break;
		}
		rtos_delay_milliseconds(5);
	}
	if (ret != BK_OK) {
		return ret;
	}

	*val = (uint16_t)buf[0] | ((uint16_t)buf[1] << 8);
	return BK_OK;
}

bk_err_t bq27220_i2c_control(uint16_t subcmd, uint16_t *result)
{
	uint8_t lo = (uint8_t)(subcmd & 0xff);
	uint8_t hi = (uint8_t)((subcmd >> 8) & 0xff);
	uint8_t mac[4];
	bk_err_t ret;

	ret = bq27220_i2c_write_reg(BQ27220_CMD_CONTROL, 1, &lo);
	if (ret != BK_OK) {
		return ret;
	}
	ret = bq27220_i2c_write_reg(BQ27220_CMD_CONTROL + 1, 1, &hi);
	if (ret != BK_OK) {
		return ret;
	}

	if (result == NULL) {
		return BK_OK;
	}

	/* MAC data settles after the subcommand; give it extra time. */
	rtos_delay_milliseconds(10);
	ret = bq27220_i2c_read_reg(BQ27220_MAC_CMD, 4, mac);
	if (ret != BK_OK) {
		return ret;
	}

	/* bytes 0/1 = the subcommand echo, bytes 2/3 = the result */
	*result = (uint16_t)mac[2] | ((uint16_t)mac[3] << 8);
	return BK_OK;
}
