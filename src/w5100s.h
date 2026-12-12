/*
 * SPDX-FileCopyrightText: 2020-2023 Espressif Systems (Shanghai) CO LTD
 * SPDX-FileCopyrightText: 2026 Xose Pérez
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Registers of the WIZnet W5100S. Adapted for the W5100S from ESP-IDF v5.5.3's
 * components/esp_eth/src/spi/w5500/w5500.h. Addresses and bits from the W5100S datasheet v1.2.8;
 * where the datasheet contradicts itself, the measurement on a RAK13800 (W5100S-L) is noted.
 */
#pragma once

/* SPI frame: a control byte, then a 16-bit address, then any number of data bytes; the chip
   increments the address itself. */
#define W5100S_SPI_READ  (0x0F)
#define W5100S_SPI_WRITE (0xF0)

#define W5100S_CHIP_VERSION (0x51) // What VERR reads

/* Common registers. */
#define W5100S_REG_MR      (0x0000) // Mode
#define W5100S_REG_SHAR    (0x0009) // Source MAC address
#define W5100S_REG_SIPR    (0x000F) // Source IP address: the address the chip answers ARP for
#define W5100S_REG_INTPTMR (0x0013) // Interrupt pending time
#define W5100S_REG_IR      (0x0015) // Interrupt
#define W5100S_REG_IMR     (0x0016) // Interrupt mask
#define W5100S_REG_MR2     (0x0030) // Mode 2
#define W5100S_REG_PHYSR0  (0x003C) // PHY status 0
#define W5100S_REG_PHYSR1  (0x003D) // PHY status 1
#define W5100S_REG_PHYCR0  (0x0046) // PHY control 0 (write-only)
#define W5100S_REG_PHYCR1  (0x0047) // PHY control 1
#define W5100S_REG_PHYLCKR (0x0072) // PHY lock (write-only)
#define W5100S_REG_VERR    (0x0080) // Chip version

/* Socket registers: socket n's block starts at 0x0400 + 0x100 * n. Only socket 0 can run MACRAW. */
#define W5100S_SOCK_REG(s, off)       (0x0400 + 0x100 * (s) + (off))
#define W5100S_REG_SOCK_MR(s)         W5100S_SOCK_REG(s, 0x00) // Socket mode
#define W5100S_REG_SOCK_CR(s)         W5100S_SOCK_REG(s, 0x01) // Socket command
#define W5100S_REG_SOCK_IR(s)         W5100S_SOCK_REG(s, 0x02) // Socket interrupt
#define W5100S_REG_SOCK_SR(s)         W5100S_SOCK_REG(s, 0x03) // Socket status
#define W5100S_REG_SOCK_MSS(s)        W5100S_SOCK_REG(s, 0x12) // Socket maximum segment size
#define W5100S_REG_SOCK_RXBUF_SIZE(s) W5100S_SOCK_REG(s, 0x1E) // Socket receive buffer size, in KB
#define W5100S_REG_SOCK_TXBUF_SIZE(s) W5100S_SOCK_REG(s, 0x1F) // Socket transmit buffer size, in KB
#define W5100S_REG_SOCK_TX_FSR(s)     W5100S_SOCK_REG(s, 0x20) // Socket TX free size
#define W5100S_REG_SOCK_TX_RD(s)      W5100S_SOCK_REG(s, 0x22) // Socket TX read pointer
#define W5100S_REG_SOCK_TX_WR(s)      W5100S_SOCK_REG(s, 0x24) // Socket TX write pointer
#define W5100S_REG_SOCK_RX_RSR(s)     W5100S_SOCK_REG(s, 0x26) // Socket RX received size
#define W5100S_REG_SOCK_RX_RD(s)      W5100S_SOCK_REG(s, 0x28) // Socket RX read pointer
#define W5100S_REG_SOCK_RX_WR(s)      W5100S_SOCK_REG(s, 0x2A) // Socket RX write pointer
#define W5100S_REG_SOCK_IMR(s)        W5100S_SOCK_REG(s, 0x2C) // Socket interrupt mask
#define W5100S_REG_SOCK_MR2(s)        W5100S_SOCK_REG(s, 0x2F) // Socket mode 2

