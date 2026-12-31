中文 | [English](README_en.md)

# bk_modem（工程内覆盖）

同名覆盖 `bk_avdk_smp/ap/components/bk_modem`，供 **hemi NT26 4G** 使用（低速 PPP + 高速 UART_NIC）。

## 为何放在工程侧

- 公共 SDK 保持原样，不提交 hemi 相关补丁
- 通过顶层 `EXTRA_COMPONENTS_DIRS` → `ap/components` 后注册，覆盖 SDK 组件

## hemi 板级配置（勿改本组件代替）

| 位置 | 内容 |
|------|------|
| `all_boards/hemi/ap/defconfig` | `CONFIG_BK_MODEM`、UART1 脚、MRDY/SRDY、RX DMA |
| `all_boards/hemi/bk7259-xingzhi-hemi.h` | `NT26_*_GPIO` |
| `ap/main/cli/cli_app_modem.c` | CLI：对齐 bk7258_aidk |

## CLI

```text
ap_cmd modem init          # 低速 PPP
ap_cmd modem init nic      # 高速 UART_NIC（2M）
ap_cmd modem deinit
```

（aidk 的 `bk_modem_config init 1 2 / 2 2` 已不再作为 hemi 测试入口。）

## 高速路径要点（相对低速 PPP）

| 项 | 低速 PPP | 高速 UART_NIC |
|--|--|--|
| CLI | `init` / `init 1 2` | `init 2 2` |
| 波特 | 探测后 `AT+IPR` → 921600 | 探测后 `AT+XJCFG` → **2M（XTAL）** |
| 数据面 | PPP | UART 以太网帧 + NAT `192.168.10.2` |
| DMA | 关 | RX DMA + 8K kfifo；TX 同步 |
| 流控 | 不用 | MRDY/SRDY（GPIO40/41） |

## 更新 SDK 后同步

若上游 `bk_modem` 有重要修复，对比 SDK 再合入本目录对应文件。静态 IP 若合入 SDK `net.c`，可去掉工程内 `bk_modem_uart_nic_static_ip_start`。
