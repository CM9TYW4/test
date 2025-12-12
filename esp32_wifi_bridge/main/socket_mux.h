#pragma once

#include <stddef.h>
#include <stdint.h>
#include "bridge_protocol.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t socket_mux_init(void);
esp_err_t socket_mux_open(uint8_t socket_id, bridge_socket_type_t type, const char *host, uint16_t port);
void socket_mux_close(uint8_t socket_id);
esp_err_t socket_mux_send(uint8_t socket_id, const uint8_t *data, size_t len);

#ifdef __cplusplus
}
#endif
