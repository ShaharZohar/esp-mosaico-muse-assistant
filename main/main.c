// SPDX-License-Identifier: Apache-2.0
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app_config.h"
#include "app_display.h"
#include "app_muse_client.h"
#include "app_muse_ui.h"
#include "app_wifi.h"
#include "bsp/esp_mosaico.h"
#include "driver/gpio.h"
#include "esp_iris.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "iris_ota_support.h"
#include "iris_screen_mirror.h"
#include "mbedtls/platform_util.h"
#include "nvs_flash.h"
#include "ui_bundle.h"

static const char *TAG = "muse_assistant";

#define MUSE_RPC_SERVICE_ID   0x5001
#define MUSE_RPC_SET_KEY_ID   1

typedef enum {
    PWR_EVT_SLEEP = 1,
    PWR_EVT_WAKE = 2,
} power_event_t;

/* Composition root retains owned handles, never component internals. */
static struct {
    esp_gsp_handle_t ui;
    app_wifi_handle_t wifi;
    app_muse_client_handle_t client;
    app_muse_ui_handle_t controller;
    QueueHandle_t power_queue;
    char model_buf[65];
} application;

static bool device_wifi_ready(void *user_ctx)
{
    (void)user_ctx;
    return app_wifi_is_connected(application.wifi);
}

static void on_wifi_state(app_wifi_state_t state, void *user_ctx)
{
    (void)user_ctx;
    if (!application.controller) {
        return;
    }
    switch (state) {
    case APP_WIFI_STATE_CONNECTING:
        app_muse_ui_post_status(application.controller, "Wi-Fi...");
        break;
    case APP_WIFI_STATE_CONNECTED:
        app_muse_ui_post_status(application.controller,
                                app_muse_client_has_key(application.client) ? "Ready" : "No Key");
        break;
    case APP_WIFI_STATE_FAILED:
    case APP_WIFI_STATE_DISCONNECTED:
    default:
        app_muse_ui_post_status(application.controller, "Offline");
        break;
    }
}

static void on_muse_phase(app_muse_phase_t phase, void *user_ctx)
{
    (void)user_ctx;
    if (!application.controller) {
        return;
    }
    switch (phase) {
    case APP_MUSE_PHASE_LISTENING:
        app_muse_ui_post_state(application.controller, APP_MUSE_UI_LISTENING,
                               "Listening... tap Stop when done");
        break;
    case APP_MUSE_PHASE_THINKING:
        app_muse_ui_post_state(application.controller, APP_MUSE_UI_THINKING,
                               "Muse is thinking...");
        break;
    case APP_MUSE_PHASE_SPEAKING:
        app_muse_ui_post_state(application.controller, APP_MUSE_UI_SPEAKING,
                               "Muse is speaking...");
        break;
    case APP_MUSE_PHASE_IDLE:
    default:
        app_muse_ui_post_state(application.controller, APP_MUSE_UI_IDLE, "Tap Talk to Muse");
        break;
    }
}

static void on_muse_response(const app_muse_response_t *resp, void *user_ctx)
{
    (void)user_ctx;
    if (!application.controller || !resp) {
        return;
    }
    if (resp->code != APP_MUSE_RESULT_OK) {
        app_muse_ui_post_state(application.controller, APP_MUSE_UI_ERROR, resp->reply);
    }
}

static void ui_start_voice(void *user_ctx)
{
    (void)user_ctx;
    if (app_muse_client_ask_voice(application.client) != ESP_OK) {
        app_muse_ui_post_state(application.controller, APP_MUSE_UI_ERROR,
                               "Muse is busy, please wait");
    }
}

static void ui_stop_voice(void *user_ctx)
{
    (void)user_ctx;
    app_muse_client_stop_listening(application.client);
}

static void ui_clear(void *user_ctx)
{
    (void)user_ctx;
    app_muse_client_clear(application.client);
}

static void ui_volume_change(int volume, void *user_ctx)
{
    (void)user_ctx;
    app_muse_client_set_volume(application.client, volume);
}

static void ui_timeout_change(uint32_t timeout_sec, void *user_ctx)
{
    (void)user_ctx;
    const esp_err_t err = app_config_save_timeout_sec(timeout_sec);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Screen timeout updated to %us", (unsigned)timeout_sec);
    } else {
        ESP_LOGW(TAG, "Failed to save screen timeout (%s)", esp_err_to_name(err));
    }
}

static void ui_sleep_enter(void *user_ctx)
{
    (void)user_ctx;
    if (application.power_queue) {
        const power_event_t ev = PWR_EVT_SLEEP;
        xQueueSend(application.power_queue, &ev, 0);
    }
}

static void wake_display_and_ui(void)
{
    if (app_display_is_sleeping()) {
        app_display_wake();
    }
    if (application.controller) {
        app_muse_ui_wake(application.controller);
    }
}

