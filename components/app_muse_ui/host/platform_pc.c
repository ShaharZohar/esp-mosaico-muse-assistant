// SPDX-License-Identifier: Apache-2.0
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app_muse_ui.h"
#include "gsp_sim_bridge.h"

/* Host simulator adapter: exercises voice states + simulated live RGB565 camera viewfinder. */
static struct {
    esp_gsp_handle_t ui;
    app_muse_ui_handle_t controller;
    void *stage_timer;
    void *cam_timer;
    int stage;
    unsigned cam_tick;
    bool cam_active;
    bool cam_frozen;
    app_muse_ui_camera_cfg_t cam_cfg;
    uint16_t *cam_buf;
    atomic_bool cam_buf_busy;
} sim_backend;

static void on_sim_frame_released(void *ctx)
{
    (void)ctx;
    atomic_store(&sim_backend.cam_buf_busy, false);
}

static uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)(((r & 0xF8U) << 8) | ((g & 0xFCU) << 3) | (b >> 3));
}

static void render_sim_camera_frame(esp_gsp_handle_t ui, void *ctx)
{
    (void)ui;
    (void)ctx;
    if (!sim_backend.cam_active || sim_backend.cam_frozen || !sim_backend.cam_buf) {
        return;
    }
    if (atomic_exchange(&sim_backend.cam_buf_busy, true)) {
        return;
    }
    sim_backend.cam_tick++;
    const uint32_t w = APP_MUSE_CAM_PREVIEW_W;
    const uint32_t h = APP_MUSE_CAM_PREVIEW_H;
    const unsigned t = sim_backend.cam_tick * 4U;

    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const uint32_t sx = sim_backend.cam_cfg.flip ? (w - 1U - x) : x;
            uint8_t r = (uint8_t)((sx * 180U) / w + 20U);
            uint8_t g = (uint8_t)((y * 160U) / h + 30U);
            uint8_t b = (uint8_t)(((sx + y + t) & 0xFFU) / 2U + 80U);
            /* Subtle center viewfinder crosshair */
            if ((x == w / 2U && y > h / 2U - 18U && y < h / 2U + 18U) ||
                (y == h / 2U && x > w / 2U - 18U && x < w / 2U + 18U)) {
                r = 56;
                g = 189;
                b = 248;
            }
            sim_backend.cam_buf[y * w + x] = rgb565(r, g, b);
        }
    }

    const esp_gsp_err_t err = app_muse_ui_push_camera_frame(
        sim_backend.controller, sim_backend.cam_buf, w * sizeof(uint16_t),
        on_sim_frame_released, NULL);
    if (err != ESP_GSP_OK) {
        atomic_store(&sim_backend.cam_buf_busy, false);
    }
}

static void sim_camera_open(void *user_ctx)
{
    (void)user_ctx;
    sim_backend.cam_active = true;
    sim_backend.cam_frozen = false;
    app_muse_ui_post_camera_status(sim_backend.controller, "");
    if (!sim_backend.cam_timer) {
        sim_backend.cam_timer = esp_gsp_timer_create(sim_backend.ui, 120,
                                                     render_sim_camera_frame, NULL);
    }
}

static void sim_camera_close(void *user_ctx)
{
    (void)user_ctx;
    sim_backend.cam_active = false;
    sim_backend.cam_frozen = false;
    if (sim_backend.cam_timer) {
        esp_gsp_timer_delete(sim_backend.ui, sim_backend.cam_timer);
        sim_backend.cam_timer = NULL;
    }
    app_muse_ui_stop_camera_canvas(sim_backend.controller);
}

static void sim_camera_capture(void *user_ctx)
{
    (void)user_ctx;
    sim_backend.cam_frozen = true;
    app_muse_ui_post_camera_captured(sim_backend.controller, true, NULL);
}

static void sim_camera_retake(void *user_ctx)
{
    (void)user_ctx;
    sim_backend.cam_frozen = false;
}

static void sim_camera_cfg_change(const app_muse_ui_camera_cfg_t *cfg, void *user_ctx)
{
    (void)user_ctx;
    if (cfg) {
        sim_backend.cam_cfg = *cfg;
    }
}

static void advance_stage(esp_gsp_handle_t ui, void *ctx)
{
    (void)ctx;
    if (sim_backend.stage_timer) {
        esp_gsp_timer_delete(ui, sim_backend.stage_timer);
        sim_backend.stage_timer = NULL;
    }
    if (sim_backend.stage == 1) {
        sim_backend.stage = 2;
        app_muse_ui_post_state(sim_backend.controller, APP_MUSE_UI_THINKING, "Muse is thinking...");
        sim_backend.stage_timer = esp_gsp_timer_create(ui, 1200, advance_stage, NULL);
    } else if (sim_backend.stage == 2) {
        sim_backend.stage = 3;
        app_muse_ui_post_state(sim_backend.controller, APP_MUSE_UI_SPEAKING, "Muse is speaking...");
        sim_backend.stage_timer = esp_gsp_timer_create(ui, 1800, advance_stage, NULL);
    } else {
        sim_backend.stage = 0;
        if (!sim_backend.cam_cfg.keep_photo) {
            app_muse_ui_post_photo_attached(sim_backend.controller, false);
        }
        app_muse_ui_post_state(sim_backend.controller, APP_MUSE_UI_IDLE, "");
    }
}

