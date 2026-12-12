/*
 * SPDX-FileCopyrightText: 2019-2024 Espressif Systems (Shanghai) CO LTD
 * SPDX-FileCopyrightText: 2026 Xose Pérez
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * WIZnet W5100S Ethernet MAC over SPI. Adapted for the W5100S from the W5500 section of
 * ESP-IDF v5.5.3's esp_eth_mac_spi.h: same configuration fields and rules.
 */
#pragma once

#include <stdint.h>

#include "driver/spi_master.h"
#include "esp_eth_com.h"
#include "esp_eth_mac.h"
#include "esp_eth_mac_spi.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief W5100S specific configuration.
 *
 * Exactly one of int_gpio_num and poll_period_ms is used: an interrupt line (int_gpio_num >= 0,
 * poll_period_ms 0), or polling (int_gpio_num -1, poll_period_ms > 0).
 */
typedef struct {
    int int_gpio_num;                          /*!< Interrupt GPIO (INTn, active low), or -1 to poll. */
    uint32_t poll_period_ms;                   /*!< Period of the receive poll when there is no interrupt line. */
    spi_host_device_t spi_host_id;             /*!< SPI host the chip is on. */
    spi_device_interface_config_t *spi_devcfg; /*!< SPI device configuration; command_bits 8 and
                                                          address_bits 16, or both 0 for those. */
    eth_spi_custom_driver_config_t custom_spi_driver; /*!< A custom SPI driver, or ETH_DEFAULT_SPI. */
} eth_w5100s_config_t;

/** @brief Default W5100S configuration: interrupt line unset, polled every 10 ms. */
#define ETH_W5100S_DEFAULT_CONFIG(spi_host, spi_devcfg_p)                                                              \
    {                                                                                                                  \
        .int_gpio_num = -1,                                                                                            \
        .poll_period_ms = 10,                                                                                          \
        .spi_host_id = spi_host,                                                                                       \
        .spi_devcfg = spi_devcfg_p,                                                                                    \
        .custom_spi_driver = ETH_DEFAULT_SPI,                                                                          \
    }

/** Driver counters, read with esp_eth_ioctl(handle, ETH_W5100S_CMD_G_STATS, &stats). */
typedef struct {
    uint32_t rx_frames;          /*!< Frames passed up. */
    uint32_t rx_header_splits;   /*!< Frame headers that straddled the end of the receive ring. */
    uint32_t rx_payload_splits;  /*!< Frame payloads that straddled the end of the receive ring. */
    uint32_t tx_frames;          /*!< Frames sent. */
    uint32_t tx_splits;          /*!< Frames that straddled the end of the transmit ring. */
    uint32_t rx_resyncs;         /*!< Times the receive ring was resynchronised (out of step, or on request). */
    uint32_t clock_low_waits;    /*!< Reads that waited out the chip's low-clock window. */
    uint32_t clock_low_refusals; /*!< Reads refused during a low-clock window too long to wait out. */
} eth_w5100s_stats_t;

/** Custom ioctl commands of the W5100S MAC. */
typedef enum {
    ETH_W5100S_CMD_G_STATS = ETH_CMD_CUSTOM_MAC_CMDS_OFFSET, /*!< Read the driver counters (eth_w5100s_stats_t *). */
    ETH_W5100S_CMD_RESYNC_RX, /*!< Drop what the receive ring holds and go on from the chip's write pointer, as after an
                                   out-of-step ring (no argument); for exercising that recovery. */
} eth_w5100s_cmd_t;

/**
 * @brief Create a W5100S Ethernet MAC instance.
 *
 * @param w5100s_config W5100S specific configuration.
 * @param mac_config    Ethernet MAC configuration.
 * @return The MAC instance, or NULL on a wrong configuration or a failed allocation.
 */
esp_eth_mac_t *esp_eth_mac_new_w5100s(const eth_w5100s_config_t *w5100s_config, const eth_mac_config_t *mac_config);

#ifdef __cplusplus
}
#endif
