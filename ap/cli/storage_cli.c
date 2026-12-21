/*
 * SD card (FatFS via VFS) + virtual U-disk (USB device MSC) CLI for
 * xingzhi-ai-395 (BK7259).
 *
 * Hardware (小智AI语音对话开发板-BK7259-AI-3.95寸-V1.0 schematic):
 *   TF cage  -> BK7259 SDIO1 = GPIO14(CLK) 15(CMD) 16(D0) 17(D1) 18(D2) 19(D3),
 *               4-bit mode -> CONFIG_SDCARD_HOST_ID=1.
 *   SD power -> SD1_VDD rail gated by the BH1098 BT-audio chip's P5 pin,
 *               driven over the UART2 expander protocol (bt_gpio_ext.c)
 *               -- NOT a BK GPIO, so the SDK's CONFIG_SDCARD_POWER_GPIO_CTRL
 *               path stays off. Schematic note says "P5：1为开，0为关" but
 *               empirically VDD is up when P5=0 (see bt_gpio_ext.h).
 *   Type-C   -> CH334P hub (always). CH340 console is a hub downstream
 *               port; BK7259 USB_DP/USB_DN (GPIO12/13 PHY) is another
 *               (CH334 DM2/DP2). Virtual U-disk enumerates *beside* the
 *               console -- do NOT flip BH1098 P17 / FSW7227 for MSC.
 *
 * Mutual exclusion (xiaozhi reference board_usb_switch.c): the FatFS VFS
 * mount and the USB MSC layer both own the SDIO controller. `msc on`
 * unmounts FatFS first; `sd mount` refuses while MSC is up.
 *
 * Usage:
 *   ap_cmd sd mount|umount|mkfs|ls [path]|cat <file>|write <file> <text>|
 *           rm <file>|power on|off|info
 *   ap_cmd msc on|off
 *   (named "msc", NOT "usb": the SDK's cli_usb.c already owns "usb")
 */
#include <stdlib.h>
#include <stdbool.h>
#include <os/os.h>
#include <os/str.h>
#include <os/mem.h>
#include "cli.h"
#include <components/log.h>
#include <common/bk_err.h>
#include <driver/gpio.h>
#include "gpio_driver.h"
#include <driver/sd_card.h>
#include <driver/sdio_host.h>
#include <soc/soc.h>

#include "bt_gpio_ext.h"

#if (CONFIG_FATFS && CONFIG_SDCARD)
#include <fcntl.h>
#include "bk_posix.h"
#include "bk_partition.h"
#include <sys/stat.h>
#include <sys/types.h>

#define TAG "storage"

#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGW(...) BK_LOGW(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)

#define SD_MOUNT_PATH      VFS_SD_0_PATITION_0   /* "/sd0" */
#define SD_POWER_SETTLE_MS 50
#define LS_MAX_DEPTH       2
#define RW_CHUNK           512

/* The BH1098 BT-audio chip (which hosts the expander) is powered from the
 * GPIO47 shared rail ("1为开"; usr_gpio_cfg.h default = output-low). It
 * must come up BEFORE any expander transaction; after power it needs
 * ~1-2s to boot, covered by the PING retry loop. */
#define BH1098_RAIL_GPIO   GPIO_47
#define BH1098_PING_TRIES  10

static bool s_bh1098_rail_up = false;
static bool s_sd_powered = false;
static bool s_sd_mounted = false;

#if CONFIG_USBD_MSC
#include "bk_cherryusb_adapter.h"
extern int msc_storage_init(void);
extern int msc_storage_deinit(void);
static bool s_usb_msc_up = false;
static bool s_usb_msc_inited = false;
#define USB_REENUMERATION_DELAY_MS 100u
#endif

/* Bring up the BH1098 (GPIO47 rail + UART2 + PING until it boots).
 * Idempotent once the link is proven alive. */
