// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct app_muse_client *app_muse_client_handle_t;

typedef enum {
    APP_MUSE_RESULT_OK = 0,
    APP_MUSE_RESULT_NO_WIFI,
    APP_MUSE_RESULT_NO_API_KEY,
    APP_MUSE_RESULT_HTTP_ERR,
    APP_MUSE_RESULT_PARSE_ERR,
    APP_MUSE_RESULT_AUDIO_ERR,
} app_muse_result_code_t;

typedef enum {
    APP_MUSE_PHASE_IDLE = 0,
    APP_MUSE_PHASE_LISTENING,
    APP_MUSE_PHASE_THINKING,
    APP_MUSE_PHASE_SPEAKING,
} app_muse_phase_t;

typedef struct {
    app_muse_result_code_t code;
    int http_status;
    const char *prompt;   /* Effective prompt text (or transcribed voice text). */
    const char *reply;    /* Muse assistant reply text, or human-readable error message. */
} app_muse_response_t;

typedef void (*app_muse_response_cb_t)(const app_muse_response_t *resp, void *user_ctx);
typedef void (*app_muse_phase_cb_t)(app_muse_phase_t phase, void *user_ctx);
typedef bool (*app_muse_wifi_ready_fn_t)(void *user_ctx);

typedef struct {
    const char *api_key;                /* Optional at init; empty -> APP_MUSE_RESULT_NO_API_KEY. */
    const char *model;                  /* Model ID (e.g. "muse-spark-1.3"). */
    const char *base_url;               /* Base URL (e.g. "https://api.meta.ai/v1"). */
    app_muse_wifi_ready_fn_t wifi_ready;/* Optional Wi-Fi readiness check. */
    void *wifi_ctx;                     /* Borrowed context for wifi_ready. */
    app_muse_response_cb_t on_response; /* Called on worker task when a request finishes. */
    void *response_ctx;                 /* Borrowed context for on_response. */
    app_muse_phase_cb_t on_phase;       /* Optional phase transition callback. */
    void *phase_ctx;                    /* Borrowed context for on_phase. */
    void (*on_image_cleared)(void *user_ctx); /* Called when single-turn mode auto-clears photo. */
    void *image_cleared_ctx;            /* Borrowed context for on_image_cleared. */
    bool enable_voice;                  /* Enable ES8311 microphone + speaker. */
    bool keep_photo;                    /* true=Keep photo across turns, false=Single turn. */
} app_muse_client_config_t;

/* Start the Meta Muse worker task and initialize conversation state. */
esp_err_t app_muse_client_create(const app_muse_client_config_t *config,
                                 app_muse_client_handle_t *out_handle);

/* Enqueue a text prompt for Meta Muse chat completions. Non-blocking. */
esp_err_t app_muse_client_ask_text(app_muse_client_handle_t handle, const char *prompt);

/* Start VAD voice capture (auto-stops after speech ends, or on stop_listening). */
esp_err_t app_muse_client_ask_voice(app_muse_client_handle_t handle);

/* Signal active voice recording to stop immediately and proceed to transcription. */
void app_muse_client_stop_listening(app_muse_client_handle_t handle);

/* Enqueue clearing the rolling conversation history (and any attached photo). Non-blocking. */
esp_err_t app_muse_client_clear(app_muse_client_handle_t handle);

/* Attach a JPEG image to the active chat session (copied and base64-encoded into PSRAM). */
esp_err_t app_muse_client_attach_image(app_muse_client_handle_t handle,
                                       const uint8_t *jpeg_data, size_t jpeg_len);

/* Remove any attached session image. */
esp_err_t app_muse_client_clear_image(app_muse_client_handle_t handle);

/* Return true if a photo is currently attached to the session. */
bool app_muse_client_has_image(app_muse_client_handle_t handle);

/* Configure whether attached photos persist across follow-up turns or clear after 1 turn. */
void app_muse_client_set_keep_photo(app_muse_client_handle_t handle, bool keep_photo);

/* Adjust/query ES8311 speaker volume (0..100). */
esp_err_t app_muse_client_set_volume(app_muse_client_handle_t handle, int volume);
int app_muse_client_get_volume(app_muse_client_handle_t handle);

/* Return true if an API key is configured. */
bool app_muse_client_has_key(app_muse_client_handle_t handle);

/* Update the API key at runtime (copies into internal Bearer header). */
esp_err_t app_muse_client_set_api_key(app_muse_client_handle_t handle, const char *api_key);

/* Return true if on-device microphone capture is available. */
bool app_muse_client_has_voice(app_muse_client_handle_t handle);

/* Stop worker task, zeroize API key, release memory and clear *handle. */
esp_err_t app_muse_client_destroy(app_muse_client_handle_t *handle);

#ifdef __cplusplus
}
#endif
