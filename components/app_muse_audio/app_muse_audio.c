// SPDX-License-Identifier: Apache-2.0
#include "app_muse_audio.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "bsp/audio.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

static const char *TAG = "app_muse_audio";

#define MUSE_AUDIO_SAMPLE_RATE      APP_MUSE_AUDIO_SAMPLE_RATE
#define MUSE_AUDIO_BITS             16
#define MUSE_AUDIO_CODEC_CHANNELS   2 /* Matches BSP I2S_SLOT_MODE_STEREO */
#define MUSE_AUDIO_WAV_CHANNELS     1 /* Mono WAV for ASR upload */
#define MUSE_AUDIO_BYTES_PER_SEC    (MUSE_AUDIO_SAMPLE_RATE * (MUSE_AUDIO_BITS / 8) * MUSE_AUDIO_WAV_CHANNELS)
#define MUSE_AUDIO_MAX_MS           12000
#define MUSE_AUDIO_NO_SPEECH_MS     6000
#define MUSE_AUDIO_TRAILING_SIL_MS  1800
#define MUSE_AUDIO_CALIB_MS         240
#define MUSE_AUDIO_MIN_RECORD_MS    1000
#define MUSE_AUDIO_FRAME_MS         40
#define MUSE_AUDIO_FRAME_SAMPLES    ((MUSE_AUDIO_SAMPLE_RATE * MUSE_AUDIO_FRAME_MS) / 1000) /* 960 */
#define MUSE_AUDIO_WAV_HDR_BYTES    44
#define MUSE_AUDIO_IO_BYTES         4096
#define MUSE_AUDIO_MAX_PCM_BYTES    (MUSE_AUDIO_BYTES_PER_SEC * (MUSE_AUDIO_MAX_MS / 1000))
#define MUSE_AUDIO_DEFAULT_VOL      95

struct app_muse_audio {
    esp_codec_dev_handle_t mic;
    esp_codec_dev_handle_t speaker;
    int volume;
    uint8_t *wav_buf;
    size_t wav_cap;
    int16_t *io_chunk; /* Internal DMA-capable stereo buffer (MUSE_AUDIO_IO_BYTES bytes). */
};

static void write_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xffU);
    p[1] = (uint8_t)((v >> 8) & 0xffU);
}

static void write_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffU);
    p[1] = (uint8_t)((v >> 8) & 0xffU);
    p[2] = (uint8_t)((v >> 16) & 0xffU);
    p[3] = (uint8_t)((v >> 24) & 0xffU);
}

static void write_wav_header(uint8_t *hdr, uint32_t pcm_bytes)
{
    const uint32_t riff_size = pcm_bytes + 36U;
    const uint16_t block_align = MUSE_AUDIO_WAV_CHANNELS * (MUSE_AUDIO_BITS / 8);
    memcpy(hdr + 0, "RIFF", 4);
    write_le32(hdr + 4, riff_size);
    memcpy(hdr + 8, "WAVE", 4);
    memcpy(hdr + 12, "fmt ", 4);
    write_le32(hdr + 16, 16U);
    write_le16(hdr + 20, 1U); /* PCM */
    write_le16(hdr + 22, MUSE_AUDIO_WAV_CHANNELS);
    write_le32(hdr + 24, MUSE_AUDIO_SAMPLE_RATE);
    write_le32(hdr + 28, MUSE_AUDIO_BYTES_PER_SEC);
    write_le16(hdr + 32, block_align);
    write_le16(hdr + 34, MUSE_AUDIO_BITS);
    memcpy(hdr + 36, "data", 4);
    write_le32(hdr + 40, pcm_bytes);
}