static bool bh1098_link_up(void)
{
    if (s_bh1098_rail_up) {
        return true;
    }
    /* 1. shared rail on */
    BK_LOG_ON_ERR(bk_gpio_enable_output(BH1098_RAIL_GPIO));
    BK_LOG_ON_ERR(bk_gpio_set_output_high(BH1098_RAIL_GPIO));

    /* 2. UART2 link + wait for BT chip boot */
    bt_gpio_ext_init();
    bool link = false;
    for (int i = 0; i < BH1098_PING_TRIES; i++) {
        if (bt_gpio_ext_ping() == BK_OK) {
            link = true;
            break;
        }
        rtos_delay_milliseconds(100);
    }
    if (!link) {
        LOGE("BH1098 not answering UART2 (GPIO47 rail? wiring?)\r\n");
        return false;
    }
    LOGI("BH1098 link up (GPIO47 rail on)\r\n");
    /* Console insurance: the dongle drives P17 (Type-C mux SEL) to ~2V at
     * boot, dropping the console -- put the mux back on the console path
     * immediately, before anything else (e.g. SD power inrush) happens.
     * NOTE: empirically this write does NOT revive the console (P17 stays
     * ~2V) -- the dongle firmware seems to own the pin. Kept anyway; the
     * post-mount btgpio diag verifies what the expander answers. */
    (void)bt_gpio_ext_write_pin(BT_GPIO_EXT_PIN_USB_MUX_SEL,
                                BT_GPIO_EXT_USB_MUX_SAFE_LEVEL);
    s_bh1098_rail_up = true;
    return true;
}

/* SDIO1 pinmux is owned by the boot-time usr_gpio_cfg.h table (copied
 * verbatim from the working xiaozhi reference: CLK/CMD/D0 with driver
 * capacity 3, DAT3 held high as GPIO output). NO runtime remapping here:
 * gpio_dev_map() writes the function code only and would clobber the
 * static DAT3-high trick / drop the boot-time driver capacity. */

/* TF card-cage card-detect switch: net TF_CD -> GPIO50 (schematic),
 * external 10K pull-up. Switch polarity (inserted = high or low) is
 * learned via `sd cd <level>` and then registered with the SD driver so
 * disk_io's retry logic knows the truth. */
#define SD_CD_GPIO         GPIO_50
#define SD_CD_UNKNOWN      0xFF
static uint8_t s_sd_cd_inserted_level = SD_CD_UNKNOWN;

static uint8_t sd_cd_read_raw(void)
{
    (void)bk_gpio_enable_input(SD_CD_GPIO);
    (void)bk_gpio_enable_pull(SD_CD_GPIO);       /* weak internal pull */
    (void)bk_gpio_pull_up(SD_CD_GPIO);
    return bk_gpio_get_input(SD_CD_GPIO) ? 1 : 0;
}

static uint8_t sd_card_present_cb(void)
{
    if (s_sd_cd_inserted_level == SD_CD_UNKNOWN) {
        return 1;                                /* polarity not learned yet */
    }
    return sd_cd_read_raw() == s_sd_cd_inserted_level;
}

static void sd_do_cd(int argc, char **argv)
{
    if (argc >= 3) {
        /* learn/force the "card inserted" level and register the callback */
        s_sd_cd_inserted_level = (os_strtoul(argv[2], NULL, 0) != 0) ? 1 : 0;
        bk_sd_card_set_present_cb(sd_card_present_cb);
        LOGI("CD polarity set: inserted=level %u, present_cb registered\r\n",
             s_sd_cd_inserted_level);
    }
    uint8_t raw = sd_cd_read_raw();
    LOGI("TF_CD (GPIO50) raw level = %u\r\n", raw);
    if (s_sd_cd_inserted_level == SD_CD_UNKNOWN) {
        LOGI("polarity unknown: insert/remove the card, run 'sd cd' again,\r\n"
             "then 'sd cd <level>' with the level seen while inserted\r\n");
    } else {
        LOGI("card %s (inserted level = %u)\r\n",
             raw == s_sd_cd_inserted_level ? "INSERTED" : "ABSENT",
             s_sd_cd_inserted_level);
    }
}

/* Software probe for the "can't scope the pins" case: the DW MSHC (SDHCI-
 * compatible) PSTATE register mirrors the physical line levels seen by the
 * controller. With the card inserted and the 10K pull-ups healthy, idle
 * levels must be CMD=1 DAT3..0=1111. CARD_INSERTED should toggle with the
 * card. If levels read 0, the pads are not reaching this controller. */
