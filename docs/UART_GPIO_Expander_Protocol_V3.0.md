中文 | [English](en/UART_GPIO_Expander_Protocol_V3.0.md)

# UART GPIO 扩展协议 V3.0

主机适配本芯片从机。命令按脚操作，一帧做完一件事。无双沿中断，主机指定上升或下降；中断后从机主动发 `EVENT`（UART 全双工，不等空闲）。

- `GET_INFO.VER = 0x03`
- 从机：`service/component/gpio_ext`
- 物理口：BH1098_dongle 的 UART1，与原有 AT 指令共用（TX=GPIO7，RX=GPIO8）
- 波特率：沿用 AT 配置 `sys_info.at_cmd_uart_baud`，默认 115200，8N1、无流控；不是 UART0 debug/HCI 的 `UART_CMD_DEVICE_BAUDRATE`
- 默认地址：`0x01`
- 功能开关：`projects/BH1098/dongle/inc/user_config.h` 中的 `GPIO_EXT_ENABLE`，本工程默认启用；其他工程默认关闭。

### BH1098_dongle AT 兼容约定

- 原有 `AT+指令\r` 格式、指令回调、AT 应答格式及 `AT+SUARTBAUD` 配置保留；也可发送 `\r\n`，尾部 `\n` 会忽略。
- UART1 按流解析：帧头 `A5` 后按 `LEN` 收齐二进制请求，帧内的 `00`、`0D`、`0A`、`A5` 和 `AT+` 均视为数据；AT 与二进制请求可连续交替发送，也可分包发送。
- 超过最大 PAYLOAD（8 字节）的请求按声明长度丢弃剩余字节，随后回复 LEN 错误；不会把其中的文本当作 AT 指令执行。
- GPIO 应答和 EVENT 都是原生二进制帧，不加 AT 文本前后缀。UART0 的 debug/HCI 通路沿用原有实现。
- 完整 `AT+` 前缀后的参数按文本接收到 `\r`，支持含 `A5` 字节的 UTF-8 名称；请将 GPIO 二进制请求放在 AT 行结束后发送。
- GPIO0/1（UART0）及 GPIO7/8（UART1）保留。可通过 `GPIO_EXT_RESERVED_MASK` 增加其他保留脚。
- 初始化沿用参考实现：建立全输入的软件默认状态，不修改现有板级 pinmux；实际引脚变更发生在 WRITE_PIN、CONFIG_INT 或 RESET。

## 1. 硬件约定

- `PIN` = 芯片 GPIO 号，从 0 起。脚数见 `GET_INFO.GPIO_COUNT`（BH1098 = 32）。
- 中断硬件只有单沿。`MODE` 只能是关 / 上升 / 下降。
- UART 命令口、log 口的 TX/RX 脚保留：写电平和配中断会失败，硬件不动。
- 除 UART 外的 GPIO 由本从机占用。

## 2. 帧

请求：`A5 | ADDR | SEQ | CMD | LEN | PAYLOAD[LEN] | CRC_H | CRC_L`

应答：`A5 | ADDR | SEQ | CMD|80 | STATUS | LEN | PAYLOAD | CRC`

CRC-16/CCITT-FALSE，覆盖 ADDR～PAYLOAD，初值 `FFFF`，多项式 `1021`。

`EVENT` 不是应答：`SEQ=00`，`CMD=C0`（不或 80），中断后主动发，不等 UART 空闲。

| STATUS | 含义 |
| --- | --- |
| `00` | 成功 |
| `01` | CRC 错（应答 CMD=`FF`） |
| `02` | 未知命令 |
| `03` | LEN 错 |
| `04` | PIN 非法 |
| `05` | 参数非法（UART 保留脚、VAL/MODE 非法） |

ADDR 不对则静默。

## 3. 命令（6 条）

