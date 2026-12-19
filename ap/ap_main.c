/*
 * xingzhi-ai-395: BK7259 + LVGL v9 + NV3051F 3.95" 720x720 MIPI round LCD + GT911 TP
 *
 * Display bring-up ported from the ESP32-P4 reference project
 * (xingzhi-ai-395, metalio-claw-4 board) onto the BK7259 bk_display_* stack.
 * Flow mirrors projects/lvgl/benchmark_v9/ap/ap_main.c.
 *
 * Board pins (小智AI语音对话开发板-BK7259-AI-3.95寸-V1.0):
 *   LCD_RST  = GPIO5      (panel hard reset, active low)
 *   LCD_BL   = GPIO7      (backlight enable, PWM-capable)
 *   TP_RST   = GPIO29     (GT911)
 *   TP_INT   = GPIO30     (GT911, active low)
 *   TP I2C   = SDA GPIO46 / SCL GPIO45 (software I2C, bus IIC1 on schematic)
 *   MIPI DSI = 2 data lanes, 720x720@60fps
 */
#include "bk_private/bk_init.h"
#include <components/system.h>
#include <os/os.h>
#include <components/shell_task.h>
#include "cli.h"
#include "components/media_types.h"
#if CONFIG_LVGL
#include "lvgl.h"
#include "lv_vendor.h"
#endif
#include "driver/drv_tp.h"
#include "media_service.h"
#include <components/bk_frame_buffer.h>
#include <common/avdk_pixel_types.h>
#include <components/bk_display.h>          /* umbrella: bus + panel + display ctlr */
#include "panel/lcd_mipi_nv3051f_720x720.h"
#include <driver/gpio.h>
#include "gpio_driver.h"
#include "xzh_factory.h"
#include "xzh_home.h"
#include "xzh_net.h"
#include "xzh_xiaozhi.h"
#include "xzh_font.h"
#include "xzh_set.h"
#include "xzh_boot.h"
#include "xzh_mon.h"
#include "xzh_pwr.h"
#if CONFIG_XIAOZHI_BQ27220
#include "bq27220_app.h"
#endif
#include "cx25601n.h"

#define TAG "xzh395"

#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGW(...) BK_LOGW(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)
#define LOGD(...) BK_LOGD(TAG, ##__VA_ARGS__)

extern void user_app_main(void);
extern void rtos_set_user_app_entry(beken_thread_function_t entry);
extern int cli_app_modem_init(void);
extern int cli_app_camera_init(void);
extern int cli_app_btgpio_init(void);
extern int cli_app_storage_init(void);
extern int cli_app_audio_init(void);
extern int xzh_face_cli_init(void);
extern int cli_app_bq27220_init(void);

/*
 * Same LDO enable sequence as benchmark_v9: powers the analog domain used by
 * the MIPI DSI PHY. Chip-level, required before the DSI link comes up.
 */
#define SYS_ANA_REG_BASE    (0x44010000)
#define LDO_ANA_REG         (0x69)

static void bk_lodoen_enable(void)
{
    uint32_t reg = REG_READ(SYS_ANA_REG_BASE + LDO_ANA_REG * 4);
    reg |= (0xF << 28) | (0x2 << 23) | (0x7 << 19) | (0x7 << 15);
    reg &= ~(0xF << 11);
    reg |= (0x8 << 11);
    REG_WRITE(SYS_ANA_REG_BASE + LDO_ANA_REG * 4, reg);
}

/* Board pins (from schematic, see file header) */
#define BOARD_LCD_RST_PIN       GPIO_5
/* GPIO51 = PU2 (XC6220) enable -> SX_3V3 rail powering the LCD module +
 * GT911 + camera + sensors. Active high ("GPIO51：1为开，0为关").
 * Without this rail the panel ignores every DSI command (black screen)
 * and the GT911 does not ACK on I2C ("read product id reg fail"). */
#define BOARD_LCD_PWR_EN_PIN    GPIO_51

