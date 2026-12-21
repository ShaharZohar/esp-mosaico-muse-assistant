// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_gsp.h"

#ifdef __cplusplus
extern "C" {
#endif

#define APP_MUSE_CAM_PREVIEW_W 280U
#define APP_MUSE_CAM_PREVIEW_H 280U

typedef struct app_muse_ui *app_muse_ui_handle_t;

typedef enum {
    APP_MUSE_UI_IDLE = 0,
    APP_MUSE_UI_LISTENING,
    APP_MUSE_UI_THINKING,
    APP_MUSE_UI_SPEAKING,
    APP_MUSE_UI_ERROR,
} app_muse_ui_state_t;

typedef struct {
    bool enabled;       /* Camera hardware & feature enabled. */
    bool flash;         /* Flash LED on GPIO34 during capture. */
    bool flip;          /* Mirror preview/capture: false=Rear, true=Front. */
    uint8_t quality;    /* JPEG quality preset: 55 (Low), 75 (Med), 88 (High). */
    bool keep_photo;    /* true=Keep photo across turns, false=Single turn auto-clear. */
} app_muse_ui_camera_cfg_t;

/** Platform-provided callbacks wired by device main.c or PC simulator host. */
typedef struct {
    void (*on_start_voice)(void *user_ctx);
    void (*on_stop_voice)(void *user_ctx);
    void (*on_clear)(void *user_ctx);
    void (*on_volume_change)(int volume, void *user_ctx);
    void (*on_timeout_change)(uint32_t timeout_sec, void *user_ctx);
    void (*on_sleep_enter)(void *user_ctx);
    void (*on_camera_open)(void *user_ctx);
    void (*on_camera_close)(void *user_ctx);
    void (*on_camera_capture)(void *user_ctx);
    void (*on_camera_retake)(void *user_ctx);
    void (*on_camera_use_photo)(void *user_ctx);
    void (*on_photo_detach)(void *user_ctx);
    void (*on_camera_cfg_change)(const app_muse_ui_camera_cfg_t *cfg, void *user_ctx);
    void *user_ctx;
    int initial_volume;
    uint32_t initial_timeout_sec;
    app_muse_ui_camera_cfg_t initial_camera;
    bool initial_camera_hw_ready;
    const char *initial_status;
    const char *model_label;
} app_muse_ui_backend_t;

typedef struct {
    app_muse_ui_state_t state;
    uint32_t turns;
    int volume;
    bool camera_open;
    bool photo_attached;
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

/** Queue a camera hardware availability status update (safe from any task). */
esp_gsp_err_t app_muse_ui_post_camera_hw(app_muse_ui_handle_t handle, bool connected);

/** Queue a camera viewfinder overlay status message (empty string hides text; safe from any task). */
esp_gsp_err_t app_muse_ui_post_camera_status(app_muse_ui_handle_t handle, const char *msg);

/** Notify UI that still capture completed (ok=true enters Review mode; ok=false shows error). */
esp_gsp_err_t app_muse_ui_post_camera_captured(app_muse_ui_handle_t handle,
                                               bool ok,
                                               const char *err_msg);

/** Queue showing/hiding the "Photo Attached" session badge on the home screen (safe from any task). */
esp_gsp_err_t app_muse_ui_post_photo_attached(app_muse_ui_handle_t handle, bool attached);

/** Push a borrowed 280x280 RGB565 frame into the camera viewfinder canvas (non-blocking). */
esp_gsp_err_t app_muse_ui_push_camera_frame(app_muse_ui_handle_t handle,
                                            const void *rgb565_pixels,
                                            size_t stride_bytes,
                                            esp_gsp_canvas_release_cb_t on_release,
                                            void *release_ctx);

/** Stop the camera viewfinder canvas and release any borrowed frames. */
esp_gsp_err_t app_muse_ui_stop_camera_canvas(app_muse_ui_handle_t handle);

/** Wake the UI from battery-saver sleep and reset the idle timer (safe from any task). */
esp_gsp_err_t app_muse_ui_wake(app_muse_ui_handle_t handle);

/** Copy diagnostics snapshot on the UI loop or after dispatch stops. */
esp_gsp_err_t app_muse_ui_read(app_muse_ui_handle_t handle,
                               app_muse_ui_snapshot_t *out_snapshot);

/** Detach callbacks, stop timers, release controller and clear *handle. */
esp_gsp_err_t app_muse_ui_destroy(app_muse_ui_handle_t *handle);

#ifdef __cplusplus
}
#endif
