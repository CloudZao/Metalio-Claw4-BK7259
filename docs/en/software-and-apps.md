[中文](../软件与应用.md) | English

# Software and Apps

This document covers the software architecture, built-in apps, communication protocols and SD card assets. The code is written in C with LVGL v9, and the entry point is under `ap/`.

## 9. Software Architecture

### 9.1 Layers

| Layer | Directory / module | Responsibilities |
|:---|:---|:---|
| Entry point | `ap/ap_main.c` | Display, touch, boot animation, home screen, Xiaozhi, monitoring, power key |
| CP | `cp/cp_main.c` | Starts the AP |
| Home screen | `ap/home/` | 3×3×3 launcher, boot MP4 |
| Apps | `ap/apps/` | App pages |
| Conversation | `ap/chat/` | Chat UI, KWS, Xiaozhi WSS, I2S audio |
| Network | `ap/net/xzh_net.c` | Wi-Fi / 4G, SIM |
| Power key / standby | `ap/apps/xzh_pwr.c` | Short press, long press, standby clock |
| Settings | `ap/apps/xzh_set.c` | Brightness, volume, standby, language, charging |
| Localization | `ap/i18n/` | Chinese / English |
| Fonts | `ap/font/` | TTF from the SD card, with a built-in bitmap font as fallback |
| Panel | `ap/panel/lcd_mipi_nv3051f_720x720.c` | NV3051F |
| CLI | `ap/cli/` | modem / camera / btgpio / audio / sd / msc / face |
| Override components | `ap/components/` | See the table below |
| Production test / test | `ap/factory/`, `ap/test/` | Factory UI, test page, pin test |

`CMakeLists.txt` adds `ap/components` to `EXTRA_COMPONENTS_DIRS`, so components with the same name override those in the SDK.

| Component | Purpose |
|:---|:---|
| `bk_modem` | Customized copy for NT26 PPP / UART_NIC |
| `bt_gpio_ext` | Host side of the BH1098 UART expander protocol |
| `cx2271` | CX2271 fuel gauge, probed first at boot |
| `bq27220` | BQ27220 fuel gauge, used when CX2271 is not found |
| `cx25601n` | Charger |
| `bk_ov2710_sensor` | OV2710 |
| `bk_face_nn` | Face detection / recognition |
| `avdk_utils` | Software I2C (tolerates SCL clock stretching) |

### 9.2 Xiaozhi States

States of `xzh_xiaozhi`:

| State | Meaning |
|:---|:---|
| idle | Idle; KWS can run on the chat page |
| connecting | Establishing the WSS connection |
| activating | Waiting for the user to bind the device with the activation code |
| listening | Uploading Opus |
| speaking | Playing TTS |
| error | Failed; can be retried |

Board User-Agent: `bk7259-xingzhi-395` / `1.0.0`.  
OTA: `https://api.tenclass.net/xiaozhi/ota/`  
WSS fallback: `wss://api.tenclass.net/xiaozhi/v1/`

