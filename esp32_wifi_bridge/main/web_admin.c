#include "web_admin.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "lwip/inet.h"
#include "wifi_manager.h"

#define WEB_EVENT_CAPACITY 32
#define WEB_COMPONENT_LEN 16
#define WEB_MESSAGE_LEN 96

static const char *TAG = "web_admin";

typedef struct {
    int64_t timestamp_us;
    char component[WEB_COMPONENT_LEN];
    char message[WEB_MESSAGE_LEN];
} web_event_t;

static httpd_handle_t s_httpd = NULL;
static SemaphoreHandle_t s_event_lock = NULL;
static web_event_t s_events[WEB_EVENT_CAPACITY];
static size_t s_event_count = 0;
static size_t s_event_head = 0;

static const char INDEX_HTML[] =
    "<!DOCTYPE html><html lang=\"en\"><head><meta charset=\"utf-8\"/>"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\"/>"
    "<title>ESP32 Wi-Fi Bridge</title>"
    "<style>body{font-family:system-ui;margin:20px;background:#0f172a;color:#e2e8f0;}"
    "section{margin-bottom:24px;padding:16px;border-radius:12px;background:#1e293b;}"
    "button,input{padding:8px;border-radius:6px;border:none;}"
"table{width:100%;border-collapse:collapse;}th,td{padding:4px;text-align:left;}"
"#logs{max-height:240px;overflow:auto;font-family:monospace;background:#0b1120;padding:12px;border-radius:8px;}"
    "</style></head><body><h1>ESP32 Wi-Fi Bridge</h1>"
    "<section><h2>Status</h2><div id=\"status\">Loading...</div></section>"
    "<section><h2>Configure Wi-Fi</h2><form id=\"wifiForm\">"
    "<input name=\"ssid\" placeholder=\"SSID\" required/>"
    "<input name=\"password\" placeholder=\"Password\" type=\"password\"/>"
    "<button type=\"submit\">Save & Connect</button></form><div id=\"wifiMsg\"></div></section>"
    "<section><h2>Event Log</h2><div id=\"logs\"></div></section>"
    "<script>async function refresh(){const res=await fetch('/api/status');"
    "const data=await res.json();const wifi=data.wifi;const info=`"
    "<p><strong>State:</strong> ${wifi.state_name} (${wifi.state})</p>"
    "<p><strong>RSSI:</strong> ${wifi.rssi} dBm</p>"
    "<p><strong>IP:</strong> ${wifi.ip}</p>"
    "<p><strong>Retries:</strong> ${wifi.retries}</p>"
    "<p><strong>Heap:</strong> ${data.heap_free} bytes</p>"
    "<p><strong>Uptime:</strong> ${(data.uptime_ms/1000).toFixed(1)} s</p>`;"
    "document.getElementById('status').innerHTML=info;"
    "document.getElementById('logs').innerHTML=data.events.map(e=>`"
    "<div>[${(e.ts_ms/1000).toFixed(1)}s] <strong>${e.component}</strong>: ${e.message}</div>`).join('');}
"
    "refresh();setInterval(refresh,3000);"
    "document.getElementById('wifiForm').addEventListener('submit',async(ev)=>{ev.preventDefault();"
    "const form=new FormData(ev.target);const res=await fetch('/api/wifi',{method:'POST',body:new URLSearchParams(form)});"
    "const data=await res.json();document.getElementById('wifiMsg').textContent=data.message;refresh();});"
    "</script></body></html>";

static esp_err_t index_handler(httpd_req_t *req);
static esp_err_t status_handler(httpd_req_t *req);
static esp_err_t wifi_handler(httpd_req_t *req);
static const char *wifi_state_name(wifi_state_t state);
static void send_json_number(httpd_req_t *req, const char *key, int64_t value);
static void append_events_json(httpd_req_t *req);
static void url_decode(char *dest, size_t dest_len, const char *src);
static bool parse_form_field(const char *body, const char *key, char *out, size_t out_len);
static void json_send_string(httpd_req_t *req, const char *key, const char *value);
static void json_escape(const char *in, char *out, size_t out_len);

