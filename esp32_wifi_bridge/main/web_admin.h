#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t web_admin_start(void);
void web_admin_log_event(const char *component, const char *message);

#ifdef __cplusplus
}
#endif