Until the device is activated, the home screen shows an activation code. Bind the device in the [Xiaozhi console](https://xiaozhi.me/).

### 9.3 Boot Sequence

`lvgl_app_xzh_init()` in `ap_main.c`:

```mermaid
flowchart TD
    s1["1. GPIO51 turns on display module power"] --> s2["2. MIPI-DSI + NV3051F"]
    s2 --> s3["3. GPIO7 backlight PWM"]
    s3 --> s4["4. Mount SD card"]
    s4 --> s5["5. Boot animation boot_animation.mp4"]
    s5 --> s6["6. LVGL vendor + GT911<br/>then: network restore, fuel gauge, CX25601N"]
    s6 --> s7["7. Home screen icons"]
    s7 --> s8["8. Load TTF in the background"]
    s8 --> s9["9. xzh_xiaozhi_boot"]
    s9 --> s10["10. System monitor + power key"]
```

The boot animation plays to the end on its own before LVGL allocates its frame buffers. The TTF, about 5 MB, is loaded after the animation so that it does not compete with H.264 / GPU for PSRAM.

### 9.4 Project Layout

```
ap/
├── ap_main.c
├── home/                 # Home screen, boot animation
├── apps/                 # Apps
├── chat/                 # Chat, KWS, Xiaozhi, audio
├── net/                  # Network configuration
├── i18n/  font/  panel/
├── cli/                  # Debug commands
├── factory/  test/
├── config/bk7259_ap/     # defconfig, usr_gpio_cfg.h
└── components/           # Components that override the SDK
cp/                       # CP entry point
partitions/bk7259/        # Flash partitions, RAM layout
docs/                     # This documentation
```

## 10. Xiaozhi Conversation

This project connects to the Xiaozhi cloud over OTA HTTP + WSS. Device-side capabilities:

- Chat page: wake with "你好博通" (Nihao Botong), or start listening from the page
- Activation code display and polling
- Opus uplink and downlink, 16 kHz sampling, 60 ms frames
- The "interrupt" switch can be saved in settings (`xzh_xiaozhi_set_interrupt`)

The chat page shows this prompt: 「快来和我聊天吧 / 用 "你好博通" 唤醒我」 ("Come and chat with me / wake me with 'Nihao Botong'"). The KWS models must be on the SD card; see "SD Card Assets" in [Build and Flash](build-and-flash.md#146-sd-card-assets).

Avatar on the home screen is currently a placeholder page ("Not implemented"). No emotion assets are needed on the SD card for now.

## 11. Built-in Apps

The order of the home screen icons is defined by `s_apps[]` in `ap/home/xzh_home.c`. Icon files:

- Most apps: `/sd0/xingzhi-assets/ic_app_home_theme1_<suffix>.png`
- TV: `/sd0/xingzhi-assets/bilibili.png`
- Video: `/sd0/xingzhi-assets/rec.png`

### 11.1 Implemented

| App | Icon suffix | Description |
|:---|:---|:---|
| Chat | `chat` | Xiaozhi conversation; the menu has emotion / chat / interrupt / clear |
| Network | `wifi` | Nearby / saved Wi-Fi networks, Wi-Fi and 4G switching, SIM switching |
| Phone | `call` | Dial pad, `ATD` / `ATH`; external SIM only |
| Music | `music` | Switches the BH1098 to Mode 3 on entry; previous / play / next / volume. Does not send `AT+MODE=1` on exit (that would reboot the dongle) |
| Calendar | `calendar` | Month view; shows 「时间未设置」 (time not set) until NTP has synchronized |
| Video | `rec` | Previews and records MP4 to `/sd0/VID_*.mp4` |
| TV | — (`bilibili.png`) | Plays MP4 files from `/sd0/mp4` |
| Camera | `camera` | Preview, capture, gallery; swipe right to return home |
| Location | `gps` | Cell-tower / Wi-Fi tabs + static map |
| Level | `spirit_level` | SC7A20H |
| Magnetometer | `magnet` | QMC6309 |
| Calculator | `calculator` | Basic arithmetic |
| Weather | `weather` | Default region 440306 (Bao'an); full province/city selection has not been ported |
| SD Card | `sd` | Browse files, turn the virtual USB drive on or off |
| Pin Test | `pin` | GPIO continuity |
| 2048 | `2048` | Mini game |
| System Info | `info` | Version, chip, MAC and more |
| Test | `test` | Automatic test, stress test, display / touch / motor and more |
| Settings | `settings` | See below |
| Radio | `radio` | HLS; audio plays through the BH1098 speaker |
| Recording | `recording` | Saves Opus to `/sd0/recordings`; list playback / deletion; cloud transcription is not connected |

#### Settings

Tabs on the left: Brightness / Standby / Volume / Language / Charge / Upgrade / Bluetooth.

- Brightness: GPIO7 PWM
- Standby: minutes until standby and minutes until automatic backlight-off; 0 = disabled
- Volume: scales the `xzh_audio` PCM
- Language: Chinese / English, stored in EasyFlash
- Charge: adjustable when the CX25601N is present
- Upgrade and Bluetooth: layout only. The Upgrade page states that this device has no companion MCU; the Bluetooth page states that the speaker uses the onboard module and phones cannot be paired here

### 11.2 Placeholders (show "Not implemented" when opened)

| App | suffix |
|:---|:---|
| Avatar | `digital_people` |
| Vibrate | `vibrate` |
| Theme | `theme` |
| AI Image | `ai_image_gen` |
| Translate | `translate` |
| Extend | `secondary_screen` |

The motor itself can be driven from the Test page (GPIO52).

### 11.3 Chat

- Requires a network connection and Xiaozhi activation
- Requires the KWS models and fonts on the SD card
- KWS is paused on the Recording and Video pages so that it does not compete for the I2S microphone

### 11.4 Radio

- Built-in station list, HLS (m3u8)
- Plays through the BH1098 I2S speaker
- Uses a lot of data over 4G; Wi-Fi is preferred

### 11.5 Recording

- Requires a mounted SD card
- Up to about 30 minutes per recording
- Files: `/sd0/recordings/REC_*.opus`

### 11.6 Camera and Video

- Make sure GPIO47 is on and BH1098 P24 = 1 before starting CSI
- The preview is RGB565 rotated by 180°
- Without a card, capture / recording prompts the user to insert one

## 12. Communication Protocols

| Protocol | Purpose |
|:---|:---|
| HTTP OTA | Xiaozhi activation, fetching the WSS address |
| WebSocket WSS | Real-time voice conversation |
| NTP | Sets the RTC once online, time zone +8 |
| NT26 AT | 4G registration, PPP, SIM, calls, cell-tower / Wi-Fi scanning |
| BH1098 AT | Bluetooth mode, music control |
| UART GPIO Expander Protocol V3.0 | BH1098 expander pins; see [UART GPIO Expander Protocol V3.0](UART_GPIO_Expander_Protocol_V3.0.md) |
| Location / weather HTTP | `claw.cloudzao.cn` |

### 12.1 Bluetooth Audio and Modes

The BK7259 sends AT commands to the BH1098 over UART2. Each line must end with `\r\n`.

| Mode | Meaning | Use on this board |
|:---|:---|:---|
| Mode 1 | Local I2S, BH1098 is the I2S master | Wake-up, conversation, recording, WAV / tone playback |
| Mode 3 | A2DP speaker | Entered when the Music app is opened |

AT commands on the music page:

| Action | AT |
|:---|:---|
| Previous | `AT+PREV` |
| Play / pause | `AT+PP` |
| Next | `AT+NEXT` |
| Volume up / down | `AT+VOLUP` / `AT+VOLDOWN` |

Notes:

- Sending `AT+MODE=1` while already in Mode 1 reboots the dongle and resets the volume to zero
- Do not send `AT+MODE=1` when leaving the music page
- Use `ap_cmd audio bt mode` to force Mode 1 only for comparison testing
- The speaker in Mode 1 requires **P4=1 and P25=1**

For the full AT / power-up sequence, see [BH1098 Notes](bh1098-notes.md).

### 12.2 4G

After switching to 4G in the Network app, `xzh_net` starts the module and uses PPP. The CLI is still available for comparison:

```text
ap_cmd modem init          # Low-speed PPP
ap_cmd modem init nic      # High-speed UART_NIC
ap_cmd modem deinit
ap_cmd modem power on|off
```

SIM switching: `AT+CFUN=0` → `AT+ECSIMCFG=SimSlot,<n>` → `AT+CFUN=1`.

## SD Card Paths (This Board)

The mount point is `/sd0`.

| Path | Purpose |
|:---|:---|
| `/sd0/xingzhi-assets/` | Home screen icons, boot animation `boot_animation.mp4` |
| `/sd0/font/sonti.TTF` | Body font |
| `/sd0/font/MiSans-Semibold.ttf` | Title font (optional, falls back to sonti) |
| `/sd0/tflite/bk_kws_wakeup.tflite` | Wake-word model |
| `/sd0/tflite/bk_kws_commands.tflite` | Command-word model |
| `/sd0/tflite/face_detection_int8_vela.tflite` | Face detection |
| `/sd0/tflite/face_verify_int8_vela.tflite` | Face recognition |
| `/sd0/recordings/` | Opus recordings |
| `/sd0/mp4/` | Videos for the TV page |
| `/sd0/mp3/` | MP3 files played from the CLI |
| `/sd0/IMG_*.jpg` | Camera photos |
| `/sd0/VID_*.mp4` | Recorded videos |
| `/sd0/btgpio.log` | P17 read/write log |
| `/sd0/charge.log` | Charging samples |
