// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct app_wifi *app_wifi_handle_t;

typedef enum {
    APP_WIFI_STATE_DISCONNECTED = 0,
    APP_WIFI_STATE_CONNECTING,
    APP_WIFI_STATE_CONNECTED,
    APP_WIFI_STATE_FAILED,
} app_wifi_state_t;

typedef void (*app_wifi_state_cb_t)(app_wifi_state_t state, void *user_ctx);

typedef struct {
    const char *ssid;             /* 1..32 bytes NUL-terminated. */
    const char *password;         /* Empty for open network, else 8..64 bytes. */
    app_wifi_state_cb_t on_state; /* Optional; invoked from ESP event loop task. */
    void *user_ctx;               /* Borrowed callback context. */
} app_wifi_config_t;

/* Start Wi-Fi STA in RAM storage using config credentials; caller owns *out_handle.
 * Returns ESP_OK on startup initiation; connection progress arrives via on_state. */
esp_err_t app_wifi_start(const app_wifi_config_t *config, app_wifi_handle_t *out_handle);

/* Query whether STA currently holds an IPv4 address. Thread-safe. */
bool app_wifi_is_connected(app_wifi_handle_t handle);

/* Stop Wi-Fi STA, unregister handlers and clear *handle. */
esp_err_t app_wifi_stop(app_wifi_handle_t *handle);

#ifdef __cplusplus
}
#endif
