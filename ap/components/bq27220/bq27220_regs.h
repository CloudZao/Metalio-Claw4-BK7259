#ifndef __BQ27220_REGS_H__
#define __BQ27220_REGS_H__

/* TI BQ27220 fuel gauge register map (ported verbatim from the xiaozhi
 * reference project ap/main/peripherals/bq27220/). */

#define BQ27220_I2C_ADDR_7BIT           0x55 // 7-bit 地址（写 0xAA / 读 0xAB）

#define BQ27220_CMD_CONTROL             0x00 // Control()
#define BQ27220_CMD_TEMPERATURE         0x06 // 温度 0.1 K
#define BQ27220_CMD_VOLTAGE             0x08 // 电压 mV
#define BQ27220_CMD_BATTERY_STATUS      0x0A // BatteryStatus()
#define BQ27220_CMD_CURRENT             0x0C // 电流 mA（有符号）
#define BQ27220_CMD_REMAINING_CAPACITY  0x10 // 剩余容量 mAh
#define BQ27220_CMD_FULL_CHARGE_CAP     0x12 // 满充容量 mAh
#define BQ27220_CMD_AVERAGE_CURRENT     0x14 // 平均电流 mA（有符号）
#define BQ27220_CMD_TIME_TO_EMPTY       0x16 // 剩余放电时间 min
#define BQ27220_CMD_TIME_TO_FULL        0x18 // 剩余充电时间 min
#define BQ27220_CMD_AVERAGE_POWER       0x24 // 平均功率 mW（有符号）
#define BQ27220_CMD_INTERNAL_TEMP       0x28 // 内部温度 0.1 K
#define BQ27220_CMD_CYCLE_COUNT         0x2A // 循环次数
#define BQ27220_CMD_STATE_OF_CHARGE     0x2C // SOC %
#define BQ27220_CMD_STATE_OF_HEALTH     0x2E // SOH %
#define BQ27220_CMD_DESIGN_CAPACITY     0x3C // 设计容量 mAh

#define BQ27220_CTRL_DEVICE_TYPE        0x0001 // Control 子命令：器件类型
#define BQ27220_CTRL_FW_VERSION         0x0002 // Control 子命令：固件版本
#define BQ27220_CTRL_HW_VERSION         0x0003 // Control 子命令：硬件版本

#define BQ27220_DEVICE_TYPE_EXPECT      0x0220 // 期望 DeviceType

#define BQ27220_BS_DSG                  (1u << 0) // BatteryStatus：放电态
#define BQ27220_BS_FC                   (1u << 9) // BatteryStatus：满充

#endif // __BQ27220_REGS_H__
