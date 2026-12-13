/*
 * SPDX-FileCopyrightText: 2020-2025 Espressif Systems (Shanghai) CO LTD
 * SPDX-FileCopyrightText: 2026 Xose Pérez
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * WIZnet W5100S MAC driver. Adapted for the W5100S from ESP-IDF v5.5.3's
 * components/esp_eth/src/spi/w5500/esp_eth_mac_w5500.c; README.md lists what changed and why.
 */
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <sys/cdefs.h>

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_attr.h"
#include "esp_check.h"
#include "esp_cpu.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_eth_mac_w5100s.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "w5100s.h"
#include "w5100s_ring.h"

static const char *TAG = "w5100s.mac";

#define W5100S_SPI_LOCK_TIMEOUT_MS      (50)
#define W5100S_100M_TX_TMO_US           (200)
#define W5100S_10M_TX_TMO_US            (1500)
#define W5100S_ETH_MAC_RX_BUF_SIZE_AUTO (0)

/* While the PHY resets, and while it leaves power-down, the chip runs on a 25 MHz internal clock
   instead of 100 MHz, and its SPI reads need four times longer to be ready: at the normal SPI
   clock they return wrong bytes, with nothing to show it. A PHY reset measured under 0.4 ms on an
   ESP32-S3 with a RAK13800; reads wait out a window five times that. Leaving power-down wasn't measurable from the
   PHY's status, so it gets a longer one. During power-down itself the slow clock lasts, and reads
   are refused instead. */
#define W5100S_PHY_RESET_CLOCK_LOW_MS (2)
#define W5100S_PWDN_EXIT_CLOCK_LOW_MS (10)

typedef struct {
    uint32_t offset;
    uint32_t copy_len;
    uint32_t rx_len;
    uint32_t remain;
} __attribute__((packed)) emac_w5100s_auto_buf_info_t;

typedef struct {
    spi_device_handle_t hdl;
    SemaphoreHandle_t lock;
} eth_spi_info_t;

typedef struct {
    void *ctx;
    void *(*init)(const void *spi_config);
    esp_err_t (*deinit)(void *spi_ctx);
    esp_err_t (*read)(void *spi_ctx, uint32_t cmd, uint32_t addr, void *data, uint32_t data_len);
    esp_err_t (*write)(void *spi_ctx, uint32_t cmd, uint32_t addr, const void *data, uint32_t data_len);
} eth_spi_custom_driver_t;

typedef struct {
    esp_eth_mac_t parent;
    esp_eth_mediator_t *eth;
    eth_spi_custom_driver_t spi;
    TaskHandle_t rx_task_hdl;
    uint32_t sw_reset_timeout_ms;
    int int_gpio_num;
    esp_timer_handle_t poll_timer;
    uint32_t poll_period_ms;
    uint8_t addr[ETH_ADDR_LEN];
    bool packets_remain;
    uint8_t *rx_buffer;
    uint8_t mcast_cnt;
    uint32_t tx_tmo;
    /* End of the chip's low-clock window, in ticks; 0 when there is none. A tick count is one
       32-bit word, so the tasks that read and set it never see half an update. */
    volatile TickType_t clock_low_until;
    volatile bool powered_down;
    /* PHYCR1 as last written, read back from here while the PHY is powered down: reads of the chip
       are refused then, and waking the PHY starts from this value. */
    uint8_t phycr1;
    eth_w5100s_stats_t stats;
} emac_w5100s_t;

static void *w5100s_spi_init(const void *spi_config)
{
    void *ret = NULL;
    eth_w5100s_config_t *w5100s_config = (eth_w5100s_config_t *)spi_config;
    eth_spi_info_t *spi = calloc(1, sizeof(eth_spi_info_t));
    ESP_GOTO_ON_FALSE(spi, NULL, err, TAG, "no memory for SPI context data");

    /* SPI device init */
    spi_device_interface_config_t spi_devcfg;
    spi_devcfg = *(w5100s_config->spi_devcfg);
    if (w5100s_config->spi_devcfg->command_bits == 0 && w5100s_config->spi_devcfg->address_bits == 0) {
        /* configure default SPI frame format: the control byte, then the 16-bit address */
        spi_devcfg.command_bits = 8;
        spi_devcfg.address_bits = 16;
    } else {
        ESP_GOTO_ON_FALSE(w5100s_config->spi_devcfg->command_bits == 8 && w5100s_config->spi_devcfg->address_bits == 16,
                          NULL, err, TAG, "incorrect SPI frame format (command_bits/address_bits)");
    }
    ESP_GOTO_ON_FALSE(spi_bus_add_device(w5100s_config->spi_host_id, &spi_devcfg, &spi->hdl) == ESP_OK, NULL, err, TAG,
                      "adding device to SPI host #%i failed", w5100s_config->spi_host_id + 1);
    /* create mutex */
    spi->lock = xSemaphoreCreateMutex();
    ESP_GOTO_ON_FALSE(spi->lock, NULL, err, TAG, "create lock failed");

    ret = spi;
    return ret;
err:
    if (spi) {
        if (spi->hdl) {
            spi_bus_remove_device(spi->hdl);
        }
        if (spi->lock) {
            vSemaphoreDelete(spi->lock);
        }
        free(spi);
    }
    return ret;
}

static esp_err_t w5100s_spi_deinit(void *spi_ctx)
{
    esp_err_t ret = ESP_OK;
    eth_spi_info_t *spi = (eth_spi_info_t *)spi_ctx;

    spi_bus_remove_device(spi->hdl);
    vSemaphoreDelete(spi->lock);

    free(spi);
    return ret;
}

static inline bool w5100s_spi_lock(eth_spi_info_t *spi)
{
    return xSemaphoreTake(spi->lock, pdMS_TO_TICKS(W5100S_SPI_LOCK_TIMEOUT_MS)) == pdTRUE;
}

static inline bool w5100s_spi_unlock(eth_spi_info_t *spi)
{
    return xSemaphoreGive(spi->lock) == pdTRUE;
}

static esp_err_t w5100s_spi_write(void *spi_ctx, uint32_t cmd, uint32_t addr, const void *value, uint32_t len)
{
    esp_err_t ret = ESP_OK;
    eth_spi_info_t *spi = (eth_spi_info_t *)spi_ctx;

    spi_transaction_t trans = {.cmd = cmd, .addr = addr, .length = 8 * len, .tx_buffer = value};
    if (w5100s_spi_lock(spi)) {
        if (spi_device_polling_transmit(spi->hdl, &trans) != ESP_OK) {
            ESP_LOGE(TAG, "%s(%d): spi transmit failed", __FUNCTION__, __LINE__);
            ret = ESP_FAIL;
        }
        w5100s_spi_unlock(spi);
    } else {
        ret = ESP_ERR_TIMEOUT;
    }
    return ret;
}

static esp_err_t w5100s_spi_read(void *spi_ctx, uint32_t cmd, uint32_t addr, void *value, uint32_t len)
{
    esp_err_t ret = ESP_OK;
    eth_spi_info_t *spi = (eth_spi_info_t *)spi_ctx;

    spi_transaction_t trans = {
        // use direct reads for registers to prevent overwrites by 4-byte boundary writes
        .flags = len <= 4 ? SPI_TRANS_USE_RXDATA : 0, .cmd = cmd, .addr = addr, .length = 8 * len, .rx_buffer = value,
    };
    if (w5100s_spi_lock(spi)) {
        if (spi_device_polling_transmit(spi->hdl, &trans) != ESP_OK) {
            ESP_LOGE(TAG, "%s(%d): spi transmit failed", __FUNCTION__, __LINE__);
            ret = ESP_FAIL;
        }
        w5100s_spi_unlock(spi);
    } else {
        ret = ESP_ERR_TIMEOUT;
    }
    if ((trans.flags & SPI_TRANS_USE_RXDATA) && len <= 4) {
        memcpy(value, trans.rx_data, len); // copy register values to output
    }
    return ret;
}