esp_err_t app_muse_audio_create(app_muse_audio_handle_t *out_handle)
{
    if (!out_handle) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_handle = NULL;

    struct app_muse_audio *ctx = calloc(1, sizeof(*ctx));
    if (!ctx) {
        return ESP_ERR_NO_MEM;
    }
    ctx->volume = MUSE_AUDIO_DEFAULT_VOL;

    esp_codec_dev_sample_info_t info = {
        .sample_rate = MUSE_AUDIO_SAMPLE_RATE,
        .bits_per_sample = MUSE_AUDIO_BITS,
        .channel = MUSE_AUDIO_CODEC_CHANNELS,
        .channel_mask = 0,
    };

    ctx->mic = bsp_audio_codec_microphone_init();
    if (ctx->mic) {
        if (esp_codec_dev_open(ctx->mic, &info) == ESP_CODEC_DEV_OK) {
            esp_codec_dev_set_in_gain(ctx->mic, 30.0f);
        } else {
            ESP_LOGW(TAG, "Failed to open ES8311 microphone");
            ctx->mic = NULL;
        }
    }

    ctx->speaker = bsp_audio_codec_speaker_init();
    if (ctx->speaker) {
        if (esp_codec_dev_open(ctx->speaker, &info) == ESP_CODEC_DEV_OK) {
            esp_codec_dev_set_out_vol(ctx->speaker, ctx->volume);
        } else {
            ESP_LOGW(TAG, "Failed to open ES8311 speaker");
            ctx->speaker = NULL;
        }
    }

    if (!ctx->mic && !ctx->speaker) {
        ESP_LOGW(TAG, "ES8311 audio unavailable");
        free(ctx);
        return ESP_ERR_NOT_FOUND;
    }

    ctx->wav_cap = MUSE_AUDIO_WAV_HDR_BYTES + MUSE_AUDIO_MAX_PCM_BYTES;
    ctx->wav_buf = heap_caps_malloc(ctx->wav_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!ctx->wav_buf) {
        ctx->wav_buf = heap_caps_malloc(ctx->wav_cap, MALLOC_CAP_8BIT);
    }
    ctx->io_chunk = heap_caps_malloc(MUSE_AUDIO_IO_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!ctx->wav_buf || !ctx->io_chunk) {
        if (ctx->mic) {
            esp_codec_dev_close(ctx->mic);
        }
        if (ctx->speaker) {
            esp_codec_dev_close(ctx->speaker);
        }
        heap_caps_free(ctx->wav_buf);
        heap_caps_free(ctx->io_chunk);
        free(ctx);
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "ES8311 ready at %d Hz stereo (mic=%d, speaker=%d, vol=%d)",
             MUSE_AUDIO_SAMPLE_RATE, ctx->mic != NULL, ctx->speaker != NULL, ctx->volume);
    *out_handle = ctx;
    return ESP_OK;
}

bool app_muse_audio_has_mic(app_muse_audio_handle_t handle)
{
    return handle && handle->mic != NULL;
}

bool app_muse_audio_has_speaker(app_muse_audio_handle_t handle)
{
    return handle && handle->speaker != NULL;
}

esp_err_t app_muse_audio_set_volume(app_muse_audio_handle_t handle, int volume)
{
    if (!handle) {
        return ESP_ERR_INVALID_ARG;
    }
    if (volume < 0) {
        volume = 0;
    } else if (volume > 100) {
        volume = 100;
    }
    handle->volume = volume;
    if (handle->speaker) {
        esp_codec_dev_set_out_vol(handle->speaker, volume);
    }
    return ESP_OK;
}

int app_muse_audio_get_volume(app_muse_audio_handle_t handle)
{
    return handle ? handle->volume : MUSE_AUDIO_DEFAULT_VOL;
}

esp_err_t app_muse_audio_record_wav_vad(app_muse_audio_handle_t handle,
                                        atomic_bool *stop_flag,
                                        const uint8_t **out_wav,
                                        size_t *out_len)
{
    if (!handle || !handle->mic || !out_wav || !out_len) {
        return ESP_ERR_INVALID_ARG;
    }

    const size_t max_mono_samples = (size_t)MUSE_AUDIO_SAMPLE_RATE * (MUSE_AUDIO_MAX_MS / 1000U);
    const size_t frame_samples = MUSE_AUDIO_FRAME_SAMPLES; /* 960 mono = 3840 stereo bytes <= 4096 */
    const size_t read_bytes = frame_samples * sizeof(int16_t) * 2U;
    int16_t *dst_mono = (int16_t *)(handle->wav_buf + MUSE_AUDIO_WAV_HDR_BYTES);

    size_t captured_samples = 0;
    uint32_t elapsed_ms = 0;
    uint32_t silence_ms = 0;
    bool heard_speech = false;
    double noise_sum = 0.0;
    uint32_t calib_frames = 0;
    double threshold = 500.0;

    while (captured_samples + frame_samples <= max_mono_samples) {
        if (stop_flag && atomic_load(stop_flag)) {
            ESP_LOGI(TAG, "Recording stopped manually at %u ms", (unsigned)elapsed_ms);
            break;
        }
        if (esp_codec_dev_read(handle->mic, handle->io_chunk, (int)read_bytes) != ESP_CODEC_DEV_OK) {
            ESP_LOGE(TAG, "Microphone read failed at %u ms", (unsigned)elapsed_ms);
            return ESP_FAIL;
        }

        double sq_sum = 0.0;
        for (size_t i = 0; i < frame_samples; ++i) {
            const int16_t s = handle->io_chunk[i * 2U];
            dst_mono[captured_samples + i] = s;
            sq_sum += (double)s * (double)s;
        }
        const double rms = sqrt(sq_sum / (double)frame_samples);
        captured_samples += frame_samples;
        elapsed_ms += MUSE_AUDIO_FRAME_MS;

        if (elapsed_ms <= MUSE_AUDIO_CALIB_MS) {
            noise_sum += rms;
            calib_frames++;
            const double avg_noise = noise_sum / (double)calib_frames;
            threshold = avg_noise * 2.4;
            if (threshold < 420.0) {
                threshold = 420.0;
            } else if (threshold > 2200.0) {
                threshold = 2200.0;
            }
            continue;
        }

        if (rms >= threshold) {
            heard_speech = true;
            silence_ms = 0;
        } else {
            silence_ms += MUSE_AUDIO_FRAME_MS;
        }

        if (heard_speech && elapsed_ms >= MUSE_AUDIO_MIN_RECORD_MS &&
            silence_ms >= MUSE_AUDIO_TRAILING_SIL_MS) {
            ESP_LOGI(TAG, "VAD auto-stop after %u ms (trailing silence=%u ms, thr=%.0f)",
                     (unsigned)elapsed_ms, (unsigned)silence_ms, threshold);
            break;
        }

        if (!heard_speech && elapsed_ms >= MUSE_AUDIO_NO_SPEECH_MS) {
            ESP_LOGI(TAG, "No speech detected after %u ms (thr=%.0f)",
                     (unsigned)elapsed_ms, threshold);
            break;
        }
    }

    const uint32_t pcm_bytes = (uint32_t)(captured_samples * sizeof(int16_t));
    write_wav_header(handle->wav_buf, pcm_bytes);
    *out_wav = handle->wav_buf;
    *out_len = MUSE_AUDIO_WAV_HDR_BYTES + pcm_bytes;
    return ESP_OK;
}

