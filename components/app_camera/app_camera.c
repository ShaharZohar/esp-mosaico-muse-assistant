// SPDX-License-Identifier: Apache-2.0
#include "app_camera.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/ppa.h"
#include "esp_cache.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_jpeg_enc.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "linux/videodev2.h"
#include "mosaico_module_camera.h"

static const char *TAG = "app_camera";

#define CAM_TASK_STACK_BYTES        8192
#define CAM_TASK_PRIO               4
#define CAM_QUEUE_LEN               8
#define CAM_BUF_ALIGN               128U
#define CAM_PREVIEW_BUF_BYTES       (APP_CAMERA_PREVIEW_W * APP_CAMERA_PREVIEW_H * sizeof(uint16_t))
#define CAM_CAPTURE_BUF_BYTES       (APP_CAMERA_CAPTURE_W * APP_CAMERA_CAPTURE_H * sizeof(uint16_t))
#define CAM_FLASH_SETTLE_FRAMES     2U
#define CAM_FLASH_FLUSH_FRAMES      1U
#define CAM_PREVIEW_INTERVAL_MS     35

typedef enum {
    CAM_CMD_OPEN = 0,
    CAM_CMD_CLOSE,
    CAM_CMD_CAPTURE,
    CAM_CMD_RESUME,
    CAM_CMD_DISABLE_HW,
    CAM_CMD_STOP,
} cam_cmd_t;

typedef enum {
    CAM_STATE_CLOSED = 0,
    CAM_STATE_STREAMING,
    CAM_STATE_FROZEN,
} cam_state_t;

struct app_camera {
    app_camera_config_t cb;
    atomic_bool enabled;
    atomic_bool flash;
    atomic_bool flip;
    atomic_uint_fast8_t quality;

    mosaico_camera_handle_t camera;
    ppa_client_handle_t ppa;
    cam_state_t state;

    uint16_t *preview_buf[2];
    atomic_bool preview_busy[2];
    uint16_t *capture_buf;
    uint8_t *jpeg_buf;
    size_t jpeg_len;

    QueueHandle_t queue;
    TaskHandle_t task;
};

static uint32_t align_down_even(uint32_t v)
{
    return v & ~1U;
}

static size_t align_up(size_t v, size_t align)
{
    return (v + align - 1U) & ~(align - 1U);
}

static void on_preview_buf_released(void *ctx)
{
    atomic_bool *busy = (atomic_bool *)ctx;
    if (busy) {
        atomic_store(busy, false);
    }
}

static void emit_hw(struct app_camera *ctx, bool connected)
{
    if (ctx->cb.on_hw_state) {
        ctx->cb.on_hw_state(connected, ctx->cb.user_ctx);
    }
}

static void emit_status(struct app_camera *ctx, const char *msg)
{
    if (ctx->cb.on_status) {
        ctx->cb.on_status(msg ? msg : "", ctx->cb.user_ctx);
    }
}

static void release_camera_hw(struct app_camera *ctx)
{
    if (!ctx->camera) {
        return;
    }
    (void)mosaico_camera_del(ctx->camera);
    ctx->camera = NULL;
}

static esp_err_t ensure_camera_ready(struct app_camera *ctx)
{
    if (!atomic_load(&ctx->enabled)) {
        emit_status(ctx, "Camera disabled in Settings");
        return ESP_ERR_INVALID_STATE;
    }

    if (ctx->camera) {
        if (mosaico_camera_is_power_down(ctx->camera)) {
            esp_err_t ret = mosaico_camera_set_power_down(ctx->camera, false);
            if (ret != ESP_OK) {
                ESP_LOGW(TAG, "Camera wake failed (%s); recreating", esp_err_to_name(ret));
                release_camera_hw(ctx);
            } else {
                (void)mosaico_camera_discard_frames(ctx->camera, 2);
                emit_hw(ctx, true);
                return ESP_OK;
            }
        } else {
            emit_hw(ctx, true);
            return ESP_OK;
        }
    }

    mosaico_camera_config_t cfg = MOSAICO_CAMERA_DEFAULT_CONFIG();
    cfg.pixel_format = V4L2_PIX_FMT_UYVY;
    cfg.buffer_count = 2;
    cfg.frame_timeout_ms = 1200;
    cfg.discovery_timeout_ms = 1500;

    esp_err_t ret = mosaico_camera_new(&cfg, &ctx->camera);
    if (ret == ESP_OK) {
        ret = mosaico_camera_open(ctx->camera);
    }
    if (ret == ESP_OK) {
        ret = mosaico_camera_start_stream(ctx->camera);
    }
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Camera init failed (%s)", esp_err_to_name(ret));
        release_camera_hw(ctx);
        emit_hw(ctx, false);
        emit_status(ctx, "No camera in left slot");
        return ret;
    }

    emit_hw(ctx, true);
    ESP_LOGI(TAG, "Camera ready on left slot");
    return ESP_OK;
}

