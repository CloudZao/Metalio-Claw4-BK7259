[中文](../UART_GPIO_Expander_Protocol_V3.0.md) | English

# UART GPIO Expander Protocol V3.0

The host adapts to this chip, which acts as the slave. Commands operate on individual pins, and each frame completes one operation. There is no dual-edge interrupt: the host selects rising or falling edge. After an interrupt, the slave sends `EVENT` on its own (UART is full duplex, so it does not wait for the line to be idle).

- `GET_INFO.VER = 0x03`
- Slave: `service/component/gpio_ext`
- Physical port: UART1 of BH1098_dongle, shared with the existing AT commands (TX=GPIO7, RX=GPIO8)
- Baud rate: uses the AT setting `sys_info.at_cmd_uart_baud`, 115200 by default, 8N1, no flow control; this is not `UART_CMD_DEVICE_BAUDRATE` of the UART0 debug/HCI port
- Default address: `0x01`
- Feature switch: `GPIO_EXT_ENABLE` in `projects/BH1098/dongle/inc/user_config.h`; enabled by default in this project and disabled by default in others.

### BH1098_dongle AT Compatibility

- The existing `AT+command\r` format, command callbacks, AT response format and `AT+SUARTBAUD` setting are preserved. `\r\n` can also be sent; the trailing `\n` is ignored.
- UART1 is parsed as a stream: after the `A5` header, a binary request is received in full according to `LEN`. `00`, `0D`, `0A`, `A5` and `AT+` inside a frame are all treated as data. AT and binary requests can be sent back to back in any order, and can also be split across packets.
- For a request that exceeds the maximum PAYLOAD (8 bytes), the remaining bytes are discarded according to the declared length, and a LEN error is returned. Text inside it is never executed as an AT command.
- GPIO responses and EVENT are raw binary frames without any AT text prefix or suffix. The UART0 debug/HCI path keeps its existing implementation.
- Parameters after a complete `AT+` prefix are received as text until `\r`, so UTF-8 names containing `A5` bytes are supported. Send GPIO binary requests only after the AT line has ended.
- GPIO0/1 (UART0) and GPIO7/8 (UART1) are reserved. Other reserved pins can be added with `GPIO_EXT_RESERVED_MASK`.
- Initialization follows the reference implementation: it sets up a software default state with all pins as inputs and does not change the existing board pinmux. Pins actually change only on WRITE_PIN, CONFIG_INT or RESET.

## 1. Hardware Conventions

- `PIN` = chip GPIO number, starting from 0. For the number of pins, see `GET_INFO.GPIO_COUNT` (BH1098 = 32).
- The hardware supports single-edge interrupts only. `MODE` can only be off / rising / falling.
- The TX/RX pins of the UART command port and log port are reserved: writing a level or configuring an interrupt fails, and the hardware is not changed.
- All GPIOs other than UART pins are owned by this slave.

## 2. Frames

Request: `A5 | ADDR | SEQ | CMD | LEN | PAYLOAD[LEN] | CRC_H | CRC_L`

Response: `A5 | ADDR | SEQ | CMD|80 | STATUS | LEN | PAYLOAD | CRC`

CRC-16/CCITT-FALSE, covering ADDR through PAYLOAD, initial value `FFFF`, polynomial `1021`.

`EVENT` is not a response: `SEQ=00`, `CMD=C0` (not ORed with 80). It is sent by the slave after an interrupt, without waiting for the UART to be idle.

| STATUS | Meaning |
| --- | --- |
| `00` | Success |
| `01` | CRC error (response CMD=`FF`) |
| `02` | Unknown command |
| `03` | LEN error |
| `04` | Invalid PIN |
| `05` | Invalid parameter (reserved UART pin, invalid VAL/MODE) |

If ADDR does not match, the slave stays silent.

## 3. Commands (6)

| CMD | Name | Request | Success response |
| --- | --- | --- | --- |
| `00` | PING | None | None |
| `01` | WRITE_PIN (output) | PIN, VAL | PIN, VAL |
| `02` | READ_PIN | PIN | VAL |
| `03` | CONFIG_INT (input) | PIN, MODE | PIN, MODE |
| `04` | GET_INFO | None | VER, GPIO_COUNT, FLAGS |
| `05` | RESET | None | None; defaults are restored after the response is sent |

