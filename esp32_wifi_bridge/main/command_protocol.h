#pragma once

#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "bridge_protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t command_protocol_init(void);
void command_protocol_send_ack(uint8_t channel, const uint8_t *payload, uint16_t len);
void command_protocol_send_error(uint8_t channel, bridge_error_t code);
void command_protocol_send_data(uint8_t channel, const uint8_t *payload, uint16_t len);
void command_protocol_publish_event(uint8_t event_id, const uint8_t *payload, uint16_t len);

#ifdef __cplusplus
}
#endif
