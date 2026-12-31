/*
 * OV2710 camera bring-up CLI for xingzhi-ai-395 (BK7259).
 *
 * Board pins (小智AI语音对话开发板-BK7259-AI-3.95寸-V1.0 schematic, camera
 * connector page; matches the official xingzhi-ai-bk7259 xiaozhi project's
 * board_profile.h):
 *   CSI_RST   = GPIO31  (sensor reset, active low)
 *   CAM_PWDN  = GPIO49  (power-down; V1.0 schematic "GPIO49：0为开，1为关"
 *                        = LOW on / HIGH off -- OPPOSITE of hemi V1.4)
 *   XCLK/MCLK = GPIO59  (CLK_AUXS_CIS, 24MHz from bk_cis_auxs_clock_enable)
 *   SCCB      = GPIO70 SCL / GPIO71 SDA (software I2C bitbang inside
 *               bk_camera_bus; SW_I2C_ENABLE is hardcoded to 1 there)
 *   Sensor I2C 7-bit addr = 0x36 (OV2710), chip id 0x2710
 *   Sensor rails: SX_3V3 (GPIO51, already enabled for the display) plus
 *   DVDD_1V8/AVDD_1V5 from two RS3236 LDOs. Their EN pins tie to net P24,
 *   which is a pin of the BH1098 BT audio chip (U9) -- NOT BK7259 GPIO24
 *   (GR901 0R not fitted). P24 is driven via the UART GPIO expander
 *   protocol V3.0 over UART2 (GPIO53 RX / GPIO54 TX via 0R R30/R31 to the
 *   BH1098's P7/P8), see bt_gpio_ext.c.
 *   The BH1098 itself is powered by the GPIO47 shared rail (4G/BT/motor/PA);
 *   it is switched on here but NEVER switched off by this file (4G shares it).
 *
 * Usage:
 *   ap_cmd camera detect    power up rails/MCLK, run sensor auto-detect on
 *                           the CSI port, print the detected chip and its
 *                           supported formats, then tear everything down.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stdint.h>
#include <os/os.h>
#include <os/str.h>
#include <os/mem.h>
#include "cli.h"
#include <components/log.h>

#if (CONFIG_BK_CAMERA && CONFIG_CSI_CAMERA)

#include <driver/gpio.h>
#include <driver/i2c_types.h>
/* bk_camera_sensor.h references bk_pixel_format_t without including its
 * definition; pull it in first (same workaround as the SDK's own csi_*.c). */
#include <common/avdk_pixel_types.h>
#include <components/bk_camera_bus.h>
#include <components/bk_camera_sensor.h>
#include <components/bk_camera_configs.h>
#include <components/bk_camera_isp_ctlr.h>
#include <components/bk_isp_camera.h>
#include <components/bk_frame_buffer.h>
#include <components/bk_display.h>
#include <driver/hpdma.h>
#include <driver/isp_base.h>
#include <driver/mipi_csi.h>
#include "cache.h"
/* Generated per-project memory layout (PSRAM slab sizes); same generated
 * header driver/pwr_clk.h pulls in. */
#include "ram_regions.h"
#include "lv_vendor.h"
#include "sw_i2c.h"
#include "gpio_driver.h"
#include "bt_gpio_ext.h"
#include <modules/pm.h>
#include <components/bk_hardware_ram.h>
#include <modules/vg_lite_gpu/vg_lite.h>
#include "soc/reg_base.h"

#define TAG "xzh_camera"
#define CAM_LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define CAM_LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)

/* From driver/isp.h -- not included directly because that header pulls in
 * isp_core.h, which lives on a private ISP include path unavailable here. */
extern bk_err_t bk_cis_auxs_clock_enable(uint32_t clk, uint32_t gpio, uint8_t enable);
extern bk_err_t bk_isp_clock_enable(uint8_t enable);
/* ap_main.c: the live DPU display controller (video layer owned by LVGL
 * outside camera preview). */
extern bk_display_ctlr_handle_t xzh_display_handle_get(void);
void bk_gpu_driver_init(void);
void bk_gpu_driver_deinit(void);
uint32_t bk_gpu_vg_lite_apply_mem_config(uint32_t tess_width, uint32_t tess_height);

/* V1.0 board: the two camera LDOs (RS3236-1.8 -> DVDD_1V8, RS3236-1.5 ->
 * AVDD_1V5) are enabled by net P24, "P24：1为开，0为关", 100K pull-downs
 * keep them off by default. P24 is a BH1098 (U9) pin, driven over the UART
 * GPIO expander protocol; GR901 (0R, NC) means BK7259 GPIO24 is NOT wired
 * to it. The BH1098 runs off the GPIO47 shared rail. */
#define CAM_PIN_RAIL    GPIO_47   /* shared rail: 4G + BT + motor + PA */
#define CAM_PIN_RESET   GPIO_31
#define CAM_PIN_PWDN    GPIO_49
#define CAM_PIN_XCLK    GPIO_59
#define CAM_PIN_SCL     GPIO_70
#define CAM_PIN_SDA     GPIO_71
#define CAM_I2C_ID      0

/* OV2710 native mode (only entry in the driver's format array). */
#define CAM_SENSOR_W    1920
#define CAM_SENSOR_H    1080
#define CAM_SENSOR_FPS  25

/* From the generated partitions/ram_regions.h via bk_include.h; 0 when the
 * project has no PSRAM slab layout. */
#ifndef CONFIG_PSRAM_MEM_SLAB_UNCODED_SIZE
#define CONFIG_PSRAM_MEM_SLAB_UNCODED_SIZE 0
#endif

static bool s_bt_link_ready = false;

/* Power the BH1098 and ask it to drive P24 high. Returns BK_OK when the
 * camera LDOs are on. */
static bk_err_t camera_rails_on(void)
{
    /* 1. shared rail on (GPIO47, "1为开"; table default is output-low) */
    BK_LOG_ON_ERR(bk_gpio_enable_output(CAM_PIN_RAIL));
    BK_LOG_ON_ERR(bk_gpio_set_output_high(CAM_PIN_RAIL));

    /* 2. UART2 link to the BH1098 */
    BK_LOG_ON_ERR(bt_gpio_ext_init());

    /* 3. wait for BT chip boot: retry PING for ~2s (local flag: a previous
     * success must not mask a dead link this time) */
    bool link_up = false;
    for (int i = 0; i < 20; i++) {
        if (bt_gpio_ext_ping() == BK_OK) {
            link_up = true;
            break;
        }
        rtos_delay_milliseconds(100);
    }
    s_bt_link_ready = link_up;
    if (!link_up) {
        CAM_LOGE("BH1098 not answering on UART2 (GPIO47 rail on? wiring?)\r\n");
        return BK_ERR_TIMEOUT;
    }
    CAM_LOGI("BH1098 link up\r\n");

    /* 4. sanity-check the protocol version once */
    uint8_t ver = 0, cnt = 0, flags = 0;
    if (bt_gpio_ext_get_info(&ver, &cnt, &flags) == BK_OK) {
        CAM_LOGI("expander info: VER=%u GPIO_COUNT=%u FLAGS=0x%02X\r\n",
                 ver, cnt, flags);
        if (ver != 3 || cnt != 32) {
            CAM_LOGE("unexpected expander info, abort (want VER=3 CNT=32)\r\n");
            return BK_FAIL;
        }
    } else {
        CAM_LOGE("GET_INFO failed\r\n");
        return BK_FAIL;
    }

    /* 5. camera LDOs on via expander P24 (the vibration motor is NOT here:
     * it is BK7259 GPIO52 straight into a 2N7002 off HJ_VDD4.2V; kept low
     * by usr_gpio_cfg.h -- an earlier P5=0 write here was a misdiagnosis
     * and P5 is actually the SD-cage power switch) */
    bk_err_t ret = bt_gpio_ext_write_pin(BT_GPIO_EXT_PIN_CAM_LDO_EN, 1);
    if (ret != BK_OK) {
        CAM_LOGE("WRITE_PIN P24=1 failed: %d\r\n", ret);
        return ret;
    }
    CAM_LOGI("rails on: BH1098 P24=1 -> DVDD_1V8/AVDD_1V5 up\r\n");
    rtos_delay_milliseconds(50);  /* analog rails + sensor POR */
    return BK_OK;
}

static void camera_rails_off(void)
{
    if (s_bt_link_ready) {
        BK_LOG_ON_ERR(bt_gpio_ext_write_pin(BT_GPIO_EXT_PIN_CAM_LDO_EN, 0));
        CAM_LOGI("rails off: BH1098 P24=0\r\n");
    }
    /* NOTE: GPIO47 stays high -- it also powers the 4G modem and PA.
     * RESET(0x05) is never sent: it would float P24 back to input. */
}

/* MIPI CSI power/clock sequence, mirrored from bk_camera_bus_enable()
 * (SDK bk_camera_bus.c:139-164): CISP clock vote -> MIPI CSI power sub-domain
 * -> 2.8V (CSI PHY) + 3V (MIPI) AUXLDO votes. Without this the AUXS clock
 * chain is only half-configured; bk_cis_auxs_clock_enable() alone returns
 * BK_OK unconditionally and gives no error indication. */
static bk_err_t camera_csi_power_on(void)
{
    BK_LOG_ON_ERR(bk_isp_clock_enable(true));
    BK_LOG_ON_ERR(bk_pm_module_vote_power_ctrl(PM_POWER_SUB_DOMAIN_MIPI_CSI,
                                               PM_POWER_MODULE_STATE_ON));

    pm_auxldo_ctrl_cfg_t auxldo_cfg = {0};
    auxldo_cfg.ldo   = AUXLDOS_SEL_2P8V;  /* csi phy ldo */
    auxldo_cfg.out   = PM_AUXLDO_2P8V_OUT_2P8V;
    auxldo_cfg.state = PM_AUXLDO_ENABLE;
    auxldo_cfg.user  = PM_AUXLDO_USER_CAMERA;
    BK_LOG_ON_ERR(bk_pm_auxldo_ctrl_vote(&auxldo_cfg));

    auxldo_cfg = (pm_auxldo_ctrl_cfg_t){0};
    auxldo_cfg.ldo   = AUXLDOS_SEL_3V;    /* csi mipi ldo */
    auxldo_cfg.out   = PM_AUXLDO_3V_OUT_2P8V;
    auxldo_cfg.state = PM_AUXLDO_ENABLE;
    auxldo_cfg.user  = PM_AUXLDO_USER_CAMERA;
    BK_LOG_ON_ERR(bk_pm_auxldo_ctrl_vote(&auxldo_cfg));
    return BK_OK;
}

/* Mirror of the power-down half of bk_camera_bus_disable()
 * (bk_camera_bus.c:183-204), incl. auxs clock off; votes are paired with
 * camera_csi_power_on(). */
static void camera_csi_power_off(void)
{
    bk_cis_auxs_clock_enable(24000000, CAM_PIN_XCLK, 0);

    pm_auxldo_ctrl_cfg_t auxldo_cfg = {0};
    auxldo_cfg.ldo   = AUXLDOS_SEL_2P8V;
    auxldo_cfg.out   = PM_AUXLDO_2P8V_OUT_2P8V;
    auxldo_cfg.state = PM_AUXLDO_DISABLE;
    auxldo_cfg.user  = PM_AUXLDO_USER_CAMERA;
    BK_LOG_ON_ERR(bk_pm_auxldo_ctrl_vote(&auxldo_cfg));

    auxldo_cfg = (pm_auxldo_ctrl_cfg_t){0};
    auxldo_cfg.ldo   = AUXLDOS_SEL_3V;
    auxldo_cfg.out   = PM_AUXLDO_3V_OUT_2P8V;
    auxldo_cfg.state = PM_AUXLDO_DISABLE;
    auxldo_cfg.user  = PM_AUXLDO_USER_CAMERA;
    BK_LOG_ON_ERR(bk_pm_auxldo_ctrl_vote(&auxldo_cfg));

    BK_LOG_ON_ERR(bk_pm_module_vote_power_ctrl(PM_POWER_SUB_DOMAIN_MIPI_CSI,
                                               PM_POWER_MODULE_STATE_OFF));
    BK_LOG_ON_ERR(bk_isp_clock_enable(false));
}