#define MSHC1_BASE   (SOC_SDIO1_REG_BASE - 0x700)   /* 0x48050000 */

static void sd_do_regs(void)
{
    volatile uint32_t *mshc = (volatile uint32_t *)(uintptr_t)MSHC1_BASE;
    uint32_t pstate = mshc[0x24 / 4];
    uint32_t caps1  = mshc[0x40 / 4];
    uint32_t caps2  = mshc[0x44 / 4];
    uint16_t clkctrl = *(volatile uint16_t *)((uint8_t *)mshc + 0x2c);

    LOGI("MSHC1 base=0x%08x\r\n", (unsigned)MSHC1_BASE);
    LOGI("PSTATE=0x%08x CLK_CTRL=0x%04x CAPS=0x%08x/0x%08x\r\n",
         (unsigned)pstate, (unsigned)clkctrl,
         (unsigned)caps1, (unsigned)caps2);
    LOGI("  CARD_INSERTED=%u CMD_level=%u DAT3..0=%u%u%u%u\r\n",
         (unsigned)((pstate >> 16) & 1),
         (unsigned)((pstate >> 24) & 1),
         (unsigned)((pstate >> 23) & 1), (unsigned)((pstate >> 22) & 1),
         (unsigned)((pstate >> 21) & 1), (unsigned)((pstate >> 20) & 1));
    LOGI("  base_clk_freq_MHz=%u (caps1[13:8])\r\n",
         (unsigned)((caps1 >> 8) & 0x3f));
    /* DAT3 = GPIO_19 (boot table: GPIO output + PULL_UP_EN -> driven HIGH
     * by gpio_default_map_init). The card latches DAT3 at its first CMD0:
     * high = SD bus mode (responds on CMD), low = SPI mode (responds on
     * DAT0 -- the host then sees exactly "CMD8 timeout + ACMD41 ocr=0").
     * Reading the pad back through its own GPIO catches a stuck line. */
    LOGI("  DAT3(GPIO19) readback=%u (must be 1 for SD mode)\r\n",
         bk_gpio_get_input(GPIO_19));
    LOGI("  bk_sdio_host_card_present=%d\r\n",
         bk_sdio_host_card_present(SDIO_HOST_ID_1));
    LOGI("run 'sd regs' with card inserted AND removed, compare\r\n");
}

static void sd_power_on(void)
{
    if (s_sd_powered) {
        return;
    }
    if (!bh1098_link_up()) {
        return;
    }
    bk_err_t err = bt_gpio_ext_write_pin(BT_GPIO_EXT_PIN_SD_POWER,
                                         BT_GPIO_EXT_SD_POWER_ON_LEVEL);
    if (err != BK_OK) {
        LOGE("SD power: BH1098 P5 write failed (%d)\r\n", err);
        return;
    }
    rtos_delay_milliseconds(SD_POWER_SETTLE_MS);   /* rail settle before CMD0 */
    /* Belt & braces: the card latches DAT3 at the first CMD0 after power-up.
     * GPIO_19 is already driven high by the boot table, but re-assert it
     * right before enumeration so no intermediate state (PM retention
     * discard, earlier failed init) can leave it low -- DAT3 low sends the
     * card into SPI mode, which presents exactly as "CMD8 timeout +
     * ACMD41 ocr=0" on an SD-mode host. */
    BK_LOG_ON_ERR(bk_gpio_enable_output(GPIO_19));
    BK_LOG_ON_ERR(bk_gpio_set_output_high(GPIO_19));
    s_sd_powered = true;
    LOGI("SD power ON (BH1098 P5=%u, %ums settle)\r\n",
         BT_GPIO_EXT_SD_POWER_ON_LEVEL, SD_POWER_SETTLE_MS);
}

static void sd_power_off(void)
{
    if (!s_sd_powered) {
        return;
    }
    /* Inverted polarity: card VDD is up when P5=0 (see bt_gpio_ext.h),
     * so powering OFF means driving P5 high. */
    (void)bt_gpio_ext_write_pin(BT_GPIO_EXT_PIN_SD_POWER,
                                BT_GPIO_EXT_SD_POWER_ON_LEVEL ? 0 : 1);
    s_sd_powered = false;
    LOGI("SD power OFF (BH1098 P5=%u)\r\n",
         BT_GPIO_EXT_SD_POWER_ON_LEVEL ? 0 : 1);
}

