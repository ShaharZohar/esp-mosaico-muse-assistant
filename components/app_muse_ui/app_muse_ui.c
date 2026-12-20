// SPDX-License-Identifier: Apache-2.0
#include "app_muse_ui.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bundle_gsp.h"

#define MUSE_UI_TICK_MS       160
#define MUSE_UI_STATUS_CAP    32
#define MUSE_UI_HINT_CAP      128

enum {
    FACE_IDLE_0 = 0,
    FACE_IDLE_1,
    FACE_LISTEN_0,
    FACE_LISTEN_1,
    FACE_THINK_0,
    FACE_THINK_1,
    FACE_THINK_2,
    FACE_SPEAK_0,
    FACE_SPEAK_1,
    FACE_SPEAK_2,
    FACE_ERROR,
    FACE_COUNT,
};

static esp_gsp_err_t (*const face_setters[FACE_COUNT])(esp_gsp_handle_t, bool) = {
    gsp_muse_face_idle_0_set_visible,
    gsp_muse_face_idle_1_set_visible,
    gsp_muse_face_listen_0_set_visible,
    gsp_muse_face_listen_1_set_visible,
    gsp_muse_face_think_0_set_visible,
    gsp_muse_face_think_1_set_visible,
    gsp_muse_face_think_2_set_visible,
    gsp_muse_face_speak_0_set_visible,
    gsp_muse_face_speak_1_set_visible,
    gsp_muse_face_speak_2_set_visible,
    gsp_muse_face_error_set_visible,
};

struct app_muse_ui {
    esp_gsp_handle_t ui;
    app_muse_ui_backend_t backend;
    void *tick_timer;

    app_muse_ui_state_t state;
    uint32_t turns;
    int volume;
    uint32_t timeout_sec;
    bool settings_open;
    bool sleeping;
    unsigned active_face;
    unsigned anim_tick;
    unsigned idle_ticks;
    esp_gsp_err_t last_error;

    char base_status[MUSE_UI_STATUS_CAP];

    atomic_bool status_dirty;
    char pending_status[MUSE_UI_STATUS_CAP];

    atomic_bool battery_dirty;
    char pending_battery[16];

    atomic_bool state_dirty;
    app_muse_ui_state_t pending_state;
    char pending_hint[MUSE_UI_HINT_CAP];

    atomic_bool wake_requested;
};

static void remember_error(struct app_muse_ui *s, esp_gsp_err_t err)
{
    if (err != ESP_GSP_OK) {
        s->last_error = err;
    }
}

static void show_face(struct app_muse_ui *s, unsigned target)
{
    if (target >= FACE_COUNT || target == s->active_face) {
        return;
    }
    if (s->active_face < FACE_COUNT) {
        remember_error(s, face_setters[s->active_face](s->ui, false));
    }
    remember_error(s, face_setters[target](s->ui, true));
    s->active_face = target;
}

static void update_volume_label(struct app_muse_ui *s)
{
    char buf[36];
    snprintf(buf, sizeof(buf), "Speaker Volume: %d%%", s->volume);
    remember_error(s, gsp_muse_volume_text_set_text(s->ui, buf));
}

static void update_timeout_label(struct app_muse_ui *s)
{
    char buf[36];
    if (s->timeout_sec == 0) {
        snprintf(buf, sizeof(buf), "Screen Timeout: Off");
    } else if (s->timeout_sec < 60) {
        snprintf(buf, sizeof(buf), "Screen Timeout: %us", (unsigned)s->timeout_sec);
    } else if (s->timeout_sec % 60 == 0) {
        snprintf(buf, sizeof(buf), "Screen Timeout: %um", (unsigned)(s->timeout_sec / 60));
    } else {
        snprintf(buf, sizeof(buf), "Screen Timeout: %us", (unsigned)s->timeout_sec);
    }
    remember_error(s, gsp_muse_timeout_text_set_text(s->ui, buf));
}

static uint32_t next_timeout_sec(uint32_t current)
{
    switch (current) {
    case 30:  return 60;
    case 60:  return 120;
    case 120: return 300;
    case 300: return 0;
    default:  return 30;
    }
}