static void cli_camera_help(void)
{
    CAM_LOGI("ap_cmd camera detect    - probe CSI camera (expect ov2710 id 0x2710)\r\n");
    CAM_LOGI("ap_cmd camera probe     - low-level SCCB sweep + chip-id verify\r\n");
    CAM_LOGI("ap_cmd camera frame [n] [w h] - stream %ux%u@%u through ISP, capture n\r\n"
             "                          frames (default 3) scaled to wxh NV12\r\n"
             "                          (default 640x360), print per-frame stats\r\n",
             CAM_SENSOR_W, CAM_SENSOR_H, CAM_SENSOR_FPS);
    CAM_LOGI("ap_cmd camera preview on|off - live camera on the 720x720 panel\r\n"
             "                          (LVGL pauses; ISP 1280x720 -> CPU center-crop\r\n"
             "                          -> NV12 DPU video layer)\r\n");
    CAM_LOGI("ap_cmd camera power on  - hold camera LDOs on (BH1098 P24 via UART2)\r\n");
    CAM_LOGI("ap_cmd camera power off - turn camera LDOs off\r\n");
    CAM_LOGI("ap_cmd camera xclk on   - rails on + hold 24MHz on GPIO59 (for pin13 measure)\r\n");
    CAM_LOGI("ap_cmd camera xclk off  - stop XCLK, LDOs off\r\n");
}

/* Single register read used by the probe paths (16-bit mem addressing, OV). */
static bk_err_t probe_read_reg(sw_i2c_handle_t *i2c, uint32_t dev_addr,
                               uint16_t reg, uint8_t *val)
{
    i2c_mem_param_t p = {
        .dev_addr = dev_addr,
        .mem_addr = reg,
        .mem_addr_size = I2C_MEM_ADDR_SIZE_16BIT,
        .data = val,
        .data_size = 1,
        .timeout_ms = 50,
    };
    return sw_i2c_memory_read(i2c, &p);
}

/* After an address ACKs: read the OV2710 chip id once (0x300A=0x27,
 * 0x300B=0x10) and print the verdict. */
static void probe_print_chip_id(sw_i2c_handle_t *i2c, uint32_t addr)
{
    uint8_t pid_h = 0, pid_l = 0;

    if (probe_read_reg(i2c, addr, 0x300A, &pid_h) != BK_OK) {
        CAM_LOGE("  0x300A read NACK\r\n");
    }
    if (probe_read_reg(i2c, addr, 0x300B, &pid_l) != BK_OK) {
        CAM_LOGE("  0x300B read NACK\r\n");
    }
    CAM_LOGI("  chip id: 0x%02X%02X (expect 2710)\r\n", pid_h, pid_l);

    if (pid_h == 0x27 && pid_l == 0x10) {
        CAM_LOGI("  ==> OV2710 CONFIRMED\r\n");
    } else {
        CAM_LOGE("  ==> unexpected id 0x%02X%02X\r\n", pid_h, pid_l);
    }
}

/* Low-level debug: sweep all 7-bit SCCB addresses with a 16-bit register
 * read (OV chip-id register 0x300A), once with PWDN low (per V1.0 schematic
 * "0为开") and once with PWDN high, printing any address that ACKs.
 * Independent of bk_camera_bus: bitbangs GPIO70/71 directly and gates
 * XCLK/RESET/PWDN by hand, so it isolates wiring/power/polarity issues
 * from driver logic. */
#define XZH_PROBE_VER "v6-lean"

static void camera_probe(void)
{
    sw_i2c_config_t i2c_cfg = {
        .sda_pin = CAM_PIN_SDA,
        .scl_pin = CAM_PIN_SCL,
    };
    sw_i2c_handle_t *i2c = sw_i2c_init(&i2c_cfg);

    CAM_LOGI("camera probe %s\r\n", XZH_PROBE_VER);

    if (i2c == NULL) {
        CAM_LOGE("sw_i2c_init failed\r\n");
        return;
    }

    if (camera_rails_on() != BK_OK) {
        CAM_LOGE("rails on failed, abort probe\r\n");
        sw_i2c_deinit(i2c);
        return;
    }
    if (camera_csi_power_on() != BK_OK) {
        CAM_LOGE("csi power sequence failed, abort probe\r\n");
        sw_i2c_deinit(i2c);
        camera_rails_off();
        return;
    }
    bk_err_t xclk_ret = bk_cis_auxs_clock_enable(24000000, CAM_PIN_XCLK, 1);
    CAM_LOGI("XCLK: bk_cis_auxs_clock_enable ret=%d (hw fixed 240M/10=24MHz, GPIO59)\r\n",
             (int)xclk_ret);
    /* OV SCCB runs in the XCLK domain: give XCLK + internal PLL time to lock
     * before any SCCB access (ESP32 reference waits 50ms; take margin). */
    rtos_delay_milliseconds(150);

    BK_LOG_ON_ERR(bk_gpio_enable_output(CAM_PIN_PWDN));
    BK_LOG_ON_ERR(bk_gpio_set_capacity(CAM_PIN_PWDN, GPIO_DRIVER_CAPACITY_3));
    BK_LOG_ON_ERR(bk_gpio_enable_output(CAM_PIN_RESET));
    BK_LOG_ON_ERR(bk_gpio_set_capacity(CAM_PIN_RESET, GPIO_DRIVER_CAPACITY_3));

    /* Diagnostics: with the bus idle, SDA/SCL are released to input mode and
     * must read high via pull-ups; if either reads low the line is physically
     * held down (solder bridge, unpowered sensor dragging it, wrong pin). */
    BK_LOG_ON_ERR(bk_gpio_disable_output(CAM_PIN_SDA));
    BK_LOG_ON_ERR(bk_gpio_enable_input(CAM_PIN_SDA));
    BK_LOG_ON_ERR(bk_gpio_disable_output(CAM_PIN_SCL));
    BK_LOG_ON_ERR(bk_gpio_enable_input(CAM_PIN_SCL));
    rtos_delay_milliseconds(1);
    CAM_LOGI("idle bus level: SDA(GPIO71)=%u SCL(GPIO70)=%u (expect 1 1)\r\n",
             (unsigned)bk_gpio_get_input(CAM_PIN_SDA),
             (unsigned)bk_gpio_get_input(CAM_PIN_SCL));

    BK_LOG_ON_ERR(bk_gpio_set_output_low(CAM_PIN_PWDN));
    BK_LOG_ON_ERR(bk_gpio_set_output_high(CAM_PIN_RESET));
    rtos_delay_milliseconds(1);
    CAM_LOGI("ctrl readback: PWDN(GPIO49)=%u RST(GPIO31)=%u XCLK(GPIO59)in=%u\r\n",
             (unsigned)bk_gpio_get_output(CAM_PIN_PWDN),
             (unsigned)bk_gpio_get_output(CAM_PIN_RESET),
             (unsigned)bk_gpio_get_input(CAM_PIN_XCLK));

    for (int pwdn = 0; pwdn <= 1; pwdn++) {
        CAM_LOGI("--- probe with PWDN(GPIO49)=%d (%s per V1.0 note) ---\r\n",
                 pwdn, pwdn ? "OFF" : "ON");

        if (pwdn) {
            BK_LOG_ON_ERR(bk_gpio_set_output_high(CAM_PIN_PWDN));
        } else {
            BK_LOG_ON_ERR(bk_gpio_set_output_low(CAM_PIN_PWDN));
        }
        rtos_delay_milliseconds(50);

        /* reset pulse: low 5ms, release, wait 100ms for sensor boot + PLL lock
         * (ESP32 reference: 200ms after PWDN, 50ms after XCLK before SCCB) */
        BK_LOG_ON_ERR(bk_gpio_set_output_low(CAM_PIN_RESET));
        rtos_delay_milliseconds(5);
        BK_LOG_ON_ERR(bk_gpio_set_output_high(CAM_PIN_RESET));
        rtos_delay_milliseconds(100);

        int found = 0;
        int first_addr = -1;
        for (uint32_t addr = 0x08; addr < 0x78; addr++) {
            uint8_t val = 0;
            if (probe_read_reg(i2c, addr, 0x300A, &val) == BK_OK) {
                CAM_LOGI("  ACK at 7-bit 0x%02X (8-bit w 0x%02X): reg 0x300A = 0x%02X\r\n",
                         (unsigned)addr, (unsigned)(addr << 1), val);
                if (first_addr < 0) {
                    first_addr = (int)addr;
                }
                found++;
            }
        }
        if (!found) {
            CAM_LOGI("  no SCCB address answered\r\n");
        } else {
            probe_print_chip_id(i2c, (uint32_t)first_addr);
        }
    }

    /* leave camera powered down */
    BK_LOG_ON_ERR(bk_gpio_set_output_high(CAM_PIN_PWDN));
    camera_csi_power_off();
    sw_i2c_deinit(i2c);
    camera_rails_off();
}

/* ------------------------------------------------------------------ */
/* Shared stream session (camera frame + camera preview).             */
/* Mirrors the official session path (multimedia_device_service        */
/* app_camera.c): bus -> sensor detect/init/set_format -> isp ctlr     */
/* dev/port init -> MP channel open (frame mode, NV12, scaled output). */
/* ISP frame buffers come from the PSRAM-backed MEM_SLAB_HEAP_UNCODED  */
/* slab, so streaming requires CONFIG_PSRAM.                           */
/* ------------------------------------------------------------------ */
typedef struct {
    bk_camera_bus_t *bus;
    bk_camera_sensor_handle_t sensor;
    bk_isp_camera_ctlr_handle_t ctlr;
    uint32_t frame_size;   /* NV12 bytes of one output frame */
    uint16_t out_w;
    uint16_t out_h;
    bool     streaming;
} cam_session_t;

static cam_session_t s_cam;

static void camera_stream_close(void);

/* NOTE: no ISP input crop here -- the closed-source VSI ISP lib raises a
 * per-frame size error (ISR 0x0C) whenever input_crop != snsRect, so
 * inFormRect must always equal the full sensor window. */
