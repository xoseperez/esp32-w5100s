/*
 * SPDX-FileCopyrightText: 2019-2024 Espressif Systems (Shanghai) CO LTD
 * SPDX-FileCopyrightText: 2026 Xose Pérez
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * The WIZnet W5100S's internal PHY. Adapted for the W5100S from the W5500 declaration in
 * ESP-IDF v5.5.3's esp_eth_phy.h.
 */
#pragma once

#include "esp_eth_phy.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Create a PHY instance for the W5100S's internal PHY.
 *
 * @param config PHY configuration; reset_gpio_num is the chip's RSTn, or -1.
 * @return The PHY instance, or NULL on a failed allocation.
 */
esp_eth_phy_t *esp_eth_phy_new_w5100s(const eth_phy_config_t *config);

#ifdef __cplusplus
}
#endif
