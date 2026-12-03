#ifndef __BQ27220_I2C_H__
#define __BQ27220_I2C_H__

#include <os/os.h>
#include <stdint.h>

/*
 * BQ27220 transport over the SDK shared sw_i2c bus (project-local port).
 *
 * The xiaozhi reference used a private open-drain bitbang because its
 * shared sw_i2c could not tolerate clock stretching. Our avdk_utils copy
 * (same-name component override) makes SCL open-drain and waits out slave
 * stretching (up to SW_I2C_SCL_STRETCH_TIMEOUT_MS), so the gauge rides the
 * same bus/pin-pair as the GT911 touch with the bus mutex and ref-count
 * coming for free.
 *
 * Register access pattern follows the reference: write command byte,
 * STOP, tBUF gap (~1ms), then read -- safer than repeated-START on this
 * gauge.
 */

/* Board wiring (小智AI 3.95寸 V1.0 schematic, U15 BQ27220 on IIC1). */
#ifndef BQ27220_I2C_SCL_GPIO
#define BQ27220_I2C_SCL_GPIO         GPIO_45
#endif
#ifndef BQ27220_I2C_SDA_GPIO
#define BQ27220_I2C_SDA_GPIO         GPIO_46
#endif

#ifndef BQ27220_I2C_TIMEOUT_MS
#define BQ27220_I2C_TIMEOUT_MS       100
#endif

/* tBUF gap between the command write and the data read (datasheet min
 * is ~us; 1ms also throttles the standard-command rate). */
#ifndef BQ27220_I2C_GAP_MS
#define BQ27220_I2C_GAP_MS           1
#endif

/* One wire frame: 1 reg byte + up to 32 MAC data bytes. */
#ifndef BQ27220_I2C_MAX_FRAME
#define BQ27220_I2C_MAX_FRAME        36
#endif

/**
 * @brief Open the gauge bus (idempotent; shares the pin pair with TP)
 * @return BK_OK 成功
 */
bk_err_t bq27220_i2c_open(void);

/**
 * @brief 关闭电量计 I2C 总线
 */
void bq27220_i2c_close(void);

/**
 * @brief 读寄存器
 * @param reg 寄存器地址
 * @param len 字节数
 * @param buf 读出缓冲
 * @return BK_OK 成功
 */
bk_err_t bq27220_i2c_read_reg(uint8_t reg, uint8_t len, uint8_t *buf);

/**
 * @brief 写寄存器
 * @param reg 寄存器地址
 * @param len 字节数
 * @param buf 写入数据
 * @return BK_OK 成功
 */
bk_err_t bq27220_i2c_write_reg(uint8_t reg, uint8_t len, const uint8_t *buf);

/**
 * @brief 读小端 16 位标准命令
 * @param cmd 命令字
 * @param val 输出值
 * @return BK_OK 成功
 */
bk_err_t bq27220_i2c_read_u16(uint8_t cmd, uint16_t *val);

/**
 * @brief 写 Control() 子命令并读回 16 位结果
 * @param subcmd 子命令
 * @param result 输出结果
 * @return BK_OK 成功
 */
bk_err_t bq27220_i2c_control(uint16_t subcmd, uint16_t *result);

#endif // __BQ27220_I2C_H__