static bk_err_t camera_stream_open(uint16_t out_w, uint16_t out_h, uint8_t buf_cnt)
{
#if !defined(CONFIG_PSRAM) || !CONFIG_PSRAM
    (void)out_w; (void)out_h; (void)buf_cnt;
    CAM_LOGE("camera streaming needs CONFIG_PSRAM=y (ISP buffers live in the\r\n"
             "PSRAM-backed frame slab; SRAM cannot hold them).\r\n");
    return BK_FAIL;
#else
    uint32_t frame_size = (uint32_t)out_w * out_h * 3 / 2;  /* NV12 */

    /* slab holds buf_cnt channel frames (+1 spare for a read/copy buffer
     * used by camera frame); refuse early instead of a slab assert. */
    if (frame_size * (uint32_t)(buf_cnt + 1) > CONFIG_PSRAM_MEM_SLAB_UNCODED_SIZE) {
        CAM_LOGE("%ux%u NV12 x%u > uncoded slab %uB; pick a smaller output\r\n",
                 out_w, out_h, (unsigned)(buf_cnt + 1),
                 (unsigned)CONFIG_PSRAM_MEM_SLAB_UNCODED_SIZE);
        return BK_FAIL;
    }

    os_memset(&s_cam, 0, sizeof(s_cam));
    s_cam.out_w = out_w;
    s_cam.out_h = out_h;
    s_cam.frame_size = frame_size;

    CAM_LOGI("stream open: %ux%u@%u -> ISP %ux%u NV12, %uB/frame\r\n",
             CAM_SENSOR_W, CAM_SENSOR_H, CAM_SENSOR_FPS,
             out_w, out_h, (unsigned)frame_size);

    if (camera_rails_on() != BK_OK) {
        CAM_LOGE("rails on failed\r\n");
        return BK_FAIL;
    }

    bk_camera_bus_config_t bus_config = CSI_CAM_BUS_I2C1_8BIT_2000TIMEOUT();
    bus_config.pin_scl = CAM_PIN_SCL;
    bus_config.pin_sda = CAM_PIN_SDA;
    bus_config.i2c_id = CAM_I2C_ID;
    bus_config.pin_xclk = CAM_PIN_XCLK;

    bk_camera_sensor_config_t sensor_config = {
        .pin_reset = CAM_PIN_RESET,
        .pin_pwdn = CAM_PIN_PWDN,
    };

    s_cam.bus = bk_camera_bus_new(&bus_config);
    if (s_cam.bus == NULL) {
        CAM_LOGE("camera bus new failed\r\n");
        goto err;
    }
    if (bk_camera_bus_enable(s_cam.bus) != AVDK_ERR_OK) {
        CAM_LOGE("camera bus enable failed\r\n");
        goto err;
    }
    /* Same XCLK/PLL settle as camera detect. */
    rtos_delay_milliseconds(50);

    sensor_config.bus = s_cam.bus;
    s_cam.sensor = bk_camera_sensor_auto_detect(&sensor_config, CSI_CAMERA_PORT);
    if (s_cam.sensor == NULL) {
        CAM_LOGE("sensor detect failed\r\n");
        goto err;
    }

    bk_camera_sensor_format_array_t formats = {0};
    bk_pixel_format_t input_fmt = BK_PIXEL_FORMAT_UNKNOW;
    if (bk_camera_sensor_query_support_formats(s_cam.sensor, &formats) == AVDK_ERR_OK) {
        for (uint32_t i = 0; i < formats.size; i++) {
            if (formats.format_array[i].width == CAM_SENSOR_W
                && formats.format_array[i].height == CAM_SENSOR_H
                && formats.format_array[i].fps == CAM_SENSOR_FPS) {
                input_fmt = formats.format_array[i].output_pixel_fmt;
                break;
            }
        }
    }
    if (input_fmt == BK_PIXEL_FORMAT_UNKNOW) {
        CAM_LOGE("sensor has no %ux%u@%u format\r\n",
                 CAM_SENSOR_W, CAM_SENSOR_H, CAM_SENSOR_FPS);
        goto err;
    }

    const void *sensor_object = bk_camera_sensor_get_sensor_object(s_cam.sensor);
    if (sensor_object == NULL) {
        CAM_LOGE("sensor object is NULL\r\n");
        goto err;
    }

    if (bk_camera_sensor_init(s_cam.sensor) != AVDK_ERR_OK) {
        CAM_LOGE("sensor init failed\r\n");
        goto err;
    }
    bk_camera_sensor_format_t fmt = {
        .width = CAM_SENSOR_W,
        .height = CAM_SENSOR_H,
        .fps = CAM_SENSOR_FPS,
    };
    if (bk_camera_sensor_set_format(s_cam.sensor, &fmt) != AVDK_ERR_OK) {
        CAM_LOGE("sensor set_format failed\r\n");
        goto err;
    }
    CAM_LOGI("sensor up: %ux%u@%u pixfmt=%d\r\n",
             CAM_SENSOR_W, CAM_SENSOR_H, CAM_SENSOR_FPS, (int)input_fmt);

    bk_isp_camera_ctlr_config_t ctlr_config =
        CAM_CSI_DEFAULT_RAW10_CONFIG(CAM_SENSOR_W, CAM_SENSOR_H, CAM_SENSOR_FPS);
    ctlr_config.input_pixel_fmt = input_fmt;
    ctlr_config.sensor_object = sensor_object;

    if (bk_camera_isp_ctlr_new(&s_cam.ctlr) != AVDK_ERR_OK || s_cam.ctlr == NULL) {
        CAM_LOGE("isp ctlr new failed\r\n");
        s_cam.ctlr = NULL;
        goto err;
    }
    if (bk_isp_camera_dev_init(s_cam.ctlr) != AVDK_ERR_OK) {
        CAM_LOGE("isp dev init failed\r\n");
        goto err;
    }
    if (bk_isp_camera_port_init(s_cam.ctlr, &ctlr_config) != AVDK_ERR_OK) {
        CAM_LOGE("isp port init failed\r\n");
        goto err;
    }

    /* HS after VSI SetMode/AE, immediately before EnablePort. Streaming in
     * set_format leaves CSI locking mid-frame; delaying here does the same. */
    if (s_cam.sensor != NULL && s_cam.sensor->reg_ctrl != NULL) {
        (void)s_cam.sensor->reg_ctrl(s_cam.sensor, 3, 0, 0);
    }

    bk_isp_camera_channel_config_t chn = CAM_MP_NV12_RB_INSTANCE_CONFIG(out_w, out_h);
    chn.port_id = ISP_MP_CHN_ID;
    chn.enable_flexa = 0;   /* frame mode: whole frames in the PSRAM slab */
    chn.work_mode = 0;
    chn.buf_cnt = buf_cnt;
    chn.format = BK_PIXEL_FORMAT_NV12;

    if (bk_isp_camera_channel_open(s_cam.ctlr, ISP_MP_CHN_ID, &chn) != AVDK_ERR_OK) {
        CAM_LOGE("MP channel open failed\r\n");
        goto err;
    }
    s_cam.streaming = true;
    /* DIAGNOSTIC: route the CSI host's error interrupt to bk_csi_isr so
     * DPHY-level packet loss (CRC/ECC/frame errors) shows up in the log.
     * The OV2710 streams 800Mbps on one lane; if the BK7259 DPHY can't
     * sustain that, the CSI state register tells us here. */
    bk_mipi_csi_enable_debug_pin();
    CAM_LOGI("MP channel open, streaming\r\n");
    return BK_OK;

err:
    camera_stream_close();
    return BK_FAIL;
#endif /* CONFIG_PSRAM */
}

static void camera_stream_close(void)
{
    if (s_cam.ctlr) {
        if (bk_isp_camera_channel_state_get(s_cam.ctlr, ISP_MP_CHN_ID) == ISP_CHANNEL_STATE_TURN_ON) {
            BK_LOG_ON_ERR(bk_isp_camera_channel_close(s_cam.ctlr, ISP_MP_CHN_ID));
        }
        BK_LOG_ON_ERR(bk_isp_camera_deinit(s_cam.ctlr));
        BK_LOG_ON_ERR(bk_isp_camera_delete(s_cam.ctlr));
        s_cam.ctlr = NULL;
    }
    /* Stop MIPI HS then reset CSI. Do not deinit the controller: that
     * writes CSI_STORE_DEBUG=0 and leaves the PHY unrecoverable until reboot. */
    if (s_cam.sensor != NULL && s_cam.sensor->reg_ctrl != NULL) {
        (void)s_cam.sensor->reg_ctrl(s_cam.sensor, 2, 0, 0);
        rtos_delay_milliseconds(20);
    }
    bk_mipi_csi_controller_reset();
    if (s_cam.sensor) {
        bk_camera_sensor_destroy(s_cam.sensor);
        s_cam.sensor = NULL;
    }
    if (s_cam.bus) {
        bk_camera_bus_disable(s_cam.bus);
        bk_camera_bus_delete(s_cam.bus);
        s_cam.bus = NULL;
    }
    s_cam.streaming = false;
    bk_mipi_csi_disable_debug_pin();
    camera_rails_off();
    rtos_delay_milliseconds(50);
}

/* Capture `count` frames and print per-frame stats (size, non-zero ratio,
 * sampled luma, achieved frame rate). */
static void camera_frame(int count, uint16_t out_w, uint16_t out_h)
{
#if !defined(CONFIG_PSRAM) || !CONFIG_PSRAM
    (void)count; (void)out_w; (void)out_h;
    CAM_LOGE("camera frame needs CONFIG_PSRAM=y\r\n");
    return;
#else
    uint8_t *buf = NULL;
    uint32_t frame_size = (uint32_t)out_w * out_h * 3 / 2;

    if (camera_stream_open(out_w, out_h, 2) != BK_OK) {
        return;
    }

    buf = (uint8_t *)bk_frame_buffer_malloc(MEM_SLAB_HEAP_UNCODED, frame_size);
    if (buf == NULL) {
        CAM_LOGE("frame buffer malloc failed (%uB)\r\n", (unsigned)frame_size);
        goto out;
    }

    uint32_t t_prev = 0, t_first = 0;
    int got = 0;
    for (int i = 0; i < count; i++) {
        uint32_t t0 = rtos_get_time();
        avdk_err_t r = bk_isp_camera_read(s_cam.ctlr, ISP_MP_CHN_ID, buf, frame_size, 2000);
        uint32_t t1 = rtos_get_time();
        if (r != AVDK_ERR_OK) {
            CAM_LOGE("  frame %d: read failed (%d, %ums)\r\n", i, r,
                     (unsigned)(t1 - t0));
            continue;
        }
        uint32_t nonzero = 0, sum_y = 0;
        uint32_t y_size = (uint32_t)out_w * out_h;
        for (uint32_t k = 0; k < frame_size; k++) {
            if (buf[k]) {
                nonzero++;
            }
        }
        for (uint32_t k = 0; k < y_size; k += 257) {  /* sample the Y plane */
            sum_y += buf[k];
        }
        CAM_LOGI("  frame %d: %ums, nonzero %u/%u (%.1f%%), avgY~%u%s\r\n",
                 i, (unsigned)(t1 - t0), (unsigned)nonzero, (unsigned)frame_size,
                 frame_size ? (100.0f * nonzero / frame_size) : 0.0f,
                 (unsigned)(sum_y / ((y_size + 256) / 257)),
                 (i == 0) ? "  (first frames may be dark: AE converging)" : "");
        got++;
        if (i == 0) {
            t_first = t0;
        }
        t_prev = t1;
    }
    if (got > 1) {
        CAM_LOGI("  %d frames in %ums -> %.2f fps (sensor %u fps)\r\n",
                 got, (unsigned)(t_prev - t_first),
                 (t_prev > t_first) ? (1000.0f * (got - 1) / (t_prev - t_first)) : 0.0f,
                 CAM_SENSOR_FPS);
    }
    CAM_LOGI("camera frame %s\r\n", (got > 0) ? "OK" : "FAILED");

out:
    /* Close the channel (stops the reader thread + ISP DMA) BEFORE freeing
     * the read buffer it copies into. */
    camera_stream_close();
    if (buf) {
        bk_frame_buffer_free(buf);
    }
#endif /* CONFIG_PSRAM */
}

/* ------------------------------------------------------------------ */
/* camera preview: ISP NV12 -> HPDMA 720x720 crop -> GPU 16-line      */
/* vg_lite blit rotate(180) to RGB565 -> DPU. Strip stamped at y=600. */
/* Tessellation heap size comes from bk_gpu_vg_lite_apply_mem_config(). */
/* ------------------------------------------------------------------ */
#define PREVIEW_ISP_W     1280
#define PREVIEW_ISP_H     720
#define PREVIEW_OUT       720     /* square view fed to the panel */
#define PREVIEW_CROP_X    ((PREVIEW_ISP_W - PREVIEW_OUT) / 2)  /* 280, even: UV-aligned */
#define PREVIEW_UI_W      720
#define PREVIEW_UI_H      600
#define PREVIEW_STRIP_H   120
#define PREVIEW_UI_CROP_X ((PREVIEW_ISP_W - PREVIEW_UI_W) / 2)
#define PREVIEW_UI_CROP_Y ((PREVIEW_ISP_H - PREVIEW_UI_H) / 2)
#define PREVIEW_GPU_FLEXA_LINES  16
#define PREVIEW_GPU_ALIGN        64U
#define PREVIEW_NV12_SIZE (PREVIEW_OUT * PREVIEW_OUT * 3 / 2)
#define PREVIEW_GPU_STRIP_BYTES ((uint32_t)PREVIEW_OUT * PREVIEW_GPU_FLEXA_LINES * 2U)
/* Uncoded-slab budget (16MB on this board): LVGL's odd frame buffer
 * permanently holds 1036800B here (ap_main.c MEM_SLAB_HEAP_UNCODED),
 * ISP channel_open takes ring x 1382400 plus a temporary 1382400
 * arm-probe buffer. ring=3 peaks at 1036800+3x1382400+1382400 = 6.57MB
 * (+headers) -> fits, with headroom for 1080p NV12 later.
 * The dst ping-pong set lives in the CODED slab instead (DPU reads CODED
 * fine -- LVGL's even buffer proves it; HPDMA's link mode leaves data-buffer
 * cache maintenance to the caller, see preview_crop_center_dma).
 * ring matters: with ring=2 the VSI lib has no pipelining depth and the
 * ISP only delivers ~12.5fps (half the sensor rate) no matter how fast
 * the consumer recycles. */
#define PREVIEW_BUF_CNT   3       /* ISP ring buffers */
#define PREVIEW_DST_CNT   2       /* ping-pong display buffers */
#define PREVIEW_DST_SIZE  (PREVIEW_OUT * PREVIEW_OUT * 2)      /* RGB565 */

typedef struct {
    uint8_t       *addr;
    volatile bool  free;
} preview_dst_t;

static preview_dst_t      s_dst[PREVIEW_DST_CNT];
static beken_thread_t     s_preview_thread = NULL;
static beken_thread_t     s_preview_key_thread = NULL;
static volatile uint32_t  s_preview_key_gen = 0;
static volatile bool      s_preview_stop = false;
static volatile bool      s_preview_running = false;
static int                s_ui_mode;
static uint16_t          *s_ui_rgb;
static uint16_t           s_ui_w;
static uint16_t           s_ui_h;
static volatile int       s_ui_freeze;
static volatile int       s_rec_mark;
static volatile int       s_vrec_hud;
static uint32_t           s_rec_t0;
static volatile uint32_t  s_ui_seq;
static const uint8_t     *s_ui_strip;
static uint8_t           *s_ui_last;
static uint8_t           *s_nv12_work;
static uint16_t           s_dma_out_w = PREVIEW_OUT;
static uint16_t           s_dma_out_h = PREVIEW_OUT;
static uint16_t           s_dma_crop_x = PREVIEW_CROP_X;
static uint16_t           s_dma_crop_y;
static uint32_t           s_dma_links = 2;