static void choose_exact_ppa_crop(uint32_t min_dim, uint32_t dst_dim,
                                  uint32_t *out_crop, float *out_scale)
{
    /* ESP32-S31 PPA SRM quantizes scale factors to 1/16 steps. Pick the largest
     * even square crop <= min_dim that maps to dst_dim with an exact k/16 ratio
     * (e.g. 640 -> 280 is 7/16, 640 -> 480 is 12/16) so every output pixel is
     * written with zero border artifacts. */
    const uint32_t target_num = dst_dim * 16U;
    for (uint32_t k = 1U; k <= 32U; ++k) {
        if ((target_num % k) != 0U) {
            continue;
        }
        const uint32_t crop = target_num / k;
        if (crop <= min_dim && (crop & 1U) == 0U && crop >= 16U) {
            *out_crop = crop;
            *out_scale = (float)k / 16.0f;
            return;
        }
    }
    const uint32_t fallback = align_down_even(min_dim);
    *out_crop = fallback;
    *out_scale = (float)dst_dim / (float)fallback;
}

static esp_err_t convert_uyvy_to_rgb565(struct app_camera *ctx,
                                        const mosaico_camera_frame_t *frame,
                                        uint16_t *dst_buf, size_t dst_buf_bytes,
                                        uint32_t dst_w, uint32_t dst_h)
{
    if (!frame || !frame->data || frame->size == 0 || !ctx->ppa || !dst_buf) {
        return ESP_ERR_INVALID_ARG;
    }
    const uint32_t min_dim = (frame->width < frame->height) ? frame->width : frame->height;
    const uint32_t bpl = frame->bytes_per_line ? frame->bytes_per_line : (frame->width * 2U);
    if (min_dim < 16U || (bpl % 2U) != 0U) {
        return ESP_ERR_INVALID_SIZE;
    }

    uint32_t crop_size = 0;
    float scale = 1.0f;
    choose_exact_ppa_crop(min_dim, dst_w, &crop_size, &scale);

    ESP_RETURN_ON_ERROR(
        esp_cache_msync((void *)frame->data, frame->size,
                        ESP_CACHE_MSYNC_FLAG_DIR_M2C | ESP_CACHE_MSYNC_FLAG_INVALIDATE),
        TAG, "invalidate cam frame");
    ESP_RETURN_ON_ERROR(
        esp_cache_msync(dst_buf, dst_buf_bytes, ESP_CACHE_MSYNC_FLAG_DIR_C2M),
        TAG, "clean dst buf");

    const ppa_srm_oper_config_t op = {
        .in = {
            .buffer = frame->data,
            .pic_w = bpl / 2U,
            .pic_h = frame->height,
            .block_w = crop_size,
            .block_h = crop_size,
            .block_offset_x = align_down_even((frame->width - crop_size) / 2U),
            .block_offset_y = align_down_even((frame->height - crop_size) / 2U),
            .srm_cm = PPA_SRM_COLOR_MODE_YUV422_UYVY,
            .yuv_range = PPA_COLOR_RANGE_LIMIT,
            .yuv_std = PPA_COLOR_CONV_STD_RGB_YUV_BT601,
        },
        .out = {
            .buffer = dst_buf,
            .buffer_size = dst_buf_bytes,
            .pic_w = dst_w,
            .pic_h = dst_h,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
        },
        .rotation_angle = PPA_SRM_ROTATION_ANGLE_270,
        .scale_x = scale,
        .scale_y = scale,
        .mirror_x = atomic_load(&ctx->flip),
        .mirror_y = true,
        .mode = PPA_TRANS_MODE_BLOCKING,
    };
    ESP_RETURN_ON_ERROR(ppa_do_scale_rotate_mirror(ctx->ppa, &op), TAG, "PPA convert");
    ESP_RETURN_ON_ERROR(
        esp_cache_msync(dst_buf, dst_buf_bytes,
                        ESP_CACHE_MSYNC_FLAG_DIR_M2C | ESP_CACHE_MSYNC_FLAG_INVALIDATE),
        TAG, "invalidate dst buf");
    return ESP_OK;
}

