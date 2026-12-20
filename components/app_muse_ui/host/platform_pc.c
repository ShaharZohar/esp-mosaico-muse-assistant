// SPDX-License-Identifier: Apache-2.0
#include <stdio.h>
#include <string.h>

#include "app_muse_ui.h"
#include "gsp_sim_bridge.h"

/* Host simulator adapter: exercises listening -> thinking -> speaking -> idle bot face states. */
static struct {
    esp_gsp_handle_t ui;
    app_muse_ui_handle_t controller;
    void *stage_timer;
    int stage;
} sim_backend;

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
        app_muse_ui_post_state(sim_backend.controller, APP_MUSE_UI_IDLE, "Tap Talk to Muse");
    }
}

static void sim_start_voice(void *user_ctx)
{
    (void)user_ctx;
    if (sim_backend.stage_timer) {
        esp_gsp_timer_delete(sim_backend.ui, sim_backend.stage_timer);
        sim_backend.stage_timer = NULL;
    }
    /* Auto-stop after 2.2s in simulator unless user clicks Stop earlier. */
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
    const app_muse_ui_backend_t cfg = {
        .on_start_voice = sim_start_voice,
        .on_stop_voice = sim_stop_voice,
        .on_clear = sim_clear,
        .on_volume_change = NULL,
        .on_timeout_change = NULL,
        .on_sleep_enter = NULL,
        .user_ctx = NULL,
        .initial_volume = 95,
        .initial_timeout_sec = 60,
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
    if (sim_backend.stage_timer) {
        esp_gsp_timer_delete(ui, sim_backend.stage_timer);
        sim_backend.stage_timer = NULL;
    }
    app_muse_ui_snapshot_t snap;
    if (app_muse_ui_read(sim_backend.controller, &snap) == ESP_GSP_OK) {
        fprintf(stderr, "muse_backend: state=%d, turns=%u, vol=%d, last_error=%d\n",
                (int)snap.state, (unsigned)snap.turns, snap.volume, (int)snap.last_error);
    }
    const esp_gsp_err_t err = app_muse_ui_destroy(&sim_backend.controller);
    if (err != ESP_GSP_OK) {
        fprintf(stderr, "muse_backend: cleanup failed (%d)\n", err);
    }
}