typedef struct
{
    uint8_t enable;
    bk_display_ctlr_handle_t dpu_ctlr_handle;
    bk_display_bus_handle_t dis_bus_handle;
    bk_avdk_lcd_panel_handle_t panel_handle;
} display_ctx_t;

static display_ctx_t *g_disp_ctx = NULL;

/* Exposed for the camera preview CLI (video layer format switch + flush). */
bk_display_ctlr_handle_t xzh_display_handle_get(void)
{
    return g_disp_ctx ? g_disp_ctx->dpu_ctlr_handle : NULL;
}

bk_avdk_lcd_panel_handle_t xzh_display_panel_get(void)
{
    return g_disp_ctx ? g_disp_ctx->panel_handle : NULL;
}

static void bk_xzh_flush_cb(void *args, void *frame_buffer, int (*cb)(void *args))
{
    bk_display_flush(args, frame_buffer, cb);
}

#if CONFIG_LVGL
static void xzh_ui_init(void)
{
    xzh_set_boot();
    xzh_home_ui_init();
}

/* I2C + saved WiFi/PPP only. The 5 MB TTF stays off this path so it
 * cannot steal PSRAM from H264/GPU while the boot clip owns the DPU. */
static void boot_prep(beken_thread_arg_t arg)
{
    beken_semaphore_t *done = (beken_semaphore_t *)arg;

    xzh_net_boot_apply();
#if CONFIG_XIAOZHI_BQ27220
    (void)bq27220_init();
#endif
    (void)cx25601n_init();
    if (done != NULL) {
        rtos_set_semaphore(done);
    }
    rtos_delete_thread(NULL);
}

static void boot_prep_inline(void)
{
    xzh_net_boot_apply();
#if CONFIG_XIAOZHI_BQ27220
    (void)bq27220_init();
#endif
    (void)cx25601n_init();
}

static void font_apply_async(void *p)
{
    (void)p;
    if (xzh_font_using_ttf()) {
        xzh_home_reload();
    }
}

static void font_thread(void *arg)
{
    (void)arg;
    xzh_font_load();
    if (xzh_font_using_ttf()) {
        (void)lv_async_call(font_apply_async, NULL);
    }
    rtos_delete_thread(NULL);
}

#endif /* CONFIG_LVGL */

