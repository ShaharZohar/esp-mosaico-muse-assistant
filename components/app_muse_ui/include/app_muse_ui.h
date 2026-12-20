// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_gsp.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct app_muse_ui *app_muse_ui_handle_t;

typedef enum {
    APP_MUSE_UI_IDLE = 0,
    APP_MUSE_UI_LISTENING,
    APP_MUSE_UI_THINKING,
    APP_MUSE_UI_SPEAKING,
    APP_MUSE_UI_ERROR,
} app_muse_ui_state_t;

/** Platform-provided callbacks wired by device main.c or PC simulator host. */
typedef struct {
    void (*on_start_voice)(void *user_ctx);
    void (*on_stop_voice)(void *user_ctx);
    void (*on_clear)(void *user_ctx);
    void (*on_volume_change)(int volume, void *user_ctx);
    void (*on_timeout_change)(uint32_t timeout_sec, void *user_ctx);
    void (*on_sleep_enter)(void *user_ctx);
    void *user_ctx;
    int initial_volume;
    uint32_t initial_timeout_sec;
    const char *initial_status;
    const char *model_label;
} app_muse_ui_backend_t;

typedef struct {
    app_muse_ui_state_t state;
    uint32_t turns;
    int volume;
    esp_gsp_err_t last_error;
} app_muse_ui_snapshot_t;

/** Create the portable Muse Bot Face UI controller; caller owns *out_handle. */
esp_gsp_err_t app_muse_ui_create(esp_gsp_handle_t ui,
                                 const app_muse_ui_backend_t *backend,
                                 app_muse_ui_handle_t *out_handle);

/** Queue a status pill update (safe from any task). */
esp_gsp_err_t app_muse_ui_post_status(app_muse_ui_handle_t handle, const char *status);

/** Queue a battery percentage pill update (percent 0-100, or <0 for unknown; safe from any task). */
esp_gsp_err_t app_muse_ui_post_battery(app_muse_ui_handle_t handle, int percent, bool charging);

/** Queue an animated bot face state transition (safe from any task). */
esp_gsp_err_t app_muse_ui_post_state(app_muse_ui_handle_t handle,
                                     app_muse_ui_state_t state,
                                     const char *hint);

/** Wake the UI from battery-saver sleep and reset the 1-minute idle timer (safe from any task). */
esp_gsp_err_t app_muse_ui_wake(app_muse_ui_handle_t handle);

/** Copy diagnostics snapshot on the UI loop or after dispatch stops. */
esp_gsp_err_t app_muse_ui_read(app_muse_ui_handle_t handle,
                               app_muse_ui_snapshot_t *out_snapshot);

/** Detach callbacks, stop timers, release controller and clear *handle. */
esp_gsp_err_t app_muse_ui_destroy(app_muse_ui_handle_t *handle);

#ifdef __cplusplus
}
#endif
