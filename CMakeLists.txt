# SPDX-FileCopyrightText: 2026 Xose Pérez
# SPDX-License-Identifier: Apache-2.0
#
# WIZnet W5100S SPI Ethernet driver for esp_eth. An application that never calls its constructors
# links none of it.

idf_component_register(
    SRCS "src/esp_eth_mac_w5100s.c" "src/esp_eth_phy_w5100s.c" "src/w5100s_ring.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "src"
    REQUIRES esp_eth esp_driver_spi
    PRIV_REQUIRES esp_driver_gpio esp_timer
)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra)
