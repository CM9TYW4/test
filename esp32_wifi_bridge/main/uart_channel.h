#pragma once

#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*uart_channel_rx_cb_t)(const uint8_t *data, size_t len);

esp_err_t uart_channel_init(uart_channel_rx_cb_t callback);
esp_err_t uart_channel_send(const uint8_t *data, size_t len);

#ifdef __cplusplus
}
#endif
