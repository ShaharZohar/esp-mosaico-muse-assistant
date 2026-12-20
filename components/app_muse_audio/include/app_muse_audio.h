// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define APP_MUSE_AUDIO_SAMPLE_RATE 24000

typedef struct app_muse_audio *app_muse_audio_handle_t;

/* Initialize ES8311 microphone and speaker codecs at 24 kHz / 16-bit stereo.
 * Caller owns *out_handle; returns ESP_OK if at least one codec initialized. */
esp_err_t app_muse_audio_create(app_muse_audio_handle_t *out_handle);

/* Return true if microphone capture is available. */
bool app_muse_audio_has_mic(app_muse_audio_handle_t handle);

/* Return true if speaker playback is available. */
bool app_muse_audio_has_speaker(app_muse_audio_handle_t handle);

/* Set speaker output volume (0..100). Returns ESP_OK on success. */
esp_err_t app_muse_audio_set_volume(app_muse_audio_handle_t handle, int volume);

/* Return current speaker volume (0..100). */
int app_muse_audio_get_volume(app_muse_audio_handle_t handle);

/* Record mono WAV with Voice Activity Detection (auto-stops ~1.8s after speech ends)
 * or immediately when *stop_flag becomes true. Max duration 12s.
 * Call from a worker task, not the UI loop. */
esp_err_t app_muse_audio_record_wav_vad(app_muse_audio_handle_t handle,
                                        atomic_bool *stop_flag,
                                        const uint8_t **out_wav,
                                        size_t *out_len);

/* Play raw 24 kHz / 16-bit signed mono PCM samples through the ES8311 speaker.
 * Call from a worker task, not the UI loop. */
esp_err_t app_muse_audio_play_pcm(app_muse_audio_handle_t handle,
                                  const uint8_t *pcm, size_t len);

/* Close codecs, release buffers and clear *handle. */
esp_err_t app_muse_audio_destroy(app_muse_audio_handle_t *handle);

#ifdef __cplusplus
}
#endif