static void push_preview_frame_from_uyvy(struct app_camera *ctx,
                                         const mosaico_camera_frame_t *frame)
{
    if (!ctx->cb.on_preview_frame) {
        return;
    }
    int slot = -1;
    for (int i = 0; i < 2; ++i) {
        if (!atomic_exchange(&ctx->preview_busy[i], true)) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        return; /* Both preview buffers still in flight in GSP; drop frame cleanly. */
    }

    const size_t aligned_sz = align_up(CAM_PREVIEW_BUF_BYTES, CAM_BUF_ALIGN);
    const esp_err_t err = convert_uyvy_to_rgb565(ctx, frame, ctx->preview_buf[slot], aligned_sz,
                                                 APP_CAMERA_PREVIEW_W, APP_CAMERA_PREVIEW_H);
    if (err != ESP_OK) {
        atomic_store(&ctx->preview_busy[slot], false);
        return;
    }

    const bool accepted = ctx->cb.on_preview_frame(
        ctx->preview_buf[slot], APP_CAMERA_PREVIEW_W * sizeof(uint16_t),
        on_preview_buf_released, &ctx->preview_busy[slot], ctx->cb.user_ctx);
    if (!accepted) {
        atomic_store(&ctx->preview_busy[slot], false);
    }
}

static esp_err_t encode_capture_jpeg(struct app_camera *ctx, size_t *out_len)
{
    jpeg_enc_config_t cfg = DEFAULT_JPEG_ENC_CONFIG();
    cfg.width = APP_CAMERA_CAPTURE_W;
    cfg.height = APP_CAMERA_CAPTURE_H;
    cfg.src_type = JPEG_PIXEL_FORMAT_RGB565_LE;
    cfg.subsampling = JPEG_SUBSAMPLE_420;
    cfg.quality = atomic_load(&ctx->quality);

    jpeg_enc_handle_t enc = NULL;
    jpeg_error_t jret = jpeg_enc_open(&cfg, &enc);
    if (jret != JPEG_ERR_OK || !enc) {
        ESP_LOGE(TAG, "jpeg_enc_open failed: %d", (int)jret);
        return ESP_FAIL;
    }

    int encoded = 0;
    jret = jpeg_enc_process(enc, (uint8_t *)ctx->capture_buf, (int)CAM_CAPTURE_BUF_BYTES,
                            ctx->jpeg_buf, (int)APP_CAMERA_MAX_JPEG, &encoded);
    jpeg_enc_close(enc);
    if (jret != JPEG_ERR_OK || encoded <= 0) {
        ESP_LOGE(TAG, "jpeg_enc_process failed: %d", (int)jret);
        return ESP_FAIL;
    }

    *out_len = (size_t)encoded;
    return ESP_OK;
}

