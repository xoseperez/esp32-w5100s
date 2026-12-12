/*
 * SPDX-FileCopyrightText: 2026 Xose Pérez
 * SPDX-License-Identifier: Apache-2.0
 *
 * A W5100S on SPI as the board's Ethernet interface: the link comes up, DHCP gives an address,
 * and the driver's counters are logged every 30 seconds. Pins and clock: idf.py menuconfig,
 * "W5100S example".
 */
#include <inttypes.h>

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_eth.h"
#include "esp_eth_mac_w5100s.h"
#include "esp_eth_phy_w5100s.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "w5100s_basic";

static void on_eth_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    esp_eth_handle_t eth = *(esp_eth_handle_t *)data;
    if (id == ETHERNET_EVENT_CONNECTED) {
        eth_speed_t speed = ETH_SPEED_10M;
        eth_duplex_t duplex = ETH_DUPLEX_HALF;
        esp_eth_ioctl(eth, ETH_CMD_G_SPEED, &speed);
        esp_eth_ioctl(eth, ETH_CMD_G_DUPLEX_MODE, &duplex);
        ESP_LOGI(TAG, "link up: %s Mb/s, %s duplex", speed == ETH_SPEED_100M ? "100" : "10",
                 duplex == ETH_DUPLEX_FULL ? "full" : "half");
    } else if (id == ETHERNET_EVENT_DISCONNECTED) {
        ESP_LOGI(TAG, "link down");
    }
}

static void on_got_ip(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    (void)id;
    const ip_event_got_ip_t *event = data;
    ESP_LOGI(TAG, "address " IPSTR ", gateway " IPSTR, IP2STR(&event->ip_info.ip), IP2STR(&event->ip_info.gw));
}

void app_main(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    /* Some boards switch the module's supply with a GPIO; it has to be on before the chip's reset. */
    if (CONFIG_EXAMPLE_POWER_GPIO >= 0) {
        gpio_reset_pin(CONFIG_EXAMPLE_POWER_GPIO);
        gpio_set_direction(CONFIG_EXAMPLE_POWER_GPIO, GPIO_MODE_OUTPUT);
        gpio_set_level(CONFIG_EXAMPLE_POWER_GPIO, 1);
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    const spi_host_device_t host = (spi_host_device_t)CONFIG_EXAMPLE_SPI_HOST;
    const spi_bus_config_t bus = {
        .miso_io_num = CONFIG_EXAMPLE_MISO_GPIO,
        .mosi_io_num = CONFIG_EXAMPLE_MOSI_GPIO,
        .sclk_io_num = CONFIG_EXAMPLE_SCLK_GPIO,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
    };
    ESP_ERROR_CHECK(spi_bus_initialize(host, &bus, SPI_DMA_CH_AUTO));
    if (CONFIG_EXAMPLE_INT_GPIO >= 0) {
        ESP_ERROR_CHECK(gpio_install_isr_service(0));
    }

    /* SPI mode 0; the driver sets the frame's 8 command and 16 address bits itself. */
    spi_device_interface_config_t device = {
        .mode = 0,
        .clock_speed_hz = CONFIG_EXAMPLE_SPI_CLOCK_MHZ * 1000 * 1000,
        .spics_io_num = CONFIG_EXAMPLE_CS_GPIO,
        .queue_size = 20,
    };
    eth_w5100s_config_t w5100s = ETH_W5100S_DEFAULT_CONFIG(host, &device);
    w5100s.int_gpio_num = CONFIG_EXAMPLE_INT_GPIO;
    w5100s.poll_period_ms = CONFIG_EXAMPLE_INT_GPIO >= 0 ? 0 : CONFIG_EXAMPLE_POLL_PERIOD_MS;

    eth_mac_config_t mac_config = ETH_MAC_DEFAULT_CONFIG();
    eth_phy_config_t phy_config = ETH_PHY_DEFAULT_CONFIG();
    phy_config.reset_gpio_num = CONFIG_EXAMPLE_RST_GPIO;
    esp_eth_mac_t *mac = esp_eth_mac_new_w5100s(&w5100s, &mac_config);
    esp_eth_phy_t *phy = esp_eth_phy_new_w5100s(&phy_config);
    if (!mac || !phy) {
        ESP_LOGE(TAG, "driver not created: check the SPI configuration");
        return;
    }
    esp_eth_config_t config = ETH_DEFAULT_CONFIG(mac, phy);
    esp_eth_handle_t eth = NULL;
    ESP_ERROR_CHECK(esp_eth_driver_install(&config, &eth));

    /* The W5100S has no address of its own: use the one ESP-IDF derives for Ethernet. */
    uint8_t addr[6];
    ESP_ERROR_CHECK(esp_read_mac(addr, ESP_MAC_ETH));
    ESP_ERROR_CHECK(esp_eth_ioctl(eth, ETH_CMD_S_MAC_ADDR, addr));

    esp_netif_config_t netif_config = ESP_NETIF_DEFAULT_ETH();
    esp_netif_t *netif = esp_netif_new(&netif_config);
    ESP_ERROR_CHECK(esp_netif_attach(netif, esp_eth_new_netif_glue(eth)));
    ESP_ERROR_CHECK(esp_event_handler_register(ETH_EVENT, ESP_EVENT_ANY_ID, on_eth_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, on_got_ip, NULL));
    ESP_ERROR_CHECK(esp_eth_start(eth));

    /* The driver's receive task, found by the name the driver gives it. How much of its stack it has
     * used shows how far mac_config.rx_task_stack_size could be trimmed, or must grow. */
    TaskHandle_t rx_task = xTaskGetHandle("w5100s_tsk");

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(30000));
        eth_w5100s_stats_t stats;
        if (esp_eth_ioctl(eth, ETH_W5100S_CMD_G_STATS, &stats) == ESP_OK) {
            ESP_LOGI(TAG,
                     "rx_frames=%" PRIu32 " tx_frames=%" PRIu32 " rx_splits=%" PRIu32 " tx_splits=%" PRIu32
                     " rx_resyncs=%" PRIu32 " clock_low_waits=%" PRIu32,
                     stats.rx_frames, stats.tx_frames, stats.rx_header_splits + stats.rx_payload_splits,
                     stats.tx_splits, stats.rx_resyncs, stats.clock_low_waits);
        }
        /* The high-water mark is the least stack the task has had free since it started, in bytes on
         * ESP-IDF. Skipped without a handle: given NULL, FreeRTOS would report this task's own stack. */
        if (rx_task != NULL) {
            const uint32_t used = mac_config.rx_task_stack_size - (uint32_t)uxTaskGetStackHighWaterMark(rx_task);
            ESP_LOGI(TAG, "rx_stack_used=%" PRIu32 "/%" PRIu32, used, mac_config.rx_task_stack_size);
        }
    }
}
