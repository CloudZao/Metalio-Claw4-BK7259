#ifndef __BQ27220_APP_H__
#define __BQ27220_APP_H__

#include <os/os.h>
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint16_t voltage_mv;       // Voltage()，mV
    int16_t  current_ma;       // Current()，mA，正充负放
    int16_t  avg_current_ma;   // AverageCurrent()，mA
    uint16_t soc_percent;      // RelativeStateOfCharge()，未标定，勿给 UI
    uint8_t  ui_percent;       // 3.3–4.2 V 线性 SOC（对齐 ESP Bq27220Gauge）
    uint16_t soh_percent;      // StateOfHealth()，%
    uint16_t remain_mah;       // RemainingCapacity()，mAh
    uint16_t full_mah;         // FullChargeCapacity()，mAh
    uint16_t design_mah;       // DesignCapacity()，mAh
    uint16_t cycle_count;      // CycleCount()
    int16_t  temperature_c_x10; // Temperature()，0.1 ℃
    uint16_t battery_status;   // BatteryStatus() 位图
} bq27220_sample_t;

/**
 * @brief 探测电量计并启动周期采样
 * @return BK_OK 成功
 */
bk_err_t bq27220_init(void);

/**
 * @brief 停止采样并释放资源
 */
void bq27220_deinit(void);

/**
 * @brief 单次读取关键电量参数
 * @param out 输出采样
 * @return BK_OK 成功
 */
bk_err_t bq27220_read_sample(bq27220_sample_t *out);

/**
 * @brief 取周期采样缓存的最新一帧
 * @param out 输出采样
 * @return BK_OK 成功，BK_FAIL 尚无有效缓存
 */
bk_err_t bq27220_get_latest(bq27220_sample_t *out);

/**
 * @brief 是否判定为充电中（入充电流 / 满充涓流保持 / 放电退出）
 * @param s 采样；NULL 则用最新缓存
 * @return true 充电中
 */
bool bq27220_is_charging(const bq27220_sample_t *s);

/**
 * @brief 是否满充（FC 位或 SOC≥100）
 * @param s 采样；NULL 则用最新缓存
 * @return true 已满
 */
bool bq27220_is_full(const bq27220_sample_t *s);

/**
 * @brief 打印一帧采样（与 log on / status 同格式）
 * @param s 采样
 */
void bq27220_log_sample(const bq27220_sample_t *s);

/**
 * @brief 调试日志开关（默认关）
 * @param enable true 打开
 */
void bq27220_set_log_enable(bool enable);

#endif // __BQ27220_APP_H__