esp_err_t app_muse_audio_play_pcm(app_muse_audio_handle_t handle,
                                  const uint8_t *pcm, size_t len)
{
    if (!handle || !handle->speaker || !pcm) {
        return ESP_ERR_INVALID_ARG;
    }
    const size_t total_samples = len / sizeof(int16_t);
    if (total_samples == 0) {
        return ESP_OK;
    }
    const int16_t *src = (const int16_t *)pcm;

    /* Compute peak amplitude for clean loudness normalization (capped at 3.0x). */
    int32_t peak = 1;
    for (size_t i = 0; i < total_samples; ++i) {
        const int32_t v = (src[i] < 0) ? -(int32_t)src[i] : (int32_t)src[i];
        if (v > peak) {
            peak = v;
        }
    }
    int32_t gain_q8 = (28000 * 256) / peak; /* Target ~85% full scale */
    if (gain_q8 < 256) {
        gain_q8 = 256;
    } else if (gain_q8 > 768) {
        gain_q8 = 768; /* Cap at 3.0x to avoid boosting noise floor */
    }

    const size_t max_stereo_frames = MUSE_AUDIO_IO_BYTES / (sizeof(int16_t) * 2U);
    size_t played = 0;

    while (played < total_samples) {
        const size_t rem = total_samples - played;
        const size_t frames = (rem < max_stereo_frames) ? rem : max_stereo_frames;
        for (size_t i = 0; i < frames; ++i) {
            int32_t s = ((int32_t)src[played + i] * gain_q8) >> 8;
            if (s > 32767) {
                s = 32767;
            } else if (s < -32768) {
                s = -32768;
            }
            const int16_t out_s = (int16_t)s;
            handle->io_chunk[i * 2U] = out_s;
            handle->io_chunk[i * 2U + 1U] = out_s;
        }
        const size_t write_bytes = frames * sizeof(int16_t) * 2U;
        if (esp_codec_dev_write(handle->speaker, handle->io_chunk, (int)write_bytes) != ESP_CODEC_DEV_OK) {
            ESP_LOGE(TAG, "Speaker write failed at %u samples", (unsigned)played);
            return ESP_FAIL;
        }
        played += frames;
    }

    /* Flush one short silent frame to cleanly close the DMA tail without a pop. */
    memset(handle->io_chunk, 0, MUSE_AUDIO_IO_BYTES);
    esp_codec_dev_write(handle->speaker, handle->io_chunk, MUSE_AUDIO_IO_BYTES);
    return ESP_OK;
}

esp_err_t app_muse_audio_destroy(app_muse_audio_handle_t *handle)
{
    if (!handle) {
        return ESP_ERR_INVALID_ARG;
    }
    struct app_muse_audio *ctx = *handle;
    if (!ctx) {
        return ESP_OK;
    }
    if (ctx->mic) {
        esp_codec_dev_close(ctx->mic);
    }
    if (ctx->speaker) {
        esp_codec_dev_close(ctx->speaker);
    }
    heap_caps_free(ctx->wav_buf);
    heap_caps_free(ctx->io_chunk);
    free(ctx);
    *handle = NULL;
    return ESP_OK;
}