static void sim_start_voice(void *user_ctx)
{
    (void)user_ctx;
    if (sim_backend.stage_timer) {
        esp_gsp_timer_delete(sim_backend.ui, sim_backend.stage_timer);
        sim_backend.stage_timer = NULL;
    }
    sim_backend.stage = 1;
    sim_backend.stage_timer = esp_gsp_timer_create(sim_backend.ui, 2200, advance_stage, NULL);
}

static void sim_stop_voice(void *user_ctx)
{
    (void)user_ctx;
    if (sim_backend.stage_timer) {
        esp_gsp_timer_delete(sim_backend.ui, sim_backend.stage_timer);
        sim_backend.stage_timer = NULL;
    }
    sim_backend.stage = 2;
    sim_backend.stage_timer = esp_gsp_timer_create(sim_backend.ui, 900, advance_stage, NULL);
}

static void sim_clear(void *user_ctx)
{
    (void)user_ctx;
    if (sim_backend.stage_timer) {
        esp_gsp_timer_delete(sim_backend.ui, sim_backend.stage_timer);
        sim_backend.stage_timer = NULL;
    }
    sim_backend.stage = 0;
}

esp_gsp_err_t gsp_bridge_app_init(esp_gsp_handle_t ui)
{
    sim_backend.ui = ui;
    sim_backend.stage = 0;
    sim_backend.cam_active = false;
    sim_backend.cam_frozen = false;
    sim_backend.cam_cfg = (app_muse_ui_camera_cfg_t){
        .enabled = true,
        .flash = false,
        .flip = false,
        .quality = 75U,
        .keep_photo = true,
    };
    atomic_init(&sim_backend.cam_buf_busy, false);
    sim_backend.cam_buf = malloc(APP_MUSE_CAM_PREVIEW_W * APP_MUSE_CAM_PREVIEW_H * sizeof(uint16_t));

    const app_muse_ui_backend_t cfg = {
        .on_start_voice = sim_start_voice,
        .on_stop_voice = sim_stop_voice,
        .on_clear = sim_clear,
        .on_volume_change = NULL,
        .on_timeout_change = NULL,
        .on_sleep_enter = NULL,
        .on_camera_open = sim_camera_open,
        .on_camera_close = sim_camera_close,
        .on_camera_capture = sim_camera_capture,
        .on_camera_retake = sim_camera_retake,
        .on_camera_use_photo = NULL,
        .on_photo_detach = NULL,
        .on_camera_cfg_change = sim_camera_cfg_change,
        .user_ctx = NULL,
        .initial_volume = 95,
        .initial_timeout_sec = 60,
        .initial_camera = sim_backend.cam_cfg,
        .initial_camera_hw_ready = true,
        .initial_status = "Ready",
        .model_label = "muse-spark-1.3",
    };
    const esp_gsp_err_t err = app_muse_ui_create(ui, &cfg, &sim_backend.controller);
    if (err == ESP_GSP_OK) {
        app_muse_ui_post_battery(sim_backend.controller, 86, false);
    }
    return err;
}

void gsp_bridge_app_deinit(esp_gsp_handle_t ui)
{
    if (sim_backend.cam_timer) {
        esp_gsp_timer_delete(ui, sim_backend.cam_timer);
        sim_backend.cam_timer = NULL;
    }
    if (sim_backend.stage_timer) {
        esp_gsp_timer_delete(ui, sim_backend.stage_timer);
        sim_backend.stage_timer = NULL;
    }
    app_muse_ui_stop_camera_canvas(sim_backend.controller);
    esp_gsp_flush(ui, 250);
    free(sim_backend.cam_buf);
    sim_backend.cam_buf = NULL;

    app_muse_ui_snapshot_t snap;
    if (app_muse_ui_read(sim_backend.controller, &snap) == ESP_GSP_OK) {
        fprintf(stderr, "muse_backend: state=%d, turns=%u, vol=%d, cam=%d, photo=%d, err=%d\n",
                (int)snap.state, (unsigned)snap.turns, snap.volume,
                (int)snap.camera_open, (int)snap.photo_attached, (int)snap.last_error);
    }
    const esp_gsp_err_t err = app_muse_ui_destroy(&sim_backend.controller);
    if (err != ESP_GSP_OK) {
        fprintf(stderr, "muse_backend: cleanup failed (%d)\n", err);
    }
}
