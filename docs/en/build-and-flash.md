[中文](../开发与烧录.md) | English

# Build and Flash

## 13. Development Environment

### 13.1 Requirements

| Item | Requirement |
|:---|:---|
| SDK | Armino SMP; repository [`https://gitee.com/bekencorp/bk_avdk_smp.git`](https://gitee.com/bekencorp/bk_avdk_smp.git), tag `release/v4.0.1.13` (commit `bd91e8b93`), with this repository's [SDK patch](#sdk-patch) applied |
| Target | `bk7259` |
| Toolchain | Provided by the SDK (`ARMINO_TOOLS_PATH`) |
| Host | Linux |
| Serial port | Type-C → CH334P hub → CH340 console |
| Flashing tool | Beken BKFIL / the flashing procedure in the SDK documentation |

### 13.2 SDK and Project

The SDK is not included in this repository. The project can be placed in any directory; pass `SDK_DIR` when building.

#### Windows Build Environment

Download the build environment: [Beken Armino SDK Windows Installer](https://dl.bekencorp.com/tools/arminosdk/WindowsInstaller).

Example directory layout:

```text
├── Armino-Bash\                 # Windows build toolchain
└── BK7259\
    ├── bk_avdk_smp\             # SDK, release/v4.0.1.13 + the patch in this repository
    └── bk7259-ai-395\           # Application project; the SDK is not part of this repository
```

```bash
git clone git@gitee.com:shenzhen-yunzao-network/bk7259-ai-395.git
cd bk7259-ai-395
```

The `Makefile` defaults to `SDK_DIR ?= $(abspath ../..)`. An `SDK_DIR=` given on the command line overrides it.

#### SDK Patch

This project depends on two SDK changes, provided as a patch in [`patches/bk_avdk_smp-v4.0.1.13.patch`](../../patches/bk_avdk_smp-v4.0.1.13.patch). The patch is based on SDK tag `release/v4.0.1.13` (commit `bd91e8b93`). Apply it once before the first build:

```bash
# Run in the parent directory of the SDK; skip the clone if you already have it
git clone https://gitee.com/bekencorp/bk_avdk_smp.git
cd bk_avdk_smp
git checkout release/v4.0.1.13

# Adjust the patch path to match your project location
git apply --check ../bk7259-ai-395/patches/bk_avdk_smp-v4.0.1.13.patch
git apply ../bk7259-ai-395/patches/bk_avdk_smp-v4.0.1.13.patch
git status --short -uno      # Should list 2 modified files
```

No output from `--check` means the patch can be applied. To undo it, run `git apply -R <patch path>`.

| Change | File | Purpose |
|:---|:---|:---|
| Disable recon cover for H.264 Flexa decoding | `bk_video_player_h264_flexa_decoder.c` | **Required**. PSRAM0 has only 4 write-through windows. With the default setting, decoding fails at the 5th reconstructed frame, so the boot animation and MP4 files on the TV page cannot play properly |
| Run the Wi-Fi build scripts with the SDK's Python | `cp/components/bk_wifi/CMakeLists.txt` | Without this change, building `libbk_wifi.a` fails on Windows when `.py` files have no file association |

If the SDK directory is shared with other projects and already contains both changes, do not apply this patch again.

When upgrading the SDK, review the patch again as described in the [Development Guide](development-guide.md#12-updating-the-sdk-patch).

### 13.3 Key Configuration

| Item | Location | Description |
|:---|:---|:---|
| AP default configuration | `ap/config/bk7259_ap/defconfig` | Display, touch, PSRAM, 4G, SD, USB, audio, KWS, face recognition |
| GPIO power-up table | `ap/config/bk7259_ap/usr_gpio_cfg.h` | Check against the schematic before changing |
| Project Kconfig | `ap/Kconfig.projbuild` | For example, loading KWS models from the SD card |
| Flash partitions | `partitions/bk7259/auto_partitions.csv` | 8 MB |
| RAM / PSRAM | `partitions/bk7259/ram_regions.csv` | Two 16 MB PSRAM chips |

After changing `defconfig`, you must delete the generated config; otherwise the old `sdkconfig` takes precedence:

```bash
rm -rf build/bk7259/bk7259-ai-395/bk7259_ap/config
rm -rf build/bk7259/bk7259-ai-395/bk7259/config
```

## 14. Building and Flashing

### 14.1 Building

```bash
cd ~/bk7259-ai-395
make bk7259 SDK_DIR=/home/xbox/bk_avdk_smp
```

Output:

| File | Purpose |
|:---|:---|
| `build/bk7259/bk7259-ai-395/package/all-app.bin` | Full image for flashing |
| `build/bk7259/bk7259-ai-395/package/app_pack.rbl` | OTA package |

If only `.c` files changed, an incremental `make bk7259 SDK_DIR=...` is enough. Ninja already builds in parallel.

### 14.2 Configuration Files

For routine board-level options, edit `defconfig` and `usr_gpio_cfg.h`. Do not hand-edit the generated `sdkconfig` in `build/`.

### 14.3 USB Port

After power-up, Type-C goes through the CH334P hub:

| Purpose | Description |
|:---|:---|
| CH340 console | Logs, CLI, regular flashing port |
| BK7259 USB Device | Virtual USB drive (MSC), appears alongside the console |
| NT26 | The module's own log / AT ports; refer to the USB names enumerated by the board |

Keep GPIO12/13 high impedance. `ap_cmd msc on` only sets BH1098 P17 to 0.

### 14.4 Flashing and Viewing Logs

Write `all-app.bin` with the Beken flashing tool. Follow the current SDK documentation:

- [Armino SMP Quick Start / Flashing (Chinese)](https://docs.bekencorp.com/arminodoc/bk_avdk_smp/smp_doc/bk7258/zh_CN/v3.1.1/get-started/index.html)

To view logs, open the serial port of the CH340. The CLI prefix is `ap_cmd`.

### 14.5 BH1098 Maintenance

BH1098 AT commands and the expander protocol use the on-board UART2, so a separate USB port is not normally needed. To check the link:

```text
ap_cmd btgpio ping
ap_cmd btgpio info
ap_cmd btgpio at AT+GVER
```

Make sure GPIO47 is high first. A timeout on the first PING is common.

### 14.6 SD Card Assets

FAT is recommended for the card. Before mounting, the storage CLI drives BH1098 P5 to its power-on level (measured as 0).

Copy the assets to the card root using these directories (they correspond to `/sd0/...` on the device):

```
xingzhi-assets/          Home screen icons, boot_animation.mp4
font/sonti.TTF
font/MiSans-Semibold.ttf
tflite/bk_kws_wakeup.tflite
tflite/bk_kws_commands.tflite
tflite/face_detection_int8_vela.tflite
tflite/face_verify_int8_vela.tflite
mp4/                     TV page
mp3/                     Songs played from the CLI
```

For the full path table, see [Software and Apps](software-and-apps.md#sd-card-paths-this-board).

Virtual USB drive:

1. Make sure the SD card is inserted
2. Open the SD Card app and enable the virtual USB drive, or run `ap_cmd msc on` on the serial console
3. FatFS is unmounted first; copy files after the drive appears on the computer
4. Eject the disk on the computer, then turn off the virtual USB drive; leaving the SD Card page also turns off MSC

If Windows shows `USB\VID_0000&PID_0002`, the descriptor request failed (hub / cable / contact). A successful enumeration shows `VID_25A7&PID_0100`.

### 14.7 Partitions

The current partition table is a single-system 8 MB layout; see `partitions/bk7259/auto_partitions.csv`:

| Partition | Size |
|:---|:---|
| primary_bootloader | 64K |
| primary_cp_app | 1360K |
| primary_ap_app | 2776K |
| ota | 1360K |
| usr_config | 60K |
| easyflash / easyflash_ap | 8K each |
| sys_rf / sys_net | 4K each |

This project has no second system partition.

## 15. Debugging and FAQ

### 15.1 Log Tags

| TAG | Module |
|:---|:---|
| `xzh395` | Display and boot |
| `xzh_app` | App pages |
| `xzh_xz` | Xiaozhi protocol |
| `xzh_kws` | Wake-up |
| `xzh_net` | Network configuration |
| `xzh_modem` | NT26 CLI |
| `CallScreen` | Phone |
| `xzh_loc` | Location |
| `xzh_cam` | Camera |
| `系统监控` | System monitor: CPU / memory / battery, about every 3 s |
| `PwrKey` | Power key |
| `bt_gpio_ext` | BH1098 expander protocol |

### 15.2 System Monitor

After boot, `xzh_mon_start()` periodically prints CPU, heap, PSRAM, network and battery information. The LVGL perf monitor (CPU% / FPS) is also shown in the lower-right corner.

### 15.3 Pin Test and Factory Test

- Pin Test on the home screen: GPIO continuity
- Test on the home screen: automatic test, stress test, display, touch, motor and more
- The factory UI code is still in `ap/factory/`; the device boots to the home screen

### 15.4 Common CLI Commands

```text
xzh_id                              # Read the NV3051F ID
ap_cmd modem init | init nic | deinit | power on|off
ap_cmd camera detect | preview on|off | power on|off
ap_cmd btgpio ping | info | write | read | at
ap_cmd audio bt rec|play|tone|mode
ap_cmd audio pa on|off
ap_cmd sd mount|umount|ls|info
ap_cmd msc on|off|stat
ap_cmd face learn|recog|list
ap_cmd camera preview on
```

`arggpio` only controls the BK7259's own GPIOs. It cannot control the BH1098 P pins.

### 15.5 FAQ

**Q: The build reports a wrong SDK path**  
Make sure `SDK_DIR` points to a `bk_avdk_smp` that contains `tools/build_tools/build_files/project_main.mk`.

**Q: The boot animation is black, or MP4 files on the TV page do not play**  
First check that the video files are on the SD card, then check that the [SDK patch](#sdk-patch) has been applied. Run `git status --short -uno` in the SDK directory; `bk_video_player_h264_flexa_decoder.c` should be listed. Rebuild after applying the patch.

**Q: I changed defconfig but the behavior did not change**  
Delete `build/bk7259/bk7259-ai-395/{bk7259_ap,bk7259}/config` and rebuild.

**Q: The screen stays dark**  
1. Check that GPIO51 is high (display module power).  
2. Check whether `xzh_id` can read the panel ID.  
3. Check GPIO5 reset and GPIO7 backlight.  
4. Check whether `usr_gpio_cfg.h` has been changed incorrectly.

**Q: Touch does not respond / reading the GT911 ID fails**  
Check GPIO51 first, then RST=29, INT=30, SCL=45 and SDA=46.

**Q: No sound from the speaker**  
Make sure audio goes through BH1098 I2S, with P4=1 and P25=1. When `audio rec/play/mp3` uses the on-chip DAC, this board's speaker is silent.

**Q: Wake-up does not work**  
Make sure the SD card is mounted and `/sd0/tflite/bk_kws_wakeup.tflite` exists. The wake word is "你好博通" (Nihao Botong).

**Q: 4G registration fails**  
1. Check that the Network app is set to 4G.  
2. Check that GPIO47 is high and the module is powered.  
3. Check that the SIM is usable.  
4. Look for `AT+CEREG` / CSQ in the log.  
5. If the handshake fails in NIC mode, check SRDY=GPIO40 and MRDY=GPIO41 for this board.

**Q: Phone calls cannot be made**  
The built-in SIM is for data only. Insert an external SIM, switch to it in the Network app, then dial again.

**Q: SD card mount fails**  
1. Check that the card is formatted as FAT.  
2. Check that P5 is at its power-on level (measured as 0).  
3. Check that SDIO1 uses CLK=GPIO14, CMD=GPIO15 and D0=GPIO16 (1-bit).  
4. Check whether MSC is still using SDIO (run `msc off` first).

**Q: The virtual USB drive has no drive letter**  
Check Windows Device Manager. For `VID_0000&PID_0002`, check the hub, cable and contacts first. Make sure P17 stays at 0.

**Q: The camera does not open**  
Sequence: GPIO47 → GPIO51 → P24=1 → CSI. `ap_cmd camera detect` sets P24 high internally.

**Q: Home screen icons are blank**  
The corresponding PNG files are missing from `/sd0/xingzhi-assets/` on the SD card.

**Q: Chinese text appears as boxes or in a bitmap font**  
When `/sd0/font/sonti.TTF` is missing, the UI falls back to a built-in subset font.

**Q: Standby or backlight-off**  
Check the minutes in Settings → Standby. 0 disables the item.