/* GPIO28 is KEY2, the power-key sense (idle high, pressed low). I2S0 MCLK
 * is unused; speaker audio is GPIO34-37. Armed only for a preview. */
static void preview_arm_key_exit(void);

/* HPDMA 2D engine state: crops the center 720x720 out of the 1280x720
 * ISP frame (~3ms). A CPU copy through the non-cached PSRAM slab costs
 * 40-80ms per frame and caps the display at ~12fps. */
static hpdma_id_t         s_dma_chnl = HPDMA_ID_MAX;
static void              *s_dma_desc = NULL;
static beken_semaphore_t  s_dma_sem = NULL;

/* GPU 16-line SRAM ping-pong + HPDMA assemble into PSRAM RGB565. */
static int                s_gpu_ready;
static int                s_gpu_vg_owned;
static void              *s_gpu_flexa;
static uintptr_t          s_gpu_pp_raw;
static uintptr_t          s_gpu_pp[2];
static uint8_t            s_gpu_idx;
static hpdma_id_t         s_gpu_dma = HPDMA_ID_MAX;
static void              *s_gpu_desc;
static beken_semaphore_t  s_gpu_sem;

static void preview_dma_finish_isr(hpdma_id_t id, void *param)
{
    (void)id;
    (void)param;
    if (s_dma_sem) {
        rtos_set_semaphore(&s_dma_sem);
    }
}

/* flush_free_cb_t: runs in DPU ISR / flush context -- keep it trivial. */
static avdk_err_t preview_flush_cb(void *args)
{
    uint32_t addr = (uint32_t)(uintptr_t)args;

    for (int i = 0; i < PREVIEW_DST_CNT; i++) {
        if ((uint32_t)(uintptr_t)s_dst[i].addr == addr) {
            s_dst[i].free = true;   /* retired from the screen */
            break;
        }
    }
    /* LVGL's last frame (first cb after preview on) matches nothing. */
    return AVDK_ERR_OK;
}

/* Crop a centered rectangle out of a 1280x720 NV12 frame with HPDMA 2D. */
static bk_err_t preview_crop_center_dma(uint32_t src, uint8_t *dst)
{
    uint16_t ow = s_dma_out_w;
    uint16_t oh = s_dma_out_h;
    uint16_t cx = s_dma_crop_x;
    uint16_t cy = s_dma_crop_y;
    /* step semantics (hpdma_test.c link_2d): GAP skipped after each row,
     * NOT the row pitch -- src reads ow B then jumps (ISP_W-ow) to the next
     * crop-line start; dst rows are contiguous so gap is 0. */
    hpdma_link_config_t cfgs[2] = {
        {
            .src_addr = src + (uint32_t)cy * PREVIEW_ISP_W + cx,
            .dst_addr = (uint32_t)(uintptr_t)dst,
            .src_xsize = ow,
            .src_ysize = oh,
            .dst_xsize = ow,
            .dst_ysize = oh,
            .src_step  = PREVIEW_ISP_W - ow,
            .dst_step  = 0,
            .finish_int_en = 0,
            .half_finish_int_en = 0,
        },
        {
            .src_addr = src + PREVIEW_ISP_W * PREVIEW_ISP_H +
                        (uint32_t)(cy / 2) * PREVIEW_ISP_W + cx,
            .dst_addr = (uint32_t)(uintptr_t)dst + (uint32_t)ow * oh,
            .src_xsize = ow,
            .src_ysize = oh / 2,
            .dst_xsize = ow,
            .dst_ysize = oh / 2,
            .src_step  = PREVIEW_ISP_W - ow,
            .dst_step  = 0,
            .finish_int_en = 1,
            .half_finish_int_en = 0,
        },
    };

    if (bk_hpdma_link_set_descs(s_dma_desc, cfgs, 2) != BK_OK) {
        return BK_FAIL;
    }
    if (bk_hpdma_link_transfer(s_dma_chnl, s_dma_desc) != BK_OK) {
        return BK_FAIL;
    }
    if (rtos_get_semaphore(&s_dma_sem, 100) != BK_OK) {
        return BK_FAIL;
    }
    /* CODED dst is cacheable: HPDMA wrote DRAM, drop the CPU's leftover
     * black fill so DPU/grab see the new pixels (same as hpdma memcpy). */
    bk_dcache_invalidate_for_consumer(dst, (uint32_t)ow * oh * 3 / 2);
    return BK_OK;
}

static int preview_y_avg(const uint8_t *y, uint32_t nbytes)
{
    uint32_t sum = 0;
    uint32_t n = 0;
    uint32_t i;

    if (y == NULL || nbytes < 64) {
        return 0;
    }
    for (i = 0; i < nbytes; i += 64) {
        sum += y[i];
        n++;
    }
    return n ? (int)(sum / n) : 0;
}

static void preview_cpu_crop(uint32_t src, uint8_t *dst)
{
    const uint8_t *sy = (const uint8_t *)(uintptr_t)src;
    const uint8_t *suv = sy + PREVIEW_ISP_W * PREVIEW_ISP_H;
    uint8_t *dy = dst;
    uint8_t *duv = dst + PREVIEW_OUT * PREVIEW_OUT;
    uint16_t cx = s_dma_crop_x;
    uint16_t cy = s_dma_crop_y;
    uint16_t ow = s_dma_out_w;
    uint16_t oh = s_dma_out_h;
    int y;

    for (y = 0; y < (int)oh; y++) {
        os_memcpy(dy + (uint32_t)y * ow,
                  sy + (uint32_t)(cy + y) * PREVIEW_ISP_W + cx,
                  ow);
    }
    for (y = 0; y < (int)(oh / 2); y++) {
        os_memcpy(duv + (uint32_t)y * ow,
                  suv + (uint32_t)(cy / 2 + y) * PREVIEW_ISP_W + cx,
                  ow);
    }
    bk_dcache_clean_for_producer(dst, (uint32_t)ow * oh * 3 / 2);
}

static uintptr_t preview_gpu_align64(uintptr_t addr)
{
    return (addr + (PREVIEW_GPU_ALIGN - 1U)) & ~((uintptr_t)PREVIEW_GPU_ALIGN - 1U);
}

static void preview_gpu_dma_isr(hpdma_id_t id, void *param)
{
    (void)id;
    (void)param;
    if (s_gpu_sem) {
        rtos_set_semaphore(&s_gpu_sem);
    }
}

static void preview_gpu_dma_deinit(void)
{
    if (s_gpu_dma < HPDMA_ID_MAX) {
        (void)bk_hpdma_disable_finish_interrupt(s_gpu_dma);
        (void)bk_hpdma_register_isr(s_gpu_dma, NULL, NULL, NULL, NULL);
        (void)bk_hpdma_free(HPDMA_DEV_DTCM, s_gpu_dma);
        s_gpu_dma = HPDMA_ID_MAX;
    }
    if (s_gpu_desc != NULL) {
        bk_hpdma_link_deinit(s_gpu_desc);
        s_gpu_desc = NULL;
    }
    if (s_gpu_sem != NULL) {
        (void)rtos_deinit_semaphore(&s_gpu_sem);
        s_gpu_sem = NULL;
    }
    if (s_gpu_pp_raw != 0) {
        hsram_free((void *)s_gpu_pp_raw);
        s_gpu_pp_raw = 0;
    }
    s_gpu_pp[0] = 0;
    s_gpu_pp[1] = 0;
    s_gpu_idx = 0;
}

static bk_err_t preview_gpu_dma_init(void)
{
    uint32_t pingpong_size = PREVIEW_GPU_STRIP_BYTES * 2U + PREVIEW_GPU_ALIGN;
    uintptr_t base;

    s_gpu_dma = HPDMA_ID_MAX;
    s_gpu_desc = NULL;
    s_gpu_sem = NULL;
    s_gpu_pp_raw = 0;
    s_gpu_idx = 0;

    base = (uintptr_t)bk_get_gpu_output_buffer(pingpong_size);
    if (base == 0) {
        CAM_LOGE("gpu ping-pong alloc failed, size=%u\r\n", (unsigned)pingpong_size);
        return BK_FAIL;
    }
    s_gpu_pp_raw = base;
    os_memset((void *)base, 0, pingpong_size);
    s_gpu_pp[0] = preview_gpu_align64(base);
    s_gpu_pp[1] = preview_gpu_align64(base + PREVIEW_GPU_STRIP_BYTES);

    s_gpu_desc = bk_hpdma_link_init(1);
    if (s_gpu_desc == NULL) {
        CAM_LOGE("gpu hpdma link init failed\r\n");
        goto fail;
    }
    s_gpu_dma = bk_hpdma_alloc(HPDMA_DEV_DTCM);
    if (s_gpu_dma >= HPDMA_ID_MAX) {
        CAM_LOGE("gpu hpdma alloc failed\r\n");
        goto fail;
    }
    (void)bk_hpdma_set_dest_burst_len(s_gpu_dma, HPDMA_BURST_LEN_INC16);
    (void)bk_hpdma_set_src_burst_len(s_gpu_dma, HPDMA_BURST_LEN_INC16);
    if (rtos_init_semaphore(&s_gpu_sem, 1) != BK_OK) {
        CAM_LOGE("gpu dma sem init failed\r\n");
        goto fail;
    }
    (void)bk_hpdma_register_isr(s_gpu_dma, NULL, NULL, preview_gpu_dma_isr, NULL);
    (void)bk_hpdma_enable_finish_interrupt(s_gpu_dma);
    return BK_OK;

fail:
    preview_gpu_dma_deinit();
    return BK_FAIL;
}

static void preview_gpu_dma_xfer(uint32_t src_addr, uint8_t *frame, uint32_t offset)
{
    hpdma_link_config_t cfg;

    os_memset(&cfg, 0, sizeof(cfg));
    cfg.src_addr = src_addr;
    cfg.dst_addr = (uint32_t)((uintptr_t)frame + offset);
    cfg.src_xsize = (uint16_t)(PREVIEW_OUT * 2);
    cfg.dst_xsize = (uint16_t)(PREVIEW_OUT * 2);
    cfg.src_ysize = PREVIEW_GPU_FLEXA_LINES;
    cfg.dst_ysize = PREVIEW_GPU_FLEXA_LINES;
    cfg.src_step = 0;
    cfg.dst_step = 0;
    cfg.finish_int_en = 1;
    cfg.half_finish_int_en = 0;
    (void)bk_hpdma_link_set_descs(s_gpu_desc, &cfg, 1);
    (void)bk_hpdma_link_transfer(s_gpu_dma, s_gpu_desc);
}

static void preview_gpu_deinit(void)
{
    preview_gpu_dma_deinit();
    if (s_gpu_vg_owned) {
        (void)vg_lite_close();
        s_gpu_vg_owned = 0;
    }
    if (s_gpu_flexa != NULL) {
        hsram_free(s_gpu_flexa);
        s_gpu_flexa = NULL;
    }
    if (s_gpu_ready) {
        bk_gpu_driver_deinit();
        s_gpu_ready = 0;
    }
}

static bk_err_t preview_gpu_init(void)
{
    vg_lite_error_t vg_ret;

    if (s_gpu_ready) {
        return BK_OK;
    }

    bk_gpu_driver_init();
    s_gpu_ready = 1;
    {
        uint32_t vg_mem_sz = bk_gpu_vg_lite_apply_mem_config(0, 0);
        if (vg_mem_sz == 0) {
            CAM_LOGE("vg_lite mem config failed\r\n");
            preview_gpu_deinit();
            return BK_FAIL;
        }
        s_gpu_flexa = bk_get_gpu_flexa_buffer(vg_mem_sz);
        if (s_gpu_flexa == NULL) {
            CAM_LOGE("gpu flexa alloc failed, size=%u\r\n", (unsigned)vg_mem_sz);
            preview_gpu_deinit();
            return BK_FAIL;
        }
        CAM_LOGI("gpu tess heap %u bytes\r\n", (unsigned)vg_mem_sz);
    }
    vg_ret = vg_lite_set_buffer((uint8_t *)s_gpu_flexa);
    if (vg_ret == VG_LITE_SUCCESS) {
        vg_ret = vg_lite_init(0, 0);
    }
    if (vg_ret != VG_LITE_SUCCESS) {
        CAM_LOGE("vg_lite_init failed, ret=%d\r\n", (int)vg_ret);
        preview_gpu_deinit();
        return BK_FAIL;
    }
    s_gpu_vg_owned = 1;
    if (preview_gpu_dma_init() != BK_OK) {
        preview_gpu_deinit();
        return BK_FAIL;
    }
    s_gpu_ready = 1;
    CAM_LOGI("gpu rot180 ready: strip=%ux%u rgb565\r\n",
             PREVIEW_OUT, PREVIEW_GPU_FLEXA_LINES);
    return BK_OK;
}

