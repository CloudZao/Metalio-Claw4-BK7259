[中文](README.md) | English

# BK7259 xingzhi-ai-395

<p align="center">
  <img src="brochure.png" alt="BK7259-AI-3.95-inch Xiaozhi AI voice-chat development board" width="400">
</p>

Application project for the Xiaozhi AI voice-chat development board (BK7259-AI-3.95-inch V1.0). It uses a BK7259 main controller, a 3.95-inch NV3051F 720×720 MIPI display, GT911 touch, an NT26 4G module and BH1098 Bluetooth audio. The UI is built with LVGL v9 on the Armino SMP SDK. The SDK is not included in this repository.

On this board, Wi-Fi is built into the BK7259, while audio and several power-control pins are on the BH1098.

## Quick Start

Use SDK `release/v4.0.1.13` and apply the [SDK patch](docs/en/build-and-flash.md#sdk-patch) before the first build. Without it, the boot animation and other videos will not play properly.

```bash
cd ~/bk7259-ai-395
make bk7259 SDK_DIR=/home/xbox/bk_avdk_smp
```

Firmware: `build/bk7259/bk7259-ai-395/package/all-app.bin`

After changing `defconfig`, delete the generated configuration before rebuilding:

```bash
rm -rf build/bk7259/bk7259-ai-395/{bk7259_ap,bk7259}/config
```

## Documentation

The full manual is organized by chapter. The Chinese version is in `docs/` and the English version is in `docs/en/`:

| Chapter | Document |
|:---|:---|
| 1–8 Product, features, architecture, specifications, pins, schematic | [docs/en/product-and-hardware.md](docs/en/product-and-hardware.md) |
| 9–12 Software architecture, Xiaozhi, built-in apps, protocols, SD paths | [docs/en/software-and-apps.md](docs/en/software-and-apps.md) |
| 13–15 Environment, build and flash, debugging and FAQ | [docs/en/build-and-flash.md](docs/en/build-and-flash.md) |
| Project/SDK boundaries, commit rules | [docs/en/development-guide.md](docs/en/development-guide.md) |
| BH1098 power-up, expander pin polarity, AT / USB | [docs/en/bh1098-notes.md](docs/en/bh1098-notes.md) |
| UART GPIO expander protocol frame format | [docs/en/UART_GPIO_Expander_Protocol_V3.0.md](docs/en/UART_GPIO_Expander_Protocol_V3.0.md) |

Documentation index: [docs/en/README.md](docs/en/README.md)
