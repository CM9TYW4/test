#include "socket_mux.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "command_protocol.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "sdkconfig.h"
#include "web_admin.h"

#define EVENT_SOCKET_STATE 0x20

typedef enum {
    SOCKET_STATE_OPEN = 1,
    SOCKET_STATE_CLOSED = 2,
    SOCKET_STATE_ERROR = 3,
} socket_state_t;

typedef struct {
    bool in_use;
    uint8_t id;
    int fd;
    bridge_socket_type_t type;
    struct sockaddr_in peer;
} socket_slot_t;

static const char *TAG = "socket_mux";

static socket_slot_t s_slots[CONFIG_BRIDGE_MAX_SOCKETS];
static SemaphoreHandle_t s_lock;
static TaskHandle_t s_rx_task;

static void socket_rx_task(void *arg);
static void publish_state(uint8_t socket_id, socket_state_t state, int32_t detail);
static void close_slot(socket_slot_t *slot, socket_state_t state);

esp_err_t socket_mux_init(void)
{
    memset(s_slots, 0, sizeof(s_slots));
    for (int i = 0; i < CONFIG_BRIDGE_MAX_SOCKETS; ++i) {
        s_slots[i].fd = -1;
        s_slots[i].id = i;
    }
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) {
        return ESP_ERR_NO_MEM;
    }

    BaseType_t res = xTaskCreatePinnedToCore(socket_rx_task, "socket_rx", 4096, NULL, 8, &s_rx_task, tskNO_AFFINITY);
    if (res != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

static int resolve_host(const char *host, uint16_t port, int sock_type, struct sockaddr_in *out)
{
    struct addrinfo hints = {
        .ai_family = AF_INET,
        .ai_socktype = sock_type,
    };
    struct addrinfo *res = NULL;
    int ret = getaddrinfo(host, NULL, &hints, &res);
    if (ret != 0 || !res) {
        return -1;
    }
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = ((struct sockaddr_in *)res->ai_addr)->sin_addr.s_addr;
    addr.sin_port = htons(port);
    freeaddrinfo(res);
    *out = addr;
    return 0;
}

esp_err_t socket_mux_open(uint8_t socket_id, bridge_socket_type_t type, const char *host, uint16_t port)
{
    if (socket_id >= CONFIG_BRIDGE_MAX_SOCKETS || !host) {
        return ESP_ERR_INVALID_ARG;
    }

    int sock_type = (type == BRIDGE_SOCKET_TCP) ? SOCK_STREAM : SOCK_DGRAM;

    struct sockaddr_in peer = {0};
    if (resolve_host(host, port, sock_type, &peer) != 0) {
        return ESP_FAIL;
    }

    int fd = lwip_socket(AF_INET, sock_type, 0);
    if (fd < 0) {
        return ESP_FAIL;
    }

    if (lwip_connect(fd, (struct sockaddr *)&peer, sizeof(peer)) < 0) {
        lwip_close(fd);
        return ESP_FAIL;
    }

    struct timeval tv = {
        .tv_sec = 5,
        .tv_usec = 0,
    };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    xSemaphoreTake(s_lock, portMAX_DELAY);
    socket_slot_t *slot = &s_slots[socket_id];
    if (slot->in_use && slot->fd >= 0) {
        lwip_close(slot->fd);
    }
    slot->in_use = true;
    slot->id = socket_id;
    slot->fd = fd;
    slot->type = type;
    slot->peer = peer;
    xSemaphoreGive(s_lock);

    publish_state(socket_id, SOCKET_STATE_OPEN, 0);
    char msg[80];
    snprintf(msg, sizeof(msg), "Open #%u %s:%u", socket_id, host, port);
    web_admin_log_event("socket", msg);
    return ESP_OK;
}

void socket_mux_close(uint8_t socket_id)
{
    if (socket_id >= CONFIG_BRIDGE_MAX_SOCKETS) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    socket_slot_t *slot = &s_slots[socket_id];
    if (slot->in_use) {
        close_slot(slot, SOCKET_STATE_CLOSED);
    }
    xSemaphoreGive(s_lock);
}

esp_err_t socket_mux_send(uint8_t socket_id, const uint8_t *data, size_t len)
{
    if (socket_id >= CONFIG_BRIDGE_MAX_SOCKETS || !data || len == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    socket_slot_t slot = s_slots[socket_id];
    xSemaphoreGive(s_lock);

    if (!slot.in_use || slot.fd < 0) {
        return ESP_ERR_INVALID_STATE;
    }

    ssize_t written = lwip_send(slot.fd, data, len, 0);
    return (written == (ssize_t)len) ? ESP_OK : ESP_FAIL;
}

static void socket_rx_task(void *arg)
{
    uint8_t *buffer = malloc(BRIDGE_FRAME_MAX_PAYLOAD);
    if (!buffer) {
        vTaskDelete(NULL);
        return;
    }

    while (true) {
        fd_set readset;
        FD_ZERO(&readset);
        int max_fd = -1;
        socket_slot_t snapshot[CONFIG_BRIDGE_MAX_SOCKETS];
        size_t snap_len = 0;

        xSemaphoreTake(s_lock, portMAX_DELAY);
        for (int i = 0; i < CONFIG_BRIDGE_MAX_SOCKETS; ++i) {
            if (s_slots[i].in_use && s_slots[i].fd >= 0) {
                snapshot[snap_len++] = s_slots[i];
                FD_SET(s_slots[i].fd, &readset);
                if (s_slots[i].fd > max_fd) {
                    max_fd = s_slots[i].fd;
                }
            }
        }
        xSemaphoreGive(s_lock);

        if (max_fd < 0) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        struct timeval tv = {
            .tv_sec = 0,
            .tv_usec = 200000,
        };
        int ready = lwip_select(max_fd + 1, &readset, NULL, NULL, &tv);
        if (ready <= 0) {
            continue;
        }

        for (size_t idx = 0; idx < snap_len; ++idx) {
            socket_slot_t snap = snapshot[idx];
            if (!FD_ISSET(snap.fd, &readset)) {
                continue;
            }

            ssize_t received = lwip_recv(snap.fd, buffer, BRIDGE_FRAME_MAX_PAYLOAD, 0);
            if (received > 0) {
                command_protocol_send_data(snap.id, buffer, (uint16_t)received);
            } else if (received == 0 || (received < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
                xSemaphoreTake(s_lock, portMAX_DELAY);
                socket_slot_t *slot = &s_slots[snap.id];
                if (slot->in_use && slot->fd == snap.fd) {
                    close_slot(slot, SOCKET_STATE_ERROR);
                }
                xSemaphoreGive(s_lock);
            }
        }
    }
}

static void publish_state(uint8_t socket_id, socket_state_t state, int32_t detail)
{
    struct __attribute__((packed)) {
        uint8_t socket_id;
        uint8_t state;
        int32_t detail;
    } evt = {
        .socket_id = socket_id,
        .state = state,
        .detail = detail,
    };
    command_protocol_publish_event(EVENT_SOCKET_STATE, (uint8_t *)&evt, sizeof(evt));
}

static void close_slot(socket_slot_t *slot, socket_state_t state)
{
    if (slot->fd >= 0) {
        lwip_close(slot->fd);
    }
    slot->fd = -1;
    slot->in_use = false;
    memset(&slot->peer, 0, sizeof(slot->peer));
    publish_state(slot->id, state, 0);
    char msg[48];
    snprintf(msg, sizeof(msg), "Close #%u state %d", slot->id, state);
    web_admin_log_event("socket", msg);
}