/* Official 16-line dest in SRAM (VG-Lite dest is not PSRAM). 180 uses
 * LVGL's rotate(180) tx=W, ty=H, then ty -= strip_offset so each strip
 * is the matching 16 dest rows. */
static bk_err_t preview_gpu_rot180(const uint8_t *nv12, uint8_t *rgb)
{
    vg_lite_buffer_t src_buf;
    vg_lite_buffer_t dst_buf;
    vg_lite_matrix_t matrix;
    vg_lite_error_t vg_ret;
    const uint16_t flexa = PREVIEW_GPU_FLEXA_LINES;
    const uint32_t strip_count = (uint32_t)PREVIEW_OUT / (uint32_t)flexa;
    uint32_t strip_index;
    int pending = 0;
    bk_err_t ret = BK_OK;

    if (!s_gpu_ready || nv12 == NULL || rgb == NULL) {
        return BK_FAIL;
    }

    os_memset(&src_buf, 0, sizeof(src_buf));
    os_memset(&dst_buf, 0, sizeof(dst_buf));
    os_memset(&matrix, 0, sizeof(matrix));

    src_buf.width = PREVIEW_OUT;
    src_buf.height = PREVIEW_OUT;
    src_buf.format = VG_LITE_NV12;
    src_buf.compress_mode = VG_LITE_DEC_DISABLE;
    src_buf.tiled = VG_LITE_LINEAR;
    src_buf.stride = PREVIEW_OUT;
    src_buf.yuv.uv_stride = PREVIEW_OUT;
    src_buf.yuv.uv_height = PREVIEW_OUT / 2;
    vg_ret = vg_lite_allocate_with_data(&src_buf, (void *)nv12,
                                        (void *)(nv12 + PREVIEW_OUT * PREVIEW_OUT),
                                        NULL, NULL);
    if (vg_ret != VG_LITE_SUCCESS) {
        CAM_LOGE("gpu wrap nv12 failed, ret=%d\r\n", (int)vg_ret);
        return BK_FAIL;
    }

    vg_lite_identity(&matrix);
    vg_lite_rotate(180.0f, &matrix);

    dst_buf.width = PREVIEW_OUT;
    dst_buf.height = flexa;
    dst_buf.format = VG_LITE_BGR565;
    dst_buf.compress_mode = VG_LITE_DEC_DISABLE;
    dst_buf.tiled = VG_LITE_LINEAR;
    s_gpu_idx = 0;
    vg_ret = vg_lite_allocate_with_data(&dst_buf, (void *)(uintptr_t)s_gpu_pp[0],
                                        NULL, NULL, NULL);
    if (vg_ret != VG_LITE_SUCCESS) {
        CAM_LOGE("gpu wrap strip dst failed, ret=%d\r\n", (int)vg_ret);
        (void)vg_lite_free_without_free_data(&src_buf);
        return BK_FAIL;
    }

    for (strip_index = 1U; strip_index <= strip_count; strip_index++) {
        uint32_t offset = (strip_index - 1U) * PREVIEW_GPU_STRIP_BYTES;

        matrix.m[0][2] = (float)PREVIEW_OUT;
        matrix.m[1][2] = (float)PREVIEW_OUT - (float)((strip_index - 1U) * flexa);

        vg_ret = vg_lite_blit(&dst_buf, &src_buf, &matrix,
                              VG_LITE_BLEND_NONE, 0, VG_LITE_FILTER_POINT);
        if (vg_ret == VG_LITE_SUCCESS) {
            vg_ret = vg_lite_finish();
        }
        if (vg_ret != VG_LITE_SUCCESS) {
            CAM_LOGE("gpu strip blit failed, strip=%u ret=%d\r\n",
                     (unsigned)strip_index, (int)vg_ret);
            ret = BK_FAIL;
            break;
        }
        if (pending) {
            if (rtos_get_semaphore(&s_gpu_sem, 100) != BK_OK) {
                CAM_LOGE("gpu strip dma timeout, strip=%u\r\n",
                         (unsigned)strip_index);
                ret = BK_FAIL;
                break;
            }
        }
        preview_gpu_dma_xfer((uint32_t)(uintptr_t)dst_buf.memory, rgb, offset);
        pending = 1;
        s_gpu_idx = (uint8_t)(1U - s_gpu_idx);
        dst_buf.memory = (vg_lite_pointer)(uintptr_t)s_gpu_pp[s_gpu_idx];
        dst_buf.address = (uint32_t)SOC_SRAM_PERI_ADDR(s_gpu_pp[s_gpu_idx]);
    }
    if (pending) {
        if (rtos_get_semaphore(&s_gpu_sem, 100) != BK_OK) {
            CAM_LOGE("gpu last strip dma timeout\r\n");
            ret = BK_FAIL;
        }
    }
    (void)vg_lite_free_without_free_data(&dst_buf);
    (void)vg_lite_free_without_free_data(&src_buf);
    if (ret == BK_OK) {
        bk_dcache_invalidate_for_consumer(rgb, PREVIEW_DST_SIZE);
    }
    return ret;
}

static int preview_clamp_u8(int v)
{
    if (v < 0) {
        return 0;
    }
    if (v > 255) {
        return 255;
    }
    return v;
}

/* GPU 180 leaves dest (0,0) at physical top-left. Chrome sits at y=600. */
static void preview_stamp_strip(uint8_t *rgb)
{
    const uint8_t *yplane;
    const uint8_t *uvplane;
    uint16_t *dst;
    int y;
    int x;

    if (rgb == NULL || s_ui_strip == NULL) {
        return;
    }
    yplane = s_ui_strip;
    uvplane = s_ui_strip + PREVIEW_OUT * PREVIEW_STRIP_H;
    dst = (uint16_t *)(rgb + (uint32_t)PREVIEW_UI_H * PREVIEW_OUT * 2);
    for (y = 0; y < PREVIEW_STRIP_H; y++) {
        const uint8_t *ys = yplane + y * PREVIEW_OUT;
        const uint8_t *us = uvplane + (y / 2) * PREVIEW_OUT;
        uint16_t *dd = dst + y * PREVIEW_OUT;

        for (x = 0; x < PREVIEW_OUT; x += 2) {
            int d = (int)us[x] - 128;
            int e = (int)us[x + 1] - 128;
            int c0 = (int)ys[x] - 16;
            int c1 = (int)ys[x + 1] - 16;
            int r0 = preview_clamp_u8((298 * c0 + 409 * e + 128) >> 8);
            int g0 = preview_clamp_u8((298 * c0 - 100 * d - 208 * e + 128) >> 8);
            int b0 = preview_clamp_u8((298 * c0 + 516 * d + 128) >> 8);
            int r1 = preview_clamp_u8((298 * c1 + 409 * e + 128) >> 8);
            int g1 = preview_clamp_u8((298 * c1 - 100 * d - 208 * e + 128) >> 8);
            int b1 = preview_clamp_u8((298 * c1 + 516 * d + 128) >> 8);

            dd[x]     = (uint16_t)(((r0 & 0xF8) << 8) | ((g0 & 0xFC) << 3) | (b0 >> 3));
            dd[x + 1] = (uint16_t)(((r1 & 0xF8) << 8) | ((g1 & 0xFC) << 3) | (b1 >> 3));
        }
    }
    bk_dcache_clean_for_producer(dst, (uint32_t)PREVIEW_OUT * PREVIEW_STRIP_H * 2);
}

static void preview_fill_rect(uint16_t *dst, int x0, int y0, int x1, int y1, uint16_t c)
{
    int y;
    int x;

    if (x0 < 0) {
        x0 = 0;
    }
    if (y0 < 0) {
        y0 = 0;
    }
    if (x1 > PREVIEW_OUT) {
        x1 = PREVIEW_OUT;
    }
    if (y1 > PREVIEW_OUT) {
        y1 = PREVIEW_OUT;
    }
    for (y = y0; y < y1; y++) {
        uint16_t *row = dst + y * PREVIEW_OUT;

        for (x = x0; x < x1; x++) {
            row[x] = c;
        }
    }
}

/* 5x7 digits 0-9 and ':'. Bit0 is the leftmost pixel. */
static const uint8_t s_hud_font[][7] = {
    {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E},
    {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E},
    {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F},
    {0x0E, 0x11, 0x01, 0x06, 0x01, 0x11, 0x0E},
    {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02},
    {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E},
    {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E},
    {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08},
    {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E},
    {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C},
    {0x00, 0x04, 0x00, 0x00, 0x00, 0x04, 0x00},
};

static void preview_stamp_glyph(uint16_t *dst, int x0, int y0, int gi, uint16_t c)
{
    int y;
    int x;
    const int sc = 3;

    if (gi < 0 || gi > 10) {
        return;
    }
    for (y = 0; y < 7; y++) {
        uint8_t bits = s_hud_font[gi][y];

        for (x = 0; x < 5; x++) {
            if (bits & (1u << (4 - x))) {
                preview_fill_rect(dst, x0 + x * sc, y0 + y * sc,
                                  x0 + (x + 1) * sc, y0 + (y + 1) * sc, c);
            }
        }
    }
}

static void preview_stamp_rec_mark(uint8_t *rgb)
{
    uint16_t *dst;
    int x;
    int y;

    if (rgb == NULL) {
        return;
    }
    dst = (uint16_t *)rgb;
    if (s_vrec_hud) {
        uint32_t sec = 0;
        char t[6];
        int i;
        int gx;

        if (s_rec_mark) {
            sec = (rtos_get_time() - s_rec_t0) / 1000U;
            if (sec > 5999U) {
                sec = 5999U;
            }
            preview_fill_rect(dst, 16, 16, 48, 48, 0xF800);
        }
        snprintf(t, sizeof(t), "%02u:%02u",
                 (unsigned)(sec / 60U), (unsigned)(sec % 60U));
        gx = PREVIEW_OUT - 16 - 5 * 18;
        preview_fill_rect(dst, gx - 8, 16, PREVIEW_OUT - 12, 16 + 7 * 3 + 8, 0x1082);
        for (i = 0; t[i] != '\0'; i++) {
            int gi = (t[i] == ':') ? 10 : (t[i] - '0');

            preview_stamp_glyph(dst, gx + i * 18, 20, gi, 0xFFFF);
        }
        preview_fill_rect(dst, 616, 620, 696, 700, 0x1082);
        for (x = 0; x < 28; x++) {
            int half = x * 20 / 28;

            for (y = 20 - half; y <= 20 + half; y++) {
                int px = 640 + x;
                int py = 640 + y;

                if (px >= 0 && px < PREVIEW_OUT && py >= 0 && py < PREVIEW_OUT) {
                    dst[py * PREVIEW_OUT + px] = 0xFFFF;
                }
            }
        }
        bk_dcache_clean_for_producer(dst + 16 * PREVIEW_OUT,
                                     32U * (uint32_t)PREVIEW_OUT * 2U);
        bk_dcache_clean_for_producer(dst + 620 * PREVIEW_OUT,
                                     80U * (uint32_t)PREVIEW_OUT * 2U);
    } else if (s_rec_mark) {
        preview_fill_rect(dst, 16, 16, 48, 48, 0xF800);
        bk_dcache_clean_for_producer(dst + 16 * PREVIEW_OUT,
                                     32U * (uint32_t)PREVIEW_OUT * 2U);
    }
}

/* CHANNEL_ACQUIRE does not abort cam_reader's in-flight pop_buf(1000ms). */
static int preview_wait_first_frame(void)
{
    int i;

    for (i = 0; i < 40; i++) {
        bk_isp_camera_frame_info_t info = {
            .channel = ISP_MP_CHN_ID,
            .port_id = BK_ISP_CAMERA_INVALID_PORT_ID,
            .timeout = 50,
        };

        if (s_cam.ctlr == NULL) {
            return -1;
        }
        if (bk_isp_camera_ctlr_ioctl(s_cam.ctlr, BK_CAM_IOCTL_FRAME_POP, &info) == AVDK_ERR_OK) {
            (void)bk_isp_camera_ctlr_ioctl(s_cam.ctlr, BK_CAM_IOCTL_FRAME_QBUF, &info);
            CAM_LOGI("first ISP frame after %d tries\r\n", i + 1);
            return 0;
        }
    }
    CAM_LOGE("no ISP frame after acquire (reader still holding DQBUF?)\r\n");
    return -1;
}

