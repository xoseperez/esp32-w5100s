/*
 * SPDX-FileCopyrightText: 2020-2024 Espressif Systems (Shanghai) CO LTD
 * SPDX-FileCopyrightText: 2026 Xose Pérez
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * WIZnet W5100S internal PHY driver. Adapted for the W5100S from ESP-IDF v5.5.3's
 * components/esp_eth/src/spi/w5500/esp_eth_phy_w5500.c; README.md lists what changed and why.
 */
#include <stdlib.h>
#include <string.h>
#include <sys/cdefs.h>

#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_eth_phy.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_eth_phy_w5100s.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "w5100s.h"

/* The chip answers 60.3 ms after its reset line is released (the datasheet's stable time,
   measured to within 0.1 ms on a RAK13800); nothing on SPI reaches it before. */
#define W5100S_RESET_READY_MS (65)

static const char *TAG = "w5100s.phy";

typedef struct {
    esp_eth_phy_t parent;
    esp_eth_mediator_t *eth;
    int addr;
    uint32_t reset_timeout_ms;
    uint32_t autonego_timeout_ms;
    eth_link_t link_status;
    int reset_gpio_num;
} phy_w5100s_t;

static esp_err_t w5100s_read_physr0(phy_w5100s_t *w5100s, uint8_t *physr0)
{
    uint32_t value = 0;
    ESP_RETURN_ON_ERROR(w5100s->eth->phy_reg_read(w5100s->eth, w5100s->addr, W5100S_REG_PHYSR0, &value), TAG,
                        "read PHYSR0 failed");
    *physr0 = (uint8_t)value;
    return ESP_OK;
}

static esp_err_t w5100s_read_phycr1(phy_w5100s_t *w5100s, uint8_t *phycr1)
{
    uint32_t value = 0;
    ESP_RETURN_ON_ERROR(w5100s->eth->phy_reg_read(w5100s->eth, w5100s->addr, W5100S_REG_PHYCR1, &value), TAG,
                        "read PHYCR1 failed");
    *phycr1 = (uint8_t)value;
    return ESP_OK;
}

static esp_err_t w5100s_write_phy(phy_w5100s_t *w5100s, uint32_t reg, uint8_t value)
{
    return w5100s->eth->phy_reg_write(w5100s->eth, w5100s->addr, reg, value);
}

/* Starts a PHY reset. The bit clears itself once the PHY is active again; the MAC keeps reads
   away from the chip while its clock is low meanwhile. */
static esp_err_t w5100s_phy_reset(phy_w5100s_t *w5100s)
{
    uint8_t phycr1 = 0;
    ESP_RETURN_ON_ERROR(w5100s_read_phycr1(w5100s, &phycr1), TAG, "read PHYCR1 failed");
    return w5100s_write_phy(w5100s, W5100S_REG_PHYCR1, (uint8_t)(phycr1 | W5100S_PHYCR1_RST));
}

static esp_err_t w5100s_update_link_duplex_speed(phy_w5100s_t *w5100s)
{
    esp_err_t ret = ESP_OK;
    esp_eth_mediator_t *eth = w5100s->eth;
    eth_speed_t speed = ETH_SPEED_10M;
    eth_duplex_t duplex = ETH_DUPLEX_HALF;
    uint8_t physr0 = 0;
    ESP_GOTO_ON_ERROR(w5100s_read_physr0(w5100s, &physr0), err, TAG, "read PHYSR0 failed");
    eth_link_t link = (physr0 & W5100S_PHYSR0_LNK) ? ETH_LINK_UP : ETH_LINK_DOWN;
    /* check if link status changed */
    if (w5100s->link_status != link) {
        /* when link up, read negotiation result; the W5100S's bits read 1 for the slower and the
           half-duplex mode, the reverse of the W5500's */
        if (link == ETH_LINK_UP) {
            speed = (physr0 & W5100S_PHYSR0_FSPD) ? ETH_SPEED_10M : ETH_SPEED_100M;
            duplex = (physr0 & W5100S_PHYSR0_FDPX) ? ETH_DUPLEX_HALF : ETH_DUPLEX_FULL;
            ESP_GOTO_ON_ERROR(eth->on_state_changed(eth, ETH_STATE_SPEED, (void *)speed), err, TAG,
                              "change speed failed");
            ESP_GOTO_ON_ERROR(eth->on_state_changed(eth, ETH_STATE_DUPLEX, (void *)duplex), err, TAG,
                              "change duplex failed");
        }
        ESP_GOTO_ON_ERROR(eth->on_state_changed(eth, ETH_STATE_LINK, (void *)link), err, TAG, "change link failed");
        w5100s->link_status = link;
    }
    return ESP_OK;
err:
    return ret;
}