static void poll_and_post_battery(bool battery_ready)
{
    if (!battery_ready || !application.controller) {
        return;
    }
    bsp_battery_status_t bat = {0};
    if (bsp_battery_read(&bat) == ESP_OK) {
        const bool charging = (bat.current_ma > 0);
        app_muse_ui_post_battery(application.controller, (int)bat.state_of_charge, charging);
        ESP_LOGD(TAG, "Battery: %u%% (%d mV, %d mA)", (unsigned)bat.state_of_charge,
                 (int)bat.voltage_mv, (int)bat.current_ma);
    }
}

static void power_task(void *arg)
{
    (void)arg;
    const int idle_level = (BSP_BUTTON_ACTIVE_LEVEL == 0) ? 1 : 0;
    int prev_ai = idle_level;
    int prev_boot = idle_level;
    power_event_t ev = PWR_EVT_WAKE;

    const bool battery_ready = (bsp_battery_init() == ESP_OK);
    if (battery_ready) {
        poll_and_post_battery(true);
    } else {
        ESP_LOGW(TAG, "BQ27220 battery gauge unavailable");
    }
    unsigned bat_poll_ticks = 0;

    while (true) {
        if (xQueueReceive(application.power_queue, &ev, pdMS_TO_TICKS(30)) == pdTRUE) {
            if (ev == PWR_EVT_SLEEP) {
                /* Allow any in-flight GSP SPI/DMA frame to finish before turning CO5300 off. */
                vTaskDelay(pdMS_TO_TICKS(80));
                app_display_sleep();
            } else if (ev == PWR_EVT_WAKE) {
                wake_display_and_ui();
                poll_and_post_battery(battery_ready);
                bat_poll_ticks = 0;
            }
        }

        const int cur_ai = gpio_get_level(BSP_BUTTON_AI_GPIO);
        const int cur_boot = gpio_get_level(BSP_BUTTON_BOOT_GPIO);

        if (prev_ai == idle_level && cur_ai == BSP_BUTTON_ACTIVE_LEVEL) {
            ESP_LOGI(TAG, "AI button pressed (GPIO %d) -> wake", (int)BSP_BUTTON_AI_GPIO);
            wake_display_and_ui();
            poll_and_post_battery(battery_ready);
            bat_poll_ticks = 0;
        } else if (prev_boot == idle_level && cur_boot == BSP_BUTTON_ACTIVE_LEVEL) {
            ESP_LOGI(TAG, "BOOT button pressed (GPIO %d) -> wake", (int)BSP_BUTTON_BOOT_GPIO);
            wake_display_and_ui();
            poll_and_post_battery(battery_ready);
            bat_poll_ticks = 0;
        }

        prev_ai = cur_ai;
        prev_boot = cur_boot;

        if (battery_ready && !app_display_is_sleeping()) {
            if (++bat_poll_ticks >= 500U) { /* ~15 seconds @ 30 ms poll */
                bat_poll_ticks = 0;
                poll_and_post_battery(true);
            }
        }
    }
}

