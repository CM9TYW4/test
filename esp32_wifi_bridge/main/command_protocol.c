#include "command_protocol.h"

#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/timers.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "sdkconfig.h"
#include "socket_mux.h"
#include "uart_channel.h"
#include "wifi_manager.h"

#define EVENT_WIFI_STATUS 0x01

static const char *TAG = "cmd_proto";

typedef struct {
    uint8_t header_buf[sizeof(bridge_frame_header_t)];
    uint8_t payload[BRIDGE_FRAME_MAX_PAYLOAD];
    size_t header_bytes;
    size_t payload_bytes;
    bool header_ready;
    bridge_frame_header_t header;
} parser_state_t;

static parser_state_t s_parser;
static TimerHandle_t s_status_timer;
static QueueHandle_t s_cmd_queue;
static TaskHandle_t s_cmd_task;

typedef struct {
    bridge_frame_header_t header;
    uint16_t payload_len;
    uint8_t payload[];
} frame_event_t;

static void parser_reset(void);
static void parser_feed(const uint8_t *data, size_t len);
static void send_frame(bridge_frame_type_t type, uint8_t channel, const uint8_t *payload, uint16_t len);
static void uart_rx_handler(const uint8_t *data, size_t len);
static void handle_frame(const bridge_frame_header_t *header, const uint8_t *payload);
static void handle_command(const bridge_frame_header_t *header, const uint8_t *payload);
static void publish_wifi_status(TimerHandle_t timer);
static bool dispatch_frame(const bridge_frame_header_t *header, const uint8_t *payload);
static void command_worker(void *arg);

static uint16_t read_u16(const uint8_t *ptr)
{
    return ((uint16_t)ptr[0] << 8) | ptr[1];
}

esp_err_t command_protocol_init(void)
{
    parser_reset();

    s_cmd_queue = xQueueCreate(6, sizeof(frame_event_t *));
    if (!s_cmd_queue) {
        ESP_LOGE(TAG, "Failed to create command queue");
        return ESP_ERR_NO_MEM;
    }

    BaseType_t task_ok = xTaskCreatePinnedToCore(command_worker, "cmd_worker", 4096, NULL, 9, &s_cmd_task, tskNO_AFFINITY);
    if (task_ok != pdPASS) {
        ESP_LOGE(TAG, "Failed to start command worker task");
        return ESP_ERR_NO_MEM;
    }

    s_status_timer = xTimerCreate("wifi_status", pdMS_TO_TICKS(CONFIG_BRIDGE_STATUS_POLL_PERIOD_MS), pdTRUE, NULL,
                                  publish_wifi_status);
    if (!s_status_timer) {
        ESP_LOGE(TAG, "Failed to create status timer");
        return ESP_ERR_NO_MEM;
    }
    xTimerStart(s_status_timer, 0);

    return uart_channel_init(uart_rx_handler);
}

static void send_frame(bridge_frame_type_t type, uint8_t channel, const uint8_t *payload, uint16_t len)
{
    if (len > BRIDGE_FRAME_MAX_PAYLOAD) {
        ESP_LOGW(TAG, "Frame truncated from %u to %u bytes", len, BRIDGE_FRAME_MAX_PAYLOAD);
        len = BRIDGE_FRAME_MAX_PAYLOAD;
    }

    bridge_frame_header_t header = {
        .magic = BRIDGE_FRAME_MAGIC,
        .version = BRIDGE_FRAME_VERSION,
        .type = type,
        .channel = channel,
        .length = len,
        .crc16 = bridge_crc16(payload, len),
    };

    uint8_t *buffer = malloc(sizeof(header) + len);
    if (!buffer) {
        ESP_LOGE(TAG, "Failed to allocate TX buffer of %u bytes", (unsigned)(sizeof(header) + len));
        return;
    }
    memcpy(buffer, &header, sizeof(header));
    if (len && payload) {
        memcpy(buffer + sizeof(header), payload, len);
    }
    uart_channel_send(buffer, sizeof(header) + len);
    free(buffer);
}

