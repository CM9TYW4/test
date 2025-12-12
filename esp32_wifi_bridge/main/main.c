#include "command_protocol.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "socket_mux.h"
#include "web_admin.h"
#include "wifi_manager.h"

static const char *TAG = "bridge_main";

void app_main(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    ESP_ERROR_CHECK(wifi_manager_init());
    ESP_ERROR_CHECK(socket_mux_init());
    ESP_ERROR_CHECK(command_protocol_init());
    ESP_ERROR_CHECK(web_admin_start());

    if (wifi_manager_connect() != ESP_OK) {
        ESP_LOGW(TAG, "Failed to auto-connect to Wi-Fi, waiting for host command");
    }

    ESP_LOGI(TAG, "ESP32 Wi-Fi bridge ready");
}
