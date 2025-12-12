#include "wifi_manager.h"

#include <stdio.h>
#include <string.h>
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "lwip/inet.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "web_admin.h"

#define WIFI_NAMESPACE "bridge"

static const char *TAG = "wifi_mgr";

static EventGroupHandle_t s_wifi_event_group;
static wifi_status_t s_status = { .state = WIFI_STATE_IDLE };
static wifi_credentials_t s_credentials = {0};
static bool s_initialized = false;
static uint8_t s_retry_count = 0;
static esp_netif_t *s_wifi_netif = NULL;

static esp_err_t wifi_manager_load_credentials(wifi_credentials_t *out);
static esp_err_t wifi_manager_store_credentials(const wifi_credentials_t *creds);
static void wifi_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data);

esp_err_t wifi_manager_init(void)
{
    if (s_initialized) {
        return ESP_OK;
    }

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    s_wifi_netif = esp_netif_create_default_wifi_sta();
    configASSERT(s_wifi_netif != NULL);

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    s_wifi_event_group = xEventGroupCreate();
    if (!s_wifi_event_group) {
        ESP_LOGE(TAG, "Failed to create event group");
        return ESP_ERR_NO_MEM;
    }

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL, NULL));

    if (wifi_manager_load_credentials(&s_credentials) != ESP_OK) {
        memset(&s_credentials, 0, sizeof(s_credentials));
        strncpy(s_credentials.ssid, CONFIG_BRIDGE_WIFI_DEFAULT_SSID, sizeof(s_credentials.ssid) - 1);
        strncpy(s_credentials.password, CONFIG_BRIDGE_WIFI_DEFAULT_PASSWORD, sizeof(s_credentials.password) - 1);
    }

    s_status.state = WIFI_STATE_IDLE;
    s_status.retries = 0;
    s_status.rssi = 0;
    s_status.ip.addr = 0;

    s_initialized = true;
    ESP_LOGI(TAG, "Wi-Fi manager initialized, default SSID=%s", s_credentials.ssid);
    web_admin_log_event("wifi", "Manager ready");
    return ESP_OK;
}

esp_err_t wifi_manager_set_credentials(const wifi_credentials_t *creds, bool persist)
{
    if (!creds || strlen(creds->ssid) == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    s_credentials = *creds;

    if (persist) {
        esp_err_t err = wifi_manager_store_credentials(&s_credentials);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Failed to persist credentials: %s", esp_err_to_name(err));
        }
    }

    return ESP_OK;
}

esp_err_t wifi_manager_connect(void)
{
    if (!s_initialized) {
        ESP_LOGE(TAG, "Wi-Fi manager not initialized");
        return ESP_ERR_INVALID_STATE;
    }

    wifi_config_t wifi_config = {0};
    memcpy(wifi_config.sta.ssid, s_credentials.ssid, sizeof(wifi_config.sta.ssid));
    memcpy(wifi_config.sta.password, s_credentials.password, sizeof(wifi_config.sta.password));
    wifi_config.sta.threshold.authmode = WIFI_AUTH_WPA_WPA2_PSK;
    wifi_config.sta.pmf_cfg.capable = true;
    wifi_config.sta.pmf_cfg.required = false;

    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err != ESP_OK) {
        return err;
    }
    err = esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
    if (err != ESP_OK) {
        return err;
    }
    err = esp_wifi_start();
    if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_STOPPED) {
        return err;
    }

    s_status.state = WIFI_STATE_CONNECTING;
    s_retry_count = 0;
    s_status.retries = 0;
    char log_msg[80];
    snprintf(log_msg, sizeof(log_msg), "Connecting to %s", s_credentials.ssid);
    web_admin_log_event("wifi", log_msg);
    ESP_LOGI(TAG, "Connecting to SSID:%s", s_credentials.ssid);
    return esp_wifi_connect();
}

void wifi_manager_get_status(wifi_status_t *status_out)
{
    if (!status_out) {
        return;
    }
    *status_out = s_status;
}

bool wifi_manager_is_connected(void)
{
    return s_status.state == WIFI_STATE_CONNECTED;
}

static esp_err_t wifi_manager_load_credentials(wifi_credentials_t *out)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(WIFI_NAMESPACE, NVS_READONLY, &handle);
    if (err != ESP_OK) {
        return err;
    }

    size_t required = sizeof(*out);
    err = nvs_get_blob(handle, "wifi", out, &required);
    nvs_close(handle);
    return err;
}

static esp_err_t wifi_manager_store_credentials(const wifi_credentials_t *creds)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(WIFI_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }

    err = nvs_set_blob(handle, "wifi", creds, sizeof(*creds));
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *disc = (wifi_event_sta_disconnected_t *)event_data;
        ESP_LOGW(TAG, "Disconnected from AP reason=%d", disc->reason);
        char msg[64];
        snprintf(msg, sizeof(msg), "Disconnected reason %d", disc->reason);
        web_admin_log_event("wifi", msg);
        if (s_retry_count < 5) {
            esp_wifi_connect();
            s_retry_count++;
            s_status.retries = s_retry_count;
            s_status.state = WIFI_STATE_CONNECTING;
        } else {
            s_status.state = WIFI_STATE_FAILED;
            web_admin_log_event("wifi", "Connection failed");
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        s_status.state = WIFI_STATE_CONNECTED;
        s_status.ip = event->ip_info.ip;
        s_status.retries = s_retry_count;
        esp_wifi_sta_get_rssi(&s_status.rssi);
        ESP_LOGI(TAG, "Got IP: " IPSTR, IP2STR(&event->ip_info.ip));
        char ip_buf[16];
        ip4addr_ntoa_r((const ip4_addr_t *)&event->ip_info.ip, ip_buf, sizeof(ip_buf));
        web_admin_log_event("wifi", ip_buf);
    }
}
