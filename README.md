# esp32-w5100s

An [ESP-IDF](https://github.com/espressif/esp-idf) `esp_eth` driver for the WIZnet W5100S on SPI. Like ESP-IDF's W5500 driver, it uses the chip as a plain Ethernet MAC: socket 0 runs in MACRAW mode with all 8 KB of transmit and 8 KB of receive buffer, and lwIP does everything above it. The chip's own TCP/IP stack is unused.

- **Status:** 0.1.0. Tested on an ESP32-S3 (RAK3312) with a RAK13800 module (W5100S-L), ESP-IDF 5.5. The example builds for the ESP32, ESP32-S3 and ESP32-C3.
- **ESP-IDF:** 5.5 and later. It uses only public `esp_eth` API, which ESP-IDF 6.0 keeps.
- **Licence:** Apache-2.0.

## Install

```
idf.py add-dependency "xoseperez/esp32-w5100s^0.1.0"
```

## Use

The chip goes on an SPI bus like any `esp_eth` SPI module. [`examples/basic`](examples/basic) is a complete application; in short:

```c
#include "esp_eth.h"
#include "esp_eth_mac_w5100s.h"
#include "esp_eth_phy_w5100s.h"

spi_device_interface_config_t device = {
    .mode = 0,
    .clock_speed_hz = 8 * 1000 * 1000,
    .spics_io_num = CS_GPIO,
    .queue_size = 20,
};
eth_w5100s_config_t w5100s = ETH_W5100S_DEFAULT_CONFIG(SPI2_HOST, &device);
w5100s.int_gpio_num = INT_GPIO;   // or -1, and leave poll_period_ms at 10
w5100s.poll_period_ms = 0;

eth_mac_config_t mac_config = ETH_MAC_DEFAULT_CONFIG();
eth_phy_config_t phy_config = ETH_PHY_DEFAULT_CONFIG();
phy_config.reset_gpio_num = RST_GPIO; // or -1

esp_eth_mac_t *mac = esp_eth_mac_new_w5100s(&w5100s, &mac_config);
esp_eth_phy_t *phy = esp_eth_phy_new_w5100s(&phy_config);
esp_eth_config_t config = ETH_DEFAULT_CONFIG(mac, phy);
esp_eth_handle_t eth;
ESP_ERROR_CHECK(esp_eth_driver_install(&config, &eth));

// The W5100S has no address of its own
uint8_t addr[6];
ESP_ERROR_CHECK(esp_read_mac(addr, ESP_MAC_ETH));
ESP_ERROR_CHECK(esp_eth_ioctl(eth, ETH_CMD_S_MAC_ADDR, addr));
```

Then attach it to a netif (`esp_eth_new_netif_glue()`) and `esp_eth_start()` it, as for any ESP-IDF Ethernet driver. Before creating the driver, initialise the SPI bus with DMA (`SPI_DMA_CH_AUTO`); with an interrupt line, also install the GPIO ISR service (`gpio_install_isr_service(0)`).

### Configuration

- **SPI device:** mode 0. Leave `command_bits` and `address_bits` at 0 and the driver sets the W5100S's frame (an 8-bit opcode and a 16-bit address); any other values are rejected. Don't set `cs_ena_pretrans`: in full duplex, ESP-IDF's SPI master then drops the command and address phases.
- **Interrupt or polling:** exactly one of `int_gpio_num` (the chip's INTn, active low) and `poll_period_ms`. Polling every 10 ms adds about 5 ms to a frame's reception on average.
- **Reset:** with `reset_gpio_num` set, the PHY driver pulses RSTn for 100 µs and waits 65 ms (the chip answers 60.3 ms after release). Without it, the MAC resets the chip through `MR[RST]`.
- **A custom SPI driver** can replace ESP-IDF's through `custom_spi_driver`, as with the W5500.

### SPI clock

**Use 8 MHz unless you have measured your board.** The W5100S needs 6 internal clock cycles plus 30 ns from a read's address to its first data byte: 90 ns at its normal 100 MHz clock (WIZnet's erratum 1 for the W5100S). Pins routed through the ESP32's GPIO matrix add about 25 ns more, which bounds the clock at about 8.7 MHz.

On an ESP32-S3 with a RAK13800 on GPIO-matrix pins, a sweep of 100,000 register reads and 16 MB of buffer traffic per clock read cleanly up to 20 MHz and failed at 26.7 MHz. But while the PHY resets, the chip's clock drops to 25 MHz and reads need four times longer: reads inside that window already failed at 10 MHz, and were clean at 8 MHz. The driver holds its reads back during those windows (below), but a read already in flight when another task resets the PHY can still land in one, so 8 MHz is the default with margin. On pins the SPI host reaches through IO MUX, the bound would be about 11 MHz; that hasn't been measured.

On the ESP32-S3, `input_delay_ns` changes nothing in full duplex (ESP-IDF's `spi_ll_set_miso_delay()` is empty there), so it can't buy a higher clock.

## What the driver handles that the W5500 driver doesn't need to

- **Ring buffers the host wraps.** Each socket buffer is an 8 KB ring the host addresses directly (transmit at `0x4000`, receive at `0x6000`), and the chip doesn't wrap the host's accesses. Transfers that cross the end are split in two.
- **The low-clock windows.** Every write to `PHYCR1` that resets the PHY or wakes it from power-down opens a short window (2 ms after a reset, 10 ms after power-down) that reads wait out; during power-down, reads are refused.
- **The PHY lock.** The four PHY registers are written between `PHYLCKR` unlock and lock. `PHYCR1[RST]` resets the PHY on 1, though the datasheet's text says 0.
- **The chip's own ARP replies.** In MACRAW mode the W5100S answers ARP requests for its own IP address (`SIPR`) by itself, and can't be told not to. At its reset value it answers requests for 0.0.0.0, so the driver sets `SIPR` to 127.0.0.1, which no host resolves over a LAN. Pings are blocked with `MR[PB]`. lwIP gives every answer.
- **An out-of-step receive ring.** A frame size that can't be right (below 60 or above 1,514 bytes, or more than the chip holds) makes the driver move its read pointer to the chip's write pointer: what the ring holds is dropped, and reception goes on from a frame boundary. Each such resynchronisation is logged and counted.

## Counters

```c
eth_w5100s_stats_t stats;
esp_eth_ioctl(eth, ETH_W5100S_CMD_G_STATS, &stats);
```

`rx_frames`, `tx_frames`, the transfers split at a ring's end (`rx_header_splits`, `rx_payload_splits`, `tx_splits`), `rx_resyncs`, and the reads that waited out or were refused during a low-clock window (`clock_low_waits`, `clock_low_refusals`). `ETH_W5100S_CMD_RESYNC_RX` runs the receive-ring resynchronisation on request, to exercise it.

## Limits

- 8 KB of receive and 8 KB of transmit buffer (five full-size frames each way), against the W5500's 16 KB.
- Frames of up to 1,514 bytes; 10/100 Mb/s.
- As in ESP-IDF's W5500 driver, the receive task and the transmit path issue socket commands from two tasks without a socket-level lock, and a transmit that times out can leave its completion flag for the next one.

## Measured

ESP32-S3 (RAK3312 on a RAK19007) with a RAK13800, SPI at 8 MHz through the GPIO matrix, 100 Mb/s full duplex, ESP-IDF 5.5.3:

| Check | Result |
|---|---|
| 100,164 echo requests, 0–1,472 bytes, 10 ms apart | all answered, no corrupted payload |
| Round trip, 56 / 1,472 bytes | 1.7 / 4.9 ms with the interrupt line; 6.5–8.1 / 9.4–9.8 ms polled every 10 ms (pings 10 ms apart fall into step with the poll, so this varies between runs) |
| Link loss (the far end's port taken down), 35 times | seen within 2 s each time, at most 1.81 s (`esp_eth`'s 2 s link poll) |
| ARP and filtering | one ARP reply per request, none for 0.0.0.0; frames for other MACs dropped |
| Receive-ring resynchronisation, 50 on request under 100 pings/s | no reception stall, no loss |
| Memory | 17.0 KB of flash at `-O2` (17.9 KB at the example's default `-Og`), 26 bytes of IRAM, no static RAM; 200 + 92 + 8 bytes of driver state, a 1,522-byte DMA receive buffer, a 4 KB receive-task stack (1.45 KB used at most). An application that never calls the constructors links none of it |

## Origin

Adapted from ESP-IDF **v5.5.3**'s W5500 driver (Apache-2.0):

| File | ESP-IDF file |
|---|---|
| `src/esp_eth_mac_w5100s.c` | `components/esp_eth/src/spi/w5500/esp_eth_mac_w5500.c` |
| `src/esp_eth_phy_w5100s.c` | `components/esp_eth/src/spi/w5500/esp_eth_phy_w5500.c` |
| `src/w5100s.h` | `components/esp_eth/src/spi/w5500/w5500.h` |
| `include/esp_eth_mac_w5100s.h` | the W5500 section of `components/esp_eth/include/esp_eth_mac_spi.h` |
| `include/esp_eth_phy_w5100s.h` | the W5500 declaration in `components/esp_eth/include/esp_eth_phy.h` |
| `src/w5100s_ring.c`, `src/w5100s_ring.h` | none: new code |

The derived files keep Espressif's copyright line, add ours, and say at the top that they were adapted. The structure is the W5500 driver's: the receive task with its interrupt or poll timer, the mediator glue, the automatically sized receive buffers, the multicast count and the PHY's state handling. What changed is what the two chips do differently:

**`esp_eth_mac_w5100s.c`**

- `w5100s_spi_init`: the frame is an opcode (`0x0F` read, `0xF0` write) then a 16-bit address, so the device has `command_bits` 8 and `address_bits` 16; the W5500 sends the address first and a control byte after it.
- `w5100s_read`, `w5100s_write`: a flat 16-bit address, no block-select bits. Reads first check the low-clock window.
- `w5100s_clock_ready`, `w5100s_clock_low_for` (new): the low-clock windows. The deadline is set just before the `PHYCR1` write that starts a window, and readers check it again after waiting, so a longer window opened meanwhile by another task isn't missed. This sits above the SPI driver, so a custom SPI driver gets it too.
- `w5100s_write_buffer`, `w5100s_read_buffer`, `w5100s_read_rx_header`: transfers past a ring's end are split with `w5100s_ring_spans()`, and counted.
- `w5100s_read16`, `w5100s_write16`, `w5100s_read16_stable`: big-endian 16-bit registers; counters the chip updates (`Sn_TX_FSR`, `Sn_RX_RSR`) are read until two reads agree.
- `w5100s_reset`: `MR[RST]`, polled until it clears. It leaves the PHY running (measured), so it opens no low-clock window. A timeout names the last `MR` value read, so a bus where nothing answers (all ones: no chip driving MISO) can be told from a chip that is there but stuck in reset.
- `w5100s_verify_id`: `VERR` must read `0x51`.
- `w5100s_setup_default`: sockets 1–3 give up their buffers before socket 0 takes 8 KB of each; `MR[PB]` by read-modify-write; `SIPR` = 127.0.0.1; multicast block in `S0_MR2` (`MMBLK`); `S0_MSS` = 1514 before OPEN, as the datasheet asks (it reads 0 after the write and 1472 once open, and full-size frames pass either way); `INTPTMR` instead of the W5500's `INTLEVEL`.
- `emac_w5100s_start`: checks that socket 0 really opened in MACRAW mode.
- `w5100s_rx_size_sane`, `w5100s_resync_rx` (new): the out-of-step ring.
- `emac_w5100s_read_phy_reg`, `emac_w5100s_write_phy_reg`: four PHY registers instead of one, writes inside `PHYLCKR` unlock and lock; `PHYCR1` is kept in memory, since reads are refused during power-down.
- `emac_w5100s_add_mac_filter`, `emac_w5100s_del_mac_filter`, `emac_w5100s_set_all_multicast`: one multicast block bit for IPv4 and IPv6 alike; both kinds count towards unblocking it.
- `emac_w5100s_task`: a read error that persists (as during power-down) ends the receive loop instead of spinning; the frames left are read at the next interrupt or poll.
- `emac_w5100s_transmit`: frames of at most 1,514 bytes; the link check reads `PHYSR0[LNK]`.
- `emac_w5100s_custom_ioctl` (new): the counters and the resynchronisation request.
- `emac_w5100s_init`: the interrupt line is set up with `gpio_config()`, not ESP-IDF's private GPIO calls.

**`esp_eth_phy_w5100s.c`**

- `w5100s_reset_hw`: RSTn low for 100 µs, then 65 ms; the pad is reset to its GPIO function first, since on the ESP32-S3 it may be a JTAG pad.
- `w5100s_reset`, `w5100s_phy_reset`: one write of `PHYCR1[RST]` = 1; the bit clears itself. (The W5500 writes 0, then 1.)
- `w5100s_update_link_duplex_speed`: `PHYSR0`'s speed and duplex bits read 1 for 10 Mb/s and half duplex, the reverse of the W5500's.
- `w5100s_autonego_ctrl`, `w5100s_set_speed`, `w5100s_set_duplex`: the mode goes to the write-only `PHYCR0` and takes effect at the next PHY reset; the current mode is read back from `PHYSR0`.
- `w5100s_pwrctl`: `PHYCR1[PWDN]`, written only when it changes.

### Picking up ESP-IDF's fixes

ESP-IDF 6.0 moved the W5500 driver to [esp-eth-drivers](https://github.com/espressif/esp-eth-drivers), rewritten on a shared WIZnet layer, so the v5.5 files this driver came from no longer change. Fixes worth porting show up in the 5.5 branch (`git diff v5.5.3 <tag> -- components/esp_eth/src/spi/w5500/`) and in esp-eth-drivers' `w5500/` and `wiznet_common/`; they are ported by hand.

## Licence

Apache-2.0: see [LICENSE](LICENSE). Copyright Espressif Systems (Shanghai) CO LTD for the parts adapted from ESP-IDF, and Xose Pérez.