/* P17 / Type-C mux forensics. Once the BH1098 boots the Type-C console is
 * dead, so this SD-card log is the ONLY observability left: GET_INFO proves
 * the UART2 link, the read/write/read triplet shows whether WRITE_PIN(P17)
 * is ACKed and whether the level sticks. Interpretation:
 *   rd0/wr/rd1 status 04 or 05  -> pin reserved/illegal in dongle firmware
 *   wr=0 but readback level wrong -> dongle firmware re-driving the pin
 * No-op while the SD card is not mounted. Read /sd0/btgpio.log on a PC. */
void cli_app_storage_btgpio_diag(const char *site)
{
    if (!s_sd_mounted) {
        return;
    }
    uint8_t ver = 0, cnt = 0, flags = 0, before = 0, after = 0;
    bk_err_t e_info = bt_gpio_ext_get_info(&ver, &cnt, &flags);
    bk_err_t e_r0   = bt_gpio_ext_read_pin(BT_GPIO_EXT_PIN_USB_MUX_SEL, &before);
    bk_err_t e_wr   = bt_gpio_ext_write_pin(BT_GPIO_EXT_PIN_USB_MUX_SEL,
                                            BT_GPIO_EXT_USB_MUX_SAFE_LEVEL);
    bk_err_t e_r1   = bt_gpio_ext_read_pin(BT_GPIO_EXT_PIN_USB_MUX_SEL, &after);

    int fd = bk_vfs_open(SD_MOUNT_PATH "/btgpio.log", O_WRONLY | O_CREAT | O_APPEND);
    if (fd < 0) {
        LOGW("btgpio diag: open log failed (%d)\r\n", fd);
        return;
    }
    char line[160];
    int n = os_snprintf(line, sizeof(line),
                        "%s: SAFE=%u info=%d(v%u g%u f0x%02x) rd0=%d(l%u) "
                        "wr=%d rd1=%d(l%u)\r\n",
                        site ? site : "?", (unsigned)BT_GPIO_EXT_USB_MUX_SAFE_LEVEL,
                        (int)e_info, (unsigned)ver, (unsigned)cnt, (unsigned)flags,
                        (int)e_r0, (unsigned)before, (int)e_wr,
                        (int)e_r1, (unsigned)after);
    if (n > 0) {
        (void)bk_vfs_write(fd, line, (uint32_t)n);
    }
    (void)bk_vfs_close(fd);
    LOGI("btgpio diag -> btgpio.log (%s)\r\n", site ? site : "?");
}

static bk_err_t sd_do_mount(void)
{
    if (s_sd_mounted) {
        LOGI("already mounted at %s\r\n", SD_MOUNT_PATH);
        return BK_OK;
    }
#if CONFIG_USBD_MSC
    if (s_usb_msc_up) {
        LOGE("USB MSC owns the card - run 'msc off' first\r\n");
        return BK_FAIL;
    }
#endif
    sd_power_on();

    struct bk_fatfs_partition part = {
        .part_type = FATFS_DEVICE,
        .part_dev.device_name = FATFS_DEV_SDCARD,
        .mount_path = SD_MOUNT_PATH,
    };
    bk_err_t ret = bk_vfs_mount("SOURCE_NONE", part.mount_path, "fatfs", 0, &part);
    if (ret != BK_OK) {
        LOGE("mount %s failed (%d) - virgin card? try 'sd mkfs'\r\n",
             SD_MOUNT_PATH, ret);
        return BK_FAIL;
    }
    s_sd_mounted = true;
    LOGI("mounted %s\r\n", SD_MOUNT_PATH);
    /* First chance to write the P17 forensic log (mount just gave us a
     * filesystem). Also re-runs the mux-SEL insurance write inside. */
    cli_app_storage_btgpio_diag("mount");
    return BK_OK;
}

