中文 | [English](README_en.md)

# BK7259 xingzhi-ai-395

<p align="center">
  <img src="brochure.png" alt="BK7259-AI-3.95 寸小智 AI 语音对话开发板" width="400">
</p>

小智 AI 语音对话开发板（BK7259-AI-3.95 寸 V1.0）应用工程。主控 BK7259，3.95 寸 NV3051F 720×720 MIPI 屏 + GT911 触摸 + NT26 4G + BH1098 蓝牙音频。LVGL v9，基于 Armino SMP SDK。SDK 不进本仓库。


本板 Wi-Fi 在 BK7259 片内，音频和若干电源脚在 BH1098 上。

## 快速开始

SDK 使用 `release/v4.0.1.13`，首次编译前需要先应用 [SDK 补丁](docs/开发与烧录.md#sdk-补丁)，否则开机动画等视频无法正常播放。

```bash
cd ~/bk7259-ai-395
make bk7259 SDK_DIR=/home/xbox/bk_avdk_smp
```

固件：`build/bk7259/bk7259-ai-395/package/all-app.bin`

改 `defconfig` 后先删生成配置再编：

```bash
rm -rf build/bk7259/bk7259-ai-395/{bk7259_ap,bk7259}/config
```

## 文档

完整手册按章节组织，中文版在 `docs/`，英文版在 `docs/en/`：

| 章节 | 文档 |
|:---|:---|
| 1–8 产品、特性、架构、规格、引脚、原理图 | [docs/产品与硬件.md](docs/产品与硬件.md) |
| 9–12 软件架构、小智、内置应用、协议、SD 路径 | [docs/软件与应用.md](docs/软件与应用.md) |
| 13–15 环境、编译烧录、调试与 FAQ | [docs/开发与烧录.md](docs/开发与烧录.md) |
| 工程与 SDK 分工、提交规范 | [docs/开发规范.md](docs/开发规范.md) |
| BH1098 上电、扩展脚极性、AT / USB | [docs/BH1098交互注意事项.md](docs/BH1098交互注意事项.md) |
| UART GPIO 扩展协议帧格式 | [docs/UART_GPIO_Expander_Protocol_V3.0.md](docs/UART_GPIO_Expander_Protocol_V3.0.md) |

目录索引：[docs/README.md](docs/README.md)
