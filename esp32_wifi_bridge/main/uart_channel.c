#include "uart_channel.h"

#include <stdlib.h>
#include "driver/uart.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

static const char *TAG = "uart_link";

static uart_channel_rx_cb_t s_rx_cb = NULL;
static TaskHandle_t s_uart_task = NULL;

static void uart_reader_task(void *arg)
{
    uint8_t *buffer = heap_caps_malloc(CONFIG_BRIDGE_MAX_FRAME_BYTES + 16, MALLOC_CAP_DEFAULT);
    if (!buffer) {
        ESP_LOGE(TAG, "Failed to allocate RX buffer");
        vTaskDelete(NULL);
        return;
    }

    while (true) {
        int len = uart_read_bytes(CONFIG_BRIDGE_UART_PORT_NUM, buffer, CONFIG_BRIDGE_MAX_FRAME_BYTES, pdMS_TO_TICKS(CONFIG_BRIDGE_FRAME_TIMEOUT_MS));
        if (len > 0 && s_rx_cb) {
            s_rx_cb(buffer, len);
        }
    }
}

esp_err_t uart_channel_init(uart_channel_rx_cb_t callback)
{
    s_rx_cb = callback;

    const uart_config_t uart_config = {
        .baud_rate = CONFIG_BRIDGE_UART_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };

    ESP_ERROR_CHECK(uart_param_config(CONFIG_BRIDGE_UART_PORT_NUM, &uart_config));
    ESP_ERROR_CHECK(uart_set_pin(CONFIG_BRIDGE_UART_PORT_NUM, CONFIG_BRIDGE_UART_TX_PIN, CONFIG_BRIDGE_UART_RX_PIN,
                                 CONFIG_BRIDGE_UART_RTS_PIN, CONFIG_BRIDGE_UART_CTS_PIN));
    ESP_ERROR_CHECK(uart_driver_install(CONFIG_BRIDGE_UART_PORT_NUM, CONFIG_BRIDGE_MAX_FRAME_BYTES * 2,
                                        CONFIG_BRIDGE_MAX_FRAME_BYTES * 2, 0, NULL, 0));

    if (s_uart_task == NULL) {
        BaseType_t ok = xTaskCreatePinnedToCore(uart_reader_task, "uart_reader", 4096, NULL, 12, &s_uart_task, tskNO_AFFINITY);
        if (ok != pdPASS) {
            ESP_LOGE(TAG, "Failed to create UART reader task");
            return ESP_FAIL;
        }
    }

    ESP_LOGI(TAG, "UART initialized on port %d @ %d bps", CONFIG_BRIDGE_UART_PORT_NUM, CONFIG_BRIDGE_UART_BAUD);
    return ESP_OK;
}

esp_err_t uart_channel_send(const uint8_t *data, size_t len)
{
    if (!data || len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    int written = uart_write_bytes(CONFIG_BRIDGE_UART_PORT_NUM, (const char *)data, len);
    return (written == (int)len) ? ESP_OK : ESP_FAIL;
}