static void preview_drop_isp_frame(void)
{
    bk_isp_camera_frame_info_t drop = {
        .channel = ISP_MP_CHN_ID,
        .port_id = BK_ISP_CAMERA_INVALID_PORT_ID,
        .timeout = 50,
    };

    if (s_cam.ctlr == NULL) {
        return;
    }
    if (bk_isp_camera_ctlr_ioctl(s_cam.ctlr, BK_CAM_IOCTL_FRAME_POP, &drop) == AVDK_ERR_OK) {
        (void)bk_isp_camera_ctlr_ioctl(s_cam.ctlr, BK_CAM_IOCTL_FRAME_QBUF, &drop);
    }
}

static bk_err_t preview_dma_alloc(uint32_t nlinks)
{
    if (nlinks < 2) {
        nlinks = 2;
    }
    s_dma_links = nlinks;
    s_dma_chnl = bk_hpdma_alloc(HPDMA_DEV_DTCM);
    if (s_dma_chnl == HPDMA_ID_MAX) {
        CAM_LOGE("hpdma channel alloc failed\r\n");
        return BK_FAIL;
    }
    s_dma_desc = bk_hpdma_link_init(nlinks);
    if (s_dma_desc == NULL) {
        CAM_LOGE("hpdma link init failed\r\n");
        bk_hpdma_free(HPDMA_DEV_DTCM, s_dma_chnl);
        s_dma_chnl = HPDMA_ID_MAX;
        return BK_FAIL;
    }
    if (rtos_init_semaphore(&s_dma_sem, 1) != BK_OK) {
        CAM_LOGE("dma sem init failed\r\n");
        bk_hpdma_link_deinit(s_dma_desc);
        s_dma_desc = NULL;
        bk_hpdma_free(HPDMA_DEV_DTCM, s_dma_chnl);
        s_dma_chnl = HPDMA_ID_MAX;
        return BK_FAIL;
    }
    BK_LOG_ON_ERR(bk_hpdma_register_isr(s_dma_chnl, NULL, NULL,
                                        preview_dma_finish_isr, NULL));
    BK_LOG_ON_ERR(bk_hpdma_enable_finish_interrupt(s_dma_chnl));
    return BK_OK;
}

static void preview_dma_free(void)
{
    if (s_dma_chnl != HPDMA_ID_MAX) {
        bk_hpdma_disable_finish_interrupt(s_dma_chnl);
        bk_hpdma_stop(s_dma_chnl);
        bk_hpdma_free(HPDMA_DEV_DTCM, s_dma_chnl);
        s_dma_chnl = HPDMA_ID_MAX;
    }
    if (s_dma_desc) {
        bk_hpdma_link_deinit(s_dma_desc);
        s_dma_desc = NULL;
    }
    if (s_dma_sem) {
        rtos_deinit_semaphore(&s_dma_sem);
        s_dma_sem = NULL;
    }
}

static void preview_task(beken_thread_arg_t arg)
{
    (void)arg;
    uint32_t shown = 0, dropped = 0, t_start = rtos_get_time();
    /* per-phase profiling, printed every 50 shown frames */
    uint32_t acc_slot = 0, acc_pop = 0, acc_dma = 0, acc_flush = 0, prof_n = 0;

    while (!s_preview_stop) {
        uint32_t t0 = rtos_get_time();
        int slot = -1;
        for (int i = 0; i < PREVIEW_DST_CNT; i++) {
            if (s_dst[i].free) {
                s_dst[i].free = false;
                slot = i;
                break;
            }
        }
        if (slot < 0) {
            preview_drop_isp_frame();
            rtos_delay_milliseconds(2);     /* both slots queued/on screen */
            acc_slot += rtos_get_time() - t0;
            continue;
        }
        uint32_t t1 = rtos_get_time();
        acc_slot += t1 - t0;

        bk_isp_camera_frame_info_t info = {
            .channel = ISP_MP_CHN_ID,
            .port_id = BK_ISP_CAMERA_INVALID_PORT_ID,
            .timeout = 200,
        };
        avdk_err_t r = bk_isp_camera_ctlr_ioctl(s_cam.ctlr, BK_CAM_IOCTL_FRAME_POP, &info);
        uint32_t t2 = rtos_get_time();
        if (r != AVDK_ERR_OK) {
            s_dst[slot].free = true;
            continue;                       /* timeout: re-check stop flag */
        }
        acc_pop += t2 - t1;

        if (preview_crop_center_dma(info.frame_addr, s_nv12_work) != BK_OK) {
            bk_isp_camera_ctlr_ioctl(s_cam.ctlr, BK_CAM_IOCTL_FRAME_QBUF, &info);
            s_dst[slot].free = true;
            dropped++;
            continue;
        }
        if (preview_gpu_rot180(s_nv12_work, s_dst[slot].addr) != BK_OK) {
            bk_isp_camera_ctlr_ioctl(s_cam.ctlr, BK_CAM_IOCTL_FRAME_QBUF, &info);
            s_dst[slot].free = true;
            dropped++;
            continue;
        }
        uint32_t t3 = rtos_get_time();
        acc_dma += t3 - t2;

        if (bk_isp_camera_ctlr_ioctl(s_cam.ctlr, BK_CAM_IOCTL_FRAME_QBUF, &info) != AVDK_ERR_OK) {
            dropped++;
        }

        bk_display_ctlr_handle_t dpu = xzh_display_handle_get();
        if (dpu == NULL) {
            s_dst[slot].free = true;
            break;
        }
        if (bk_display_flush(dpu, s_dst[slot].addr, preview_flush_cb) != AVDK_ERR_OK) {
            s_dst[slot].free = true;        /* flush refused: retire ourselves */
            dropped++;
            continue;
        }
        acc_flush += rtos_get_time() - t3;
        shown++;

        if (++prof_n >= 50) {
            CAM_LOGI("prof/50f: slot=%ums pop=%ums dma=%ums flush=%ums\r\n",
                     (unsigned)acc_slot, (unsigned)acc_pop,
                     (unsigned)acc_dma, (unsigned)acc_flush);
            acc_slot = acc_pop = acc_dma = acc_flush = 0;
            prof_n = 0;
        }
    }

    uint32_t dt = rtos_get_time() - t_start;
    CAM_LOGI("preview task exit: %u shown, %u dropped in %ums -> %.1f fps\r\n",
             (unsigned)shown, (unsigned)dropped, (unsigned)dt,
             dt ? (1000.0f * shown / dt) : 0.0f);

    s_preview_thread = NULL;
    s_preview_running = false;
    rtos_delete_thread(NULL);
}

static void preview_dst_free_all(void)
{
    for (int i = 0; i < PREVIEW_DST_CNT; i++) {
        if (s_dst[i].addr) {
            bk_frame_buffer_free(s_dst[i].addr);
            s_dst[i].addr = NULL;
        }
        s_dst[i].free = false;
    }
    if (s_nv12_work) {
        bk_frame_buffer_free(s_nv12_work);
        s_nv12_work = NULL;
    }
}

static void camera_preview_on(void)
{
#if !defined(CONFIG_PSRAM) || !CONFIG_PSRAM
    CAM_LOGE("camera preview needs CONFIG_PSRAM=y\r\n");
    return;
#else
    if (s_preview_running || s_cam.streaming) {
        CAM_LOGE("camera busy (preview/frame running?)\r\n");
        return;
    }
    bk_display_ctlr_handle_t dpu = xzh_display_handle_get();
    if (dpu == NULL) {
        CAM_LOGE("display not ready\r\n");
        return;
    }
    (void)dpu;

    /* 0. ping-pong RGB565 display buffers -- CODED slab (DPU reads it;
     *    UNCODED stays free for the 3-deep ISP ring). One NV12 work
     *    buffer holds the HPDMA crop for the GPU. */
    for (int i = 0; i < PREVIEW_DST_CNT; i++) {
        s_dst[i].addr = (uint8_t *)bk_frame_buffer_malloc(MEM_SLAB_HEAP_CODED,
                                                          PREVIEW_DST_SIZE);
        if (s_dst[i].addr == NULL) {
            CAM_LOGE("preview buffer %d malloc failed (%uB)\r\n", i,
                     (unsigned)PREVIEW_DST_SIZE);
            preview_dst_free_all();
            return;
        }
        os_memset(s_dst[i].addr, 0, PREVIEW_DST_SIZE);
        bk_dcache_clean_for_producer(s_dst[i].addr, PREVIEW_DST_SIZE);
        s_dst[i].free = true;
    }
    s_nv12_work = (uint8_t *)bk_frame_buffer_malloc(MEM_SLAB_HEAP_CODED,
                                                    PREVIEW_NV12_SIZE);
    if (s_nv12_work == NULL) {
        CAM_LOGE("preview nv12 work malloc failed (%uB)\r\n",
                 (unsigned)PREVIEW_NV12_SIZE);
        preview_dst_free_all();
        return;
    }

    s_ui_mode = 0;
    s_dma_out_w = PREVIEW_OUT;
    s_dma_out_h = PREVIEW_OUT;
    s_dma_crop_x = PREVIEW_CROP_X;
    s_dma_crop_y = 0;

    /* 0b. HPDMA 2D engine for the center crop */
    if (preview_dma_alloc(2) != BK_OK) {
        preview_dst_free_all();
        return;
    }
    if (preview_gpu_init() != BK_OK) {
        preview_dma_free();
        preview_dst_free_all();
        return;
    }

    /* 1. LVGL yields the video layer. Give DPU one vsync to drop the last
     *    RGB565 frame before CSI/ISP start; a VERBOSE dpu_flush log in that
     *    ISR used to stall MIPI bring-up for a full second. */
    lv_vendor_stop();
    rtos_delay_milliseconds(40);

    /* 2. camera stream up at 1280x720 (ISP input_crop is broken in the
     *    closed VSI lib, so the square crop happens in software) */
    if (camera_stream_open(PREVIEW_ISP_W, PREVIEW_ISP_H, PREVIEW_BUF_CNT) != BK_OK) {
        goto err;
    }

    /* 2b. hand the MP channel to this zero-copy consumer: without this the
     * channel reader thread keeps draining the same ring and races the
     * FRAME_DQBUF loop (frames rot in the unread read-queue -> flicker) */
    uint8_t ch = ISP_MP_CHN_ID;
    if (bk_isp_camera_ctlr_ioctl(s_cam.ctlr, BK_CAM_IOCTL_CHANNEL_ACQUIRE, &ch) != AVDK_ERR_OK) {
        CAM_LOGE("channel acquire failed\r\n");
        camera_stream_close();
        goto err;
    }

    /* 3. DPU stays RGB565 (GPU outputs VG_LITE_BGR565). */
    s_preview_stop = false;
    s_preview_running = true;
    bk_err_t err = rtos_create_thread(&s_preview_thread,
                                      5, "cam_prev",
                                      preview_task, 8192, NULL);
    if (err != BK_OK) {
        CAM_LOGE("preview task create failed: %d\r\n", err);
        s_preview_running = false;
        bk_isp_camera_ctlr_ioctl(s_cam.ctlr, BK_CAM_IOCTL_CHANNEL_RELEASE, &ch);
        camera_stream_close();
        goto err;
    }
    CAM_LOGI("preview on: ISP %ux%u -> HPDMA crop %ux%u -> GPU rot180 RGB565,\r\n"
             "'camera preview off' or KEY2 (GPIO28) to stop\r\n",
             PREVIEW_ISP_W, PREVIEW_ISP_H, PREVIEW_OUT, PREVIEW_OUT);
    preview_arm_key_exit();
    return;

err:
    lv_vendor_start();
    preview_gpu_deinit();
    preview_dma_free();
    preview_dst_free_all();
#endif /* CONFIG_PSRAM */
}