/* Buffer memory. All 8 KB of each goes to socket 0. Where the rings sit was checked on a RAK13800
   with real frames, since the datasheet's memory map and its example code disagree. */
#define W5100S_TX_BASE   (0x4000)
#define W5100S_RX_BASE   (0x6000)
#define W5100S_RING_SIZE (0x2000)
#define W5100S_RING_KB   (8)

#define W5100S_MR_RST (1 << 7) // Software reset; clears itself
#define W5100S_MR_PB  (1 << 4) // Ping block: the chip doesn't answer pings itself

#define W5100S_IMR_SOCK0 (1 << 0) // Socket 0 interrupt

#define W5100S_PHYSR0_LNK    (1 << 0) // Link up
#define W5100S_PHYSR0_FSPD   (1 << 1) // Link speed: 1 = 10 Mb/s, 0 = 100 Mb/s
#define W5100S_PHYSR0_FDPX   (1 << 2) // Link duplex: 1 = half, 0 = full
#define W5100S_PHYSR0_DPX    (1 << 3) // Configured duplex: 1 = half
#define W5100S_PHYSR0_SPD    (1 << 4) // Configured speed: 1 = 10 Mb/s
#define W5100S_PHYSR0_AUTO   (1 << 5) // 1 = autonegotiation off
#define W5100S_PHYSR0_CABOFF (1 << 7) // Cable unplugged

#define W5100S_PHYSR1_ACT (1 << 7) // PHY active, after a PHY reset completes

/* PHYCR0 operating modes; they take effect at the next PHY reset. */
#define W5100S_PHYCR0_AUTO     (0x00)
#define W5100S_PHYCR0_100_FULL (0x04)
#define W5100S_PHYCR0_100_HALF (0x05)
#define W5100S_PHYCR0_10_FULL  (0x06)
#define W5100S_PHYCR0_10_HALF  (0x07)

/* PHYCR1. Writing 1 to RST starts a PHY reset, and the bit clears itself when the PHY is active
   again. The datasheet's text says a reset starts on 0, and gives 0x41 as the reset value; the
   chip reads 0x40 after a reset and resets its PHY on 1 (measured on a RAK13800). */
#define W5100S_PHYCR1_RST  (1 << 0)
#define W5100S_PHYCR1_PWDN (1 << 5) // PHY power-down

#define W5100S_PHYLCKR_UNLOCK (0x53) // Unlocks PHYCR0 and PHYCR1 for writing
#define W5100S_PHYLCKR_LOCK   (0x00) // Any other value locks them

#define W5100S_SMR_MAC_RAW    (0x04)   // MACRAW mode (socket 0 only)
#define W5100S_SMR_MAC_FILTER (1 << 6) // Drop unicast frames for other MAC addresses

#define W5100S_SMR2_MBBLK   (1 << 6) // Block broadcast (MACRAW)
#define W5100S_SMR2_MMBLK   (1 << 5) // Block multicast, IPv4 and IPv6 alike (MACRAW)
#define W5100S_SMR2_IPV6BLK (1 << 4) // Block IPv6 (MACRAW)

#define W5100S_SCR_OPEN  (0x01) // Open command
#define W5100S_SCR_CLOSE (0x10) // Close command
#define W5100S_SCR_SEND  (0x20) // Send command
#define W5100S_SCR_RECV  (0x40) // Recv command

#define W5100S_SSR_MACRAW (0x42) // Socket status once open in MACRAW mode

#define W5100S_SIR_RECV (1 << 2) // Receive done
#define W5100S_SIR_SEND (1 << 4) // Send done

/* The largest MACRAW frame, without its checksum. The datasheet asks for it in Sn_MSS before OPEN. */
#define W5100S_MACRAW_MSS (1514)

/* Each received frame starts with a 2-byte size that counts the 2 bytes themselves. */
#define W5100S_RX_HEADER_LEN (2)
