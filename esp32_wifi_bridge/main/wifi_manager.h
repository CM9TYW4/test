#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_netif_ip_addr.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    WIFI_STATE_IDLE = 0,
    WIFI_STATE_CONNECTING,
    WIFI_STATE_CONNECTED,
    WIFI_STATE_FAILED,
} wifi_state_t;

typedef struct {
    char ssid[32];
    char password[64];
} wifi_credentials_t;

typedef struct {
    wifi_state_t state;
    int rssi;
    esp_ip4_addr_t ip;
    uint8_t retries;
} wifi_status_t;

esp_err_t wifi_manager_init(void);
esp_err_t wifi_manager_set_credentials(const wifi_credentials_t *creds, bool persist);
esp_err_t wifi_manager_connect(void);
void wifi_manager_get_status(wifi_status_t *status_out);
bool wifi_manager_is_connected(void);

#ifdef __cplusplus
}
#endif
