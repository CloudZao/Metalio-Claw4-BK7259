/*
 * Periodic system resource dump, aligned with the ESP32 样机
 * 系统监控 / >>>CPU >>>内存 >>>温度 >>>电池 lines. Extra HSRAM/PSRAM
 * and 网络 follow the official multi-heap split in bk_mem.html.
 */
#include "xzh_mon.h"

#include <os/os.h>
#include <os/mem.h>
#include <components/system.h>
#include <modules/wifi.h>
#include "bk_modem_at_cmd.h"
#include "bq27220_app.h"

#ifndef CONFIG_SMP_CORE_CNT
#define MON_CORES 2
#else
#define MON_CORES CONFIG_SMP_CORE_CNT
#endif

#define TAG "系统监控"
#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)

#define MON_PERIOD_MS 3000

extern uint32_t ulTaskGetIdleRunTimeCounterForCore(int xCoreID);

static beken_thread_t s_th;

static unsigned kb(size_t bytes)
{
    return (unsigned)(bytes / 1024);
}

static void wifi_rssi(int *rssi, int *ok)
{
    wifi_link_status_t link;

    *ok = 0;
    *rssi = 0;
    os_memset(&link, 0, sizeof(link));
    if (bk_wifi_sta_get_link_status(&link) != BK_OK) {
        return;
    }
    if (link.state != WIFI_LINKSTATE_STA_GOT_IP &&
        link.state != WIFI_LINKSTATE_STA_CONNECTED) {
        return;
    }
    *rssi = link.rssi;
    *ok = 1;
}

static void mon_task(void *arg)
{
    uint32_t idle_prev[MON_CORES];
    uint32_t tick_prev;
    int c;

    (void)arg;
    for (c = 0; c < MON_CORES; c++) {
        idle_prev[c] = ulTaskGetIdleRunTimeCounterForCore(c);
    }
    tick_prev = (uint32_t)bk_get_tick();

    while (1) {
        uint32_t now;
        uint32_t span;
        int usage[MON_CORES];
        int total = 0;
        int avg;
        int core1;
        int rssi = 0;
        int wifi_ok = 0;
        int csq;
        bq27220_sample_t bat;

        rtos_delay_milliseconds(MON_PERIOD_MS);

        now = (uint32_t)bk_get_tick();
        span = now - tick_prev;
        os_memset(usage, 0, sizeof(usage));
        if (span > 0) {
            for (c = 0; c < MON_CORES; c++) {
                uint32_t idle = ulTaskGetIdleRunTimeCounterForCore(c);
                uint32_t didle = idle - idle_prev[c];
                uint32_t ipct = (didle >= span) ? 100 : ((didle * 100) / span);

                usage[c] = (int)(100 - ipct);
                total += usage[c];
                idle_prev[c] = idle;
            }
        }
        tick_prev = now;
        avg = (MON_CORES > 0) ? (total / MON_CORES) : 0;
        core1 = (MON_CORES > 1) ? usage[1] : 0;

        LOGI("\r\n >>>CPU   | 内核0: %3d%% | 内核1: %3d%% | 平均: %3d%%\r\n",
             usage[0], core1, avg);
        LOGI(">>>内存  | 剩余: %6u KB | 历史最小: %6u KB\r\n",
             kb(rtos_get_free_heap_size()),
             kb(rtos_get_minimum_free_heap_size()));
        LOGI(">>>HSRAM | 剩余: %6u KB | 历史最小: %6u KB\r\n",
             kb(rtos_get_hsram_free_heap_size()),
             kb(rtos_get_hsram_minimum_free_heap_size()));
        LOGI(">>>PSRAM | 剩余: %6u KB | 历史最小: %6u KB\r\n",
             kb(rtos_get_psram_free_heap_size()),
             kb(rtos_get_psram_minimum_free_heap_size()));

        if (bq27220_get_latest(&bat) == BK_OK) {
            int t10 = (int)bat.temperature_c_x10;
            int t_abs = (t10 < 0) ? -t10 : t10;
            int charging = bq27220_is_charging(&bat) ? 1 : 0;
            int discharging = (bat.current_ma < 0) ? 1 : 0;

            LOGI(">>>温度  | 芯片: %s%3d.%d °C\r\n",
                 (t10 < 0) ? "-" : "", t_abs / 10, t_abs % 10);
            LOGI(">>>电池  | 电量: %3u%% | 电压: %5u mV | 充电: %s | 放电: %s\r\n",
                 (unsigned)bat.ui_percent,
                 (unsigned)bat.voltage_mv,
                 charging ? "yes" : "no",
                 discharging ? "yes" : "no");
        }

        wifi_rssi(&rssi, &wifi_ok);
        csq = bk_modem_at_csq_value();
        if (wifi_ok) {
            LOGI(">>>net  | 4G: CSQ=%d | WiFi: %d dBm\r\n", csq, rssi);
        } else {
            LOGI(">>>net  | 4G: CSQ=%d | WiFi: --\r\n", csq);
        }
    }
}

void xzh_mon_start(void)
{
    if (s_th != NULL) {
        return;
    }
    if (rtos_create_psram_thread(&s_th, 3, "xzh_mon", mon_task,
                                 3072, NULL) != BK_OK) {
        s_th = NULL;
        BK_LOGW(TAG, "start fail\r\n");
    }
}
