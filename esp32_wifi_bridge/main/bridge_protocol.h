#pragma once

#include <stdint.h>
#include "sdkconfig.h"

#define BRIDGE_FRAME_MAGIC 0xB16D
#define BRIDGE_FRAME_VERSION 0x01

#define BRIDGE_FRAME_MAX_PAYLOAD CONFIG_BRIDGE_MAX_FRAME_BYTES

typedef enum {
    BRIDGE_FRAME_TYPE_CMD = 0x01,
    BRIDGE_FRAME_TYPE_DATA = 0x02,
    BRIDGE_FRAME_TYPE_EVENT = 0x03,
    BRIDGE_FRAME_TYPE_ACK = 0x04,
    BRIDGE_FRAME_TYPE_ERROR = 0x05,
} bridge_frame_type_t;

typedef enum {
    BRIDGE_CMD_PING = 0x01,
    BRIDGE_CMD_GET_INFO = 0x02,
    BRIDGE_CMD_WIFI_SET = 0x03,
    BRIDGE_CMD_WIFI_CONNECT = 0x04,
    BRIDGE_CMD_WIFI_STATUS = 0x05,
    BRIDGE_CMD_SOCKET_OPEN = 0x06,
    BRIDGE_CMD_SOCKET_CLOSE = 0x07,
    BRIDGE_CMD_SOCKET_SEND = 0x08,
    BRIDGE_CMD_DNS_LOOKUP = 0x09,
} bridge_command_t;

typedef enum {
    BRIDGE_SOCKET_TCP = 0x01,
    BRIDGE_SOCKET_UDP = 0x02,
} bridge_socket_type_t;

typedef enum {
    BRIDGE_ERROR_NONE = 0x00,
    BRIDGE_ERROR_INVALID_FRAME = 0x01,
    BRIDGE_ERROR_BUSY = 0x02,
    BRIDGE_ERROR_RANGE = 0x03,
    BRIDGE_ERROR_WIFI = 0x04,
    BRIDGE_ERROR_SOCKET = 0x05,
    BRIDGE_ERROR_INTERNAL = 0x06,
} bridge_error_t;

typedef struct __attribute__((packed)) {
    uint16_t magic;
    uint8_t version;
    uint8_t type;
    uint8_t channel;
    uint16_t length;
    uint16_t crc16;
} bridge_frame_header_t;

_Static_assert(sizeof(bridge_frame_header_t) == 9, "unexpected header size");

uint16_t bridge_crc16(const uint8_t *data, uint16_t len);

#endif