/* Reads wait out the chip's low-clock window, or are refused during a long one (power-down), since
   a read at the normal SPI clock would return wrong bytes there. This sits above the SPI driver,
   so it holds for a custom SPI driver too.
   The deadline is checked again after each wait, because another task may have opened a longer
   window meanwhile, and readers never clear it. One further away than the longest window is left
   over from before the tick counter wrapped, and ignored.
   A read that has already passed this check when another task resets the PHY can still land in
   the window. At the default 8 MHz clock, reads inside a PHY reset window measured clean on an
   ESP32-S3 with a RAK13800; above about 10 MHz they don't. */
static esp_err_t w5100s_clock_ready(emac_w5100s_t *emac)
{
    const int32_t longest = (int32_t)pdMS_TO_TICKS(W5100S_PWDN_EXIT_CLOCK_LOW_MS) + 1;
    for (;;) {
        if (emac->powered_down) {
            emac->stats.clock_low_refusals++;
            return ESP_ERR_INVALID_STATE;
        }
        const int32_t left = (int32_t)(emac->clock_low_until - xTaskGetTickCount());
        if (left <= 0 || left > longest) {
            return ESP_OK;
        }
        emac->stats.clock_low_waits++;
        vTaskDelay(left);
    }
}

static void w5100s_clock_low_for(emac_w5100s_t *emac, uint32_t ms)
{
    /* One tick more than the window: the current tick may already be almost over. */
    emac->clock_low_until = xTaskGetTickCount() + pdMS_TO_TICKS(ms) + 1;
}

static esp_err_t w5100s_read(emac_w5100s_t *emac, uint32_t address, void *data, uint32_t len)
{
    ESP_RETURN_ON_ERROR(w5100s_clock_ready(emac), TAG, "chip clock low");
    return emac->spi.read(emac->spi.ctx, W5100S_SPI_READ, address, data, len);
}

static esp_err_t w5100s_write(emac_w5100s_t *emac, uint32_t address, const void *data, uint32_t len)
{
    return emac->spi.write(emac->spi.ctx, W5100S_SPI_WRITE, address, data, len);
}

static esp_err_t w5100s_read8(emac_w5100s_t *emac, uint32_t address, uint8_t *value)
{
    return w5100s_read(emac, address, value, 1);
}

static esp_err_t w5100s_write8(emac_w5100s_t *emac, uint32_t address, uint8_t value)
{
    return w5100s_write(emac, address, &value, 1);
}

/* The chip's 16-bit registers are big-endian. */
static esp_err_t w5100s_read16(emac_w5100s_t *emac, uint32_t address, uint16_t *value)
{
    uint8_t b[2];
    ESP_RETURN_ON_ERROR(w5100s_read(emac, address, b, sizeof(b)), TAG, "read 0x%04" PRIx32, address);
    *value = (uint16_t)(b[0] << 8 | b[1]);
    return ESP_OK;
}

static esp_err_t w5100s_write16(emac_w5100s_t *emac, uint32_t address, uint16_t value)
{
    const uint8_t b[2] = {(uint8_t)(value >> 8), (uint8_t)value};
    return w5100s_write(emac, address, b, sizeof(b));
}

