// SPDX-License-Identifier: Apache-2.0
#include "app_wifi.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "mbedtls/platform_util.h"

static const char *TAG = "app_wifi";

#define APP_WIFI_MAX_RETRIES 8

struct app_wifi {
    esp_netif_t *netif;
    esp_event_handler_instance_t wifi_inst;
    esp_event_handler_instance_t ip_inst;
    app_wifi_state_cb_t on_state;
    void *user_ctx;
    atomic_int state;
    int retries;
};

static void publish_state(struct app_wifi *ctx, app_wifi_state_t next)
{
    atomic_store(&ctx->state, (int)next);
    if (ctx->on_state) {
        ctx->on_state(next, ctx->user_ctx);
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t base,
                               int32_t id, void *data)
{
    struct app_wifi *ctx = (struct app_wifi *)arg;
    (void)data;

    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        publish_state(ctx, APP_WIFI_STATE_CONNECTING);
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        if (ctx->retries < APP_WIFI_MAX_RETRIES) {
            ctx->retries++;
            publish_state(ctx, APP_WIFI_STATE_CONNECTING);
            ESP_LOGW(TAG, "Wi-Fi disconnected; retry %d/%d", ctx->retries, APP_WIFI_MAX_RETRIES);
            esp_wifi_connect();
        } else {
            ESP_LOGE(TAG, "Wi-Fi connection failed after %d retries", APP_WIFI_MAX_RETRIES);
            publish_state(ctx, APP_WIFI_STATE_FAILED);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ctx->retries = 0;
        ESP_LOGI(TAG, "Wi-Fi connected and IP acquired");
        publish_state(ctx, APP_WIFI_STATE_CONNECTED);
    }
}

esp_err_t app_wifi_start(const app_wifi_config_t *config, app_wifi_handle_t *out_handle)
{
    if (!config || !config->ssid || !config->ssid[0] || !config->password || !out_handle) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_handle = NULL;

    struct app_wifi *ctx = calloc(1, sizeof(*ctx));
    if (!ctx) {
        return ESP_ERR_NO_MEM;
    }
    ctx->on_state = config->on_state;
    ctx->user_ctx = config->user_ctx;
    atomic_init(&ctx->state, (int)APP_WIFI_STATE_DISCONNECTED);

    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        free(ctx);
        return err;
    }
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        free(ctx);
        return err;
    }

    ctx->netif = esp_netif_create_default_wifi_sta();
    if (!ctx->netif) {
        free(ctx);
        return ESP_ERR_NO_MEM;
    }

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&init_cfg);
    if (err != ESP_OK) {
        esp_netif_destroy_default_wifi(ctx->netif);
        free(ctx);
        return err;
    }

    err = esp_wifi_set_storage(WIFI_STORAGE_RAM);
    if (err == ESP_OK) {
        err = esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                  wifi_event_handler, ctx, &ctx->wifi_inst);
    }
    if (err == ESP_OK) {
        err = esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                  wifi_event_handler, ctx, &ctx->ip_inst);
    }

    wifi_config_t *wifi_cfg = calloc(1, sizeof(*wifi_cfg));
    if (!wifi_cfg) {
        err = ESP_ERR_NO_MEM;
    }
    if (err == ESP_OK) {
        const size_t ssid_len = strlen(config->ssid);
        const size_t pass_len = strlen(config->password);
        memcpy(wifi_cfg->sta.ssid, config->ssid,
               ssid_len < sizeof(wifi_cfg->sta.ssid) ? ssid_len : sizeof(wifi_cfg->sta.ssid));
        memcpy(wifi_cfg->sta.password, config->password,
               pass_len < sizeof(wifi_cfg->sta.password) ? pass_len : sizeof(wifi_cfg->sta.password));
        wifi_cfg->sta.threshold.authmode = pass_len > 0 ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;

        err = esp_wifi_set_mode(WIFI_MODE_STA);
        if (err == ESP_OK) {
            err = esp_wifi_set_config(WIFI_IF_STA, wifi_cfg);
        }
        if (err == ESP_OK) {
            err = esp_wifi_start();
        }
        if (err == ESP_OK) {
            /* Enable modem sleep for battery savings while keeping low-latency connectivity. */
            esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
        }
    }
    if (wifi_cfg) {
        mbedtls_platform_zeroize(wifi_cfg, sizeof(*wifi_cfg));
        free(wifi_cfg);
    }

    if (err != ESP_OK) {
        if (ctx->ip_inst) {
            esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, ctx->ip_inst);
        }
        if (ctx->wifi_inst) {
            esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, ctx->wifi_inst);
        }
        esp_wifi_deinit();
        esp_netif_destroy_default_wifi(ctx->netif);
        free(ctx);
        return err;
    }

    *out_handle = ctx;
    return ESP_OK;
}

bool app_wifi_is_connected(app_wifi_handle_t handle)
{
    if (!handle) {
        return false;
    }
    return atomic_load(&handle->state) == (int)APP_WIFI_STATE_CONNECTED;
}

esp_err_t app_wifi_stop(app_wifi_handle_t *handle)
{
    if (!handle) {
        return ESP_ERR_INVALID_ARG;
    }
    struct app_wifi *ctx = *handle;
    if (!ctx) {
        return ESP_OK;
    }
    if (ctx->ip_inst) {
        esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, ctx->ip_inst);
    }
    if (ctx->wifi_inst) {
        esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, ctx->wifi_inst);
    }
    esp_wifi_stop();
    esp_wifi_deinit();
    if (ctx->netif) {
        esp_netif_destroy_default_wifi(ctx->netif);
    }
    free(ctx);
    *handle = NULL;
    return ESP_OK;
}