static esp_err_t w5100s_set_mediator(esp_eth_phy_t *phy, esp_eth_mediator_t *eth)
{
    esp_err_t ret = ESP_OK;
    ESP_GOTO_ON_FALSE(eth, ESP_ERR_INVALID_ARG, err, TAG, "mediator can't be null");
    phy_w5100s_t *w5100s = __containerof(phy, phy_w5100s_t, parent);
    w5100s->eth = eth;
    return ESP_OK;
err:
    return ret;
}

static esp_err_t w5100s_get_link(esp_eth_phy_t *phy)
{
    esp_err_t ret = ESP_OK;
    phy_w5100s_t *w5100s = __containerof(phy, phy_w5100s_t, parent);
    /* Updata information about link, speed, duplex */
    ESP_GOTO_ON_ERROR(w5100s_update_link_duplex_speed(w5100s), err, TAG, "update link duplex speed failed");
    return ESP_OK;
err:
    return ret;
}

static esp_err_t w5100s_set_link(esp_eth_phy_t *phy, eth_link_t link)
{
    esp_err_t ret = ESP_OK;
    phy_w5100s_t *w5100s = __containerof(phy, phy_w5100s_t, parent);
    esp_eth_mediator_t *eth = w5100s->eth;
    if (w5100s->link_status != link) {
        w5100s->link_status = link;
        // link status changed, inmiedately report to upper layers
        ESP_GOTO_ON_ERROR(eth->on_state_changed(eth, ETH_STATE_LINK, (void *)w5100s->link_status), err, TAG,
                          "change link failed");
    }
err:
    return ret;
}

static esp_err_t w5100s_reset(esp_eth_phy_t *phy)
{
    esp_err_t ret = ESP_OK;
    phy_w5100s_t *w5100s = __containerof(phy, phy_w5100s_t, parent);
    w5100s->link_status = ETH_LINK_DOWN;
    ESP_GOTO_ON_ERROR(w5100s_phy_reset(w5100s), err, TAG, "PHY reset failed");
    return ESP_OK;
err:
    return ret;
}

static esp_err_t w5100s_reset_hw(esp_eth_phy_t *phy)
{
    phy_w5100s_t *w5100s = __containerof(phy, phy_w5100s_t, parent);
    // set reset_gpio_num to a negative value can skip hardware reset phy chip
    if (w5100s->reset_gpio_num >= 0) {
        /* The reset line may be a pad that starts in another function (a JTAG pad on the ESP32-S3) */
        gpio_reset_pin(w5100s->reset_gpio_num);
        gpio_set_level(w5100s->reset_gpio_num, 0);
        gpio_set_direction(w5100s->reset_gpio_num, GPIO_MODE_OUTPUT);
        esp_rom_delay_us(100); // insert min input assert time
        gpio_set_level(w5100s->reset_gpio_num, 1);
        vTaskDelay(pdMS_TO_TICKS(W5100S_RESET_READY_MS));
    }
    return ESP_OK;
}