static void camera_preview_off(void)
{
    if (!s_preview_running && s_preview_thread == NULL) {
        CAM_LOGI("preview not running\r\n");
        return;
    }

    s_preview_stop = true;
    for (int i = 0; i < 50 && (s_preview_running || s_preview_thread != NULL); i++) {
        rtos_delay_milliseconds(20);    /* wait for task self-exit */
    }
    if (s_preview_running || s_preview_thread != NULL) {
        CAM_LOGE("preview task did not exit in time\r\n");
    }

    /* return the channel to the reader thread before tearing down */
    uint8_t ch = ISP_MP_CHN_ID;
    bk_isp_camera_ctlr_ioctl(s_cam.ctlr, BK_CAM_IOCTL_CHANNEL_RELEASE, &ch);
    camera_stream_close();

    /* CLI and UI preview both steal the DPU video layer (lv_vendor_stop). */
    preview_gpu_deinit();
    {
        bk_display_ctlr_handle_t dpu = xzh_display_handle_get();
        if (dpu) {
            bk_display_pixel_format_config_t back = {
                .format = BK_PIXEL_FORMAT_RGB565,
                .decompress = false,
            };
            BK_LOG_ON_ERR(bk_display_pixel_format_set(dpu, &back));
        }
        lv_vendor_start();
    }

    /* The DPU retires our ping-pong buffers via preview_flush_cb (also
     * when LVGL's first frames replace them); wait, then free. */
    for (int t = 0; t < 50; t++) {
        bool all_free = true;
        for (int i = 0; i < PREVIEW_DST_CNT; i++) {
            if (s_dst[i].addr && !s_dst[i].free) {
                all_free = false;
            }
        }
        if (all_free) {
            break;
        }
        rtos_delay_milliseconds(20);
    }
    preview_dst_free_all();
    preview_dma_free();
    s_ui_rgb = NULL;
    s_ui_strip = NULL;
    s_ui_last = NULL;
    s_ui_mode = 0;
    s_rec_mark = 0;
    s_vrec_hud = 0;
    CAM_LOGI("preview off\r\n");
}

static void preview_key_task(beken_thread_arg_t arg)
{
    uint32_t gen = (uint32_t)(uintptr_t)arg;
    uint8_t seen_high = 0;

    while (s_preview_key_gen == gen) {
        if (!s_preview_running) {
            rtos_delay_milliseconds(30);
            if (!s_preview_running || s_preview_key_gen != gen) {
                break;
            }
        }
        if (bk_gpio_get_input(GPIO_28)) {
            seen_high = 1;
        } else if (seen_high && s_preview_running && s_preview_key_gen == gen) {
            CAM_LOGI("preview: GPIO28 released, stopping\r\n");
            seen_high = 0;
            camera_preview_off();
            break;
        }
        rtos_delay_milliseconds(40);
    }
    if (s_preview_key_gen == gen) {
        s_preview_key_thread = NULL;
    }
    rtos_delete_thread(NULL);
}

static void preview_arm_key_exit(void)
{
    gpio_config_t cfg = {
        .io_mode = GPIO_INPUT_ENABLE,
        .pull_mode = GPIO_PULL_UP_EN,
        .func_mode = GPIO_SECOND_FUNC_DISABLE,
    };

    gpio_dev_unmap(GPIO_28);
    bk_gpio_set_config(GPIO_28, &cfg);
    s_preview_key_gen++;
    if (rtos_create_thread(&s_preview_key_thread, 5, "cam_key",
                           preview_key_task, 4096,
                           (beken_thread_arg_t)(uintptr_t)s_preview_key_gen) != BK_OK) {
        CAM_LOGE("preview key watch failed\r\n");
        s_preview_key_thread = NULL;
    }
}

static int camera_detect(void)
{
    bk_camera_bus_t *bus = NULL;
    bk_camera_sensor_handle_t sensor = NULL;
    int ok = -1;

    bk_camera_bus_config_t bus_config = CSI_CAM_BUS_I2C1_8BIT_2000TIMEOUT();
    bus_config.pin_scl = CAM_PIN_SCL;
    bus_config.pin_sda = CAM_PIN_SDA;
    bus_config.i2c_id = CAM_I2C_ID;
    bus_config.pin_xclk = CAM_PIN_XCLK;

    bk_camera_sensor_config_t sensor_config = {
        .pin_reset = CAM_PIN_RESET,
        .pin_pwdn = CAM_PIN_PWDN,
    };

    if (camera_rails_on() != BK_OK) {
        CAM_LOGE("rails on failed, abort detect\r\n");
        return -1;
    }

    bus = bk_camera_bus_new(&bus_config);
    if (bus == NULL) {
        CAM_LOGE("camera bus new failed\r\n");
        camera_rails_off();
        return -1;
    }
    if (bk_camera_bus_enable(bus) != AVDK_ERR_OK) {
        CAM_LOGE("camera bus enable failed\r\n");
        bk_camera_bus_delete(bus);
        camera_rails_off();
        return -1;
    }
    rtos_delay_milliseconds(50);

    sensor_config.bus = bus;
    sensor = bk_camera_sensor_auto_detect(&sensor_config, CSI_CAMERA_PORT);
    if (sensor == NULL) {
        CAM_LOGE("camera detect FAILED (no sensor answered on SCCB)\r\n");
    } else {
        CAM_LOGI("camera detect OK\r\n");
        bk_camera_sensor_destroy(sensor);
        ok = 0;
    }

    bk_camera_bus_disable(bus);
    bk_camera_bus_delete(bus);
    camera_rails_off();
    return ok;
}

static void cli_camera_cmd(char *pcWriteBuffer, int xWriteBufferLen, int argc, char **argv)
{
    (void)pcWriteBuffer;
    (void)xWriteBufferLen;

    if (argc == 2 && os_strcmp(argv[1], "probe") == 0) {
        camera_probe();
        return;
    }

    if (argc >= 2 && os_strcmp(argv[1], "frame") == 0) {
        int count = (argc >= 3) ? atoi(argv[2]) : 3;
        uint16_t out_w = (argc >= 5) ? (uint16_t)atoi(argv[3]) : 640;
        uint16_t out_h = (argc >= 5) ? (uint16_t)atoi(argv[4]) : 360;
        if (count < 1) {
            count = 1;
        }
        if (count > 50) {
            count = 50;
        }
        if (out_w == 0 || out_h == 0 || out_w > CAM_SENSOR_W || out_h > CAM_SENSOR_H
            || (out_w & 1) || (out_h & 1)) {
            CAM_LOGE("bad output size %ux%u (need even, <= %ux%u)\r\n",
                     out_w, out_h, CAM_SENSOR_W, CAM_SENSOR_H);
            return;
        }
        camera_frame(count, out_w, out_h);
        return;
    }

    if (argc == 3 && os_strcmp(argv[1], "preview") == 0) {
        if (os_strcmp(argv[2], "on") == 0) {
            camera_preview_on();
        } else if (os_strcmp(argv[2], "off") == 0) {
            camera_preview_off();
        } else {
            cli_camera_help();
        }
        return;
    }

    if (argc == 2 && os_strcmp(argv[1], "detect") == 0) {
        (void)camera_detect();
        return;
    }

    if (os_strcmp(argv[1], "power") == 0 && argc >= 3) {
        if (os_strcmp(argv[2], "on") == 0) {
            if (camera_rails_on() == BK_OK) {
                CAM_LOGI("camera LDOs ON - DVDD_1V8/AVDD_1V5 up (measure now)\r\n");
            } else {
                CAM_LOGE("camera power on FAILED - LDOs not up\r\n");
            }
            return;
        }
        if (os_strcmp(argv[2], "off") == 0) {
            camera_rails_off();
            CAM_LOGI("camera LDOs OFF\r\n");
            return;
        }
    }

    if (os_strcmp(argv[1], "xclk") == 0 && argc >= 3) {
        if (os_strcmp(argv[2], "on") == 0) {
            /* Static state for unhurried MCLK measurement at connector pin13:
             * rails up, XCLK held on, sensor out of power-down and reset. */
            if (camera_rails_on() != BK_OK) {
                CAM_LOGE("rails on failed, abort xclk on\r\n");
                return;
            }
            if (camera_csi_power_on() != BK_OK) {
                CAM_LOGE("csi power sequence failed, abort xclk on\r\n");
                camera_rails_off();
                return;
            }
            bk_err_t ret = bk_cis_auxs_clock_enable(24000000, CAM_PIN_XCLK, 1);
            CAM_LOGI("XCLK: bk_cis_auxs_clock_enable ret=%d (hw fixed 240M/10=24MHz)\r\n",
                     (int)ret);
            BK_LOG_ON_ERR(bk_gpio_enable_output(CAM_PIN_PWDN));
            BK_LOG_ON_ERR(bk_gpio_set_output_low(CAM_PIN_PWDN));
            BK_LOG_ON_ERR(bk_gpio_enable_output(CAM_PIN_RESET));
            BK_LOG_ON_ERR(bk_gpio_set_output_high(CAM_PIN_RESET));
            CAM_LOGI("XCLK held ON, PWDN=0 RST=1 - measure connector pin13 now\r\n");
            return;
        }
        if (os_strcmp(argv[2], "off") == 0) {
            BK_LOG_ON_ERR(bk_gpio_set_output_high(CAM_PIN_PWDN));
            camera_csi_power_off();
            camera_rails_off();
            CAM_LOGI("XCLK OFF, camera LDOs OFF\r\n");
            return;
        }
    }

    cli_camera_help();
}

#define CAMERA_CMD_CNT (sizeof(s_camera_commands) / sizeof(struct cli_command))
static const struct cli_command s_camera_commands[] = {
    {"camera", "ap_cmd camera detect|probe|frame [n] [w h]|power on|off|xclk on|off", cli_camera_cmd},
};


static bool s_nn_running;
static bool s_nn_held;
static bk_isp_camera_frame_info_t s_nn_info;

int cli_app_camera_nn_qbuf(void);

int cli_app_camera_nn_open(uint16_t w, uint16_t h)
{
    if (s_preview_running || s_cam.streaming || s_nn_running) {
        CAM_LOGE("camera busy\r\n");
        return -1;
    }
    if (w == 0 || h == 0 || (w & 1) || (h & 1) || w > CAM_SENSOR_W || h > CAM_SENSOR_H) {
        CAM_LOGE("bad nn size %ux%u\r\n", w, h);
        return -1;
    }
    if (camera_stream_open(w, h, 3) != BK_OK) {
        return -1;
    }
    uint8_t ch = ISP_MP_CHN_ID;
    if (bk_isp_camera_ctlr_ioctl(s_cam.ctlr, BK_CAM_IOCTL_CHANNEL_ACQUIRE, &ch) != AVDK_ERR_OK) {
        CAM_LOGE("nn channel acquire failed\r\n");
        camera_stream_close();
        return -1;
    }
    s_nn_running = true;
    s_nn_held = false;
    os_memset(&s_nn_info, 0, sizeof(s_nn_info));
    CAM_LOGI("nn stream %ux%u NV12\r\n", w, h);
    return 0;
}

int cli_app_camera_nn_close(void)
{
    if (s_nn_held) {
        (void)cli_app_camera_nn_qbuf();
    }
    if (s_nn_running && s_cam.ctlr) {
        uint8_t ch = ISP_MP_CHN_ID;
        bk_isp_camera_ctlr_ioctl(s_cam.ctlr, BK_CAM_IOCTL_CHANNEL_RELEASE, &ch);
    }
    if (s_nn_running || s_cam.streaming) {
        camera_stream_close();
    }
    s_nn_running = false;
    s_nn_held = false;
    return 0;
}

int cli_app_camera_nn_pop(uint8_t **nv12, uint32_t timeout_ms)
{
    if (!s_nn_running || s_cam.ctlr == NULL || nv12 == NULL) {
        return -1;
    }
    if (s_nn_held) {
        (void)cli_app_camera_nn_qbuf();
    }
    os_memset(&s_nn_info, 0, sizeof(s_nn_info));
    s_nn_info.channel = ISP_MP_CHN_ID;
    s_nn_info.port_id = BK_ISP_CAMERA_INVALID_PORT_ID;
    s_nn_info.timeout = timeout_ms;
    if (bk_isp_camera_ctlr_ioctl(s_cam.ctlr, BK_CAM_IOCTL_FRAME_POP, &s_nn_info) != AVDK_ERR_OK) {
        return -1;
    }
    s_nn_held = true;
    *nv12 = (uint8_t *)(uintptr_t)s_nn_info.frame_addr;
    return 0;
}

int cli_app_camera_nn_qbuf(void)
{
    if (!s_nn_held || s_cam.ctlr == NULL) {
        return 0;
    }
    (void)bk_isp_camera_ctlr_ioctl(s_cam.ctlr, BK_CAM_IOCTL_FRAME_QBUF, &s_nn_info);
    s_nn_held = false;
    return 0;
}