static void handle_capture(struct app_camera *ctx)
{
    if (!ctx->camera || ctx->state != CAM_STATE_STREAMING) {
        if (ctx->cb.on_captured) {
            ctx->cb.on_captured(false, NULL, 0, "Camera not ready", ctx->cb.user_ctx);
        }
        return;
    }

    const bool use_flash = atomic_load(&ctx->flash);
    mosaico_camera_flash_state_t flash_state = {0};
    bool flash_prepared = false;

    if (use_flash) {
        if (mosaico_camera_prepare_flash_capture(ctx->camera, &flash_state) == ESP_OK) {
            flash_prepared = true;
            (void)mosaico_camera_discard_frames(ctx->camera, CAM_FLASH_SETTLE_FRAMES);
            (void)mosaico_camera_flash_trigger(ctx->camera);
            (void)mosaico_camera_discard_frames(ctx->camera, CAM_FLASH_FLUSH_FRAMES);
        }
    }

    mosaico_camera_frame_t frame = {0};
    esp_err_t ret = mosaico_camera_get_frame(ctx->camera, &frame);
    if (use_flash) {
        (void)mosaico_camera_flash_stop(ctx->camera);
    }
    if (ret != ESP_OK) {
        if (flash_prepared) {
            (void)mosaico_camera_restore_flash_capture(ctx->camera, &flash_state);
        }
        if (ctx->cb.on_captured) {
            ctx->cb.on_captured(false, NULL, 0, "Frame capture failed", ctx->cb.user_ctx);
        }
        return;
    }

    /* Update viewfinder with the exact captured frame before freezing. */
    push_preview_frame_from_uyvy(ctx, &frame);

    const size_t cap_aligned = align_up(CAM_CAPTURE_BUF_BYTES, CAM_BUF_ALIGN);
    ret = convert_uyvy_to_rgb565(ctx, &frame, ctx->capture_buf, cap_aligned,
                                 APP_CAMERA_CAPTURE_W, APP_CAMERA_CAPTURE_H);
    (void)mosaico_camera_return_frame(ctx->camera, &frame);
    if (flash_prepared) {
        (void)mosaico_camera_restore_flash_capture(ctx->camera, &flash_state);
    }

    size_t jpeg_size = 0;
    if (ret == ESP_OK) {
        ret = encode_capture_jpeg(ctx, &jpeg_size);
    }
    if (ret != ESP_OK || jpeg_size == 0) {
        if (ctx->cb.on_captured) {
            ctx->cb.on_captured(false, NULL, 0, "JPEG encode failed", ctx->cb.user_ctx);
        }
        return;
    }

    ctx->jpeg_len = jpeg_size;
    ctx->state = CAM_STATE_FROZEN;
    ESP_LOGI(TAG, "Captured %ux%u JPEG (%u bytes, q=%u, flash=%d)",
             (unsigned)APP_CAMERA_CAPTURE_W, (unsigned)APP_CAMERA_CAPTURE_H,
             (unsigned)jpeg_size, (unsigned)atomic_load(&ctx->quality), (int)use_flash);

    if (ctx->cb.on_captured) {
        ctx->cb.on_captured(true, ctx->jpeg_buf, jpeg_size, NULL, ctx->cb.user_ctx);
    }
}

static void handle_close(struct app_camera *ctx)
{
    ctx->state = CAM_STATE_CLOSED;
    if (ctx->cb.on_canvas_stop) {
        ctx->cb.on_canvas_stop(ctx->cb.user_ctx);
    }
    if (ctx->camera && !mosaico_camera_is_power_down(ctx->camera)) {
        (void)mosaico_camera_set_power_down(ctx->camera, true);
    }
}