static bk_err_t lvgl_app_xzh_init(void)
{
    bk_err_t ret = BK_OK;
    lv_vnd_config_t lv_vnd_config = {0};
    uint32_t frame_buffer_size = 0;

    /* Bring up the screen module power rail FIRST: the panel needs VDD
     * before the reset pulse / init sequence in bk_display_init(), and
     * the GT911 needs it before drv_tp_open() probes the I2C bus. */
    gpio_dev_unmap(BOARD_LCD_PWR_EN_PIN);
    BK_LOG_ON_ERR(bk_gpio_enable_output(BOARD_LCD_PWR_EN_PIN));
    bk_gpio_set_output_high(BOARD_LCD_PWR_EN_PIN);
    rtos_delay_milliseconds(50);   /* let the rail settle before reset */

    g_disp_ctx = os_malloc(sizeof(display_ctx_t));
    if (g_disp_ctx == NULL) {
        LOGE("Failed to allocate display context\n");
        return BK_FAIL;
    }
    os_memset(g_disp_ctx, 0, sizeof(display_ctx_t));

    bk_display_dpu_config_t dpu_config =
    {
        .video.enable = true,
        .video.decompress = false,
        .video.format = BK_PIXEL_FORMAT_RGB565,
    };

    /* Panel hard reset on GPIO5 (reference board used GPIO3 on ESP32-P4) */
    const bk_lcd_panel_config_t panel_config =
    {
        .reset_pin = BOARD_LCD_RST_PIN,
    };

#define WIDTH   (720)
#define HEIGHT  (720)

    // Create DSI bus
    AVDK_GOTO_ON_ERROR(bk_display_dsi_bus_new(&g_disp_ctx->dis_bus_handle, NULL), err, TAG, "display dsi bus new err\n");
    AVDK_GOTO_ON_ERROR(bk_lcd_mipi_panel_new(g_disp_ctx->dis_bus_handle, &panel_config, &lcd_device_nv3051f_mipi_720x720, &g_disp_ctx->panel_handle),
                       err, TAG, "create panel err\n");

    dpu_config.video.disp_x = 0;
    dpu_config.video.disp_y = 0;
    dpu_config.video.disp_w = lcd_device_nv3051f_mipi_720x720.timing.h_size;
    dpu_config.video.disp_h = lcd_device_nv3051f_mipi_720x720.timing.v_size;

    AVDK_GOTO_ON_ERROR(bk_display_dpu_ctlr_new(&g_disp_ctx->dpu_ctlr_handle, g_disp_ctx->panel_handle, &dpu_config), err, TAG, "display dpu ctlr new err\n");
    AVDK_GOTO_ON_ERROR(bk_display_init(g_disp_ctx->dpu_ctlr_handle), err, TAG, "display init err\n");
    AVDK_GOTO_ON_ERROR(bk_display_open(g_disp_ctx->dpu_ctlr_handle), err, TAG, "display open err\n");

    /* GPIO7 LCD_BL: PWM 25 kHz, start at 100% until settings apply. */
    xzh_set_bl_init();

    lv_vnd_config.width = WIDTH;
    lv_vnd_config.height = HEIGHT;
    lv_vnd_config.render_mode = RENDER_PARTIAL_MODE;
    if (lv_vnd_config.render_mode == RENDER_PARTIAL_MODE) {
        lv_vnd_config.draw_pixel_size = WIDTH * 128 * sizeof(bk_color_t);
    }
    lv_vnd_config.rotation = ROTATE_NONE;
    lv_vnd_config.disp_width = WIDTH;
    lv_vnd_config.disp_height = HEIGHT;
    lv_vnd_config.output_compress = false;

    frame_buffer_size = lv_vnd_config.disp_width * lv_vnd_config.disp_height * sizeof(bk_color_t);

    for (int i = 0; i < CONFIG_LVGL_FRAME_BUFFER_NUM; i++) {
        if (i % 2) {
            lv_vnd_config.frame_buffer[i] = bk_frame_buffer_malloc(MEM_SLAB_HEAP_UNCODED, frame_buffer_size);
        } else {
            lv_vnd_config.frame_buffer[i] = bk_frame_buffer_malloc(MEM_SLAB_HEAP_CODED, frame_buffer_size);
        }
    }
    lv_vnd_config.args = g_disp_ctx->dpu_ctlr_handle;
    lv_vnd_config.flush_cb = bk_xzh_flush_cb;

    lv_vendor_init(&lv_vnd_config);

#if (CONFIG_TP)
    drv_tp_open(lv_vnd_config.width, lv_vnd_config.height, TP_MIRROR_NONE);
#endif

    /* Clip first so SD is not shared with the 5 MB TTF. Prep is I2C/net
     * only. Icons decode after H264 frees its slabs. TTF loads after
     * LVGL is on screen, then home_reload swaps in Chinese. */
    (void)cli_app_storage_ensure_mounted();
    {
        beken_semaphore_t prep_done;
        beken_thread_t th = NULL;
        int sem_ok = (rtos_init_semaphore(&prep_done, 1) == BK_OK);
        int spawned = 0;

        if (sem_ok &&
            rtos_create_psram_thread(&th, 5, "xzh_bprep", boot_prep,
                                     8192, &prep_done) == BK_OK) {
            spawned = 1;
        }
        (void)xzh_boot_play();
        if (spawned) {
            rtos_get_semaphore(&prep_done, BEKEN_WAIT_FOREVER);
        } else {
            boot_prep_inline();
        }
        if (sem_ok) {
            rtos_deinit_semaphore(&prep_done);
        }
    }
    /* One full RGB565 frame, so the layer is no longer the compressed
     * video buffer when LVGL starts sending 128-line strips. The buffer
     * belongs to LVGL, so the free callback stays NULL. */
    if (g_disp_ctx->dpu_ctlr_handle != NULL && lv_vnd_config.frame_buffer[0] != NULL) {
        os_memset(lv_vnd_config.frame_buffer[0], 0, frame_buffer_size);
        if (bk_display_flush(g_disp_ctx->dpu_ctlr_handle,
                             lv_vnd_config.frame_buffer[0], NULL) == AVDK_ERR_OK) {
            rtos_delay_milliseconds(40);
        }
    }
    xzh_home_prepare();

    lv_vendor_disp_lock();
    xzh_ui_init();
    lv_vendor_disp_unlock();

    lv_vendor_start();
    rtos_delay_milliseconds(50);
    xzh_set_apply_bri();
    {
        beken_thread_t font_th = NULL;

        if (rtos_create_psram_thread(&font_th, 4, "xzh_font", font_thread,
                                     16384, NULL) != BK_OK) {
            xzh_font_load();
            if (xzh_font_using_ttf()) {
                lv_vendor_disp_lock();
                xzh_home_reload();
                lv_vendor_disp_unlock();
            }
        }
    }
    xzh_xiaozhi_boot();
    xzh_mon_start();
    xzh_pwr_start();
    /* Factory UI stays in the tree for the bring-up buttons, but it is not
     * the boot screen. Its worker also starts USB MSC, which unmounts the
     * card the home icons are read from. */

    return BK_OK;

err:
    // Handle error and release allocated resources
    if (g_disp_ctx) {
        if (g_disp_ctx->dpu_ctlr_handle) {
            bk_display_deinit(g_disp_ctx->dpu_ctlr_handle);
            bk_display_delete(g_disp_ctx->dpu_ctlr_handle);
            g_disp_ctx->dpu_ctlr_handle = NULL;
        }

        if (g_disp_ctx->panel_handle) {
            bk_lcd_panel_delete(g_disp_ctx->panel_handle);
            g_disp_ctx->panel_handle = NULL;
        }

        if (g_disp_ctx->dis_bus_handle) {
            bk_display_bus_delete(g_disp_ctx->dis_bus_handle);
            g_disp_ctx->dis_bus_handle = NULL;
        }

        os_free(g_disp_ctx);
        g_disp_ctx = NULL;
    }

    return ret;
}

