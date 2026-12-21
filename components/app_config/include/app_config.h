// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define APP_CONFIG_MUSE_DEFAULT_MODEL    "muse-spark-1.3"
#define APP_CONFIG_MUSE_DEFAULT_BASE_URL "https://api.meta.ai/v1"

#define APP_CONFIG_CAM_QUALITY_LOW       55U
#define APP_CONFIG_CAM_QUALITY_MED       75U
#define APP_CONFIG_CAM_QUALITY_HIGH      88U

typedef struct {
    char ssid[33];      /* 1..32 bytes plus NUL. */
    char password[65];  /* Empty, 8..63 printable ASCII bytes, or 64 hex digits, plus NUL. */
} app_config_wifi_t;

typedef struct {
    char api_key[257];   /* Meta Model API Bearer token (1..256 bytes plus NUL). */
    char model[65];      /* Muse model ID (default: muse-spark-1.3). */
    char base_url[129];  /* Base URL without trailing slash (default: https://api.meta.ai/v1). */
} app_config_muse_t;

typedef struct {
    bool enabled;        /* Enable camera module discovery/capture (default: true). */
    bool flash;          /* Enable GPIO34 flash LED during capture (default: false). */
    bool flip;           /* Mirror preview/capture: false=Rear, true=Front (default: false). */
    uint8_t quality;     /* JPEG quality (55/75/88, default: 75). */
    bool keep_photo;     /* Keep attached photo across turns (default: true). */
} app_config_camera_t;

/* Read saved Vibe Mode Wi-Fi credentials in task context; out must be non-NULL.
 * Returns ESP_OK only for a complete, valid pair; clears out on any failure.
 * The caller owns the snapshot and must clear it after use. */
esp_err_t app_config_load_wifi(app_config_wifi_t *out);

/* Read saved Meta Muse API settings from Vibe Mode shared NVS; out must be non-NULL.
 * Requires "muse_api_key" (falls back to app-local NVS); "muse_model" and "muse_base_url"
 * fall back to defaults. Clears out on failure. Caller must zeroize out after use. */
esp_err_t app_config_load_muse(app_config_muse_t *out);

/* Persist Meta Muse API key in app-local NVS ("muse_app"/"api_key") without touching
 * Vibe Mode's sysmeta partition. Returns ESP_OK on success. */
esp_err_t app_config_save_muse_key(const char *api_key);

/* Load/save screen saver timeout in seconds (0 = Off; default 60) in app-local NVS. */
uint32_t app_config_load_timeout_sec(void);
esp_err_t app_config_save_timeout_sec(uint32_t timeout_sec);

/* Load/save camera preferences in app-local NVS ("muse_app"). */
void app_config_load_camera(app_config_camera_t *out);
esp_err_t app_config_save_camera(const app_config_camera_t *cfg);

#ifdef __cplusplus
}
#endif
