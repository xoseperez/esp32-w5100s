# SPDX-FileCopyrightText: 2026 Xose Pérez
# SPDX-License-Identifier: Apache-2.0
idf_component_register(
    SRCS "basic_main.c"
    PRIV_REQUIRES esp_eth esp_netif esp_event esp_driver_spi esp_driver_gpio
)