static void camera_task(void *arg)
{
    struct app_camera *ctx = (struct app_camera *)arg;
    cam_cmd_t cmd = CAM_CMD_CLOSE;
    unsigned fail_streak = 0;

    while (true) {
        const TickType_t wait_ticks = (ctx->state == CAM_STATE_STREAMING)
                                          ? pdMS_TO_TICKS(CAM_PREVIEW_INTERVAL_MS)
                                          : portMAX_DELAY;
        if (xQueueReceive(ctx->queue, &cmd, wait_ticks) == pdTRUE) {
            if (cmd == CAM_CMD_STOP) {
                handle_close(ctx);
                break;
            }
            if (cmd == CAM_CMD_OPEN) {
                fail_streak = 0;
                if (ensure_camera_ready(ctx) == ESP_OK) {
                    emit_status(ctx, "");
                    ctx->state = CAM_STATE_STREAMING;
                } else {
                    ctx->state = CAM_STATE_CLOSED;
                }
            } else if (cmd == CAM_CMD_CLOSE) {
                handle_close(ctx);
            } else if (cmd == CAM_CMD_CAPTURE) {
                handle_capture(ctx);
            } else if (cmd == CAM_CMD_RESUME) {
                if (ctx->camera && atomic_load(&ctx->enabled)) {
                    emit_status(ctx, "");
                    ctx->state = CAM_STATE_STREAMING;
                }
            } else if (cmd == CAM_CMD_DISABLE_HW) {
                handle_close(ctx);
                release_camera_hw(ctx);
            }
            continue;
        }

        if (ctx->state == CAM_STATE_STREAMING && ctx->camera) {
            mosaico_camera_frame_t frame = {0};
            const esp_err_t ret = mosaico_camera_get_frame(ctx->camera, &frame);
            if (ret == ESP_OK) {
                fail_streak = 0;
                push_preview_frame_from_uyvy(ctx, &frame);
                (void)mosaico_camera_return_frame(ctx->camera, &frame);
            } else {
                if (++fail_streak >= 3U) {
                    ESP_LOGW(TAG, "Camera preview stalled (%s); restarting", esp_err_to_name(ret));
                    fail_streak = 0;
                    if (mosaico_camera_restart(ctx->camera) != ESP_OK) {
                        release_camera_hw(ctx);
                        emit_hw(ctx, false);
                        emit_status(ctx, "Camera disconnected");
                        ctx->state = CAM_STATE_CLOSED;
                    }
                }
            }
        }
    }

    release_camera_hw(ctx);
    ctx->task = NULL;
    vTaskDelete(NULL);
}