static void apply_state(struct app_muse_ui *s, app_muse_ui_state_t next, const char *hint)
{
    s->state = next;
    s->anim_tick = 0;

    const bool recording = (next == APP_MUSE_UI_LISTENING);
    remember_error(s, gsp_muse_talk_btn_set_visible(s->ui, !recording));
    remember_error(s, gsp_muse_stop_btn_set_visible(s->ui, recording));

    switch (next) {
    case APP_MUSE_UI_IDLE:
        show_face(s, FACE_IDLE_0);
        remember_error(s, gsp_muse_status_text_set_text(s->ui, s->base_status));
        remember_error(s, gsp_muse_hint_text_set_text(
                              s->ui, (hint && hint[0]) ? hint : "Tap Talk to Muse"));
        break;
    case APP_MUSE_UI_LISTENING:
        show_face(s, FACE_LISTEN_0);
        remember_error(s, gsp_muse_status_text_set_text(s->ui, "Listening"));
        remember_error(s, gsp_muse_hint_text_set_text(
                              s->ui, (hint && hint[0]) ? hint : "Listening... tap Stop when done"));
        break;
    case APP_MUSE_UI_THINKING:
        show_face(s, FACE_THINK_0);
        remember_error(s, gsp_muse_status_text_set_text(s->ui, "Thinking"));
        remember_error(s, gsp_muse_hint_text_set_text(
                              s->ui, (hint && hint[0]) ? hint : "Muse is thinking..."));
        break;
    case APP_MUSE_UI_SPEAKING:
        s->turns++;
        show_face(s, FACE_SPEAK_1);
        remember_error(s, gsp_muse_status_text_set_text(s->ui, "Speaking"));
        remember_error(s, gsp_muse_hint_text_set_text(
                              s->ui, (hint && hint[0]) ? hint : "Muse is speaking..."));
        break;
    case APP_MUSE_UI_ERROR:
    default:
        show_face(s, FACE_ERROR);
        remember_error(s, gsp_muse_status_text_set_text(s->ui, "Notice"));
        remember_error(s, gsp_muse_hint_text_set_text(
                              s->ui, (hint && hint[0]) ? hint : "Please try again"));
        break;
    }
}

static void on_ui_tick(esp_gsp_handle_t ui, void *ctx)
{
    (void)ui;
    struct app_muse_ui *s = (struct app_muse_ui *)ctx;

    if (atomic_exchange(&s->wake_requested, false)) {
        s->idle_ticks = 0;
        if (s->sleeping) {
            s->sleeping = false;
            /* Force a guaranteed dirty redraw after the CO5300 OLED powers back on. */
            remember_error(s, face_setters[s->active_face](s->ui, false));
            remember_error(s, face_setters[s->active_face](s->ui, true));
            remember_error(s, gsp_muse_status_text_set_text(s->ui, s->base_status));
            remember_error(s, gsp_muse_hint_text_set_text(s->ui, "Tap Talk to Muse"));
        }
    }

    if (atomic_exchange(&s->status_dirty, false)) {
        snprintf(s->base_status, sizeof(s->base_status), "%s", s->pending_status);
        if (s->state == APP_MUSE_UI_IDLE && !s->sleeping) {
            remember_error(s, gsp_muse_status_text_set_text(s->ui, s->base_status));
        }
    }

    if (atomic_exchange(&s->battery_dirty, false)) {
        if (!s->sleeping) {
            remember_error(s, gsp_muse_battery_text_set_text(s->ui, s->pending_battery));
        }
    }

    if (atomic_exchange(&s->state_dirty, false)) {
        s->idle_ticks = 0;
        if (!s->sleeping) {
            apply_state(s, s->pending_state, s->pending_hint);
        }
        return;
    }

    if (s->sleeping) {
        /* Do not submit any GSP frames while OLED is in battery-saver sleep. */
        return;
    }

    if (s->settings_open) {
        return;
    }

    if (s->timeout_sec > 0 && (s->state == APP_MUSE_UI_IDLE || s->state == APP_MUSE_UI_ERROR)) {
        const unsigned sleep_ticks = (s->timeout_sec * 1000U) / MUSE_UI_TICK_MS;
        if (++s->idle_ticks >= sleep_ticks) {
            s->sleeping = true;
            if (s->backend.on_sleep_enter) {
                s->backend.on_sleep_enter(s->backend.user_ctx);
            }
            return;
        }
    } else {
        s->idle_ticks = 0;
    }

    s->anim_tick++;
    switch (s->state) {
    case APP_MUSE_UI_IDLE: {
        /* Friendly periodic blink every ~3.5 seconds (22 ticks @ 160ms). */
        const unsigned phase = s->anim_tick % 24U;
        show_face(s, (phase == 22U) ? FACE_IDLE_1 : FACE_IDLE_0);
        break;
    }
    case APP_MUSE_UI_LISTENING:
        show_face(s, (s->anim_tick & 1U) ? FACE_LISTEN_1 : FACE_LISTEN_0);
        break;
    case APP_MUSE_UI_THINKING: {
        static const unsigned seq[] = {FACE_THINK_0, FACE_THINK_1, FACE_THINK_2, FACE_THINK_1};
        show_face(s, seq[(s->anim_tick / 2U) % 4U]);
        break;
    }
    case APP_MUSE_UI_SPEAKING: {
        static const unsigned seq[] = {FACE_SPEAK_0, FACE_SPEAK_1, FACE_SPEAK_2, FACE_SPEAK_1};
        show_face(s, seq[s->anim_tick % 4U]);
        break;
    }
    case APP_MUSE_UI_ERROR:
    default:
        break;
    }
}

