[中文](../产品与硬件.md) | English

# Product and Hardware

This document covers the product overview, features, architecture, specifications, pins and schematic notes. The reference board is the **Xiaozhi AI Voice-Chat Development Board BK7259-AI-3.95-inch V1.0**.

## 1. Product Overview

This project is the **BK7259 application firmware** for the 3.95-inch Xiaozhi voice-chat board. The device combines a 720×720 touchscreen, microphone, speaker, camera and dual-mode networking. It can be woken offline and then talks to Xiaozhi in the cloud.

| Item | Description |
|:---|:---|
| Product name | Xiaozhi AI Voice-Chat Development Board (BK7259-AI-3.95-inch) |
| Main controller | BK7259 (Armino SMP, AP + CP) |
| Bluetooth audio / IO expander | BH1098: codec, Bluetooth speaker, expander GPIO, AT control |
| 4G module | NT26 (4G LTE); built-in soldered SIM, external SIM supported |
| Display | 3.95-inch MIPI-DSI, 720×720, NV3051F, GT911 capacitive touch |
| UI | LVGL v9 |

Repository: `git@gitee.com:shenzhen-yunzao-network/bk7259-ai-395.git`  
Project path: `~/bk7259-ai-395`  
The SDK is not included in this repository. Point `SDK_DIR` at your local `bk_avdk_smp` when building.

## 2. Key Features

### 2.1 AI Voice Interaction

- **Offline wake-up**: Beken KWS, wake word "你好博通" (Nihao Botong). Models are loaded from the SD card: `/sd0/tflite/bk_kws_wakeup.tflite` and `/sd0/tflite/bk_kws_commands.tflite`
- **Streaming conversation**: OTA activation + WebSocket (WSS) hello / listen / STT / TTS, with Opus encoding and decoding
- **Audio path**: BH1098 I2S, 16 kHz; the analog microphone and the speaker are both on the BH1098
- **Cloud**: `https://api.tenclass.net/xiaozhi/ota/`; the home screen shows an activation code until the device is activated

### 2.2 Multimodal

