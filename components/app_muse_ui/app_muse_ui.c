// SPDX-License-Identifier: Apache-2.0
#include "app_muse_ui.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GSP_BUNDLE_ENABLE_RAW_IDS
#include "bundle_gsp.h"

#define MUSE_UI_TICK_MS       160
#define MUSE_UI_STATUS_CAP    32
#define MUSE_UI_HINT_CAP      128
#define MUSE_UI_CAM_MSG_CAP   64

#define COLOR_TAB_ACTIVE      0x0082FBu
#define COLOR_TAB_INACTIVE    0x1E293Bu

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
    app_muse_ui_camera_cfg_t cam_cfg;
    bool cam_hw_ready;
    bool settings_open;
    bool settings_camera_tab;
    bool camera_open;
    bool camera_review;
    bool camera_capturing;
    bool photo_attached;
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

    atomic_bool cam_hw_dirty;
    bool pending_cam_hw;

    atomic_bool cam_msg_dirty;
    char pending_cam_msg[MUSE_UI_CAM_MSG_CAP];

    atomic_bool cam_captured_dirty;
    bool pending_cam_captured_ok;
    char pending_cam_captured_err[MUSE_UI_CAM_MSG_CAP];

    atomic_bool photo_attached_dirty;
    bool pending_photo_attached;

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

static const char *quality_label(uint8_t q)
{
    if (q <= 60U) {
        return "Low";
    }
    if (q >= 82U) {
        return "High";
    }
    return "Med";
}

static uint8_t next_quality(uint8_t q)
{
    if (q <= 60U) {
        return 75U;
    }
    if (q >= 82U) {
        return 55U;
    }
    return 88U;
}

static void update_camera_labels(struct app_muse_ui *s)
{
    const char *hw_str = !s->cam_cfg.enabled
                             ? "Camera: Disabled"
                             : (s->cam_hw_ready ? "Camera: Connected (Left Slot)"
                                                : "Camera: Not Detected");
    remember_error(s, gsp_muse_cam_hw_status_set_text(s->ui, hw_str));
    remember_error(s, gsp_muse_cam_set_enable_text_set_text(
                          s->ui, s->cam_cfg.enabled ? "Camera: On" : "Camera: Off"));
    remember_error(s, gsp_muse_cam_set_flash_text_set_text(
                          s->ui, s->cam_cfg.flash ? "Flash: On" : "Flash: Off"));
    remember_error(s, gsp_muse_cam_set_flip_text_set_text(
                          s->ui, s->cam_cfg.flip ? "View: Front" : "View: Rear"));

    char qbuf[28];
    snprintf(qbuf, sizeof(qbuf), "Quality: %s", quality_label(s->cam_cfg.quality));
    remember_error(s, gsp_muse_cam_set_quality_text_set_text(s->ui, qbuf));

    remember_error(s, gsp_muse_cam_set_keep_text_set_text(
                          s->ui, s->cam_cfg.keep_photo ? "Photo Session: Keep in Chat"
                                                       : "Photo Session: Single Turn"));

    /* Sync viewfinder top bar labels as well. */
    remember_error(s, gsp_muse_cam_mode_text_set_text(
                          s->ui, s->cam_cfg.flip ? "Front" : "Rear"));
    remember_error(s, gsp_muse_cam_flash_text_set_text(
                          s->ui, s->cam_cfg.flash ? "Flash: On" : "Flash: Off"));
}

static void set_settings_tab(struct app_muse_ui *s, bool camera_tab)
{
    s->settings_camera_tab = camera_tab;
    remember_error(s, gsp_muse_settings_general_page_set_visible(s->ui, !camera_tab));
    remember_error(s, gsp_muse_settings_camera_page_set_visible(s->ui, camera_tab));
    remember_error(s, esp_gsp_component_set_color_rgb888(
                          s->ui, GSP_MUSE_OBJ_KEY_TAB_GENERAL_BTN,
                          camera_tab ? COLOR_TAB_INACTIVE : COLOR_TAB_ACTIVE));
    remember_error(s, esp_gsp_component_set_color_rgb888(
                          s->ui, GSP_MUSE_OBJ_KEY_TAB_CAMERA_BTN,
                          camera_tab ? COLOR_TAB_ACTIVE : COLOR_TAB_INACTIVE));
    if (camera_tab) {
        update_camera_labels(s);
    }
}