static bk_err_t sd_do_umount(bool power_down)
{
    if (!s_sd_mounted) {
        LOGI("not mounted\r\n");
        if (!power_down) {
            return BK_OK;
        }
    }
    if (s_sd_mounted) {
        bk_err_t ret = bk_vfs_umount(SD_MOUNT_PATH);
        if (ret != BK_OK) {
            LOGE("umount %s failed (%d)\r\n", SD_MOUNT_PATH, ret);
            return BK_FAIL;
        }
        s_sd_mounted = false;
        LOGI("umounted %s\r\n", SD_MOUNT_PATH);
    }
    if (power_down) {
        sd_power_off();
    }
    return BK_OK;
}

static void sd_do_mkfs(void)
{
    struct bk_fatfs_partition part = {
        .part_type = FATFS_DEVICE,
        .part_dev.device_name = FATFS_DEV_SDCARD,
        .mount_path = SD_MOUNT_PATH,
    };
    if (s_sd_mounted) {
        LOGE("unmount first ('sd umount')\r\n");
        return;
    }
    sd_power_on();
    bk_err_t ret = bk_vfs_mkfs("PART_NONE", "fatfs", &part);
    if (ret != BK_OK) {
        LOGE("mkfs failed (%d)\r\n", ret);
        return;
    }
    LOGI("mkfs OK - now 'sd mount'\r\n");
}

static void ls_dir(const char *path, int depth)
{
    DIR *dir = bk_vfs_opendir(path);
    if (dir == NULL) {
        LOGE("opendir %s failed\r\n", path);
        return;
    }
    struct dirent *ent;
    while ((ent = bk_vfs_readdir(dir)) != NULL) {
        if (os_strcmp(ent->d_name, ".") == 0 || os_strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        char child[128];
        os_snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);
        if (ent->d_type == DT_DIR) {
            LOGI("%*s[DIR ] %s/\r\n", depth * 2, "", ent->d_name);
            if (depth < LS_MAX_DEPTH) {
                ls_dir(child, depth + 1);
            }
        } else {
            struct stat st;
            if (bk_vfs_stat(child, &st) == 0) {
                LOGI("%*s[FILE] %s (%ld B)\r\n", depth * 2, "", ent->d_name,
                     (long)st.st_size);
            } else {
                LOGI("%*s[FILE] %s\r\n", depth * 2, "", ent->d_name);
            }
        }
    }
    bk_vfs_closedir(dir);
}

static void sd_do_cat(const char *name)
{
    char path[128];
    os_snprintf(path, sizeof(path), SD_MOUNT_PATH "/%s", name);

    int fd = bk_vfs_open(path, O_RDONLY);
    if (fd < 0) {
        LOGE("open %s failed\r\n", path);
        return;
    }
    uint8_t buf[RW_CHUNK + 1];
    int n;
    LOGI("---- %s ----\r\n", path);
    while ((n = bk_vfs_read(fd, buf, RW_CHUNK)) > 0) {
        buf[n] = '\0';
        os_printf("%s", (char *)buf);
    }
    os_printf("\r\n---- end ----\r\n");
    bk_vfs_close(fd);
}

static void sd_do_write(const char *name, const char *text)
{
    char path[128];
    os_snprintf(path, sizeof(path), SD_MOUNT_PATH "/%s", name);

    int fd = bk_vfs_open(path, O_WRONLY | O_CREAT | O_TRUNC);
    if (fd < 0) {
        LOGE("open %s failed\r\n", path);
        return;
    }
    int len = os_strlen(text);
    int n = bk_vfs_write(fd, text, len);
    bk_vfs_close(fd);
    if (n != len) {
        LOGE("write %s: %d/%d bytes\r\n", path, n, len);
        return;
    }
    LOGI("wrote %d bytes -> %s\r\n", n, path);
}