- **Camera**: OV2710 MIPI-CSI with live preview, photo capture and gallery; photos are saved as `/sd0/IMG_<ms>.jpg`
- **Video recording**: H.264 + 16 kHz PCM, muxed into `/sd0/VID_<ms>.mp4`
- **Location**: the Location app has cell-tower and Wi-Fi tabs (4G module `AT+ECBCINFO` / `AT+ECWIFISCAN`; falls back to the BK radio if the module's Wi-Fi scan fails)
- **Magnetic field**: QMC6309, 3-axis
- **Level**: SC7A20H accelerometer
- **Face recognition**: Ethos-U / TFLM, with models at `/sd0/tflite/face_{detection,verify}_int8_vela.tflite`; CLI `ap_cmd face learn|recog|list`

### 2.3 Connectivity

- **Wi-Fi**: BK7259 on-chip radio; STA scan, save and connect
- **4G LTE**: NT26; switch between Wi-Fi and 4G in the Network app. 4G data currently uses PPP
- **SIM**: the built-in SIM (SimSlot=1) is mainly for data; only an external SIM (SimSlot=0) can dial from the Phone app
- **Bluetooth audio**: BH1098, AT commands over UART2; the Music app switches to Mode 3 (A2DP)
- **Virtual USB drive**: the SD Card app or `ap_cmd msc on` exposes the microSD card as USB MSC. Type-C goes through the CH334P hub, so the drive and the CH340 console appear side by side

#### 4G and SIM

| SIM type | Description | Can make calls |
|:---|:---|:---:|
| Built-in SIM (SimSlot=1) | Soldered at the factory, mainly for 4G data | No |
| External SIM (SimSlot=0) | Standard SIM inserted by the user | Yes |

Before making a call, switch to the external SIM in the Network app and make sure the device is in 4G mode.

#### Location App

| Tab | Method | Description |
|:---|:---|:---|
| Wi-Fi location | Scan by the 4G module, then by the BK radio if that fails | Uploads the result, then fetches a static map |
| Cell-tower location | `AT+ECBCINFO` | Requires 4G to be up |

The schematic reserves UART5 for GPS (GPIO64/65). The Location app does not currently have an NMEA satellite tab.

### 2.4 Power and Battery

- Single-cell lithium battery + fuel gauge: CX2271 (I2C 0x18) is probed first at boot; if it is not found, BQ27220 (I2C 0x55) is used
- CX25601N charger (I2C 0x6B); the Charge page in Settings can write ICHG / IINDPM
- Power key: GPIO28 reads the key, and GPIO38 sends shutdown pulses to the power IC (repeating 100 ms low / 100 ms high)
- Short press ≤500 ms: enters standby from the home screen, returns home from standby, toggles the conversation on the chat page
- Long press ≥1500 ms: opens the reboot / power-off dialog; holding the key for about 5 s still makes the power IC cut power in hardware
- Standby and automatic backlight-off are configured in Settings → Standby, in minutes. **0 disables the item.** Both default to 0 when nothing has been written to EasyFlash

Power rails:

| Rail | Control | Purpose |
|:---|:---|:---|
| Display / touch / camera module power | GPIO51 = 1 | If off, the screen is black and reading the GT911 ID fails |
| Shared rail for BH1098 + 4G + motor + PA | GPIO47 = 1 | Turning it off drops 4G and camera-related power; the project only turns it on, never off |

## 3. Use Cases

The home screen has 3 pages of 3×3 icons. Existing apps can be combined for further development. The table below gives examples, not fixed factory configurations.

| Use case (example) | Related apps / capabilities |
|:---|:---|
| Voice assistant | Chat, Network, Settings |
| Photo / video | Camera, Video, SD Card |
| Meeting notes | Chat, Recording (Opus), Phone |
| Outdoor connectivity | Location (cell tower / Wi-Fi), 4G |
| Leisure | Music (Bluetooth speaker), TV (MP4 from SD card), Radio, 2048 |
| Development and debugging | Pin Test, Test, System Info, Magnetometer / Level, serial CLI |

## 4. System Architecture

```mermaid
flowchart TB
    ui["User interaction<br/>720×720 LVGL 9 · wake word · power key GPIO28"]
    apps["Applications<br/>Chat · Camera · Video · Location · Radio · Recording · ..."]
    svc["Services<br/>xzh_audio · xzh_kws · xzh_xiaozhi · FatFS · monitoring"]
    proto["Protocols<br/>WebSocket WSS · HTTP OTA · NT26 AT"]
    board["Board<br/>display · touch · network · battery · charging"]
    drv["Drivers<br/>MIPI-DSI · MIPI-CSI · I2S · SDIO1 · UART · BH1098 expander protocol"]

    subgraph hw["Hardware"]
        direction LR
        bk["BK7259<br/>UI · Wi-Fi · audio/video"]
        bh["BH1098<br/>codec · Bluetooth · expander pins"]
        nt26["NT26 4G"]
    end

    cloud["Xiaozhi cloud<br/>ASR · LLM · TTS"]

    ui --> apps --> svc --> proto --> board --> drv --> hw
    proto <--> cloud
    bk <-->|"UART2 + I2S0"| bh
    bk <-->|"UART1"| nt26
```

### 4.1 Voice Conversation Data Flow

```mermaid
flowchart LR
    speak["User speaks"] --> mic["BH1098 microphone"]
    mic --> i2s["I2S0 slave"]
    i2s --> kws["Beken KWS"]
    kws --> enc["Opus encode"]
    enc --> wss["WSS"]
    wss --> cloud["Cloud ASR / LLM / TTS"]
    cloud --> rx["Device receives stream"]
    rx --> dec["Opus decode"]
    dec --> spk["BH1098 speaker"]
    rx --> lvgl["LVGL chat bubbles"]
```

## 5. Hardware Specifications

| Category | Specification |
|:---|:---|
| Main controller | BK7259, Armino SMP |
| Flash | 8 MB; partitions in `partitions/bk7259/auto_partitions.csv` |
| PSRAM | Two chips, 16 MB each; see `partitions/bk7259/ram_regions.csv` |
| Display | 3.95-inch MIPI-DSI, 720×720, NV3051F, 2 data lanes, 60 fps |
| Touch | GT911, software I2C |
| Audio | BH1098; I2S 16 kHz; also serves as codec / Bluetooth speaker |
| Camera | OV2710, MIPI-CSI, SCCB address 0x36 |
| Network | On-chip Wi-Fi + NT26 4G |
| Bluetooth | BH1098, UART2 115200, AT |
| Power | Lithium battery + CX2271 / BQ27220 fuel gauge + CX25601N charger |
| Sensors | SC7A20H (0x19), QMC6309 (0x7C) |
| Vibration | Motor, GPIO52 → 2N7002 |
| Keys | Power key GPIO28, shutdown pulse GPIO38 |
| Storage | microSD, SDIO1, mounted at `/sd0` |

## 6. Chip and Peripheral Architecture

The board is built around **BK7259 + BH1098 + NT26**. Wi-Fi is on the BK7259. The BH1098 handles analog audio, Bluetooth and several power / switching pins.

```mermaid
flowchart TB
    bk["BK7259<br/>LVGL · Wi-Fi · CSI/DSI · SDIO · protocols"]
    bh["BH1098<br/>I2S master · Bluetooth AT · expander GPIO"]
    nt26["NT26<br/>4G LTE"]

    bk <-->|"UART2 115200<br/>RX=53 TX=54"| bh
    bk <-->|"I2S0 slave<br/>WS=34 BCK=35 DOUT=36 DIN=37"| bh
    bk <-->|"UART1<br/>RX=42 TX=43<br/>SRDY=40 MRDY=41"| nt26
```

| Chip | Role | Interface | Responsibilities |
|:---|:---|:---|:---|
| BK7259 | Main controller | — | UI, Wi-Fi, camera, SD, Xiaozhi protocol, sensors |
| BH1098 | Audio / expander | UART2 + I2S0 | Microphone, speaker, Bluetooth, P4/P5/P17/P24/P25 |
| NT26 | Cellular | UART1 + MRDY/SRDY | 4G data, calls, cell-tower / Wi-Fi scanning |

Switch between Wi-Fi and 4G in the Network app. The mode is stored in EasyFlash and restored at boot by `xzh_net_boot_apply()`.

## 7. Peripherals and Pins

Sources for the pin tables:

- File header and display initialization in `ap/ap_main.c`
- `ap/config/bk7259_ap/usr_gpio_cfg.h`
- `ap/config/bk7259_ap/defconfig`
- `ap/cli/modem_cli.c`, `ap/cli/camera_cli.c`, `ap/cli/storage_cli.c`
- BH1098 expander pins: see [BH1098 Notes](bh1098-notes.md)

### 7.1 BK7259 GPIO

| Function | GPIO | Description |
|:---|:---:|:---|
| LCD reset | 5 | Active-low hardware reset |
| LCD backlight | 7 | Driven high at power-up, 25 kHz PWM at runtime |
| LCD / touch / camera module power | 51 | 1 = on (XC6220 → SX_3V3) |
| GT911 RST / INT | 29 / 30 | INT is active low |
| Touch and sensor I2C | SCL 45 / SDA 46 | Software I2C: GT911, CX2271 / BQ27220, CX25601N, SC7A20H, QMC6309 |
| I2S0 WS / BCK / DOUT / DIN | 34 / 35 / 36 / 37 | BK7259 is the slave, BH1098 is the master |
| BH1098 UART2 RX / TX | 53 / 54 | 115200 8N1 |
| NT26 UART1 RX / TX | 42 / 43 | MCU RX=42 connects to the module's TXD |
| NT26 SRDY / MRDY | 40 / 41 | Per this board's netlist; 40/41 are swapped compared with the hemi board. PPP does not use flow control |
| NT26 reset | 21 | RESET_N, active low |
| Shared power rail | 47 | 1 = on; 4G + BH1098 + motor + PA |
| SDIO1 CLK / CMD / D0 | 14 / 15 / 16 | TF card, 1-bit, `CONFIG_SDCARD_HOST_ID=1`; GPIO17/18 are not used for SDIO, and GPIO19 (DAT3) is held high |
| Camera RST / PWDN / XCLK | 31 / 49 / 59 | XCLK is around 24 MHz; the camera CLI is authoritative |
| Camera SCCB | SCL 70 / SDA 71 | OV2710 |
| Power key | 28 | High when idle, low when pressed |
| Shutdown pulse | 38 | Connected to the power IC |
| Vibration motor | 52 | Driven from the Test page |
| USB D+ / D- | 12 / 13 | Keep high impedance; the analog PHY takes over |
| GPS UART5 (reserved) | RX 64 / TX 65 | NMEA is not currently used by the Location app |

### 7.2 BH1098 Expander Pins

The host cannot operate these pins as BK GPIOs. Use `ap_cmd btgpio`.

| Pin | Net | Purpose | Active level |
|:---|:---|:---|:---|
| P4 | FSUSB42 SEL | Speaker analog source | 1 = BH1098; 0 = 4G |
| P5 | SD1_VDD | TF card power | **0 = on** (opposite of the schematic label) |
| P17 | FSW7227 SEL | Type-C side | Keep at 0 |
| P24 | Camera LDO EN | DVDD / AVDD | 1 = on |
| P25 | PA_EN | NS4150B | 1 = on |

Never send the expander protocol's `RESET(0x05)` command. For details and measurements, see [BH1098 Notes](bh1098-notes.md).

### 7.3 I2C Addresses

| Device | 7-bit address | Bus |
|:---|:---:|:---|
| GT911 | Probed by the driver | SCL45 / SDA46 |
| CX2271 | 0x18 | Same as above |
| BQ27220 | 0x55 | Same as above |
| CX25601N | 0x6B | Same as above |
| SC7A20H | 0x19 | Same as above |
| QMC6309 | 0x7C | Same as above |
| OV2710 | 0x36 | SCL70 / SDA71 |

### 7.4 Peripheral Block Diagram

```mermaid
flowchart LR
    subgraph bk["BK7259"]
        i2c["I2C 45/46"]
        i2s["I2S0 34-37"]
        dsi["MIPI-DSI"]
        csi["MIPI-CSI"]
        sdio["SDIO1 14/15/16"]
        uart2["UART2 53/54"]
        uart1["UART1 42/43"]
        cam_i2c["SCCB 70/71"]
    end

    dsi --> lcd["NV3051F 720x720"]
    i2c --> gt["GT911"]
    i2c --> bq["CX2271 / BQ27220"]
    i2c --> chg["CX25601N"]
    i2c --> acc["SC7A20H"]
    i2c --> mag["QMC6309"]
    i2s <--> bh["BH1098"]
    uart2 <--> bh
    bh --> pa["NS4150B speaker"]
    bh --> sd_pwr["SD power P5"]
    bh --> cam_ldo["Camera LDO P24"]
    csi <--> ov["OV2710"]
    cam_i2c <--> ov
    sdio <--> sd["microSD"]
    uart1 <--> nt26["NT26"]
```

## 8. Schematic Notes

Source comments often refer to schematic page names, such as "控制蓝牙、4G、马达、功放" (control of Bluetooth, 4G, motor and power amplifier). The following points directly affect the software:

1. **GPIO51** must turn on the display module power before the panel is reset or the GT911 is probed.
2. BH1098, 4G, motor and PA have power only after **GPIO47** is turned on. The first `btgpio ping` often times out; just retry.
3. Analog audio goes only through the BH1098. In the schematic, the BK7259 on-chip DAC pins are not connected to the speaker, so the speaker is silent when `audio rec/play/mp3` uses the on-chip path.
4. The camera LDO is controlled by BH1098 P24, not BK GPIO24.
5. Type-C always goes through the CH334P hub: one branch to the CH340 console and one to BK7259 USB. The virtual USB drive does not require switching P17.

For expander pin polarity, AT modes and USB enumeration, the on-board measurements in [BH1098 Notes](bh1098-notes.md) are authoritative.