/* ------------------------------------------------------------------ */
/* Diagnostic CLI: read the panel ID over DSI (RDDID 0x04).            */
/*   - valid id  -> panel is alive, issue is video path/config         */
/*   - failure   -> panel not powered / not responding (check VDD rail)*/
/* ------------------------------------------------------------------ */
void cli_xzh_id_cmd(char *pcWriteBuffer, int xWriteBufferLen, int argc, char **argv)
{
    uint32_t id = 0;
    bk_err_t ret;

    (void)pcWriteBuffer;
    (void)xWriteBufferLen;
    (void)argc;
    (void)argv;

    if (g_disp_ctx == NULL || g_disp_ctx->panel_handle == NULL) {
        os_printf("xzh: display not ready\r\n");
        return;
    }
    ret = bk_lcd_panel_read_id(g_disp_ctx->panel_handle, &id);
    if (ret == BK_OK) {
        os_printf("xzh: panel id = 0x%06x\r\n", (unsigned)id);
    } else {
        os_printf("xzh: panel read id failed, ret=%d\r\n", ret);
    }
}

static const struct cli_command s_xzh_commands[] =
{
    {"xzh_id", "read NV3051F panel id via DSI", cli_xzh_id_cmd},
};

static int cli_xzh_init(void)
{
    return cli_register_commands(s_xzh_commands, sizeof(s_xzh_commands) / sizeof(s_xzh_commands[0]));
}

int main(void)
{
    bk_init();

    media_service_init();

    bk_lodoen_enable();

    bk_frame_buffer_init();

    cli_xzh_init();
    cli_app_modem_init();
    cli_app_camera_init();
    cli_app_btgpio_init();
    cli_app_storage_init();
    cli_app_audio_init();
    xzh_face_cli_init();
#if CONFIG_XIAOZHI_BQ27220
    cli_app_bq27220_init();
#endif

    lvgl_app_xzh_init();

    return 0;
}
