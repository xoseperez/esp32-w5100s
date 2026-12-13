# Changelog

## 0.1.0 (unreleased)

First release. The driver as it runs in an ESP32-S3 LoRaWAN gateway with a RAK13800 module:

- MAC and PHY drivers for the WIZnet W5100S in MACRAW mode, adapted from ESP-IDF v5.5.3's W5500 driver.
- Host-side ring wrapping, the low-clock windows after a PHY reset or power-down, the PHY register lock, `SIPR` set so the chip's own ARP replies stay silent, and receive-ring resynchronisation.
- Driver counters and a resynchronisation request through `esp_eth_ioctl()`.
- A start that fails names the value read: `MR` when the software reset times out (all ones when nothing answers), `VERR` when the version doesn't match.
- Example `examples/basic`: DHCP over a W5100S, with pins and clock in menuconfig; it logs the driver's counters and its receive task's peak stack use every 30 s.