static void sd_cmd(char *pcWriteBuffer, int xWriteBufferLen, int argc, char **argv)
{
    (void)pcWriteBuffer;
    (void)xWriteBufferLen;

    if (argc < 2) {
        goto help;
    }

    if (os_strcmp(argv[1], "mount") == 0) {
        sd_do_mount();
        return;
    }
    if (os_strcmp(argv[1], "umount") == 0) {
        sd_do_umount(true);
        return;
    }
    if (os_strcmp(argv[1], "mkfs") == 0) {
        sd_do_mkfs();
        return;
    }
    if (os_strcmp(argv[1], "ls") == 0) {
        if (sd_do_mount() != BK_OK) {
            return;
        }
        ls_dir(argc >= 3 ? argv[2] : SD_MOUNT_PATH, 0);
        return;
    }
    if (os_strcmp(argv[1], "cat") == 0 && argc >= 3) {
        if (sd_do_mount() != BK_OK) {
            return;
        }
        sd_do_cat(argv[2]);
        return;
    }
    if (os_strcmp(argv[1], "write") == 0 && argc >= 4) {
        if (sd_do_mount() != BK_OK) {
            return;
        }
        sd_do_write(argv[2], argv[3]);
        return;
    }
    if (os_strcmp(argv[1], "rm") == 0 && argc >= 3) {
        if (sd_do_mount() != BK_OK) {
            return;
        }
        char path[128];
        os_snprintf(path, sizeof(path), SD_MOUNT_PATH "/%s", argv[2]);
        bk_err_t ret = bk_vfs_unlink(path);
        LOGI("rm %s: %d\r\n", path, ret);
        return;
    }
    if (os_strcmp(argv[1], "cd") == 0) {
        sd_do_cd(argc, argv);
        return;
    }
    if (os_strcmp(argv[1], "regs") == 0) {
        sd_do_regs();
        return;
    }
    if (os_strcmp(argv[1], "info") == 0) {
        sd_power_on();
        bk_err_t ret = bk_sd_card_init();
        LOGI("sd_card_init=%d size=%u sectors (%u MB)\r\n",
             ret, (unsigned)bk_sd_card_get_card_size(),
             (unsigned)(bk_sd_card_get_card_size() / 2048));
        return;
    }
    if (os_strcmp(argv[1], "power") == 0 && argc >= 3) {
        if (os_strcmp(argv[2], "on") == 0) {
            sd_power_on();
            return;
        }
        if (os_strcmp(argv[2], "off") == 0) {
            if (s_sd_mounted) {
                LOGE("unmount first\r\n");
                return;
            }
            sd_power_off();
            return;
        }
    }

help:
    LOGI("usage: sd mount|umount|mkfs|ls [path]|cat <f>|write <f> <txt>|rm <f>|cd [level]|regs|info|power on|off\r\n");
}

#if CONFIG_USBD_MSC
/* Schematic: USB_DP/USB_DN sit on GPIO12/13 and feed CH334 hub port 2.
 * Keep Type-C on the hub (P17=0) so CH340 stays; MSC appears as a
 * sibling device. USB0_DP/DN are not IO-matrix codes on BK7259 — analog
 * PHY takes the pads once they are high-Z (not driven as GPIO). */
static void usb_phy_pins_release(void)
{
    gpio_dev_unmap(GPIO_12);
    gpio_dev_unmap(GPIO_13);
    (void)bk_gpio_disable_output(GPIO_12);
    (void)bk_gpio_disable_output(GPIO_13);
    (void)bk_gpio_disable_input(GPIO_12);
    (void)bk_gpio_disable_input(GPIO_13);
    (void)bk_gpio_disable_pull(GPIO_12);
    (void)bk_gpio_disable_pull(GPIO_13);
}

static void usb_dp_attach(bool attach)
{
    if (attach) {
        (void)bk_cherryusb_device_connect();
    } else {
        (void)bk_cherryusb_device_disconnect();
    }
}

static bk_err_t usb_msc_up(void)
{
    if (s_usb_msc_up) {
        LOGI("MSC already up\r\n");
        return BK_OK;
    }
    if (s_sd_mounted) {
        LOGW("unmounting FatFS first (SDIO is exclusive)\r\n");
        if (sd_do_umount(false) != BK_OK) {
            LOGE("umount failed - abort\r\n");
            return BK_FAIL;
        }
    }
    sd_power_on();
    (void)bk_sd_card_init();

    /* Hub must stay on Type-C. P17=0 is the console/hub path. */
    (void)bt_gpio_ext_write_pin(BT_GPIO_EXT_PIN_USB_MUX_SEL,
                                BT_GPIO_EXT_USB_MUX_SAFE_LEVEL);

    usb_phy_pins_release();

    if (!s_usb_msc_inited) {
        int rc = msc_storage_init();
        if (rc != 0) {
            LOGE("msc_storage_init failed (%d)\r\n", rc);
            return BK_FAIL;
        }
        s_usb_msc_inited = true;
    } else {
        usb_dp_attach(true);
    }
    s_usb_msc_up = true;
    LOGW("USB MSC up - PC should show a disk next to CH340 (hub port 2).\r\n");
    LOGW("Console stays on this COM; do not expect it to drop.\r\n");
    return BK_OK;
}