| CMD | 名称 | 请求 | 成功应答 |
| --- | --- | --- | --- |
| `00` | PING | 无 | 无 |
| `01` | WRITE_PIN（输出） | PIN, VAL | PIN, VAL |
| `02` | READ_PIN | PIN | VAL |
| `03` | CONFIG_INT（输入） | PIN, MODE | PIN, MODE |
| `04` | GET_INFO | 无 | VER, GPIO_COUNT, FLAGS |
| `05` | RESET | 无 | 无，发完应答后恢复默认 |

`VAL`：`00` 低，`01` 高。

`MODE`：`00` 输入且关中断，`01` 上升沿，`02` 下降沿。

`GET_INFO.FLAGS` bit0 = 支持中断上报。

`EVENT`（从机→主机）：`LEN=02`，`PIN, MODE`。发出即清该脚 pending。

### 一帧的语义

- **WRITE_PIN**：该脚改成输出并驱动 `VAL`，同时关掉该脚中断。拉高/拉低只发这一帧。
- **READ_PIN**：读当前电平，不改输入/输出。默认上电全是输入。
- **CONFIG_INT**：该脚改成输入（先 `enable_input`，这颗 SoC 外部中断必须输入使能才有效），再打开内部上拉并挂沿。`MODE=1/2` 选沿；`MODE=0` 只做输入、不中断。按键对地配下降沿：空闲为高，按下 1→0 上报 `EVENT`。
- **RESET**：全输入、中断全关。

配下降沿后一直等 1→0，不会改成上升沿。脚已经是低时，要先变高再拉低才会进中断。

## 4. 示例（ADDR=`01`，GPIO18=`0x12`）

PING：

```
发 A5 01 01 00 00 C5 44
收 A5 01 01 80 00 00 F6 B3
```

GET_INFO（BH1098）：

```
发 A5 01 02 04 00 50 D0
收 A5 01 02 84 00 03 03 20 01 10 C4
```

拉高 GPIO18（一帧）：

```
发 A5 01 03 01 02 12 01 C8 86
收 A5 01 03 81 00 02 12 01 14 9E
```

拉低 GPIO18：

```
发 A5 01 03 01 02 12 00 D8 A7
收 A5 01 03 81 00 02 12 00 04 BF
```

读 GPIO18：

```
发   A5 01 05 02 01 12 68 3A
收高 A5 01 05 82 00 01 01 7B A7
收低 A5 01 05 82 00 01 00 6B 86
```

GPIO18 下降沿中断（一帧）：

```
发 A5 01 04 03 02 12 02 72 59
收 A5 01 04 83 00 02 12 02 A8 3F
```

把 18 从高拉到低后，主动上报：

```
   A5 01 00 C0 00 02 12 02 51 24
```

上升沿把 `MODE` 换成 `01`：`A5 01 04 03 02 12 01 42 3A`，EVENT 为 `A5 01 00 C0 00 02 12 01 61 47`。

关掉中断（脚保持输入）：

```
发 A5 01 06 03 02 12 00 16 98
收 A5 01 06 83 00 02 12 00 03 3D
```

## 5. 时序

UART 全双工：从机收主机命令的同时可以发 `EVENT`。`EVENT` 的 `CMD=C0 SEQ=00`，主机按帧解析即可，不要把它当成上一条命令的应答。

`EVENT` 不在 GPIO ISR 里直接写串口。BH1098_dongle 在初始化时创建信号量和 `UART1_GPIO_EVT` 任务，ISR 只记录 pending 并释放信号量；任务通过 `bh_uart_write` 发送。TX 走独立队列，可与正在进行的 RX 并行。GPIO pending 的任务侧读改写受中断临界区保护。

RESET 应答发送成功后，按当前 UART1 波特率等待最多 128 个 FIFO 字节加 1 个移位寄存器字节的发送时间（8N1），并补偿任务 tick 取整，随后恢复 GPIO 默认值。RESET 应答发送失败则取消本次复位，不会在后续 WRITE_PIN 应答后触发。

残帧从机一直等 LEN，主机超时重发。

## 6. 上板验收

- 上板验收：先发送 `AT+GVER\r` 确认原有应答，再发送本节 PING/GET_INFO 示例；GPIO18 输出与 CONFIG_INT/EVENT 需连接实际 GPIO 信号验证。