void command_protocol_send_ack(uint8_t channel, const uint8_t *payload, uint16_t len)
{
    send_frame(BRIDGE_FRAME_TYPE_ACK, channel, payload, len);
}

void command_protocol_send_error(uint8_t channel, bridge_error_t code)
{
    uint8_t payload = code;
    send_frame(BRIDGE_FRAME_TYPE_ERROR, channel, &payload, 1);
}

void command_protocol_send_data(uint8_t channel, const uint8_t *payload, uint16_t len)
{
    send_frame(BRIDGE_FRAME_TYPE_DATA, channel, payload, len);
}

void command_protocol_publish_event(uint8_t event_id, const uint8_t *payload, uint16_t len)
{
    uint8_t buffer[BRIDGE_FRAME_MAX_PAYLOAD];
    if (len + 1 > sizeof(buffer)) {
        len = sizeof(buffer) - 1;
    }
    buffer[0] = event_id;
    if (payload && len) {
        memcpy(buffer + 1, payload, len);
    }
    send_frame(BRIDGE_FRAME_TYPE_EVENT, 0, buffer, len + 1);
}

static void publish_wifi_status(TimerHandle_t timer)
{
    (void)timer;
    wifi_status_t status;
    wifi_manager_get_status(&status);

    struct __attribute__((packed)) {
        uint8_t state;
        int8_t rssi;
        uint8_t retries;
        uint32_t ip;
    } pkt = {
        .state = status.state,
        .rssi = (int8_t)status.rssi,
        .retries = status.retries,
        .ip = status.ip.addr,
    };

    command_protocol_publish_event(EVENT_WIFI_STATUS, (uint8_t *)&pkt, sizeof(pkt));
}

static void uart_rx_handler(const uint8_t *data, size_t len)
{
    parser_feed(data, len);
}

static void parser_feed(const uint8_t *data, size_t len)
{
    for (size_t i = 0; i < len; ++i) {
        uint8_t byte = data[i];
        if (!s_parser.header_ready) {
            s_parser.header_buf[s_parser.header_bytes++] = byte;
            if (s_parser.header_bytes == sizeof(bridge_frame_header_t)) {
                memcpy(&s_parser.header, s_parser.header_buf, sizeof(bridge_frame_header_t));
                if (s_parser.header.magic != BRIDGE_FRAME_MAGIC || s_parser.header.length > BRIDGE_FRAME_MAX_PAYLOAD) {
                    s_parser.header_bytes = 0;
                    continue;
                }
                s_parser.header_ready = true;
                s_parser.payload_bytes = 0;
            }
        } else {
            if (s_parser.payload_bytes < s_parser.header.length) {
                s_parser.payload[s_parser.payload_bytes++] = byte;
            }
            if (s_parser.payload_bytes == s_parser.header.length) {
                uint16_t crc = bridge_crc16(s_parser.payload, s_parser.header.length);
                if (crc == s_parser.header.crc16) {
                    if (!dispatch_frame(&s_parser.header, s_parser.payload)) {
                        ESP_LOGW(TAG, "Dropping frame (queue full)");
                    }
                } else {
                    ESP_LOGW(TAG, "CRC mismatch (expected %04x got %04x)", s_parser.header.crc16, crc);
                }
                parser_reset();
            }
        }
    }
}

static void parser_reset(void)
{
    memset(&s_parser, 0, sizeof(s_parser));
}

static bool dispatch_frame(const bridge_frame_header_t *header, const uint8_t *payload)
{
    frame_event_t *evt = malloc(sizeof(frame_event_t) + header->length);
    if (!evt) {
        return false;
    }
    evt->header = *header;
    evt->payload_len = header->length;
    if (header->length) {
        memcpy(evt->payload, payload, header->length);
    }
    if (xQueueSend(s_cmd_queue, &evt, 0) != pdTRUE) {
        free(evt);
        return false;
    }
    return true;
}

