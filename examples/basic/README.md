# W5100S basic example

Brings up a WIZnet W5100S on SPI as the board's Ethernet interface: the link comes up, DHCP gives an address, and every 30 seconds the driver's counters are logged, with how much of its receive task's stack has been used at most (`rx_stack_used`, against `rx_task_stack_size` in `eth_mac_config_t`).

```
idf.py set-target esp32s3
idf.py menuconfig      # "W5100S example": SPI host, pins, clock, INTn, RSTn, power switch
idf.py build flash monitor
```

The defaults per target:

| Target | SPI host | SCLK | MOSI | MISO | CS | INTn | RSTn | Power | Tested |
|---|---|---|---|---|---|---|---|---|---|
| ESP32-S3 | SPI3 | 13 | 11 | 10 | 12 | 39 | 41 | 14 | yes: RAK3312 on a RAK19007 base, RAK13800 in the IO slot |
| ESP32 | SPI2 | 14 | 13 | 12 | 15 | 4 | — | — | no |
| ESP32-C3 | SPI2 | 6 | 7 | 2 | 10 | 4 | — | — | no |

On the ESP32, GPIO 12 is a strapping pin (flash voltage) and on the ESP32-C3 GPIO 2 is one too: the W5100S leaves MISO floating while CS is high, so they normally boot fine, but a board that pulls them the wrong way won't.

Expected output:

```
I (...) w5100s.mac: version=0x51
I (...) w5100s_basic: link up: 100 Mb/s, full duplex
I (...) w5100s_basic: address 192.168.1.50, gateway 192.168.1.1
I (...) w5100s_basic: rx_frames=... tx_frames=... rx_splits=... tx_splits=... rx_resyncs=0 clock_low_waits=2
I (...) w5100s_basic: rx_stack_used=.../4096
```