static esp_err_t w5100s_send_command(emac_w5100s_t *emac, uint8_t command, uint32_t timeout_ms)
{
    esp_err_t ret = ESP_OK;
    ESP_GOTO_ON_ERROR(w5100s_write8(emac, W5100S_REG_SOCK_CR(0), command), err, TAG, "write SCR failed");
    // after W5100S accepts the command, the command register will be cleared automatically
    uint32_t to = 0;
    for (to = 0; to < timeout_ms / 10; to++) {
        ESP_GOTO_ON_ERROR(w5100s_read8(emac, W5100S_REG_SOCK_CR(0), &command), err, TAG, "read SCR failed");
        if (!command) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    ESP_GOTO_ON_FALSE(to < timeout_ms / 10, ESP_ERR_TIMEOUT, err, TAG, "send command timeout");

err:
    return ret;
}

/* Reads a 16-bit counter the chip updates on its own until two reads agree: a read can land
   between the chip's updates of the high and the low byte. */
static esp_err_t w5100s_read16_stable(emac_w5100s_t *emac, uint32_t address, uint16_t *value)
{
    uint16_t a = 0;
    uint16_t b = 0;
    do {
        ESP_RETURN_ON_ERROR(w5100s_read16(emac, address, &a), TAG, "read 0x%04" PRIx32, address);
        ESP_RETURN_ON_ERROR(w5100s_read16(emac, address, &b), TAG, "read 0x%04" PRIx32, address);
    } while (a != b);
    *value = a;
    return ESP_OK;
}

static esp_err_t w5100s_get_tx_free_size(emac_w5100s_t *emac, uint16_t *size)
{
    return w5100s_read16_stable(emac, W5100S_REG_SOCK_TX_FSR(0), size);
}

static esp_err_t w5100s_get_rx_received_size(emac_w5100s_t *emac, uint16_t *size)
{
    return w5100s_read16_stable(emac, W5100S_REG_SOCK_RX_RSR(0), size);
}

/* The chip doesn't wrap the host's accesses to its rings: a transfer that runs past a ring's end
   continues at the ring's base, as a second transfer. */
static esp_err_t w5100s_write_buffer(emac_w5100s_t *emac, const void *buffer, uint32_t len, uint16_t offset)
{
    w5100s_span_t spans[2];
    const size_t n = w5100s_ring_spans(W5100S_TX_BASE, W5100S_RING_SIZE, offset, (uint16_t)len, spans);
    ESP_RETURN_ON_FALSE(n, ESP_ERR_INVALID_SIZE, TAG, "TX length %" PRIu32, len);
    if (n == 2) {
        emac->stats.tx_splits++;
    }
    const uint8_t *p = buffer;
    for (size_t i = 0; i < n; i++) {
        ESP_RETURN_ON_ERROR(w5100s_write(emac, spans[i].addr, p, spans[i].len), TAG, "write TX buffer failed");
        p += spans[i].len;
    }
    return ESP_OK;
}

static esp_err_t w5100s_read_buffer(emac_w5100s_t *emac, void *buffer, uint32_t len, uint16_t offset,
                                    uint32_t *split_counter)
{
    w5100s_span_t spans[2];
    const size_t n = w5100s_ring_spans(W5100S_RX_BASE, W5100S_RING_SIZE, offset, (uint16_t)len, spans);
    ESP_RETURN_ON_FALSE(n, ESP_ERR_INVALID_SIZE, TAG, "RX length %" PRIu32, len);
    if (n == 2) {
        (*split_counter)++;
    }
    uint8_t *p = buffer;
    for (size_t i = 0; i < n; i++) {
        ESP_RETURN_ON_ERROR(w5100s_read(emac, spans[i].addr, p, spans[i].len), TAG, "read RX buffer failed");
        p += spans[i].len;
    }
    return ESP_OK;
}

static esp_err_t w5100s_read_rx_header(emac_w5100s_t *emac, uint16_t offset, uint16_t *size)
{
    uint8_t b[W5100S_RX_HEADER_LEN];
    ESP_RETURN_ON_ERROR(w5100s_read_buffer(emac, b, sizeof(b), offset, &emac->stats.rx_header_splits), TAG,
                        "read frame header failed");
    *size = (uint16_t)(b[0] << 8 | b[1]);
    return ESP_OK;
}

static esp_err_t w5100s_set_mac_addr(emac_w5100s_t *emac)
{
    esp_err_t ret = ESP_OK;
    ESP_GOTO_ON_ERROR(w5100s_write(emac, W5100S_REG_SHAR, emac->addr, 6), err, TAG,
                      "write MAC address register failed");
err:
    return ret;
}

static esp_err_t w5100s_reset(emac_w5100s_t *emac)
{
    esp_err_t ret = ESP_OK;
    /* software reset; it leaves the PHY running (no low-clock window, measured on a RAK13800) */
    uint8_t mr = W5100S_MR_RST; // Set RST bit (auto clear)
    ESP_GOTO_ON_ERROR(w5100s_write8(emac, W5100S_REG_MR, mr), err, TAG, "write MR failed");
    uint32_t to = 0;
    for (to = 0; to < emac->sw_reset_timeout_ms / 10; to++) {
        ESP_GOTO_ON_ERROR(w5100s_read8(emac, W5100S_REG_MR, &mr), err, TAG, "read MR failed");
        if (!(mr & W5100S_MR_RST)) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    ESP_GOTO_ON_FALSE(to < emac->sw_reset_timeout_ms / 10, ESP_ERR_TIMEOUT, err, TAG, "reset timeout, MR=0x%02x", mr);

err:
    return ret;
}

static esp_err_t w5100s_verify_id(emac_w5100s_t *emac)
{
    esp_err_t ret = ESP_OK;
    uint8_t version = 0;

    // The version is polled, as the W5500 driver does for units that read 0 right after a reset.
    ESP_LOGD(TAG, "Waiting W5100S to start & verify version...");
    uint32_t to = 0;
    for (to = 0; to < emac->sw_reset_timeout_ms / 10; to++) {
        ESP_GOTO_ON_ERROR(w5100s_read8(emac, W5100S_REG_VERR, &version), err, TAG, "read VERR failed");
        if (version == W5100S_CHIP_VERSION) {
            ESP_LOGI(TAG, "version=0x%02x", version);
            return ESP_OK;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    ESP_LOGE(TAG, "W5100S version mismatched, expected 0x%02x, got 0x%02" PRIx8, W5100S_CHIP_VERSION, version);
    return ESP_ERR_INVALID_VERSION;
err:
    return ret;
}

static esp_err_t w5100s_setup_default(emac_w5100s_t *emac)
{
    esp_err_t ret = ESP_OK;
    uint8_t reg_value = 0;

    // Only socket 0 can run in MACRAW mode, so it gets the whole buffer (8 KB TX and 8 KB RX). The
    // other sockets give theirs up first: the sizes must never add up to more than 8 KB.
    for (int i = 1; i < 4; i++) {
        ESP_GOTO_ON_ERROR(w5100s_write8(emac, W5100S_REG_SOCK_RXBUF_SIZE(i), 0), err, TAG, "set rx buffer size failed");
        ESP_GOTO_ON_ERROR(w5100s_write8(emac, W5100S_REG_SOCK_TXBUF_SIZE(i), 0), err, TAG, "set tx buffer size failed");
    }
    ESP_GOTO_ON_ERROR(w5100s_write8(emac, W5100S_REG_SOCK_RXBUF_SIZE(0), W5100S_RING_KB), err, TAG,
                      "set rx buffer size failed");
    ESP_GOTO_ON_ERROR(w5100s_write8(emac, W5100S_REG_SOCK_TXBUF_SIZE(0), W5100S_RING_KB), err, TAG,
                      "set tx buffer size failed");

    /* In MACRAW mode the chip answers pings and ARP requests for its own IP address (SIPR) by
       itself, besides lwIP. Ping block stops the first. ARP replies can't be switched off, and left
       at its reset value of 0.0.0.0 the chip answers requests for 0.0.0.0 (seen on a RAK13800), so
       SIPR gets a loopback address, which no host resolves over a LAN. The mode register's
       reserved low bits keep their reset value. */
    ESP_GOTO_ON_ERROR(w5100s_read8(emac, W5100S_REG_MR, &reg_value), err, TAG, "read MR failed");
    reg_value |= W5100S_MR_PB;
    ESP_GOTO_ON_ERROR(w5100s_write8(emac, W5100S_REG_MR, reg_value), err, TAG, "write MR failed");
    static const uint8_t sipr[4] = {127, 0, 0, 1};
    ESP_GOTO_ON_ERROR(w5100s_write(emac, W5100S_REG_SIPR, sipr, sizeof(sipr)), err, TAG, "write SIPR failed");
    /* Disable interrupt for all sockets by default */
    ESP_GOTO_ON_ERROR(w5100s_write8(emac, W5100S_REG_IMR, 0), err, TAG, "write IMR failed");
    /* MACRAW mode for socket 0 with the MAC filter on; broadcast passes, multicast is blocked until
       something asks for it */
    ESP_GOTO_ON_ERROR(w5100s_write8(emac, W5100S_REG_SOCK_MR(0), W5100S_SMR_MAC_RAW | W5100S_SMR_MAC_FILTER), err, TAG,
                      "write SMR failed");
    ESP_GOTO_ON_ERROR(w5100s_write8(emac, W5100S_REG_SOCK_MR2(0), W5100S_SMR2_MMBLK), err, TAG, "write SMR2 failed");
    /* The datasheet asks for the MACRAW frame size before OPEN. On a RAK13800 the register read 0
       after this write and 1472 once the socket was open, and 1,514-byte frames went through in
       both directions all the same; the write stays, as the datasheet asks. */
    ESP_GOTO_ON_ERROR(w5100s_write16(emac, W5100S_REG_SOCK_MSS(0), W5100S_MACRAW_MSS), err, TAG, "write MSS failed");
    /* Enable receive event for socket 0 */
    ESP_GOTO_ON_ERROR(w5100s_write8(emac, W5100S_REG_SOCK_IMR(0), W5100S_SIR_RECV), err, TAG, "write SOCK0 IMR failed");
    /* The longest delay before the interrupt asserts again (about 2.6 ms), to lower the chances of
       missing it, as the W5500 driver does */
    ESP_GOTO_ON_ERROR(w5100s_write16(emac, W5100S_REG_INTPTMR, 0xFFFF), err, TAG, "write INTPTMR failed");

err:
    return ret;
}

static esp_err_t emac_w5100s_start(esp_eth_mac_t *mac)
{
    esp_err_t ret = ESP_OK;
    emac_w5100s_t *emac = __containerof(mac, emac_w5100s_t, parent);
    uint8_t status = 0;
    /* open socket 0 */
    ESP_GOTO_ON_ERROR(w5100s_send_command(emac, W5100S_SCR_OPEN, 100), err, TAG, "issue OPEN command failed");
    ESP_GOTO_ON_ERROR(w5100s_read8(emac, W5100S_REG_SOCK_SR(0), &status), err, TAG, "read SSR failed");
    ESP_GOTO_ON_FALSE(status == W5100S_SSR_MACRAW, ESP_ERR_INVALID_STATE, err, TAG, "socket 0 status 0x%02x", status);
    /* enable interrupt for socket 0 */
    ESP_GOTO_ON_ERROR(w5100s_write8(emac, W5100S_REG_IMR, W5100S_IMR_SOCK0), err, TAG, "write IMR failed");

err:
    return ret;
}

static esp_err_t emac_w5100s_stop(esp_eth_mac_t *mac)
{
    esp_err_t ret = ESP_OK;
    emac_w5100s_t *emac = __containerof(mac, emac_w5100s_t, parent);
    /* disable interrupt */
    ESP_GOTO_ON_ERROR(w5100s_write8(emac, W5100S_REG_IMR, 0), err, TAG, "write IMR failed");
    /* close socket 0 */
    ESP_GOTO_ON_ERROR(w5100s_send_command(emac, W5100S_SCR_CLOSE, 100), err, TAG, "issue CLOSE command failed");

err:
    return ret;
}

/* The way back when the receive ring is out of step: moving the read pointer to the chip's write
   pointer drops whatever the ring holds and lands on a frame boundary, since the chip advances the
   write pointer by whole frames. The socket stays open, so a transmit running in another task is
   not disturbed. */
static void w5100s_resync_rx(emac_w5100s_t *emac, const char *why, uint32_t value)
{
    emac->stats.rx_resyncs++;
    ESP_LOGW(TAG, "receive ring out of step (%s %" PRIu32 "): skipping to the write pointer, resyncs=%" PRIu32, why,
             value, emac->stats.rx_resyncs);
    emac->packets_remain = false;
    uint16_t wr = 0;
    if (w5100s_read16_stable(emac, W5100S_REG_SOCK_RX_WR(0), &wr) != ESP_OK ||
        w5100s_write16(emac, W5100S_REG_SOCK_RX_RD(0), wr) != ESP_OK ||
        w5100s_send_command(emac, W5100S_SCR_RECV, 100) != ESP_OK) {
        ESP_LOGE(TAG, "receive ring not resynchronised");
    }
}

static esp_err_t emac_w5100s_set_mediator(esp_eth_mac_t *mac, esp_eth_mediator_t *eth)
{
    esp_err_t ret = ESP_OK;
    ESP_GOTO_ON_FALSE(eth, ESP_ERR_INVALID_ARG, err, TAG, "can't set mac's mediator to null");
    emac_w5100s_t *emac = __containerof(mac, emac_w5100s_t, parent);
    emac->eth = eth;
    return ESP_OK;
err:
    return ret;
}

static bool w5100s_is_phy_reg(uint32_t phy_reg)
{
    return phy_reg == W5100S_REG_PHYSR0 || phy_reg == W5100S_REG_PHYSR1 || phy_reg == W5100S_REG_PHYCR0 ||
           phy_reg == W5100S_REG_PHYCR1;
}

static esp_err_t emac_w5100s_write_phy_reg(esp_eth_mac_t *mac, uint32_t phy_addr, uint32_t phy_reg, uint32_t reg_value)
{
    (void)phy_addr;
    esp_err_t ret = ESP_OK;
    emac_w5100s_t *emac = __containerof(mac, emac_w5100s_t, parent);
    // PHY registers and MAC registers are mixed together in the W5100S; the control registers are
    // writable only while PHYLCKR is unlocked.
    ESP_GOTO_ON_FALSE(phy_reg == W5100S_REG_PHYCR0 || phy_reg == W5100S_REG_PHYCR1, ESP_FAIL, err, TAG,
                      "wrong PHY register");
    const bool was_down = emac->powered_down;
    const bool cr1 = phy_reg == W5100S_REG_PHYCR1;
    ESP_GOTO_ON_ERROR(w5100s_write8(emac, W5100S_REG_PHYLCKR, W5100S_PHYLCKR_UNLOCK), err, TAG, "unlock PHY failed");
    /* The low-clock window opens before the write that starts it, so that a read another task
       starts from here on waits; writes aren't affected by the slow clock. */
    if (cr1 && (reg_value & W5100S_PHYCR1_PWDN)) {
        emac->powered_down = true;
    } else if (cr1 && was_down) {
        w5100s_clock_low_for(emac, W5100S_PWDN_EXIT_CLOCK_LOW_MS);
    } else if (cr1 && (reg_value & W5100S_PHYCR1_RST)) {
        w5100s_clock_low_for(emac, W5100S_PHY_RESET_CLOCK_LOW_MS);
    }
    ret = w5100s_write8(emac, phy_reg, (uint8_t)reg_value);
    if (cr1 && ret == ESP_OK) {
        /* The reset bit clears itself, so it isn't kept */
        emac->phycr1 = (uint8_t)(reg_value & ~W5100S_PHYCR1_RST);
        emac->powered_down = (reg_value & W5100S_PHYCR1_PWDN) != 0;
    } else if (cr1) {
        emac->powered_down = was_down;
    }
    esp_err_t lock = w5100s_write8(emac, W5100S_REG_PHYLCKR, W5100S_PHYLCKR_LOCK);
    ESP_GOTO_ON_ERROR(ret, err, TAG, "write PHY register failed");
    ESP_GOTO_ON_ERROR(lock, err, TAG, "lock PHY failed");

err:
    return ret;
}

static esp_err_t emac_w5100s_read_phy_reg(esp_eth_mac_t *mac, uint32_t phy_addr, uint32_t phy_reg, uint32_t *reg_value)
{
    (void)phy_addr;
    esp_err_t ret = ESP_OK;
    ESP_GOTO_ON_FALSE(reg_value, ESP_ERR_INVALID_ARG, err, TAG, "can't set reg_value to null");
    emac_w5100s_t *emac = __containerof(mac, emac_w5100s_t, parent);
    ESP_GOTO_ON_FALSE(w5100s_is_phy_reg(phy_reg) && phy_reg != W5100S_REG_PHYCR0, ESP_FAIL, err, TAG,
                      "wrong PHY register");
    uint8_t value = 0;
    if (phy_reg == W5100S_REG_PHYCR1 && emac->powered_down) {
        *reg_value = emac->phycr1;
        return ESP_OK;
    }
    ESP_GOTO_ON_ERROR(w5100s_read8(emac, phy_reg, &value), err, TAG, "read PHY register failed");
    if (phy_reg == W5100S_REG_PHYCR1) {
        emac->phycr1 = value;
    }
    *reg_value = value;

err:
    return ret;
}

static esp_err_t emac_w5100s_set_addr(esp_eth_mac_t *mac, uint8_t *addr)
{
    esp_err_t ret = ESP_OK;
    ESP_GOTO_ON_FALSE(addr, ESP_ERR_INVALID_ARG, err, TAG, "invalid argument");
    emac_w5100s_t *emac = __containerof(mac, emac_w5100s_t, parent);
    memcpy(emac->addr, addr, 6);
    ESP_GOTO_ON_ERROR(w5100s_set_mac_addr(emac), err, TAG, "set mac address failed");

err:
    return ret;
}

static esp_err_t emac_w5100s_get_addr(esp_eth_mac_t *mac, uint8_t *addr)
{
    esp_err_t ret = ESP_OK;
    ESP_GOTO_ON_FALSE(addr, ESP_ERR_INVALID_ARG, err, TAG, "invalid argument");
    emac_w5100s_t *emac = __containerof(mac, emac_w5100s_t, parent);
    memcpy(addr, emac->addr, 6);

err:
    return ret;
}

/* The W5100S has one multicast block bit for IPv4 and IPv6 alike (the W5500 always lets IPv6
   multicast through), so both kinds count towards unblocking it. */
static esp_err_t emac_w5100s_set_block_mcast(esp_eth_mac_t *mac, bool block)
{
    esp_err_t ret = ESP_OK;
    emac_w5100s_t *emac = __containerof(mac, emac_w5100s_t, parent);
    uint8_t smr2;
    ESP_GOTO_ON_ERROR(w5100s_read8(emac, W5100S_REG_SOCK_MR2(0), &smr2), err, TAG, "read SMR2 failed");
    if (block) {
        smr2 |= W5100S_SMR2_MMBLK;
    } else {
        smr2 &= ~W5100S_SMR2_MMBLK;
    }
    ESP_GOTO_ON_ERROR(w5100s_write8(emac, W5100S_REG_SOCK_MR2(0), smr2), err, TAG, "write SMR2 failed");
err:
    return ret;
}

static bool w5100s_is_ip_mcast(const uint8_t *addr)
{
    return (addr[0] == 0x01 && addr[1] == 0x00 && addr[2] == 0x5e) || (addr[0] == 0x33 && addr[1] == 0x33);
}

static esp_err_t emac_w5100s_add_mac_filter(esp_eth_mac_t *mac, uint8_t *addr)
{
    esp_err_t ret = ESP_OK;
    emac_w5100s_t *emac = __containerof(mac, emac_w5100s_t, parent);
    // W5100S doesn't have specific MAC filter, so we just un-block multicast.
    if (w5100s_is_ip_mcast(addr)) {
        ESP_GOTO_ON_ERROR(emac_w5100s_set_block_mcast(mac, false), err, TAG, "set block multicast failed");
        emac->mcast_cnt++;
    } else {
        ESP_LOGE(TAG, "W5100S filters in IP multicast frames only!");
        ret = ESP_ERR_NOT_SUPPORTED;
    }
err:
    return ret;
}

static esp_err_t emac_w5100s_del_mac_filter(esp_eth_mac_t *mac, uint8_t *addr)
{
    esp_err_t ret = ESP_OK;
    emac_w5100s_t *emac = __containerof(mac, emac_w5100s_t, parent);

    if (w5100s_is_ip_mcast(addr) && emac->mcast_cnt > 0) {
        emac->mcast_cnt--;
    }
    if (emac->mcast_cnt == 0) {
        // W5100S doesn't have specific MAC filter, so we just block multicast
        ESP_GOTO_ON_ERROR(emac_w5100s_set_block_mcast(mac, true), err, TAG, "set block multicast failed");
    }
err:
    return ret;
}

static esp_err_t emac_w5100s_set_link(esp_eth_mac_t *mac, eth_link_t link)
{
    esp_err_t ret = ESP_OK;
    emac_w5100s_t *emac = __containerof(mac, emac_w5100s_t, parent);
    switch (link) {
        case ETH_LINK_UP:
            ESP_LOGD(TAG, "link is up");
            ESP_GOTO_ON_ERROR(mac->start(mac), err, TAG, "w5100s start failed");
            if (emac->poll_timer) {
                ESP_GOTO_ON_ERROR(esp_timer_start_periodic(emac->poll_timer, emac->poll_period_ms * 1000), err, TAG,
                                  "start poll timer failed");
            }
            break;
        case ETH_LINK_DOWN:
            ESP_LOGD(TAG, "link is down");
            ESP_GOTO_ON_ERROR(mac->stop(mac), err, TAG, "w5100s stop failed");
            if (emac->poll_timer) {
                ESP_GOTO_ON_ERROR(esp_timer_stop(emac->poll_timer), err, TAG, "stop poll timer failed");
            }
            break;
        default:
            ESP_GOTO_ON_FALSE(false, ESP_ERR_INVALID_ARG, err, TAG, "unknown link status");
            break;
    }

err:
    return ret;
}

static esp_err_t emac_w5100s_set_speed(esp_eth_mac_t *mac, eth_speed_t speed)
{
    esp_err_t ret = ESP_OK;
    emac_w5100s_t *emac = __containerof(mac, emac_w5100s_t, parent);
    switch (speed) {
        case ETH_SPEED_10M:
            emac->tx_tmo = W5100S_10M_TX_TMO_US;
            ESP_LOGD(TAG, "working in 10Mbps");
            break;
        case ETH_SPEED_100M:
            emac->tx_tmo = W5100S_100M_TX_TMO_US;
            ESP_LOGD(TAG, "working in 100Mbps");
            break;
        default:
            ESP_GOTO_ON_FALSE(false, ESP_ERR_INVALID_ARG, err, TAG, "unknown speed");
            break;
    }

err:
    return ret;
}

static esp_err_t emac_w5100s_set_duplex(esp_eth_mac_t *mac, eth_duplex_t duplex)
{
    (void)mac;
    esp_err_t ret = ESP_OK;
    switch (duplex) {
        case ETH_DUPLEX_HALF:
            ESP_LOGD(TAG, "working in half duplex");
            break;
        case ETH_DUPLEX_FULL:
            ESP_LOGD(TAG, "working in full duplex");
            break;
        default:
            ESP_GOTO_ON_FALSE(false, ESP_ERR_INVALID_ARG, err, TAG, "unknown duplex");
            break;
    }

err:
    return ret;
}

static esp_err_t emac_w5100s_set_promiscuous(esp_eth_mac_t *mac, bool enable)
{
    esp_err_t ret = ESP_OK;
    emac_w5100s_t *emac = __containerof(mac, emac_w5100s_t, parent);
    uint8_t smr = 0;
    ESP_GOTO_ON_ERROR(w5100s_read8(emac, W5100S_REG_SOCK_MR(0), &smr), err, TAG, "read SMR failed");
    if (enable) {
        smr &= ~W5100S_SMR_MAC_FILTER;
    } else {
        smr |= W5100S_SMR_MAC_FILTER;
    }
    ESP_GOTO_ON_ERROR(w5100s_write8(emac, W5100S_REG_SOCK_MR(0), smr), err, TAG, "write SMR failed");

err:
    return ret;
}

static esp_err_t emac_w5100s_set_all_multicast(esp_eth_mac_t *mac, bool enable)
{
    emac_w5100s_t *emac = __containerof(mac, emac_w5100s_t, parent);
    ESP_RETURN_ON_ERROR(emac_w5100s_set_block_mcast(mac, !enable), TAG, "set block multicast failed");
    emac->mcast_cnt = 0;
    return ESP_OK;
}

static esp_err_t emac_w5100s_enable_flow_ctrl(esp_eth_mac_t *mac, bool enable)
{
    (void)mac;
    (void)enable;
    /* w5100s doesn't support flow control function */
    return ESP_ERR_NOT_SUPPORTED;
}

static esp_err_t emac_w5100s_set_peer_pause_ability(esp_eth_mac_t *mac, uint32_t ability)
{
    (void)mac;
    (void)ability;
    /* w5100s doesn't support PAUSE function */
    return ESP_ERR_NOT_SUPPORTED;
}

static esp_err_t emac_w5100s_custom_ioctl(esp_eth_mac_t *mac, int cmd, void *data)
{
    emac_w5100s_t *emac = __containerof(mac, emac_w5100s_t, parent);
    switch (cmd) {
        case ETH_W5100S_CMD_G_STATS:
            ESP_RETURN_ON_FALSE(data, ESP_ERR_INVALID_ARG, TAG, "stats can't be null");
            memcpy(data, &emac->stats, sizeof(emac->stats));
            return ESP_OK;
        case ETH_W5100S_CMD_RESYNC_RX:
            w5100s_resync_rx(emac, "request", 0);
            return ESP_OK;
        default:
            return ESP_ERR_NOT_SUPPORTED;
    }
}

static inline bool is_w5100s_sane_for_rxtx(emac_w5100s_t *emac)
{
    uint8_t physr0;
    /* the PHY is fit for receiving and sending while its link is up */
    if (w5100s_read8(emac, W5100S_REG_PHYSR0, &physr0) == ESP_OK && (physr0 & W5100S_PHYSR0_LNK)) {
        return true;
    }
    return false;
}

static esp_err_t emac_w5100s_transmit(esp_eth_mac_t *mac, uint8_t *buf, uint32_t length)
{
    esp_err_t ret = ESP_OK;
    emac_w5100s_t *emac = __containerof(mac, emac_w5100s_t, parent);
    uint16_t offset = 0;

    ESP_GOTO_ON_FALSE(length <= W5100S_MACRAW_MSS, ESP_ERR_INVALID_ARG, err, TAG,
                      "frame size is too big (actual %" PRIu32 ", maximum %u)", length, W5100S_MACRAW_MSS);
    // check if there're free memory to store this packet
    uint16_t free_size = 0;
    ESP_GOTO_ON_ERROR(w5100s_get_tx_free_size(emac, &free_size), err, TAG, "get free size failed");
    ESP_GOTO_ON_FALSE(length <= free_size, ESP_ERR_NO_MEM, err, TAG,
                      "free size (%" PRIu16 ") < send length (%" PRIu32 ")", free_size, length);
    // get current write pointer
    ESP_GOTO_ON_ERROR(w5100s_read16(emac, W5100S_REG_SOCK_TX_WR(0), &offset), err, TAG, "read TX WR failed");
    // copy data to tx memory
    ESP_GOTO_ON_ERROR(w5100s_write_buffer(emac, buf, length, offset), err, TAG, "write frame failed");
    // update write pointer
    offset += length;
    ESP_GOTO_ON_ERROR(w5100s_write16(emac, W5100S_REG_SOCK_TX_WR(0), offset), err, TAG, "write TX WR failed");
    // issue SEND command
    ESP_GOTO_ON_ERROR(w5100s_send_command(emac, W5100S_SCR_SEND, 100), err, TAG, "issue SEND command failed");

    // pooling the TX done event
    uint8_t status = 0;
    uint64_t start = esp_timer_get_time();
    uint64_t now = 0;
    do {
        now = esp_timer_get_time();
        if (!is_w5100s_sane_for_rxtx(emac) || (now - start) > emac->tx_tmo) {
            return ESP_FAIL;
        }
        ESP_GOTO_ON_ERROR(w5100s_read8(emac, W5100S_REG_SOCK_IR(0), &status), err, TAG, "read SOCK0 IR failed");
    } while (!(status & W5100S_SIR_SEND));
    // clear the event bit
    ESP_GOTO_ON_ERROR(w5100s_write8(emac, W5100S_REG_SOCK_IR(0), W5100S_SIR_SEND), err, TAG, "write SOCK0 IR failed");
    emac->stats.tx_frames++;

err:
    return ret;
}

/* A frame's size field (which counts its own two bytes) that can't be right means the ring is out
   of step: anything read from it would be garbage, so it is reopened instead. */
static bool w5100s_rx_size_sane(uint16_t size, uint16_t remain_bytes)
{
    return size >= W5100S_RX_HEADER_LEN + ETH_MIN_PACKET_SIZE - ETH_CRC_LEN &&
           size <= W5100S_RX_HEADER_LEN + W5100S_MACRAW_MSS && size <= remain_bytes;
}

static esp_err_t emac_w5100s_alloc_recv_buf(emac_w5100s_t *emac, uint8_t **buf, uint32_t *length)
{
    esp_err_t ret = ESP_OK;
    uint16_t offset = 0;
    uint16_t size = 0;
    uint16_t rx_len = 0;
    uint32_t copy_len = 0;
    uint16_t remain_bytes = 0;
    *buf = NULL;

    ESP_GOTO_ON_ERROR(w5100s_get_rx_received_size(emac, &remain_bytes), err, TAG, "read RX RSR failed");
    if (remain_bytes) {
        // get current read pointer
        ESP_GOTO_ON_ERROR(w5100s_read16(emac, W5100S_REG_SOCK_RX_RD(0), &offset), err, TAG, "read RX RD failed");
        // read head
        ESP_GOTO_ON_ERROR(w5100s_read_rx_header(emac, offset, &size), err, TAG, "read frame header failed");
        if (!w5100s_rx_size_sane(size, remain_bytes)) {
            w5100s_resync_rx(emac, "frame size", size);
            ret = ESP_ERR_INVALID_RESPONSE;
            goto err;
        }
        rx_len = size - W5100S_RX_HEADER_LEN; // data size includes 2 bytes of header
        // frames larger than expected will be truncated
        copy_len = rx_len > *length ? *length : rx_len;
        *buf = malloc(copy_len);
        if (*buf != NULL) {
            emac_w5100s_auto_buf_info_t *buff_info = (emac_w5100s_auto_buf_info_t *)*buf;
            buff_info->offset = offset;
            buff_info->copy_len = copy_len;
            buff_info->rx_len = rx_len;
            buff_info->remain = remain_bytes;
        } else {
            ret = ESP_ERR_NO_MEM;
            goto err;
        }
    }
err:
    *length = rx_len;
    return ret;
}

static esp_err_t emac_w5100s_receive(esp_eth_mac_t *mac, uint8_t *buf, uint32_t *length)
{
    esp_err_t ret = ESP_OK;
    emac_w5100s_t *emac = __containerof(mac, emac_w5100s_t, parent);
    uint16_t offset = 0;
    uint16_t size = 0;
    uint16_t rx_len = 0;
    uint16_t copy_len = 0;
    uint16_t remain_bytes = 0;
    emac->packets_remain = false;

    if (*length != W5100S_ETH_MAC_RX_BUF_SIZE_AUTO) {
        ESP_GOTO_ON_ERROR(w5100s_get_rx_received_size(emac, &remain_bytes), err, TAG, "read RX RSR failed");
        if (remain_bytes) {
            // get current read pointer
            ESP_GOTO_ON_ERROR(w5100s_read16(emac, W5100S_REG_SOCK_RX_RD(0), &offset), err, TAG, "read RX RD failed");
            // read head first
            ESP_GOTO_ON_ERROR(w5100s_read_rx_header(emac, offset, &size), err, TAG, "read frame header failed");
            if (!w5100s_rx_size_sane(size, remain_bytes)) {
                w5100s_resync_rx(emac, "frame size", size);
                ret = ESP_ERR_INVALID_RESPONSE;
                goto err;
            }
            rx_len = size - W5100S_RX_HEADER_LEN; // data size includes 2 bytes of header
            // frames larger than expected will be truncated
            copy_len = rx_len > *length ? *length : rx_len;
        } else {
            // silently return when no frame is waiting
            goto err;
        }
    } else {
        emac_w5100s_auto_buf_info_t *buff_info = (emac_w5100s_auto_buf_info_t *)buf;
        offset = buff_info->offset;
        copy_len = buff_info->copy_len;
        rx_len = buff_info->rx_len;
        remain_bytes = buff_info->remain;
    }
    // 2 bytes of header
    offset += W5100S_RX_HEADER_LEN;
    // read the payload
    ESP_GOTO_ON_ERROR(w5100s_read_buffer(emac, emac->rx_buffer, copy_len, offset, &emac->stats.rx_payload_splits), err,
                      TAG, "read payload failed, len=%" PRIu16 ", offset=%" PRIu16, rx_len, offset);
    memcpy(buf, emac->rx_buffer, copy_len);
    offset += rx_len;
    // update read pointer
    ESP_GOTO_ON_ERROR(w5100s_write16(emac, W5100S_REG_SOCK_RX_RD(0), offset), err, TAG, "write RX RD failed");
    /* issue RECV command */
    ESP_GOTO_ON_ERROR(w5100s_send_command(emac, W5100S_SCR_RECV, 100), err, TAG, "issue RECV command failed");
    // check if there're more data need to process
    remain_bytes -= rx_len + W5100S_RX_HEADER_LEN;
    emac->packets_remain = remain_bytes > 0;
    emac->stats.rx_frames++;

    *length = copy_len;
    return ret;
err:
    *length = 0;
    return ret;
}

static esp_err_t emac_w5100s_flush_recv_frame(emac_w5100s_t *emac)
{
    esp_err_t ret = ESP_OK;
    uint16_t offset = 0;
    uint16_t size = 0;
    uint16_t remain_bytes = 0;
    emac->packets_remain = false;

    ESP_GOTO_ON_ERROR(w5100s_get_rx_received_size(emac, &remain_bytes), err, TAG, "read RX RSR failed");
    if (remain_bytes) {
        // get current read pointer
        ESP_GOTO_ON_ERROR(w5100s_read16(emac, W5100S_REG_SOCK_RX_RD(0), &offset), err, TAG, "read RX RD failed");
        // read head first
        ESP_GOTO_ON_ERROR(w5100s_read_rx_header(emac, offset, &size), err, TAG, "read frame header failed");
        if (!w5100s_rx_size_sane(size, remain_bytes)) {
            w5100s_resync_rx(emac, "frame size", size);
            ret = ESP_ERR_INVALID_RESPONSE;
            goto err;
        }
        // update read pointer
        offset += size;
        ESP_GOTO_ON_ERROR(w5100s_write16(emac, W5100S_REG_SOCK_RX_RD(0), offset), err, TAG, "write RX RD failed");
        /* issue RECV command */
        ESP_GOTO_ON_ERROR(w5100s_send_command(emac, W5100S_SCR_RECV, 100), err, TAG, "issue RECV command failed");
        // check if there're more data need to process
        remain_bytes -= size;
        emac->packets_remain = remain_bytes > 0;
    }
err:
    return ret;
}

IRAM_ATTR static void w5100s_isr_handler(void *arg)
{
    emac_w5100s_t *emac = (emac_w5100s_t *)arg;
    BaseType_t high_task_wakeup = pdFALSE;
    /* notify w5100s task */
    vTaskNotifyGiveFromISR(emac->rx_task_hdl, &high_task_wakeup);
    if (high_task_wakeup != pdFALSE) {
        portYIELD_FROM_ISR();
    }
}

static void w5100s_poll_timer(void *arg)
{
    emac_w5100s_t *emac = (emac_w5100s_t *)arg;
    xTaskNotifyGive(emac->rx_task_hdl);
}

static void emac_w5100s_task(void *arg)
{
    emac_w5100s_t *emac = (emac_w5100s_t *)arg;
    uint8_t status = 0;
    uint8_t *buffer = NULL;
    uint32_t frame_len = 0;
    uint32_t buf_len = 0;
    esp_err_t ret;
    while (1) {
        /* check if the task receives any notification */
        if (emac->int_gpio_num >= 0) {                                // if in interrupt mode
            if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000)) == 0 && // if no notification ...
                gpio_get_level(emac->int_gpio_num) != 0) {            // ...and no interrupt asserted
                continue;                                             // -> just continue to check again
            }
        } else {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        }
        /* read interrupt status */
        if (w5100s_read8(emac, W5100S_REG_SOCK_IR(0), &status) != ESP_OK) {
            continue;
        }
        /* packet received */
        if (status & W5100S_SIR_RECV) {
            /* clear interrupt status */
            w5100s_write8(emac, W5100S_REG_SOCK_IR(0), W5100S_SIR_RECV);
            do {
                /* define max expected frame len */
                frame_len = ETH_MAX_PACKET_SIZE;
                if ((ret = emac_w5100s_alloc_recv_buf(emac, &buffer, &frame_len)) == ESP_OK) {
                    if (buffer != NULL) {
                        /* we have memory to receive the frame of maximal size previously defined */
                        buf_len = W5100S_ETH_MAC_RX_BUF_SIZE_AUTO;
                        if (emac->parent.receive(&emac->parent, buffer, &buf_len) == ESP_OK) {
                            if (buf_len == 0) {
                                free(buffer);
                            } else if (frame_len > buf_len) {
                                ESP_LOGE(TAG, "received frame was truncated");
                                free(buffer);
                            } else {
                                ESP_LOGD(TAG, "receive len=%" PRIu32, buf_len);
                                /* pass the buffer to stack (e.g. TCP/IP layer) */
                                emac->eth->stack_input(emac->eth, buffer, buf_len);
                            }
                        } else {
                            ESP_LOGE(TAG, "frame read from module failed");
                            free(buffer);
                        }
                    } else if (frame_len) {
                        ESP_LOGE(TAG, "invalid combination of frame_len(%" PRIu32 ") and buffer pointer(%p)", frame_len,
                                 buffer);
                    }
                } else if (ret == ESP_ERR_NO_MEM) {
                    ESP_LOGE(TAG, "no mem for receive buffer");
                    emac_w5100s_flush_recv_frame(emac);
                } else if (ret != ESP_ERR_INVALID_RESPONSE) {
                    /* (an out-of-step ring has been resynchronised and logged already) A read that
                       keeps failing, as during power-down, would otherwise spin here; the frames
                       left are read at the next interrupt or poll. */
                    ESP_LOGE(TAG, "unexpected error 0x%x", ret);
                    emac->packets_remain = false;
                }
            } while (emac->packets_remain);
        }
    }
    vTaskDelete(NULL);
}

static esp_err_t emac_w5100s_init(esp_eth_mac_t *mac)
{
    esp_err_t ret = ESP_OK;
    emac_w5100s_t *emac = __containerof(mac, emac_w5100s_t, parent);
    esp_eth_mediator_t *eth = emac->eth;
    if (emac->int_gpio_num >= 0) {
        /* INTn is active low and open while idle */
        const gpio_config_t io = {
            .pin_bit_mask = 1ULL << emac->int_gpio_num,
            .mode = GPIO_MODE_INPUT,
            .pull_up_en = GPIO_PULLUP_ENABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_NEGEDGE,
        };
        ESP_GOTO_ON_ERROR(gpio_config(&io), err, TAG, "interrupt gpio");
        ESP_GOTO_ON_ERROR(gpio_isr_handler_add(emac->int_gpio_num, w5100s_isr_handler, emac), err, TAG,
                          "interrupt handler");
    }
    ESP_GOTO_ON_ERROR(eth->on_state_changed(eth, ETH_STATE_LLINIT, NULL), err, TAG, "lowlevel init failed");
    /* The hardware reset just before init leaves the PHY running on its normal clock */
    emac->powered_down = false;
    emac->clock_low_until = xTaskGetTickCount();
    /* reset w5100s */
    ESP_GOTO_ON_ERROR(w5100s_reset(emac), err, TAG, "reset w5100s failed");
    /* verify chip id */
    ESP_GOTO_ON_ERROR(w5100s_verify_id(emac), err, TAG, "verify chip ID failed");
    /* default setup of internal registers */
    ESP_GOTO_ON_ERROR(w5100s_setup_default(emac), err, TAG, "w5100s default setup failed");
    return ESP_OK;
err:
    if (emac->int_gpio_num >= 0) {
        gpio_isr_handler_remove(emac->int_gpio_num);
        gpio_reset_pin(emac->int_gpio_num);
    }
    eth->on_state_changed(eth, ETH_STATE_DEINIT, NULL);
    return ret;
}

static esp_err_t emac_w5100s_deinit(esp_eth_mac_t *mac)
{
    emac_w5100s_t *emac = __containerof(mac, emac_w5100s_t, parent);
    esp_eth_mediator_t *eth = emac->eth;
    mac->stop(mac);
    if (emac->int_gpio_num >= 0) {
        gpio_isr_handler_remove(emac->int_gpio_num);
        gpio_reset_pin(emac->int_gpio_num);
    }
    if (emac->poll_timer && esp_timer_is_active(emac->poll_timer)) {
        esp_timer_stop(emac->poll_timer);
    }
    eth->on_state_changed(eth, ETH_STATE_DEINIT, NULL);
    return ESP_OK;
}

static esp_err_t emac_w5100s_del(esp_eth_mac_t *mac)
{
    emac_w5100s_t *emac = __containerof(mac, emac_w5100s_t, parent);
    if (emac->poll_timer) {
        esp_timer_delete(emac->poll_timer);
    }
    vTaskDelete(emac->rx_task_hdl);
    emac->spi.deinit(emac->spi.ctx);
    heap_caps_free(emac->rx_buffer);
    free(emac);
    return ESP_OK;
}

esp_eth_mac_t *esp_eth_mac_new_w5100s(const eth_w5100s_config_t *w5100s_config, const eth_mac_config_t *mac_config)
{
    esp_eth_mac_t *ret = NULL;
    emac_w5100s_t *emac = NULL;
    ESP_GOTO_ON_FALSE(w5100s_config && mac_config, NULL, err, TAG, "invalid argument");
    ESP_GOTO_ON_FALSE((w5100s_config->int_gpio_num >= 0) != (w5100s_config->poll_period_ms > 0), NULL, err, TAG,
                      "invalid configuration argument combination");
    emac = calloc(1, sizeof(emac_w5100s_t));
    ESP_GOTO_ON_FALSE(emac, NULL, err, TAG, "no mem for MAC instance");
    /* bind methods and attributes */
    emac->sw_reset_timeout_ms = mac_config->sw_reset_timeout_ms;
    emac->int_gpio_num = w5100s_config->int_gpio_num;
    emac->poll_period_ms = w5100s_config->poll_period_ms;
    emac->tx_tmo = W5100S_100M_TX_TMO_US;
    emac->parent.set_mediator = emac_w5100s_set_mediator;
    emac->parent.init = emac_w5100s_init;
    emac->parent.deinit = emac_w5100s_deinit;
    emac->parent.start = emac_w5100s_start;
    emac->parent.stop = emac_w5100s_stop;
    emac->parent.del = emac_w5100s_del;
    emac->parent.write_phy_reg = emac_w5100s_write_phy_reg;
    emac->parent.read_phy_reg = emac_w5100s_read_phy_reg;
    emac->parent.set_addr = emac_w5100s_set_addr;
    emac->parent.get_addr = emac_w5100s_get_addr;
    emac->parent.add_mac_filter = emac_w5100s_add_mac_filter;
    emac->parent.rm_mac_filter = emac_w5100s_del_mac_filter;
    emac->parent.set_speed = emac_w5100s_set_speed;
    emac->parent.set_duplex = emac_w5100s_set_duplex;
    emac->parent.set_link = emac_w5100s_set_link;
    emac->parent.set_promiscuous = emac_w5100s_set_promiscuous;
    emac->parent.set_all_multicast = emac_w5100s_set_all_multicast;
    emac->parent.set_peer_pause_ability = emac_w5100s_set_peer_pause_ability;
    emac->parent.enable_flow_ctrl = emac_w5100s_enable_flow_ctrl;
    emac->parent.transmit = emac_w5100s_transmit;
    emac->parent.receive = emac_w5100s_receive;
    emac->parent.custom_ioctl = emac_w5100s_custom_ioctl;

    if (w5100s_config->custom_spi_driver.init != NULL && w5100s_config->custom_spi_driver.deinit != NULL &&
        w5100s_config->custom_spi_driver.read != NULL && w5100s_config->custom_spi_driver.write != NULL) {
        ESP_LOGD(TAG, "Using user's custom SPI Driver");
        emac->spi.init = w5100s_config->custom_spi_driver.init;
        emac->spi.deinit = w5100s_config->custom_spi_driver.deinit;
        emac->spi.read = w5100s_config->custom_spi_driver.read;
        emac->spi.write = w5100s_config->custom_spi_driver.write;
        /* Custom SPI driver device init */
        ESP_GOTO_ON_FALSE((emac->spi.ctx = emac->spi.init(w5100s_config->custom_spi_driver.config)) != NULL, NULL, err,
                          TAG, "SPI initialization failed");
    } else {
        ESP_LOGD(TAG, "Using default SPI Driver");
        emac->spi.init = w5100s_spi_init;
        emac->spi.deinit = w5100s_spi_deinit;
        emac->spi.read = w5100s_spi_read;
        emac->spi.write = w5100s_spi_write;
        /* SPI device init */
        ESP_GOTO_ON_FALSE((emac->spi.ctx = emac->spi.init(w5100s_config)) != NULL, NULL, err, TAG,
                          "SPI initialization failed");
    }

    /* create w5100s task */
    BaseType_t core_num = tskNO_AFFINITY;
    if (mac_config->flags & ETH_MAC_FLAG_PIN_TO_CORE) {
        core_num = esp_cpu_get_core_id();
    }
    BaseType_t xReturned = xTaskCreatePinnedToCore(emac_w5100s_task, "w5100s_tsk", mac_config->rx_task_stack_size, emac,
                                                   mac_config->rx_task_prio, &emac->rx_task_hdl, core_num);
    ESP_GOTO_ON_FALSE(xReturned == pdPASS, NULL, err, TAG, "create w5100s task failed");

    emac->rx_buffer = heap_caps_malloc(ETH_MAX_PACKET_SIZE, MALLOC_CAP_DMA);
    ESP_GOTO_ON_FALSE(emac->rx_buffer, NULL, err, TAG, "RX buffer allocation failed");

    if (emac->int_gpio_num < 0) {
        const esp_timer_create_args_t poll_timer_args = {
            .callback = w5100s_poll_timer, .name = "emac_spi_poll_timer", .arg = emac, .skip_unhandled_events = true};
        ESP_GOTO_ON_FALSE(esp_timer_create(&poll_timer_args, &emac->poll_timer) == ESP_OK, NULL, err, TAG,
                          "create poll timer failed");
    }

    return &(emac->parent);

err:
    if (emac) {
        if (emac->poll_timer) {
            esp_timer_delete(emac->poll_timer);
        }
        if (emac->rx_task_hdl) {
            vTaskDelete(emac->rx_task_hdl);
        }
        if (emac->spi.ctx) {
            emac->spi.deinit(emac->spi.ctx);
        }
        heap_caps_free(emac->rx_buffer);
        free(emac);
    }
    return ret;
}