static void init_ai_button_and_power(void)
{
    const gpio_config_t btn_cfg = {
        .pin_bit_mask = (1ULL << BSP_BUTTON_AI_GPIO) | (1ULL << BSP_BUTTON_BOOT_GPIO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    const esp_err_t gpio_err = gpio_config(&btn_cfg);
    if (gpio_err != ESP_OK) {
        ESP_LOGW(TAG, "Button GPIO config failed (%s)", esp_err_to_name(gpio_err));
    }

    application.power_queue = xQueueCreate(4, sizeof(power_event_t));
    if (application.power_queue) {
        xTaskCreate(power_task, "muse_power", 4096, NULL, 4, NULL);
        ESP_LOGI(TAG, "Button wake polling enabled (AI=GPIO%d, BOOT=GPIO%d)",
                 (int)BSP_BUTTON_AI_GPIO, (int)BSP_BUTTON_BOOT_GPIO);
    }
}

static esp_err_t rpc_set_api_key(const esp_iris_rpc_request_t *request,
                                 uint8_t *response, size_t response_capacity,
                                 size_t *response_size, void *user_ctx)
{
    (void)user_ctx;
    if (!request || !request->payload || request->payload_size == 0 ||
        request->payload_size > 256) {
        return ESP_ERR_INVALID_ARG;
    }
    char *key = calloc(1, request->payload_size + 1);
    if (!key) {
        return ESP_ERR_NO_MEM;
    }
    memcpy(key, request->payload, request->payload_size);
    key[request->payload_size] = '\0';

    esp_err_t err = app_config_save_muse_key(key);
    if (err == ESP_OK && application.client) {
        err = app_muse_client_set_api_key(application.client, key);
    }
    mbedtls_platform_zeroize(key, request->payload_size + 1);
    free(key);

    if (err == ESP_OK && application.controller) {
        const bool wifi_up = app_wifi_is_connected(application.wifi);
        app_muse_ui_post_status(application.controller, wifi_up ? "Ready" : "No Wi-Fi");
        app_muse_ui_post_state(application.controller, APP_MUSE_UI_IDLE, "API key saved");
    }
    if (err == ESP_OK && response && response_size && response_capacity >= 2) {
        memcpy(response, "ok", 2);
        *response_size = 2;
    }
    return err;
}

void app_main(void)
{
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_iris_boot_probe());
    ESP_ERROR_CHECK(nvs_flash_init());
    /* Recovery must remain reachable even if UI or networking fails. */
    iris_ota_support_start();

    const char *initial_status = "No Wi-Fi";
    app_config_wifi_t *wifi_cfg = calloc(1, sizeof(*wifi_cfg));
    if (wifi_cfg) {
        const esp_err_t wifi_err = app_config_load_wifi(wifi_cfg);
        if (wifi_err == ESP_OK) {
            const app_wifi_config_t sta = {
                .ssid = wifi_cfg->ssid,
                .password = wifi_cfg->password,
                .on_state = on_wifi_state,
                .user_ctx = NULL,
            };
            if (app_wifi_start(&sta, &application.wifi) == ESP_OK) {
                initial_status = "Wi-Fi...";
            } else {
                ESP_LOGW(TAG, "Wi-Fi start failed; running offline");
                initial_status = "Offline";
            }
        } else {
            ESP_LOGI(TAG, "Wi-Fi unconfigured in Vibe Mode (%s)", esp_err_to_name(wifi_err));
        }
        mbedtls_platform_zeroize(wifi_cfg, sizeof(*wifi_cfg));
        free(wifi_cfg);
    }

    app_config_muse_t *muse_cfg = calloc(1, sizeof(*muse_cfg));
    bool has_muse_key = false;
    if (muse_cfg) {
        const esp_err_t muse_err = app_config_load_muse(muse_cfg);
        if (muse_err == ESP_OK) {
            has_muse_key = true;
            ESP_LOGI(TAG, "Loaded Meta Muse configuration (model=%s)", muse_cfg->model);
        } else {
            ESP_LOGI(TAG, "Meta Muse key unconfigured (%s)", esp_err_to_name(muse_err));
            snprintf(muse_cfg->model, sizeof(muse_cfg->model), "%s",
                     APP_CONFIG_MUSE_DEFAULT_MODEL);
            snprintf(muse_cfg->base_url, sizeof(muse_cfg->base_url), "%s",
                     APP_CONFIG_MUSE_DEFAULT_BASE_URL);
        }
        snprintf(application.model_buf, sizeof(application.model_buf), "%s", muse_cfg->model);

        const app_muse_client_config_t client_cfg = {
            .api_key = has_muse_key ? muse_cfg->api_key : "",
            .model = muse_cfg->model,
            .base_url = muse_cfg->base_url,
            .wifi_ready = device_wifi_ready,
            .wifi_ctx = NULL,
            .on_response = on_muse_response,
            .response_ctx = NULL,
            .on_phase = on_muse_phase,
            .phase_ctx = NULL,
            .enable_voice = true,
        };
        ESP_ERROR_CHECK(app_muse_client_create(&client_cfg, &application.client));

        mbedtls_platform_zeroize(muse_cfg, sizeof(*muse_cfg));
        free(muse_cfg);
    }

    if (!has_muse_key && application.wifi) {
        initial_status = "No Key";
    }

    esp_gsp_config_t gsp_cfg;
    const esp_err_t bundle_err = ui_bundle_open(&gsp_cfg);
    if (bundle_err != ESP_OK) {
        ESP_LOGE(TAG, "GSP UI unavailable (0x%x); Recovery RPC remains active", bundle_err);
        return;
    }

    esp_gsp_esp_lcd_config_t display;
    const esp_err_t display_err = app_display_init(&display);
    if (display_err != ESP_OK) {
        ESP_LOGE(TAG, "Display unavailable (0x%x); Recovery RPC remains active", display_err);
        return;
    }

    ESP_ERROR_CHECK(iris_screen_mirror_init());
    ESP_ERROR_CHECK(esp_gsp_esp_lcd_start(&gsp_cfg, &display, &application.ui));
    ESP_ERROR_CHECK(iris_screen_mirror_attach(application.ui));

    const app_muse_ui_backend_t ui_backend = {
        .on_start_voice = ui_start_voice,
        .on_stop_voice = ui_stop_voice,
        .on_clear = ui_clear,
        .on_volume_change = ui_volume_change,
        .on_timeout_change = ui_timeout_change,
        .on_sleep_enter = ui_sleep_enter,
        .user_ctx = NULL,
        .initial_volume = app_muse_client_get_volume(application.client),
        .initial_timeout_sec = app_config_load_timeout_sec(),
        .initial_status = initial_status,
        .model_label = application.model_buf,
    };
    ESP_ERROR_CHECK(app_muse_ui_create(application.ui, &ui_backend, &application.controller));
    init_ai_button_and_power();
    ESP_ERROR_CHECK_WITHOUT_ABORT(
        esp_iris_rpc_register(MUSE_RPC_SERVICE_ID, MUSE_RPC_SET_KEY_ID, rpc_set_api_key, NULL));
    ESP_LOGI(TAG, "ESP-Mosaico Meta Muse Bot ready");
}