static void on_ui_event(esp_gsp_handle_t ui, const esp_gsp_event_t *event, void *ctx)
{
    (void)ui;
    struct app_muse_ui *s = (struct app_muse_ui *)ctx;

    if (s->sleeping) {
        /* Ignore stray touches while screen is off; wake via the top AI button. */
        return;
    }
    s->idle_ticks = 0;

    if (gsp_muse_event_is_open_settings(event)) {
        s->settings_open = true;
        update_volume_label(s);
        update_timeout_label(s);
        remember_error(s, gsp_muse_settings_panel_set_visible(s->ui, true));
    } else if (gsp_muse_event_is_close_settings(event)) {
        s->settings_open = false;
        remember_error(s, gsp_muse_settings_panel_set_visible(s->ui, false));
    } else if (gsp_muse_event_is_cycle_timeout(event)) {
        s->timeout_sec = next_timeout_sec(s->timeout_sec);
        update_timeout_label(s);
        if (s->backend.on_timeout_change) {
            s->backend.on_timeout_change(s->timeout_sec, s->backend.user_ctx);
        }
    } else if (gsp_muse_event_is_vol_down(event)) {
        if (s->volume > 20) {
            s->volume -= 10;
            if (s->volume < 20) {
                s->volume = 20;
            }
        }
        update_volume_label(s);
        if (s->backend.on_volume_change) {
            s->backend.on_volume_change(s->volume, s->backend.user_ctx);
        }
    } else if (gsp_muse_event_is_vol_up(event)) {
        if (s->volume < 100) {
            s->volume += 10;
            if (s->volume > 100) {
                s->volume = 100;
            }
        }
        update_volume_label(s);
        if (s->backend.on_volume_change) {
            s->backend.on_volume_change(s->volume, s->backend.user_ctx);
        }
    } else if (gsp_muse_event_is_clear_memory(event)) {
        if (s->backend.on_clear) {
            s->backend.on_clear(s->backend.user_ctx);
        }
        s->settings_open = false;
        remember_error(s, gsp_muse_settings_panel_set_visible(s->ui, false));
        apply_state(s, APP_MUSE_UI_IDLE, "Memory cleared");
    } else if (gsp_muse_event_is_talk_action(event)) {
        if (s->settings_open || s->state == APP_MUSE_UI_THINKING ||
            s->state == APP_MUSE_UI_SPEAKING || s->state == APP_MUSE_UI_LISTENING) {
            return;
        }
        apply_state(s, APP_MUSE_UI_LISTENING, "Listening... tap Stop when done");
        if (s->backend.on_start_voice) {
            s->backend.on_start_voice(s->backend.user_ctx);
        }
    } else if (gsp_muse_event_is_stop_action(event)) {
        if (s->state != APP_MUSE_UI_LISTENING) {
            return;
        }
        apply_state(s, APP_MUSE_UI_THINKING, "Processing your voice...");
        if (s->backend.on_stop_voice) {
            s->backend.on_stop_voice(s->backend.user_ctx);
        }
    }
}