static void command_worker(void *arg)
{
    frame_event_t *evt = NULL;
    while (true) {
        if (xQueueReceive(s_cmd_queue, &evt, portMAX_DELAY) == pdTRUE && evt) {
            handle_frame(&evt->header, evt->payload);
            free(evt);
        }
    }
}

static void handle_frame(const bridge_frame_header_t *header, const uint8_t *payload)
{
    if (header->type == BRIDGE_FRAME_TYPE_CMD) {
        handle_command(header, payload);
    }
}

static void handle_command(const bridge_frame_header_t *header, const uint8_t *payload)
{
    if (header->length == 0) {
        command_protocol_send_error(header->channel, BRIDGE_ERROR_INVALID_FRAME);
        return;
    }

    switch (payload[0]) {
        case BRIDGE_CMD_PING:
            command_protocol_send_ack(header->channel, payload + 1, header->length - 1);
            break;
        case BRIDGE_CMD_GET_INFO: {
            wifi_status_t status;
            wifi_manager_get_status(&status);
            struct __attribute__((packed)) {
                uint8_t version;
                uint8_t wifi_state;
                int8_t rssi;
                uint8_t retries;
                uint32_t ip;
                uint8_t max_sockets;
                uint32_t heap_free;
            } info = {
                .version = BRIDGE_FRAME_VERSION,
                .wifi_state = status.state,
                .rssi = status.rssi,
                .retries = status.retries,
                .ip = status.ip.addr,
                .max_sockets = CONFIG_BRIDGE_MAX_SOCKETS,
                .heap_free = esp_get_free_heap_size(),
            };
            command_protocol_send_ack(header->channel, (uint8_t *)&info, sizeof(info));
            break;
        }
        case BRIDGE_CMD_WIFI_SET: {
            if (header->length < 4) {
                command_protocol_send_error(header->channel, BRIDGE_ERROR_RANGE);
                break;
            }
            uint8_t flags = payload[1];
            uint8_t ssid_len = payload[2];
            uint8_t pass_len = payload[3];
            if (4 + ssid_len + pass_len > header->length) {
                command_protocol_send_error(header->channel, BRIDGE_ERROR_RANGE);
                break;
            }
            wifi_credentials_t creds = {0};
            memcpy(creds.ssid, &payload[4], ssid_len);
            memcpy(creds.password, &payload[4 + ssid_len], pass_len);
            esp_err_t err = wifi_manager_set_credentials(&creds, flags & 0x01);
            if (err != ESP_OK) {
                command_protocol_send_error(header->channel, BRIDGE_ERROR_INTERNAL);
            } else {
                command_protocol_send_ack(header->channel, NULL, 0);
            }
            break;
        }
        case BRIDGE_CMD_WIFI_CONNECT: {
            esp_err_t err = wifi_manager_connect();
            if (err != ESP_OK) {
                command_protocol_send_error(header->channel, BRIDGE_ERROR_WIFI);
            } else {
                command_protocol_send_ack(header->channel, NULL, 0);
            }
            break;
        }
        case BRIDGE_CMD_WIFI_STATUS: {
            wifi_status_t status;
            wifi_manager_get_status(&status);
            struct __attribute__((packed)) {
                uint8_t state;
                int8_t rssi;
                uint8_t retries;
                uint32_t ip;
            } pkt = {
                .state = status.state,
                .rssi = status.rssi,
                .retries = status.retries,
                .ip = status.ip.addr,
            };
            command_protocol_send_ack(header->channel, (uint8_t *)&pkt, sizeof(pkt));
            break;
        }
        case BRIDGE_CMD_SOCKET_OPEN: {
            if (header->length < 6) {
                command_protocol_send_error(header->channel, BRIDGE_ERROR_RANGE);
                break;
            }
            uint8_t socket_id = payload[1];
            bridge_socket_type_t type = payload[2];
            uint16_t port = read_u16(&payload[3]);
            uint8_t host_len = payload[5];
            if (6 + host_len > header->length) {
                command_protocol_send_error(header->channel, BRIDGE_ERROR_RANGE);
                break;
            }
            char host[64] = {0};
            if (host_len >= sizeof(host)) {
                command_protocol_send_error(header->channel, BRIDGE_ERROR_RANGE);
                break;
            }
            memcpy(host, &payload[6], host_len);
            esp_err_t err = socket_mux_open(socket_id, type, host, port);
            if (err != ESP_OK) {
                command_protocol_send_error(header->channel, BRIDGE_ERROR_SOCKET);
            } else {
                command_protocol_send_ack(header->channel, NULL, 0);
            }
            break;
        }
        case BRIDGE_CMD_SOCKET_CLOSE: {
            if (header->length < 2) {
                command_protocol_send_error(header->channel, BRIDGE_ERROR_RANGE);
                break;
            }
            uint8_t socket_id = payload[1];
            socket_mux_close(socket_id);
            command_protocol_send_ack(header->channel, NULL, 0);
            break;
        }
        case BRIDGE_CMD_SOCKET_SEND: {
            if (header->length < 4) {
                command_protocol_send_error(header->channel, BRIDGE_ERROR_RANGE);
                break;
            }
            uint8_t socket_id = payload[1];
            uint16_t data_len = read_u16(&payload[2]);
            if (4 + data_len > header->length) {
                command_protocol_send_error(header->channel, BRIDGE_ERROR_RANGE);
                break;
            }
            esp_err_t err = socket_mux_send(socket_id, &payload[4], data_len);
            if (err != ESP_OK) {
                command_protocol_send_error(header->channel, BRIDGE_ERROR_SOCKET);
            } else {
                command_protocol_send_ack(header->channel, NULL, 0);
            }
            break;
        }
        case BRIDGE_CMD_DNS_LOOKUP: {
            if (header->length < 2) {
                command_protocol_send_error(header->channel, BRIDGE_ERROR_RANGE);
                break;
            }
            uint8_t host_len = payload[1];
            if (2 + host_len > header->length || host_len == 0) {
                command_protocol_send_error(header->channel, BRIDGE_ERROR_RANGE);
                break;
            }
            char host[64] = {0};
            if (host_len >= sizeof(host)) {
                command_protocol_send_error(header->channel, BRIDGE_ERROR_RANGE);
                break;
            }
            memcpy(host, &payload[2], host_len);
            struct addrinfo hints = {
                .ai_family = AF_INET,
                .ai_socktype = SOCK_STREAM,
            };
            struct addrinfo *res = NULL;
            int ret = getaddrinfo(host, NULL, &hints, &res);
            if (ret != 0) {
                command_protocol_send_error(header->channel, BRIDGE_ERROR_SOCKET);
                break;
            }
            uint8_t response[1 + 4 * 3] = {0};
            uint8_t count = 0;
            for (struct addrinfo *p = res; p && count < 3; p = p->ai_next) {
                struct sockaddr_in *addr = (struct sockaddr_in *)p->ai_addr;
                memcpy(&response[1 + count * 4], &addr->sin_addr.s_addr, 4);
                count++;
            }
            response[0] = count;
            command_protocol_send_ack(header->channel, response, 1 + count * 4);
            freeaddrinfo(res);
            break;
        }
        default:
            command_protocol_send_error(header->channel, BRIDGE_ERROR_INVALID_FRAME);
            break;
    }
}

uint16_t bridge_crc16(const uint8_t *data, uint16_t len)
{
    uint16_t crc = 0xFFFF;
    for (uint16_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) {
            if (crc & 1) {
                crc = (crc >> 1) ^ 0xA001;
            } else {
                crc >>= 1;
            }
        }
    }
    return crc;
}