esp_err_t web_admin_start(void)
{
    if (s_httpd) {
        return ESP_OK;
    }

    if (!s_event_lock) {
        s_event_lock = xSemaphoreCreateMutex();
        if (!s_event_lock) {
            return ESP_ERR_NO_MEM;
        }
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 80;
    config.max_open_sockets = 7;
    config.stack_size = 6144;
    config.backlog_conn = 5;

    esp_err_t err = httpd_start(&s_httpd, &config);
    if (err != ESP_OK) {
        return err;
    }

    const httpd_uri_t index_uri = {
        .uri = "/",
        .method = HTTP_GET,
        .handler = index_handler,
        .user_ctx = NULL,
    };
    httpd_register_uri_handler(s_httpd, &index_uri);

    const httpd_uri_t status_uri = {
        .uri = "/api/status",
        .method = HTTP_GET,
        .handler = status_handler,
        .user_ctx = NULL,
    };
    httpd_register_uri_handler(s_httpd, &status_uri);

    const httpd_uri_t wifi_uri = {
        .uri = "/api/wifi",
        .method = HTTP_POST,
        .handler = wifi_handler,
        .user_ctx = NULL,
    };
    httpd_register_uri_handler(s_httpd, &wifi_uri);

    web_admin_log_event("web", "HTTP panel started");
    ESP_LOGI(TAG, "Web admin listening on http://<device-ip>/");
    return ESP_OK;
}

void web_admin_log_event(const char *component, const char *message)
{
    if (!component || !message) {
        return;
    }
    if (!s_event_lock) {
        s_event_lock = xSemaphoreCreateMutex();
        if (!s_event_lock) {
            return;
        }
    }

    web_event_t evt = {
        .timestamp_us = esp_timer_get_time(),
    };
    strncpy(evt.component, component, WEB_COMPONENT_LEN - 1);
    strncpy(evt.message, message, WEB_MESSAGE_LEN - 1);

    xSemaphoreTake(s_event_lock, portMAX_DELAY);
    s_events[s_event_head] = evt;
    s_event_head = (s_event_head + 1) % WEB_EVENT_CAPACITY;
    if (s_event_count < WEB_EVENT_CAPACITY) {
        s_event_count++;
    }
    xSemaphoreGive(s_event_lock);
}

static esp_err_t index_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, INDEX_HTML, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t status_handler(httpd_req_t *req)
{
    wifi_status_t status;
    wifi_manager_get_status(&status);

    char ip_buf[16];
    const ip4_addr_t *addr = (const ip4_addr_t *)&status.ip;
    if (status.ip.addr != 0) {
        ip4addr_ntoa_r(addr, ip_buf, sizeof(ip_buf));
    } else {
        strcpy(ip_buf, "0.0.0.0");
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr_chunk(req, "{");
    send_json_number(req, "uptime_ms", esp_timer_get_time() / 1000);
    httpd_resp_sendstr_chunk(req, ",");
    send_json_number(req, "heap_free", esp_get_free_heap_size());
    httpd_resp_sendstr_chunk(req, ",\"wifi\":{");
    send_json_number(req, "state", status.state);
    httpd_resp_sendstr_chunk(req, ",");
    send_json_number(req, "rssi", status.rssi);
    httpd_resp_sendstr_chunk(req, ",");
    send_json_number(req, "retries", status.retries);
    httpd_resp_sendstr_chunk(req, ",\"state_name\":\"");
    httpd_resp_sendstr_chunk(req, wifi_state_name(status.state));
    httpd_resp_sendstr_chunk(req, "\",\"ip\":\"");
    httpd_resp_sendstr_chunk(req, ip_buf);
    httpd_resp_sendstr_chunk(req, "\"}");
    httpd_resp_sendstr_chunk(req, ",\"events\":[");
    append_events_json(req);
    httpd_resp_sendstr_chunk(req, "]}");
    return httpd_resp_sendstr_chunk(req, NULL);
}

static esp_err_t wifi_handler(httpd_req_t *req)
{
    char *content = malloc(req->content_len + 1);
    if (!content) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
    }

    int received = 0;
    while (received < req->content_len) {
        int ret = httpd_req_recv(req, content + received, req->content_len - received);
        if (ret <= 0) {
            free(content);
            if (ret == HTTPD_SOCK_ERR_TIMEOUT) {
                continue;
            }
            return ESP_FAIL;
        }
        received += ret;
    }
    content[received] = '\0';

    char ssid[32] = {0};
    char password[64] = {0};
    parse_form_field(content, "ssid", ssid, sizeof(ssid));
    parse_form_field(content, "password", password, sizeof(password));
    free(content);

    httpd_resp_set_type(req, "application/json");

    if (strlen(ssid) == 0) {
        httpd_resp_sendstr(req, "{\"ok\":false,\"message\":\"SSID required\"}");
        return ESP_OK;
    }

    wifi_credentials_t creds = {0};
    strncpy(creds.ssid, ssid, sizeof(creds.ssid) - 1);
    strncpy(creds.password, password, sizeof(creds.password) - 1);

    esp_err_t err = wifi_manager_set_credentials(&creds, true);
    if (err != ESP_OK) {
        httpd_resp_sendstr(req, "{\"ok\":false,\"message\":\"Failed to save credentials\"}");
        return ESP_OK;
    }

    err = wifi_manager_connect();
    if (err != ESP_OK) {
        httpd_resp_sendstr(req, "{\"ok\":false,\"message\":\"Connect failed\"}");
        web_admin_log_event("wifi", "Connect failed via web UI");
        return ESP_OK;
    }

    web_admin_log_event("wifi", "Credentials updated via web");
    httpd_resp_sendstr(req, "{\"ok\":true,\"message\":\"Connecting...\"}");
    return ESP_OK;
}

static void send_json_number(httpd_req_t *req, const char *key, int64_t value)
{
    char buffer[64];
    int len = snprintf(buffer, sizeof(buffer), "\"%s\":%lld", key, (long long)value);
    httpd_resp_send_chunk(req, buffer, len);
}

static const char *wifi_state_name(wifi_state_t state)
{
    switch (state) {
        case WIFI_STATE_IDLE:
            return "idle";
        case WIFI_STATE_CONNECTING:
            return "connecting";
        case WIFI_STATE_CONNECTED:
            return "connected";
        case WIFI_STATE_FAILED:
            return "failed";
        default:
            return "unknown";
    }
}

static void append_events_json(httpd_req_t *req)
{
    if (!s_event_lock) {
        return;
    }
    xSemaphoreTake(s_event_lock, portMAX_DELAY);
    size_t count = s_event_count;
    size_t index = (s_event_head + WEB_EVENT_CAPACITY - count) % WEB_EVENT_CAPACITY;
    for (size_t i = 0; i < count; ++i) {
        if (i > 0) {
            httpd_resp_sendstr_chunk(req, ",");
        }
        const web_event_t *evt = &s_events[index];
        char chunk[96];
        int len = snprintf(chunk, sizeof(chunk), "{\"ts_ms\":%lld,", (long long)(evt->timestamp_us / 1000));
        httpd_resp_send_chunk(req, chunk, len);
        json_send_string(req, "component", evt->component);
        httpd_resp_sendstr_chunk(req, ",");
        json_send_string(req, "message", evt->message);
        httpd_resp_sendstr_chunk(req, "}");
        index = (index + 1) % WEB_EVENT_CAPACITY;
    }
    xSemaphoreGive(s_event_lock);
}

static void json_send_string(httpd_req_t *req, const char *key, const char *value)
{
    if (!value) {
        value = "";
    }
    char escaped[WEB_MESSAGE_LEN * 2];
    json_escape(value, escaped, sizeof(escaped));
    httpd_resp_sendstr_chunk(req, "\"");
    httpd_resp_sendstr_chunk(req, key);
    httpd_resp_sendstr_chunk(req, "\":\"");
    httpd_resp_sendstr_chunk(req, escaped);
    httpd_resp_sendstr_chunk(req, "\"");
}

static void json_escape(const char *in, char *out, size_t out_len)
{
    size_t idx = 0;
    while (*in && idx + 2 < out_len) {
        char c = *in++;
        if (c == '"' || c == '\\') {
            if (idx + 2 >= out_len) {
                break;
            }
            out[idx++] = '\\';
        }
        if ((unsigned char)c < 0x20) {
            c = '?';
        }
        out[idx++] = c;
    }
    out[idx] = '\0';
}

static void url_decode(char *dest, size_t dest_len, const char *src)
{
    size_t di = 0;
    for (size_t si = 0; src[si] && di + 1 < dest_len; ++si) {
        char c = src[si];
        if (c == '+') {
            dest[di++] = ' ';
        } else if (c == '%' && src[si + 1] && src[si + 2]) {
            char hex[3] = { src[si + 1], src[si + 2], '\0' };
            dest[di++] = (char)strtol(hex, NULL, 16);
            si += 2;
        } else {
            dest[di++] = c;
        }
    }
    dest[di] = '\0';
}

static bool parse_form_field(const char *body, const char *key, char *out, size_t out_len)
{
    char pattern[32];
    snprintf(pattern, sizeof(pattern), "%s=", key);
    const char *start = strstr(body, pattern);
    if (!start) {
        out[0] = '\0';
        return false;
    }
    start += strlen(pattern);
    const char *end = strchr(start, '&');
    size_t len = end ? (size_t)(end - start) : strlen(start);
    char *tmp = malloc(len + 1);
    if (!tmp) {
        out[0] = '\0';
        return false;
    }
    memcpy(tmp, start, len);
    tmp[len] = '\0';
    url_decode(out, out_len, tmp);
    free(tmp);
    return true;
}
