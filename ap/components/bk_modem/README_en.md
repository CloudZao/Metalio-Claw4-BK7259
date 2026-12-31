[中文](README.md) | English

# bk_modem (Project Override)

Overrides the component of the same name at `bk_avdk_smp/ap/components/bk_modem`. It is used for **hemi NT26 4G** (low-speed PPP + high-speed UART_NIC).

## Why It Lives in the Project

- The shared SDK stays unchanged, with no hemi-specific patches committed to it
- It is registered later through the top-level `EXTRA_COMPONENTS_DIRS` → `ap/components`, so it overrides the SDK component

## hemi Board Configuration (Do Not Change This Component Instead)

| Location | Contents |
|------|------|
| `all_boards/hemi/ap/defconfig` | `CONFIG_BK_MODEM`, UART1 pins, MRDY/SRDY, RX DMA |
| `all_boards/hemi/bk7259-xingzhi-hemi.h` | `NT26_*_GPIO` |
| `ap/main/cli/cli_app_modem.c` | CLI, aligned with bk7258_aidk |

## CLI

```text
ap_cmd modem init          # Low-speed PPP
ap_cmd modem init nic      # High-speed UART_NIC (2M)
ap_cmd modem deinit
```

(aidk's `bk_modem_config init 1 2 / 2 2` is no longer used as the hemi test entry point.)

## High-Speed Path (Compared with Low-Speed PPP)

| Item | Low-speed PPP | High-speed UART_NIC |
|--|--|--|
| CLI | `init` / `init 1 2` | `init 2 2` |
| Baud rate | After probing, `AT+IPR` → 921600 | After probing, `AT+XJCFG` → **2M (XTAL)** |
| Data plane | PPP | Ethernet frames over UART + NAT `192.168.10.2` |
| DMA | Off | RX DMA + 8K kfifo; synchronous TX |
| Flow control | Not used | MRDY/SRDY (GPIO40/41) |

## Syncing After an SDK Update

If the upstream `bk_modem` receives important fixes, compare it with the SDK and merge the changes into the corresponding files here. If static IP support is merged into the SDK's `net.c`, `bk_modem_uart_nic_static_ip_start` in this project can be removed.