esp_gsp_err_t app_muse_ui_create(esp_gsp_handle_t ui,
                                 const app_muse_ui_backend_t *backend,
                                 app_muse_ui_handle_t *out_handle)
{
    if (!out_handle) {
        return ESP_GSP_ERR_INVALID_ARG;
    }
    *out_handle = NULL;
    if (!ui) {
        return ESP_GSP_ERR_INVALID_ARG;
    }

    struct app_muse_ui *s = calloc(1, sizeof(*s));
    if (!s) {
        return ESP_GSP_ERR_NO_MEM;
    }
    s->ui = ui;
    if (backend) {
        s->backend = *backend;
    }
    s->volume = (s->backend.initial_volume > 0 && s->backend.initial_volume <= 100)
                    ? s->backend.initial_volume
                    : 95;
    s->timeout_sec = backend ? s->backend.initial_timeout_sec : 60U;
    snprintf(s->base_status, sizeof(s->base_status), "%s",
             (s->backend.initial_status && s->backend.initial_status[0])
                 ? s->backend.initial_status
                 : "Ready");
    atomic_init(&s->status_dirty, false);
    atomic_init(&s->battery_dirty, false);
    atomic_init(&s->state_dirty, false);
    atomic_init(&s->wake_requested, false);

    /* Ensure only FACE_IDLE_0 is visible initially. */
    for (unsigned i = 0; i < FACE_COUNT; ++i) {
        remember_error(s, face_setters[i](ui, i == FACE_IDLE_0));
    }
    s->active_face = FACE_IDLE_0;
    remember_error(s, gsp_muse_settings_panel_set_visible(ui, false));
    if (s->backend.model_label && s->backend.model_label[0]) {
        char model_buf[80];
        snprintf(model_buf, sizeof(model_buf), "Model: %s", s->backend.model_label);
        remember_error(s, gsp_muse_settings_model_set_text(ui, model_buf));
    }
    update_volume_label(s);
    update_timeout_label(s);
    apply_state(s, APP_MUSE_UI_IDLE, "Tap Talk to Muse");

    s->tick_timer = esp_gsp_timer_create(ui, MUSE_UI_TICK_MS, on_ui_tick, s);
    if (!s->tick_timer) {
        free(s);
        return ESP_GSP_ERR_NO_MEM;
    }

    const esp_gsp_err_t err = esp_gsp_on_event(ui, on_ui_event, s);
    if (err != ESP_GSP_OK) {
        esp_gsp_timer_delete(ui, s->tick_timer);
        free(s);
        return err;
    }

    *out_handle = s;
    return ESP_GSP_OK;
}

esp_gsp_err_t app_muse_ui_post_status(app_muse_ui_handle_t handle, const char *status)
{
    if (!handle || !status) {
        return ESP_GSP_ERR_INVALID_ARG;
    }
    snprintf(handle->pending_status, sizeof(handle->pending_status), "%s", status);
    atomic_store(&handle->status_dirty, true);
    return ESP_GSP_OK;
}

esp_gsp_err_t app_muse_ui_post_battery(app_muse_ui_handle_t handle, int percent, bool charging)
{
    if (!handle) {
        return ESP_GSP_ERR_INVALID_ARG;
    }
    if (percent < 0) {
        snprintf(handle->pending_battery, sizeof(handle->pending_battery), "--%%");
    } else {
        if (percent > 100) {
            percent = 100;
        }
        snprintf(handle->pending_battery, sizeof(handle->pending_battery),
                 charging ? "%d%%+" : "%d%%", percent);
    }
    atomic_store(&handle->battery_dirty, true);
    return ESP_GSP_OK;
}

esp_gsp_err_t app_muse_ui_post_state(app_muse_ui_handle_t handle,
                                     app_muse_ui_state_t state,
                                     const char *hint)
{
    if (!handle) {
        return ESP_GSP_ERR_INVALID_ARG;
    }
    handle->pending_state = state;
    if (hint && hint[0]) {
        snprintf(handle->pending_hint, sizeof(handle->pending_hint), "%s", hint);
    } else {
        handle->pending_hint[0] = '\0';
    }
    atomic_store(&handle->state_dirty, true);
    return ESP_GSP_OK;
}

esp_gsp_err_t app_muse_ui_wake(app_muse_ui_handle_t handle)
{
    if (!handle) {
        return ESP_GSP_ERR_INVALID_ARG;
    }
    atomic_store(&handle->wake_requested, true);
    return ESP_GSP_OK;
}

esp_gsp_err_t app_muse_ui_read(app_muse_ui_handle_t handle,
                               app_muse_ui_snapshot_t *out_snapshot)
{
    if (!handle || !out_snapshot) {
        return ESP_GSP_ERR_INVALID_ARG;
    }
    *out_snapshot = (app_muse_ui_snapshot_t){
        .state = handle->state,
        .turns = handle->turns,
        .volume = handle->volume,
        .last_error = handle->last_error,
    };
    return ESP_GSP_OK;
}

esp_gsp_err_t app_muse_ui_destroy(app_muse_ui_handle_t *handle)
{
    if (!handle) {
        return ESP_GSP_ERR_INVALID_ARG;
    }
    struct app_muse_ui *s = *handle;
    if (!s) {
        return ESP_OK;
    }
    esp_gsp_err_t err = esp_gsp_on_event(s->ui, NULL, NULL);
    if (err != ESP_GSP_OK) {
        return err;
    }
    if (s->tick_timer) {
        err = esp_gsp_timer_delete(s->ui, s->tick_timer);
        if (err != ESP_GSP_OK) {
            return err;
        }
    }
    free(s);
    *handle = NULL;
    return ESP_OK;
}