`VAL`: `00` low, `01` high.

`MODE`: `00` input with interrupt off, `01` rising edge, `02` falling edge.

`GET_INFO.FLAGS` bit0 = interrupt reporting supported.

`EVENT` (slave → host): `LEN=02`, `PIN, MODE`. Sending it clears the pending flag of that pin.

### What One Frame Does

- **WRITE_PIN**: switches the pin to output, drives `VAL` and turns off the pin's interrupt. A single frame is enough to drive the pin high or low.
- **READ_PIN**: reads the current level without changing the pin direction. All pins are inputs by default after power-up.
- **CONFIG_INT**: switches the pin to input (`enable_input` first, because external interrupts on this SoC only work with input enabled), then enables the internal pull-up and attaches the edge. `MODE=1/2` selects the edge; `MODE=0` makes the pin an input without an interrupt. For a key connected to ground, use the falling edge: the pin is high when idle, and a press (1→0) reports `EVENT`.
- **RESET**: all pins become inputs and all interrupts are turned off.

With the falling edge configured, the slave keeps waiting for 1→0 and never switches to the rising edge. If the pin is already low, it must go high and then low again to trigger the interrupt.

## 4. Examples (ADDR=`01`, GPIO18=`0x12`)

PING:

```
TX A5 01 01 00 00 C5 44
RX A5 01 01 80 00 00 F6 B3
```

GET_INFO (BH1098):

```
TX A5 01 02 04 00 50 D0
RX A5 01 02 84 00 03 03 20 01 10 C4
```

Drive GPIO18 high (one frame):

```
TX A5 01 03 01 02 12 01 C8 86
RX A5 01 03 81 00 02 12 01 14 9E
```

Drive GPIO18 low:

```
TX A5 01 03 01 02 12 00 D8 A7
RX A5 01 03 81 00 02 12 00 04 BF
```

Read GPIO18:

```
TX        A5 01 05 02 01 12 68 3A
RX (high) A5 01 05 82 00 01 01 7B A7
RX (low)  A5 01 05 82 00 01 00 6B 86
```

Falling-edge interrupt on GPIO18 (one frame):

```
TX A5 01 04 03 02 12 02 72 59
RX A5 01 04 83 00 02 12 02 A8 3F
```

After GPIO18 goes from high to low, the slave reports:

```
   A5 01 00 C0 00 02 12 02 51 24
```

For the rising edge, change `MODE` to `01`: `A5 01 04 03 02 12 01 42 3A`; the EVENT is `A5 01 00 C0 00 02 12 01 61 47`.

Turn off the interrupt (the pin stays an input):

```
TX A5 01 06 03 02 12 00 16 98
RX A5 01 06 83 00 02 12 00 03 3D
```

## 5. Timing

UART is full duplex: the slave can send `EVENT` while receiving a host command. `EVENT` has `CMD=C0 SEQ=00`; the host should parse it as its own frame and not mistake it for the response to the previous command.

`EVENT` is not written to the UART directly in the GPIO ISR. BH1098_dongle creates a semaphore and the `UART1_GPIO_EVT` task during initialization. The ISR only records the pending flag and releases the semaphore; the task sends the frame with `bh_uart_write`. TX uses its own queue and can run in parallel with an ongoing RX. Task-side read-modify-write of the GPIO pending flags is protected by an interrupt critical section.

After the RESET response has been sent successfully, the slave waits for the time needed to send up to 128 FIFO bytes plus 1 shift-register byte at the current UART1 baud rate (8N1), compensates for task tick rounding, and then restores the GPIO defaults. If sending the RESET response fails, that reset is cancelled and is not triggered after a later WRITE_PIN response.

For an incomplete frame, the slave keeps waiting for LEN bytes; the host resends after a timeout.

## 6. Board Acceptance

- Send `AT+GVER\r` first to confirm the existing response, then send the PING/GET_INFO examples from section 4. GPIO18 output and CONFIG_INT/EVENT must be verified with real GPIO signals connected.