static void notify_camera_cfg(struct app_muse_ui *s)
{
    update_camera_labels(s);
    if (s->backend.on_camera_cfg_change) {
        s->backend.on_camera_cfg_change(&s->cam_cfg, s->backend.user_ctx);
    }
}

static void set_camera_review_mode(struct app_muse_ui *s, bool review)
{
    s->camera_review = review;
    s->camera_capturing = false;
    remember_error(s, gsp_muse_cam_live_bar_set_visible(s->ui, !review));
    remember_error(s, gsp_muse_cam_review_bar_set_visible(s->ui, review));
}

static void close_camera_overlay(struct app_muse_ui *s)
{
    if (!s->camera_open) {
        return;
    }
    s->camera_open = false;
    s->camera_review = false;
    s->camera_capturing = false;
    remember_error(s, gsp_muse_cam_panel_set_visible(s->ui, false));
    if (s->backend.on_camera_close) {
        s->backend.on_camera_close(s->backend.user_ctx);
    }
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
                              s->ui,
                              (hint && hint[0])
                                  ? hint
                                  : (s->photo_attached ? "Photo attached - tap Talk to Muse"
                                                       : "Tap Talk to Muse")));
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
            remember_error(s, face_setters[s->active_face](s->ui, false));
            remember_error(s, face_setters[s->active_face](s->ui, true));
            remember_error(s, gsp_muse_status_text_set_text(s->ui, s->base_status));
            remember_error(s, gsp_muse_hint_text_set_text(
                                  s->ui, s->photo_attached ? "Photo attached - tap Talk to Muse"
                                                           : "Tap Talk to Muse"));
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

    if (atomic_exchange(&s->cam_hw_dirty, false)) {
        s->cam_hw_ready = s->pending_cam_hw;
        if (!s->sleeping) {
            update_camera_labels(s);
        }
    }

    if (atomic_exchange(&s->cam_msg_dirty, false)) {
        if (!s->sleeping) {
            remember_error(s, gsp_muse_cam_status_text_set_text(s->ui, s->pending_cam_msg));
        }
    }

    if (atomic_exchange(&s->cam_captured_dirty, false)) {
        s->idle_ticks = 0;
        if (s->camera_open) {
            if (s->pending_cam_captured_ok) {
                remember_error(s, gsp_muse_cam_status_text_set_text(s->ui, ""));
                set_camera_review_mode(s, true);
            } else {
                s->camera_capturing = false;
                remember_error(s, gsp_muse_cam_status_text_set_text(
                                      s->ui, s->pending_cam_captured_err[0]
                                                 ? s->pending_cam_captured_err
                                                 : "Capture failed"));
                set_camera_review_mode(s, false);
            }
        }
    }

    if (atomic_exchange(&s->photo_attached_dirty, false)) {
        s->photo_attached = s->pending_photo_attached;
        if (!s->sleeping) {
            remember_error(s, gsp_muse_photo_badge_set_visible(s->ui, s->photo_attached));
            if (s->state == APP_MUSE_UI_IDLE && !s->camera_open && !s->settings_open) {
                remember_error(s, gsp_muse_hint_text_set_text(
                                      s->ui, s->photo_attached
                                                 ? "Photo attached - tap Talk to Muse"
                                                 : "Tap Talk to Muse"));
            }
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
        return;
    }

    if (s->settings_open || s->camera_open) {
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
        return;
    }
    s->idle_ticks = 0;

    /* Camera viewfinder events */
    if (gsp_muse_event_is_open_camera(event)) {
        if (s->settings_open || s->camera_open || s->state == APP_MUSE_UI_LISTENING ||
            s->state == APP_MUSE_UI_THINKING || s->state == APP_MUSE_UI_SPEAKING) {
            return;
        }
        s->camera_open = true;
        set_camera_review_mode(s, false);
        update_camera_labels(s);
        remember_error(s, gsp_muse_cam_status_text_set_text(
                              s->ui, s->cam_cfg.enabled ? "Starting camera..."
                                                        : "Camera disabled in Settings"));
        remember_error(s, gsp_muse_cam_panel_set_visible(s->ui, true));
        if (s->cam_cfg.enabled && s->backend.on_camera_open) {
            s->backend.on_camera_open(s->backend.user_ctx);
        }
        return;
    }
    if (gsp_muse_event_is_cam_close(event)) {
        close_camera_overlay(s);
        return;
    }
    if (gsp_muse_event_is_cam_toggle_flash(event)) {
        s->cam_cfg.flash = !s->cam_cfg.flash;
        notify_camera_cfg(s);
        return;
    }
    if (gsp_muse_event_is_cam_toggle_flip(event)) {
        s->cam_cfg.flip = !s->cam_cfg.flip;
        notify_camera_cfg(s);
        return;
    }
    if (gsp_muse_event_is_cam_capture(event)) {
        if (!s->camera_open || s->camera_review || s->camera_capturing || !s->cam_cfg.enabled) {
            return;
        }
        s->camera_capturing = true;
        remember_error(s, gsp_muse_cam_status_text_set_text(s->ui, "Capturing..."));
        if (s->backend.on_camera_capture) {
            s->backend.on_camera_capture(s->backend.user_ctx);
        }
        return;
    }
    if (gsp_muse_event_is_cam_retake(event)) {
        if (!s->camera_open || !s->camera_review) {
            return;
        }
        set_camera_review_mode(s, false);
        remember_error(s, gsp_muse_cam_status_text_set_text(s->ui, ""));
        if (s->backend.on_camera_retake) {
            s->backend.on_camera_retake(s->backend.user_ctx);
        }
        return;
    }
    if (gsp_muse_event_is_cam_use_photo(event)) {
        if (!s->camera_open || !s->camera_review) {
            return;
        }
        s->photo_attached = true;
        remember_error(s, gsp_muse_photo_badge_set_visible(s->ui, true));
        if (s->backend.on_camera_use_photo) {
            s->backend.on_camera_use_photo(s->backend.user_ctx);
        }
        close_camera_overlay(s);
        apply_state(s, APP_MUSE_UI_IDLE, "Photo attached - tap Talk to Muse");
        return;
    }
    if (gsp_muse_event_is_detach_photo(event)) {
        if (s->settings_open || s->camera_open) {
            return;
        }
        s->photo_attached = false;
        remember_error(s, gsp_muse_photo_badge_set_visible(s->ui, false));
        if (s->backend.on_photo_detach) {
            s->backend.on_photo_detach(s->backend.user_ctx);
        }
        if (s->state == APP_MUSE_UI_IDLE) {
            remember_error(s, gsp_muse_hint_text_set_text(s->ui, "Photo removed"));
        }
        return;
    }

    /* Settings events */
    if (gsp_muse_event_is_open_settings(event)) {
        if (s->camera_open) {
            return;
        }
        s->settings_open = true;
        update_volume_label(s);
        update_timeout_label(s);
        update_camera_labels(s);
        set_settings_tab(s, s->settings_camera_tab);
        remember_error(s, gsp_muse_settings_panel_set_visible(s->ui, true));
    } else if (gsp_muse_event_is_close_settings(event)) {
        s->settings_open = false;
        remember_error(s, gsp_muse_settings_panel_set_visible(s->ui, false));
    } else if (gsp_muse_event_is_settings_tab_general(event)) {
        set_settings_tab(s, false);
    } else if (gsp_muse_event_is_settings_tab_camera(event)) {
        set_settings_tab(s, true);
    } else if (gsp_muse_event_is_cam_set_enable(event)) {
        s->cam_cfg.enabled = !s->cam_cfg.enabled;
        notify_camera_cfg(s);
    } else if (gsp_muse_event_is_cam_set_flash(event)) {
        s->cam_cfg.flash = !s->cam_cfg.flash;
        notify_camera_cfg(s);
    } else if (gsp_muse_event_is_cam_set_flip(event)) {
        s->cam_cfg.flip = !s->cam_cfg.flip;
        notify_camera_cfg(s);
    } else if (gsp_muse_event_is_cam_set_quality(event)) {
        s->cam_cfg.quality = next_quality(s->cam_cfg.quality);
        notify_camera_cfg(s);
    } else if (gsp_muse_event_is_cam_set_keep(event)) {
        s->cam_cfg.keep_photo = !s->cam_cfg.keep_photo;
        notify_camera_cfg(s);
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
        s->photo_attached = false;
        remember_error(s, gsp_muse_photo_badge_set_visible(s->ui, false));
        if (s->backend.on_clear) {
            s->backend.on_clear(s->backend.user_ctx);
        }
        s->settings_open = false;
        remember_error(s, gsp_muse_settings_panel_set_visible(s->ui, false));
        apply_state(s, APP_MUSE_UI_IDLE, "Memory cleared");
    } else if (gsp_muse_event_is_talk_action(event)) {
        if (s->settings_open || s->camera_open || s->state == APP_MUSE_UI_THINKING ||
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
        s->cam_cfg = backend->initial_camera;
        s->cam_hw_ready = backend->initial_camera_hw_ready;
    } else {
        s->cam_cfg.enabled = true;
        s->cam_cfg.quality = 75U;
        s->cam_cfg.keep_photo = true;
    }
    if (s->cam_cfg.quality == 0U) {
        s->cam_cfg.quality = 75U;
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
    atomic_init(&s->cam_hw_dirty, false);
    atomic_init(&s->cam_msg_dirty, false);
    atomic_init(&s->cam_captured_dirty, false);
    atomic_init(&s->photo_attached_dirty, false);
    atomic_init(&s->wake_requested, false);

    for (unsigned i = 0; i < FACE_COUNT; ++i) {
        remember_error(s, face_setters[i](ui, i == FACE_IDLE_0));
    }
    s->active_face = FACE_IDLE_0;
    remember_error(s, gsp_muse_settings_panel_set_visible(ui, false));
    remember_error(s, gsp_muse_cam_panel_set_visible(ui, false));
    remember_error(s, gsp_muse_photo_badge_set_visible(ui, false));
    if (s->backend.model_label && s->backend.model_label[0]) {
        char model_buf[80];
        snprintf(model_buf, sizeof(model_buf), "Model: %s", s->backend.model_label);
        remember_error(s, gsp_muse_settings_model_set_text(ui, model_buf));
    }
    update_volume_label(s);
    update_timeout_label(s);
    update_camera_labels(s);
    set_settings_tab(s, false);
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

esp_gsp_err_t app_muse_ui_post_camera_hw(app_muse_ui_handle_t handle, bool connected)
{
    if (!handle) {
        return ESP_GSP_ERR_INVALID_ARG;
    }
    handle->pending_cam_hw = connected;
    atomic_store(&handle->cam_hw_dirty, true);
    return ESP_GSP_OK;
}

esp_gsp_err_t app_muse_ui_post_camera_status(app_muse_ui_handle_t handle, const char *msg)
{
    if (!handle) {
        return ESP_GSP_ERR_INVALID_ARG;
    }
    snprintf(handle->pending_cam_msg, sizeof(handle->pending_cam_msg), "%s", msg ? msg : "");
    atomic_store(&handle->cam_msg_dirty, true);
    return ESP_GSP_OK;
}

esp_gsp_err_t app_muse_ui_post_camera_captured(app_muse_ui_handle_t handle,
                                               bool ok,
                                               const char *err_msg)
{
    if (!handle) {
        return ESP_GSP_ERR_INVALID_ARG;
    }
    handle->pending_cam_captured_ok = ok;
    snprintf(handle->pending_cam_captured_err, sizeof(handle->pending_cam_captured_err),
             "%s", err_msg ? err_msg : "");
    atomic_store(&handle->cam_captured_dirty, true);
    return ESP_GSP_OK;
}

esp_gsp_err_t app_muse_ui_post_photo_attached(app_muse_ui_handle_t handle, bool attached)
{
    if (!handle) {
        return ESP_GSP_ERR_INVALID_ARG;
    }
    handle->pending_photo_attached = attached;
    atomic_store(&handle->photo_attached_dirty, true);
    return ESP_GSP_OK;
}

esp_gsp_err_t app_muse_ui_push_camera_frame(app_muse_ui_handle_t handle,
                                            const void *rgb565_pixels,
                                            size_t stride_bytes,
                                            esp_gsp_canvas_release_cb_t on_release,
                                            void *release_ctx)
{
    if (!handle || !rgb565_pixels) {
        return ESP_GSP_ERR_INVALID_ARG;
    }
    return esp_gsp_canvas_try_push(handle->ui, GSP_MUSE_BIND_CAM_PREVIEW,
                                   rgb565_pixels, stride_bytes, on_release, release_ctx);
}

esp_gsp_err_t app_muse_ui_stop_camera_canvas(app_muse_ui_handle_t handle)
{
    if (!handle) {
        return ESP_GSP_ERR_INVALID_ARG;
    }
    return esp_gsp_canvas_stop(handle->ui, GSP_MUSE_BIND_CAM_PREVIEW);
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
        .camera_open = handle->camera_open,
        .photo_attached = handle->photo_attached,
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