static bk_err_t usb_msc_down(void)
{
    if (!s_usb_msc_up) {
        LOGI("MSC already down\r\n");
        return BK_OK;
    }
    if (s_usb_msc_inited) {
        usb_dp_attach(false);
        rtos_delay_milliseconds(USB_REENUMERATION_DELAY_MS);
        int rc = msc_storage_deinit();
        if (rc != 0) {
            LOGE("msc_storage_deinit failed (%d)\r\n", rc);
        } else {
            s_usb_msc_inited = false;
        }
    }
    s_usb_msc_up = false;
    LOGI("USB MSC down. 'sd mount' to remount FatFS. Console unchanged.\r\n");
    return BK_OK;
}

static void usb_cmd(char *pcWriteBuffer, int xWriteBufferLen, int argc, char **argv)
{
    (void)pcWriteBuffer;
    (void)xWriteBufferLen;

    if (argc < 2) {
        LOGI("usage: msc on|off|stat\r\n");
        LOGI("  msc=%s (hub port 2; P17 not switched)\r\n",
             s_usb_msc_up ? "UP" : "down");
        return;
    }
    if (os_strcmp(argv[1], "on") == 0) {
        (void)usb_msc_up();
        return;
    }
    if (os_strcmp(argv[1], "off") == 0) {
        (void)usb_msc_down();
        return;
    }
    if (os_strcmp(argv[1], "stat") == 0) {
        LOGI("msc=%s inited=%u\r\n",
             s_usb_msc_up ? "UP" : "down",
             s_usb_msc_inited ? 1 : 0);
        return;
    }
    LOGI("usage: msc on|off|stat\r\n");
}
#endif /* CONFIG_USBD_MSC */

static const struct cli_command s_storage_commands[] = {
    {"sd", "sd mount|umount|mkfs|ls|cat|write|rm|cd|info|power", sd_cmd},
#if CONFIG_USBD_MSC
    {"msc", "msc on|off|stat", usb_cmd},
#endif
};

int cli_app_storage_init(void)
{
    return cli_register_commands(s_storage_commands,
                                 sizeof(s_storage_commands) / sizeof(s_storage_commands[0]));
}

/* Exported for the audio CLI (and any other consumer that needs the card):
 * powers the slot and mounts FatFS at /sd0 unless USB MSC owns it. */
int cli_app_storage_ensure_mounted(void)
{
    return (sd_do_mount() == BK_OK) ? (int)BK_OK : (int)BK_FAIL;
}

int cli_app_msc_up(void)
{
#if CONFIG_USBD_MSC
    return (usb_msc_up() == BK_OK) ? 0 : -1;
#else
    return -1;
#endif
}

int cli_app_msc_down(void)
{
#if CONFIG_USBD_MSC
    return (usb_msc_down() == BK_OK) ? 0 : -1;
#else
    return 0;
#endif
}

bool cli_app_msc_is_up(void)
{
#if CONFIG_USBD_MSC
    return s_usb_msc_up;
#else
    return false;
#endif
}

#else /* !(CONFIG_FATFS && CONFIG_SDCARD) */

int cli_app_storage_init(void)
{
    return 0;
}

int cli_app_storage_ensure_mounted(void)
{
    return (int)BK_FAIL;
}

void cli_app_storage_btgpio_diag(const char *site)
{
    (void)site;
}

int cli_app_msc_up(void)
{
    return -1;
}

int cli_app_msc_down(void)
{
    return 0;
}

bool cli_app_msc_is_up(void)
{
    return false;
}

#endif /* CONFIG_FATFS && CONFIG_SDCARD */
