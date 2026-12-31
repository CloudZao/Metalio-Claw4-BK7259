[中文](../BH1098交互注意事项.md) | English

# BH1098 Notes

Board: Xiaozhi AI Voice-Chat Development Board BK7259-AI-3.95-inch V1.0. Analog audio and several power / switching pins are on the **BH1098 (U9/U100)**, not on the BK7259. The host communicates with it only through the **UART2 expander protocol + AT** and as an **I2S0 slave**.

For the frame format, see [UART GPIO Expander Protocol V3.0](UART_GPIO_Expander_Protocol_V3.0.md). This document only records conventions measured on the board and known pitfalls.

## 1. Power-Up Sequence

The BH1098 shares the **BK7259 GPIO47** power rail with 4G / motor / PA (`1` = on). `usr_gpio_cfg.h` outputs low by default, so the chip is off.

1. `GPIO47 = 1`
2. Wait for the chip to start (about 1–2 s; the code sends up to 10 PINGs at 100 ms intervals)
3. Then send expander protocol or AT commands

**Do not turn off GPIO47**: the camera shuts down and 4G drops as well. The CLIs in this project only turn it on, never off.

A timeout on the first PING is very common (`recv data timeout:300`). It is fine as long as a retry succeeds.

## 2. Communication Ports

| Side | Port | Pins |
|---|---|---|
| BK7259 | UART2, 115200 8N1 | RX=GPIO53, TX=GPIO54 |
| BH1098 | UART1, shared with AT | TX=P7, RX=P8 (through R30/R31, 0Ω) |

- Frame header `0xA5` → binary expander protocol (ADDR=`0x01`)
- Anything else → AT text, ending with `\r\n` (the chip ignores lines that end with only `\r`)
- **Do not** use `arggpio -i 17` to drive BH1098 P17. `arggpio` controls the BK7259's own GPIOs. Use `ap_cmd btgpio` for expander pins

Implementation: `ap/components/bt_gpio_ext/`.

## 3. Expander Pins (Measured Polarity Is Authoritative)

| Pin | Net | Purpose | Active level | Notes |
|---|---|---|---|---|
| P4 | FSUSB42 SEL | Speaker analog source | **1** = BH1098 Z_OUTP/N; 0 = 4G/ES8311 | Labeled "差分声音输入切换" (differential audio input switch) in the schematic; with P4=0 the local I2S/A2DP speaker is silent |
| P5 | SD1_VDD | TF card power | **0 = on** (opposite of "1 = on" in the schematic) | Measured diode path; wrong polarity causes CMD7 failures / undervoltage |
| P17 | FSW7227 SEL | Type-C side | **Keep at 0** | See section 5; **do not switch it for the USB drive** |
| P24 | Camera LDO EN | DVDD_1V8 / AVDD_1V5 | **1 = on** | Not BK GPIO24 (GR901 is not populated) |
| P25 | PA_EN | NS4150B amplifier | **1 = on** | Not a BK GPIO |

**Never send the expander protocol's `RESET(0x05)` command**: it returns the pins to input, so P24 drops and the camera LDO turns off.

## 4. AT / Working Modes

After power-up, the dongle enters **Mode 1** (local I2S) by itself.

| Mode | Meaning | On this board |
|---|---|---|
| Mode 1 | Local I2S PCM, BH1098 is the I2S master | Recording / WAV playback / 1 kHz tone |
| Mode 3 | A2DP | Used when playing audio from a phone over Bluetooth |

**Do not** send `AT+MODE=1` when already in Mode 1: the chip prints `workmode 1, reboot to apply`, reboots and resets the volume to zero. `audio bt tone/play/rec` already skips `AT+RX=2` / `AT+MODE=1`. Only `ap_cmd audio bt mode` forces it, for A/B comparison.

`AT+RX=2` switches the receive path. Mode 1 recording on this board does not need it.

## 5. Type-C / USB (and P17)

Type-C **always goes through the CH334P hub**:

- Hub Port1: CH340 console
- Hub Port3: BK7259 `USB_DP` / `USB_DN` (analog PHY, not the IO multiplexing of GPIO12/13)
- The virtual USB drive and the CH340 appear **side by side**, so the console does not need to be switched away

Therefore:

- `msc on` **only sets P17 to 0**; do not set it to 1
- `arggpio` cannot control P17
- Keep GPIO12/13 high impedance; the analog PHY takes over D+/D-

If Windows shows `USB\VID_0000&PID_0002`, the descriptor request failed (hub / cable / contact); it does not mean the VID is misconfigured. A successful enumeration shows `VID_25A7&PID_0100` and a drive letter. FatFS and USB MSC **cannot use SDIO at the same time**: `msc on` unmounts first.

## 6. Audio (I2S)

The analog microphone and speaker are both on the BH1098. The BK7259 on-chip DAC (GPIO38/39) is not routed out in the schematic, so the speaker is silent when `audio rec/play/mp3` uses the on-chip path.

I2S0 (BK7259 is the **slave**):

| BK7259 | Function |
|---|---|
| GPIO34 | WS |
| GPIO35 | BCK |
| GPIO36 | DOUT |
| GPIO37 | DIN |

Format: Philips, 16 kHz, 32-bit stereo slot, 16-bit samples left-aligned. Recording has been verified; the speaker in Mode 1 requires **P4=1 and P25=1**.

## 7. Camera

Turn on GPIO47 first, then `WRITE_PIN P24=1`, then CSI. If P24 has dropped, the LDO is off; the sensor driver itself is not the problem.

## 8. CLI

```text
ap_cmd btgpio ping
ap_cmd btgpio info
ap_cmd btgpio write <pin> <0|1>
ap_cmd btgpio read <pin>
ap_cmd btgpio at AT+GVER

ap_cmd audio bt rec /sd0/mic.wav 3
ap_cmd audio bt play /sd0/mic.wav
ap_cmd audio bt tone
ap_cmd audio pa on|off          # P4=1 + P25

ap_cmd camera detect            # Sets P24 high internally
ap_cmd msc on|off|stat          # Does not switch P17
```

Once the SD card is mounted, P17 reads and writes are appended to `/sd0/btgpio.log`, so they can still be read from the card if the console is lost.

## 9. Code Entry Points

| File | Contents |
|---|---|
| `ap/components/bt_gpio_ext/` | UART2 host side |
| `ap/cli/audio_cli.c` | Mode 1 I2S, P4/P25 |
| `ap/cli/storage_cli.c` | P5, P17=0, MSC |
| `ap/cli/camera_cli.c` | P24 |
| `ap/cli/gpio_cli.c` | `arggpio` (BK7259 GPIOs only) |