esp_err_t app_camera_create(const app_camera_config_t *config, app_camera_handle_t *out_handle)
{
    if (!config || !out_handle) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_handle = NULL;

    struct app_camera *ctx = heap_caps_calloc(1, sizeof(*ctx), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!ctx) {
        return ESP_ERR_NO_MEM;
    }
    ctx->cb = *config;
    atomic_init(&ctx->enabled, config->enabled);
    atomic_init(&ctx->flash, config->flash);
    atomic_init(&ctx->flip, config->flip);
    atomic_init(&ctx->quality, config->quality ? config->quality : 75U);
    atomic_init(&ctx->preview_busy[0], false);
    atomic_init(&ctx->preview_busy[1], false);

    const size_t prev_sz = align_up(CAM_PREVIEW_BUF_BYTES, CAM_BUF_ALIGN);
    const size_t cap_sz = align_up(CAM_CAPTURE_BUF_BYTES, CAM_BUF_ALIGN);
    ctx->preview_buf[0] = heap_caps_aligned_alloc(CAM_BUF_ALIGN, prev_sz,
                                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    ctx->preview_buf[1] = heap_caps_aligned_alloc(CAM_BUF_ALIGN, prev_sz,
                                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    ctx->capture_buf = heap_caps_aligned_alloc(CAM_BUF_ALIGN, cap_sz,
                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    ctx->jpeg_buf = heap_caps_malloc(APP_CAMERA_MAX_JPEG, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!ctx->preview_buf[0] || !ctx->preview_buf[1] || !ctx->capture_buf || !ctx->jpeg_buf) {
        heap_caps_free(ctx->preview_buf[0]);
        heap_caps_free(ctx->preview_buf[1]);
        heap_caps_free(ctx->capture_buf);
        heap_caps_free(ctx->jpeg_buf);
        heap_caps_free(ctx);
        return ESP_ERR_NO_MEM;
    }
    memset(ctx->preview_buf[0], 0, prev_sz);
    memset(ctx->preview_buf[1], 0, prev_sz);
    memset(ctx->capture_buf, 0, cap_sz);

    const ppa_client_config_t ppa_cfg = {
        .oper_type = PPA_OPERATION_SRM,
        .max_pending_trans_num = 1,
    };
    const esp_err_t ppa_err = ppa_register_client(&ppa_cfg, &ctx->ppa);
    if (ppa_err != ESP_OK) {
        ESP_LOGE(TAG, "PPA register failed (%s)", esp_err_to_name(ppa_err));
        heap_caps_free(ctx->preview_buf[0]);
        heap_caps_free(ctx->preview_buf[1]);
        heap_caps_free(ctx->capture_buf);
        heap_caps_free(ctx->jpeg_buf);
        heap_caps_free(ctx);
        return ppa_err;
    }

    ctx->queue = xQueueCreate(CAM_QUEUE_LEN, sizeof(cam_cmd_t));
    if (!ctx->queue || xTaskCreate(camera_task, "app_cam", CAM_TASK_STACK_BYTES,
                                   ctx, CAM_TASK_PRIO, &ctx->task) != pdPASS) {
        if (ctx->queue) {
            vQueueDelete(ctx->queue);
        }
        (void)ppa_unregister_client(ctx->ppa);
        heap_caps_free(ctx->preview_buf[0]);
        heap_caps_free(ctx->preview_buf[1]);
        heap_caps_free(ctx->capture_buf);
        heap_caps_free(ctx->jpeg_buf);
        heap_caps_free(ctx);
        return ESP_ERR_NO_MEM;
    }

    *out_handle = ctx;
    return ESP_OK;
}

static esp_err_t send_cmd(app_camera_handle_t handle, cam_cmd_t cmd)
{
    if (!handle || !handle->queue) {
        return ESP_ERR_INVALID_ARG;
    }
    return (xQueueSend(handle->queue, &cmd, 0) == pdTRUE) ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t app_camera_open(app_camera_handle_t handle)
{
    return send_cmd(handle, CAM_CMD_OPEN);
}

esp_err_t app_camera_close(app_camera_handle_t handle)
{
    return send_cmd(handle, CAM_CMD_CLOSE);
}

esp_err_t app_camera_capture(app_camera_handle_t handle)
{
    return send_cmd(handle, CAM_CMD_CAPTURE);
}

esp_err_t app_camera_resume(app_camera_handle_t handle)
{
    return send_cmd(handle, CAM_CMD_RESUME);
}

void app_camera_update_settings(app_camera_handle_t handle, bool enabled,
                                bool flash, bool flip, uint8_t quality)
{
    if (!handle) {
        return;
    }
    const bool was_enabled = atomic_exchange(&handle->enabled, enabled);
    atomic_store(&handle->flash, flash);
    atomic_store(&handle->flip, flip);
    atomic_store(&handle->quality, quality ? quality : 75U);
    if (was_enabled && !enabled) {
        (void)send_cmd(handle, CAM_CMD_DISABLE_HW);
    }
}

bool app_camera_get_last_jpeg(app_camera_handle_t handle,
                              const uint8_t **out_data, size_t *out_len)
{
    if (!handle || !handle->jpeg_buf || handle->jpeg_len == 0) {
        return false;
    }
    if (out_data) {
        *out_data = handle->jpeg_buf;
    }
    if (out_len) {
        *out_len = handle->jpeg_len;
    }
    return true;
}

esp_err_t app_camera_destroy(app_camera_handle_t *handle)
{
    if (!handle) {
        return ESP_ERR_INVALID_ARG;
    }
    struct app_camera *ctx = *handle;
    if (!ctx) {
        return ESP_OK;
    }
    if (ctx->task && ctx->queue) {
        const cam_cmd_t stop = CAM_CMD_STOP;
        xQueueSend(ctx->queue, &stop, pdMS_TO_TICKS(100));
        for (int i = 0; i < 50 && ctx->task != NULL; ++i) {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }
    if (ctx->queue) {
        vQueueDelete(ctx->queue);
    }
    if (ctx->ppa) {
        (void)ppa_unregister_client(ctx->ppa);
    }
    heap_caps_free(ctx->preview_buf[0]);
    heap_caps_free(ctx->preview_buf[1]);
    heap_caps_free(ctx->capture_buf);
    heap_caps_free(ctx->jpeg_buf);
    heap_caps_free(ctx);
    *handle = NULL;
    return ESP_OK;
}