static esp_err_t w5100s_autonego_ctrl(esp_eth_phy_t *phy, eth_phy_autoneg_cmd_t cmd, bool *autonego_en_stat)
{
    esp_err_t ret = ESP_OK;
    phy_w5100s_t *w5100s = __containerof(phy, phy_w5100s_t, parent);
    uint8_t physr0 = 0;
    ESP_GOTO_ON_ERROR(w5100s_read_physr0(w5100s, &physr0), err, TAG, "read PHYSR0 failed");
    /* PHYCR0 is write-only; PHYSR0 shows the mode it holds */
    const bool auto_en = !(physr0 & W5100S_PHYSR0_AUTO);
    switch (cmd) {
        case ESP_ETH_PHY_AUTONEGO_RESTART:
            ESP_GOTO_ON_FALSE(auto_en, ESP_ERR_INVALID_STATE, err, TAG, "auto negotiation is disabled");
            /* in case any link status has changed, let's assume we're in link down status */
            w5100s->link_status = ETH_LINK_DOWN;
            ESP_GOTO_ON_ERROR(w5100s_phy_reset(w5100s), err, TAG, "PHY reset failed");
            *autonego_en_stat = true;
            break;
        case ESP_ETH_PHY_AUTONEGO_DIS: {
            /* Autonegotiation can't be disabled on its own: the mode is fixed at the speed and duplex
           in use, which applies at the next PHY reset */
            const bool ten = physr0 & W5100S_PHYSR0_FSPD;
            const bool half = physr0 & W5100S_PHYSR0_FDPX;
            const uint8_t mode = ten ? (half ? W5100S_PHYCR0_10_HALF : W5100S_PHYCR0_10_FULL)
                                     : (half ? W5100S_PHYCR0_100_HALF : W5100S_PHYCR0_100_FULL);
            ESP_GOTO_ON_ERROR(w5100s_write_phy(w5100s, W5100S_REG_PHYCR0, mode), err, TAG, "write PHYCR0 failed");
            w5100s->link_status = ETH_LINK_DOWN;
            ESP_GOTO_ON_ERROR(w5100s_phy_reset(w5100s), err, TAG, "PHY reset failed");
            *autonego_en_stat = false;
            break;
        }
        case ESP_ETH_PHY_AUTONEGO_EN:
            ESP_GOTO_ON_ERROR(w5100s_write_phy(w5100s, W5100S_REG_PHYCR0, W5100S_PHYCR0_AUTO), err, TAG,
                              "write PHYCR0 failed");
            w5100s->link_status = ETH_LINK_DOWN;
            ESP_GOTO_ON_ERROR(w5100s_phy_reset(w5100s), err, TAG, "PHY reset failed");
            *autonego_en_stat = true;
            break;
        case ESP_ETH_PHY_AUTONEGO_G_STAT:
            *autonego_en_stat = auto_en;
            break;
        default:
            return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
err:
    return ret;
}

static esp_err_t w5100s_pwrctl(esp_eth_phy_t *phy, bool enable)
{
    esp_err_t ret = ESP_OK;
    phy_w5100s_t *w5100s = __containerof(phy, phy_w5100s_t, parent);
    uint8_t phycr1 = 0;
    ESP_GOTO_ON_ERROR(w5100s_read_phycr1(w5100s, &phycr1), err, TAG, "read PHYCR1 failed");
    const uint8_t want = enable ? (uint8_t)(phycr1 & ~W5100S_PHYCR1_PWDN) : (uint8_t)(phycr1 | W5100S_PHYCR1_PWDN);
    /* Every write to PHYCR1 keeps reads away for a while, so nothing is written when nothing changes */
    if (want != phycr1) {
        ESP_GOTO_ON_ERROR(w5100s_write_phy(w5100s, W5100S_REG_PHYCR1, want), err, TAG, "write PHYCR1 failed");
    }
err:
    return ret;
}

static esp_err_t w5100s_set_addr(esp_eth_phy_t *phy, uint32_t addr)
{
    phy_w5100s_t *w5100s = __containerof(phy, phy_w5100s_t, parent);
    w5100s->addr = addr;
    return ESP_OK;
}

static esp_err_t w5100s_get_addr(esp_eth_phy_t *phy, uint32_t *addr)
{
    esp_err_t ret = ESP_OK;
    ESP_GOTO_ON_FALSE(addr, ESP_ERR_INVALID_ARG, err, TAG, "addr can't be null");
    phy_w5100s_t *w5100s = __containerof(phy, phy_w5100s_t, parent);
    *addr = w5100s->addr;
    return ESP_OK;
err:
    return ret;
}

static esp_err_t w5100s_del(esp_eth_phy_t *phy)
{
    phy_w5100s_t *w5100s = __containerof(phy, phy_w5100s_t, parent);
    free(w5100s);
    return ESP_OK;
}

static esp_err_t w5100s_advertise_pause_ability(esp_eth_phy_t *phy, uint32_t ability)
{
    (void)phy;
    (void)ability;
    // pause ability advertisement is not supported for W5100S internal PHY
    return ESP_OK;
}

static esp_err_t w5100s_loopback(esp_eth_phy_t *phy, bool enable)
{
    (void)phy;
    (void)enable;
    // Loopback is not supported for W5100S internal PHY
    return ESP_ERR_NOT_SUPPORTED;
}

/* A fixed mode takes effect at the next PHY reset. */
static esp_err_t w5100s_set_mode(phy_w5100s_t *w5100s, bool ten, bool half)
{
    const uint8_t mode = ten ? (half ? W5100S_PHYCR0_10_HALF : W5100S_PHYCR0_10_FULL)
                             : (half ? W5100S_PHYCR0_100_HALF : W5100S_PHYCR0_100_FULL);
    /* Since the link is going to be reconfigured, consider it down to be status updated once the driver re-started */
    w5100s->link_status = ETH_LINK_DOWN;
    ESP_RETURN_ON_ERROR(w5100s_write_phy(w5100s, W5100S_REG_PHYCR0, mode), TAG, "write PHYCR0 failed");
    return w5100s_phy_reset(w5100s);
}

static esp_err_t w5100s_set_speed(esp_eth_phy_t *phy, eth_speed_t speed)
{
    esp_err_t ret = ESP_OK;
    phy_w5100s_t *w5100s = __containerof(phy, phy_w5100s_t, parent);
    uint8_t physr0 = 0;
    ESP_GOTO_ON_ERROR(w5100s_read_physr0(w5100s, &physr0), err, TAG, "read PHYSR0 failed");
    ESP_GOTO_ON_ERROR(w5100s_set_mode(w5100s, speed == ETH_SPEED_10M, physr0 & W5100S_PHYSR0_FDPX), err, TAG,
                      "set speed failed");
err:
    return ret;
}

static esp_err_t w5100s_set_duplex(esp_eth_phy_t *phy, eth_duplex_t duplex)
{
    esp_err_t ret = ESP_OK;
    phy_w5100s_t *w5100s = __containerof(phy, phy_w5100s_t, parent);
    uint8_t physr0 = 0;
    ESP_GOTO_ON_ERROR(w5100s_read_physr0(w5100s, &physr0), err, TAG, "read PHYSR0 failed");
    ESP_GOTO_ON_ERROR(w5100s_set_mode(w5100s, physr0 & W5100S_PHYSR0_FSPD, duplex == ETH_DUPLEX_HALF), err, TAG,
                      "set duplex failed");
err:
    return ret;
}

static esp_err_t w5100s_init(esp_eth_phy_t *phy)
{
    esp_err_t ret = ESP_OK;
    /* Power on Ethernet PHY */
    ESP_GOTO_ON_ERROR(w5100s_pwrctl(phy, true), err, TAG, "power control failed");
    /* Reset Ethernet PHY */
    ESP_GOTO_ON_ERROR(w5100s_reset(phy), err, TAG, "reset failed");
    return ESP_OK;
err:
    return ret;
}

static esp_err_t w5100s_deinit(esp_eth_phy_t *phy)
{
    esp_err_t ret = ESP_OK;
    /* Power off Ethernet PHY */
    ESP_GOTO_ON_ERROR(w5100s_pwrctl(phy, false), err, TAG, "power control failed");
    return ESP_OK;
err:
    return ret;
}

esp_eth_phy_t *esp_eth_phy_new_w5100s(const eth_phy_config_t *config)
{
    esp_eth_phy_t *ret = NULL;
    ESP_GOTO_ON_FALSE(config, NULL, err, TAG, "invalid arguments");
    phy_w5100s_t *w5100s = calloc(1, sizeof(phy_w5100s_t));
    ESP_GOTO_ON_FALSE(w5100s, NULL, err, TAG, "no mem for PHY instance");
    w5100s->addr = config->phy_addr;
    w5100s->reset_timeout_ms = config->reset_timeout_ms;
    w5100s->reset_gpio_num = config->reset_gpio_num;
    w5100s->link_status = ETH_LINK_DOWN;
    w5100s->autonego_timeout_ms = config->autonego_timeout_ms;
    w5100s->parent.reset = w5100s_reset;
    w5100s->parent.reset_hw = w5100s_reset_hw;
    w5100s->parent.init = w5100s_init;
    w5100s->parent.deinit = w5100s_deinit;
    w5100s->parent.set_mediator = w5100s_set_mediator;
    w5100s->parent.autonego_ctrl = w5100s_autonego_ctrl;
    w5100s->parent.get_link = w5100s_get_link;
    w5100s->parent.set_link = w5100s_set_link;
    w5100s->parent.pwrctl = w5100s_pwrctl;
    w5100s->parent.get_addr = w5100s_get_addr;
    w5100s->parent.set_addr = w5100s_set_addr;
    w5100s->parent.advertise_pause_ability = w5100s_advertise_pause_ability;
    w5100s->parent.loopback = w5100s_loopback;
    w5100s->parent.set_speed = w5100s_set_speed;
    w5100s->parent.set_duplex = w5100s_set_duplex;
    w5100s->parent.del = w5100s_del;
    return &(w5100s->parent);
err:
    return ret;
}
