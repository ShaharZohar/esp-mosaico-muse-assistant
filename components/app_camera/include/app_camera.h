// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define APP_CAMERA_PREVIEW_W   280U
#define APP_CAMERA_PREVIEW_H   280U
#define APP_CAMERA_CAPTURE_W   480U
#define APP_CAMERA_CAPTURE_H   480U
#define APP_CAMERA_MAX_JPEG    (256U * 1024U)

typedef struct app_camera *app_camera_handle_t;

typedef void (*app_camera_frame_release_cb_t)(void *release_ctx);

typedef struct {
    /* Called on the camera task with a borrowed 280x280 RGB565 frame.
     * Return true if the consumer accepted ownership (and will invoke on_release);
     * return false if dropped so app_camera can immediately reuse the buffer. */
    bool (*on_preview_frame)(const void *rgb565_pixels, size_t stride_bytes,
                             app_camera_frame_release_cb_t on_release,
                             void *release_ctx, void *user_ctx);
    /* Called when camera hardware discovery succeeds or fails. */
    void (*on_hw_state)(bool connected, void *user_ctx);
    /* Called with human-readable viewfinder status text ("" hides overlay). */
    void (*on_status)(const char *msg, void *user_ctx);
    /* Called when still capture completes; jpeg_data remains valid until next capture/destroy. */
    void (*on_captured)(bool ok, const uint8_t *jpeg_data, size_t jpeg_len,
                        const char *err_msg, void *user_ctx);
    /* Called when viewfinder closes and canvas should stop borrowing frames. */
    void (*on_canvas_stop)(void *user_ctx);
    void *user_ctx;

    bool enabled;
    bool flash;
    bool flip;
    uint8_t quality;
} app_camera_config_t;

/* Create camera manager and background task. Does not power on the sensor until opened. */
esp_err_t app_camera_create(const app_camera_config_t *config, app_camera_handle_t *out_handle);

/* Open viewfinder and begin streaming RGB565 preview frames. Non-blocking. */
esp_err_t app_camera_open(app_camera_handle_t handle);

/* Close viewfinder and place camera sensor in power-down sleep. Non-blocking. */
esp_err_t app_camera_close(app_camera_handle_t handle);

/* Capture a high-res JPEG still (with optional flash) and freeze preview for review. */
esp_err_t app_camera_capture(app_camera_handle_t handle);

/* Resume live preview after a capture review (Retake). */
esp_err_t app_camera_resume(app_camera_handle_t handle);

/* Update runtime camera settings (enabled, flash, flip, quality). */
void app_camera_update_settings(app_camera_handle_t handle, bool enabled,
                                bool flash, bool flip, uint8_t quality);

/* Copy pointer/size of the last captured JPEG (valid until next capture or destroy). */
bool app_camera_get_last_jpeg(app_camera_handle_t handle,
                              const uint8_t **out_data, size_t *out_len);

/* Stop task, release camera/PPA/buffers, and clear *handle. */
esp_err_t app_camera_destroy(app_camera_handle_t *handle);

#ifdef __cplusplus
}
#endif