static void camera_ui_task(beken_thread_arg_t arg)
{
    uint32_t n_pop_ok = 0;
    uint32_t n_pop_fail = 0;
    uint32_t n_dma_fail = 0;
    uint32_t n_gpu_fail = 0;
    uint32_t n_flush = 0;
    uint32_t n_loop = 0;
    uint32_t acc_gpu = 0;

    (void)arg;
    while (!s_preview_stop) {
        int slot = -1;
        int i;
        bk_isp_camera_frame_info_t info = {
            .channel = ISP_MP_CHN_ID,
            .port_id = BK_ISP_CAMERA_INVALID_PORT_ID,
            .timeout = 200,
        };
        avdk_err_t r;

        if (s_ui_freeze) {
            preview_drop_isp_frame();
            rtos_delay_milliseconds(10);
            continue;
        }
        for (i = 0; i < PREVIEW_DST_CNT; i++) {
            if (s_dst[i].free) {
                s_dst[i].free = false;
                slot = i;
                break;
            }
        }
        if (slot < 0) {
            preview_drop_isp_frame();
            rtos_delay_milliseconds(2);
            continue;
        }
        r = bk_isp_camera_ctlr_ioctl(s_cam.ctlr, BK_CAM_IOCTL_FRAME_POP, &info);
        if (r != AVDK_ERR_OK) {
            n_pop_fail++;
            s_dst[slot].free = true;
            goto stat;
        }
        n_pop_ok++;
        if (preview_crop_center_dma(info.frame_addr, s_nv12_work) != BK_OK) {
            (void)bk_isp_camera_ctlr_ioctl(s_cam.ctlr, BK_CAM_IOCTL_FRAME_QBUF, &info);
            s_dst[slot].free = true;
            n_dma_fail++;
            goto stat;
        }
        {
            int src_y = preview_y_avg((const uint8_t *)(uintptr_t)info.frame_addr,
                                      PREVIEW_ISP_W * PREVIEW_ISP_H);
            int dst_y = preview_y_avg(s_nv12_work,
                                      (uint32_t)PREVIEW_OUT * PREVIEW_OUT);

            if (dst_y < 24 && src_y > 28) {
                preview_cpu_crop(info.frame_addr, s_nv12_work);
                if (n_loop == 0) {
                    CAM_LOGI("HPDMA dest black (srcY=%d dstY=%d), CPU crop\r\n",
                             src_y, dst_y);
                }
            } else if (n_flush < 3) {
                CAM_LOGI("frame Y src=%d dst=%d\r\n", src_y, dst_y);
            }
        }
        {
            uint32_t t_gpu = rtos_get_time();

            if (preview_gpu_rot180(s_nv12_work, s_dst[slot].addr) != BK_OK) {
                (void)bk_isp_camera_ctlr_ioctl(s_cam.ctlr, BK_CAM_IOCTL_FRAME_QBUF, &info);
                s_dst[slot].free = true;
                n_gpu_fail++;
                goto stat;
            }
            acc_gpu += rtos_get_time() - t_gpu;
        }
        preview_stamp_strip(s_dst[slot].addr);
        preview_stamp_rec_mark(s_dst[slot].addr);
        (void)bk_isp_camera_ctlr_ioctl(s_cam.ctlr, BK_CAM_IOCTL_FRAME_QBUF, &info);
        {
            bk_display_ctlr_handle_t dpu = xzh_display_handle_get();

            if (dpu == NULL ||
                bk_display_flush(dpu, s_dst[slot].addr, preview_flush_cb) != AVDK_ERR_OK) {
                s_dst[slot].free = true;
                goto stat;
            }
        }
        s_ui_last = s_dst[slot].addr;
        s_ui_seq++;
        n_flush++;
stat:
        if (++n_loop >= 30) {
            CAM_LOGI("ui 30: pop_ok=%u pop_fail=%u dma_fail=%u gpu_fail=%u gpu=%ums flush=%u\r\n",
                     (unsigned)n_pop_ok, (unsigned)n_pop_fail,
                     (unsigned)n_dma_fail, (unsigned)n_gpu_fail,
                     (unsigned)acc_gpu, (unsigned)n_flush);
            n_pop_ok = n_pop_fail = n_dma_fail = n_gpu_fail = n_flush = n_loop = 0;
            acc_gpu = 0;
        }
    }
    s_preview_thread = NULL;
    s_preview_running = false;
    rtos_delete_thread(NULL);
}

static void camera_ui_on(uint16_t *rgb, uint16_t w, uint16_t h)
{
#if !defined(CONFIG_PSRAM) || !CONFIG_PSRAM
    (void)rgb;
    (void)w;
    (void)h;
    CAM_LOGE("camera preview needs CONFIG_PSRAM=y\r\n");
    return;
#else
    bk_display_ctlr_handle_t dpu;
    uint8_t ch;
    int i;

    if (s_preview_running || s_cam.streaming) {
        CAM_LOGE("camera busy (preview/frame running?)\r\n");
        return;
    }
    if (rgb == NULL || w != PREVIEW_UI_W || h != PREVIEW_UI_H || (w & 1) || (h & 1)) {
        CAM_LOGE("bad ui size %ux%u\r\n", w, h);
        return;
    }
    dpu = xzh_display_handle_get();
    if (dpu == NULL) {
        CAM_LOGE("display not ready\r\n");
        return;
    }
    (void)dpu;
    for (i = 0; i < PREVIEW_DST_CNT; i++) {
        s_dst[i].addr = (uint8_t *)bk_frame_buffer_malloc(MEM_SLAB_HEAP_CODED,
                                                          PREVIEW_DST_SIZE);
        if (s_dst[i].addr == NULL) {
            CAM_LOGE("ui dst %d malloc failed\r\n", i);
            preview_dst_free_all();
            return;
        }
        os_memset(s_dst[i].addr, 0, PREVIEW_DST_SIZE);
        bk_dcache_clean_for_producer(s_dst[i].addr, PREVIEW_DST_SIZE);
        s_dst[i].free = true;
    }
    s_nv12_work = (uint8_t *)bk_frame_buffer_malloc(MEM_SLAB_HEAP_CODED,
                                                    PREVIEW_NV12_SIZE);
    if (s_nv12_work == NULL) {
        CAM_LOGE("ui nv12 work malloc failed\r\n");
        preview_dst_free_all();
        return;
    }
    /* Identical HPDMA crop to CLI preview (720x720, UV packed after Y). */
    s_dma_out_w = PREVIEW_OUT;
    s_dma_out_h = PREVIEW_OUT;
    s_dma_crop_x = PREVIEW_CROP_X;
    s_dma_crop_y = 0;
    if (preview_dma_alloc(2) != BK_OK) {
        preview_dst_free_all();
        return;
    }
    if (preview_gpu_init() != BK_OK) {
        preview_dma_free();
        preview_dst_free_all();
        return;
    }

    /* Caller must already have stopped LVGL (cannot lv_vendor_stop here:
     * xzh_cam_open runs on the LVGL thread). */
    if (camera_stream_open(PREVIEW_ISP_W, PREVIEW_ISP_H, PREVIEW_BUF_CNT) != BK_OK) {
        goto err;
    }
    ch = ISP_MP_CHN_ID;
    if (bk_isp_camera_ctlr_ioctl(s_cam.ctlr, BK_CAM_IOCTL_CHANNEL_ACQUIRE, &ch) != AVDK_ERR_OK) {
        CAM_LOGE("channel acquire failed\r\n");
        camera_stream_close();
        goto err;
    }
    (void)preview_wait_first_frame();

    s_ui_rgb = rgb;
    s_ui_w = w;
    s_ui_h = h;
    s_ui_freeze = 0;
    s_rec_mark = 0;
    s_vrec_hud = 0;
    s_ui_seq = 0;
    s_ui_last = NULL;
    s_ui_mode = 1;
    s_preview_stop = false;
    s_preview_running = true;
    if (rtos_create_thread(&s_preview_thread, 5, "cam_ui",
                           camera_ui_task, 8192, NULL) != BK_OK) {
        CAM_LOGE("ui task create failed\r\n");
        s_preview_running = false;
        s_ui_mode = 0;
        bk_isp_camera_ctlr_ioctl(s_cam.ctlr, BK_CAM_IOCTL_CHANNEL_RELEASE, &ch);
        camera_stream_close();
        goto err;
    }
    CAM_LOGI("ui preview on: HPDMA crop + GPU rot180 RGB565 + strip, ISP %ux%u\r\n",
             w, h);
    return;

err:
    lv_vendor_start();
    preview_gpu_deinit();
    preview_dma_free();
    preview_dst_free_all();
    s_ui_rgb = NULL;
    s_ui_mode = 0;
#endif
}

int cli_app_camera_ui_start(uint16_t *rgb565, uint16_t w, uint16_t h)
{
    camera_ui_on(rgb565, w, h);
    return s_preview_running ? 0 : -1;
}

int cli_app_camera_ui_stop(void)
{
    camera_preview_off();
    return 0;
}

void cli_app_camera_ui_set_strip(const uint8_t *nv12, uint32_t bytes)
{
    if (nv12 == NULL || bytes < (uint32_t)PREVIEW_OUT * PREVIEW_STRIP_H * 3 / 2) {
        s_ui_strip = NULL;
        return;
    }
    s_ui_strip = nv12;
}

void cli_app_camera_ui_freeze(int freeze)
{
    s_ui_freeze = freeze ? 1 : 0;
}

uint32_t cli_app_camera_ui_seq(void)
{
    return s_ui_seq;
}

int cli_app_camera_ui_grab_rgb(uint16_t *dst, uint16_t w, uint16_t h)
{
    uint8_t *src = s_ui_last;

    if (dst == NULL || w != PREVIEW_UI_W || h != PREVIEW_UI_H || src == NULL) {
        return -1;
    }
    bk_dcache_invalidate_for_consumer(src, PREVIEW_DST_SIZE);
    os_memcpy(dst, src, (uint32_t)w * (uint32_t)h * 2U);
    return 0;
}

void cli_app_camera_ui_set_rec_mark(int on)
{
    s_rec_mark = on ? 1 : 0;
    if (on) {
        s_rec_t0 = rtos_get_time();
    }
}

void cli_app_camera_ui_set_vrec_hud(int on)
{
    s_vrec_hud = on ? 1 : 0;
}

int cli_app_camera_ui_grab_rgb_full(uint16_t *dst, uint16_t w, uint16_t h)
{
    uint8_t *src = s_ui_last;

    if (dst == NULL || w != PREVIEW_OUT || h != PREVIEW_OUT || src == NULL) {
        return -1;
    }
    bk_dcache_invalidate_for_consumer(src, PREVIEW_DST_SIZE);
    os_memcpy(dst, src, PREVIEW_DST_SIZE);
    return 0;
}

int cli_app_camera_preview_on(void)
{
    camera_preview_on();
    return s_preview_running ? 0 : -1;
}

int cli_app_camera_preview_off(void)
{
    camera_preview_off();
    return 0;
}

bool cli_app_camera_preview_running(void)
{
    return s_preview_running;
}

int cli_app_camera_detect(void)
{
    return camera_detect();
}

#endif /* CONFIG_BK_CAMERA && CONFIG_CSI_CAMERA */

int cli_app_camera_init(void)
{
#if (CONFIG_BK_CAMERA && CONFIG_CSI_CAMERA)
    return cli_register_commands(s_camera_commands, CAMERA_CMD_CNT);
#else
    return 0;
#endif
}

#if !(CONFIG_BK_CAMERA && CONFIG_CSI_CAMERA)
int cli_app_camera_preview_on(void)
{
    return -1;
}

int cli_app_camera_preview_off(void)
{
    return 0;
}

bool cli_app_camera_preview_running(void)
{
    return false;
}

int cli_app_camera_nn_open(uint16_t w, uint16_t h)
{
    (void)w;
    (void)h;
    return -1;
}

int cli_app_camera_nn_close(void)
{
    return 0;
}

int cli_app_camera_nn_pop(uint8_t **nv12, uint32_t timeout_ms)
{
    (void)nv12;
    (void)timeout_ms;
    return -1;
}

int cli_app_camera_nn_qbuf(void)
{
    return 0;
}

int cli_app_camera_detect(void)
{
    return -1;
}

int cli_app_camera_ui_start(uint16_t *rgb565, uint16_t w, uint16_t h)
{
    (void)rgb565;
    (void)w;
    (void)h;
    return -1;
}

int cli_app_camera_ui_stop(void)
{
    return 0;
}

void cli_app_camera_ui_set_strip(const uint8_t *nv12, uint32_t bytes)
{
    (void)nv12;
    (void)bytes;
}

void cli_app_camera_ui_freeze(int freeze)
{
    (void)freeze;
}

uint32_t cli_app_camera_ui_seq(void)
{
    return 0;
}

int cli_app_camera_ui_grab_rgb(uint16_t *dst, uint16_t w, uint16_t h)
{
    (void)dst;
    (void)w;
    (void)h;
    return -1;
}

void cli_app_camera_ui_set_rec_mark(int on)
{
    (void)on;
}

void cli_app_camera_ui_set_vrec_hud(int on)
{
    (void)on;
}

int cli_app_camera_ui_grab_rgb_full(uint16_t *dst, uint16_t w, uint16_t h)
{
    (void)dst;
    (void)w;
    (void)h;
    return -1;
}
#endif
