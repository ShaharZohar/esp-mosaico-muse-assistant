// SPDX-License-Identifier: Apache-2.0
#include "app_config.h"

#include <stdbool.h>
#include <string.h>

#include "mbedtls/platform_util.h"
#include "mosaico_shared.h"
#include "nvs.h"

static bool password_valid(const char *password)
{
    const size_t length = strlen(password);
    if (length == 0) {
        return true; /* A saved empty password represents an open network. */
    }
    if (length < 8 || length > 64) {
        return false;
    }
    for (size_t i = 0; i < length; ++i) {
        const unsigned char c = (unsigned char)password[i];
        if (length == 64) {
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                  (c >= 'A' && c <= 'F'))) {
                return false;
            }
        } else if (c < 0x20 || c > 0x7e) {
            return false;
        }
    }
    return true;
}

static bool ascii_token_valid(const char *value)
{
    const size_t length = strlen(value);
    if (length == 0) {
        return false;
    }
    for (size_t i = 0; i < length; ++i) {
        const unsigned char c = (unsigned char)value[i];
        if (c < 0x21 || c > 0x7e) {
            return false;
        }
    }
    return true;
}

esp_err_t app_config_load_wifi(app_config_wifi_t *out)
{
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    mbedtls_platform_zeroize(out, sizeof(*out));
    esp_err_t err = mosaico_shared_get("wifi_ssid", out->ssid, sizeof(out->ssid));
    if (err == ESP_OK) {
        err = mosaico_shared_get("wifi_password", out->password, sizeof(out->password));
    }
    if (err == ESP_OK && (!out->ssid[0] || !password_valid(out->password))) {
        err = ESP_ERR_INVALID_ARG;
    }
    if (err != ESP_OK) {
        /* Never expose a partial pair or retain credentials from a prior read. */
        mbedtls_platform_zeroize(out, sizeof(*out));
    }
    return err;
}

static esp_err_t load_local_muse_key(char *out, size_t capacity)
{
    nvs_handle_t nvs = 0;
    esp_err_t err = nvs_open("muse_app", NVS_READONLY, &nvs);
    if (err != ESP_OK) {
        return err;
    }
    size_t len = capacity;
    err = nvs_get_str(nvs, "api_key", out, &len);
    nvs_close(nvs);
    return err;
}

esp_err_t app_config_save_muse_key(const char *api_key)
{
    if (!api_key || !ascii_token_valid(api_key) || strlen(api_key) > 256) {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t nvs = 0;
    esp_err_t err = nvs_open("muse_app", NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(nvs, "api_key", api_key);
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);
    return err;
}

uint32_t app_config_load_timeout_sec(void)
{
    nvs_handle_t nvs = 0;
    if (nvs_open("muse_app", NVS_READONLY, &nvs) != ESP_OK) {
        return 60U;
    }
    uint32_t val = 60U;
    if (nvs_get_u32(nvs, "timeout_sec", &val) != ESP_OK) {
        val = 60U;
    }
    nvs_close(nvs);
    return val;
}

esp_err_t app_config_save_timeout_sec(uint32_t timeout_sec)
{
    nvs_handle_t nvs = 0;
    esp_err_t err = nvs_open("muse_app", NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_u32(nvs, "timeout_sec", timeout_sec);
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);
    return err;
}

esp_err_t app_config_load_muse(app_config_muse_t *out)
{
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    mbedtls_platform_zeroize(out, sizeof(*out));

    esp_err_t err = mosaico_shared_get("muse_api_key", out->api_key, sizeof(out->api_key));
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = load_local_muse_key(out->api_key, sizeof(out->api_key));
    }
    if (err != ESP_OK) {
        mbedtls_platform_zeroize(out, sizeof(*out));
        return err;
    }
    if (!ascii_token_valid(out->api_key)) {
        mbedtls_platform_zeroize(out, sizeof(*out));
        return ESP_ERR_INVALID_ARG;
    }

    err = mosaico_shared_get("muse_model", out->model, sizeof(out->model));
    if (err == ESP_ERR_NVS_NOT_FOUND || (err == ESP_OK && !out->model[0])) {
        strncpy(out->model, APP_CONFIG_MUSE_DEFAULT_MODEL, sizeof(out->model) - 1);
        out->model[sizeof(out->model) - 1] = '\0';
    } else if (err != ESP_OK || !ascii_token_valid(out->model)) {
        mbedtls_platform_zeroize(out, sizeof(*out));
        return (err == ESP_OK) ? ESP_ERR_INVALID_ARG : err;
    }

    err = mosaico_shared_get("muse_base_url", out->base_url, sizeof(out->base_url));
    if (err == ESP_ERR_NVS_NOT_FOUND || (err == ESP_OK && !out->base_url[0])) {
        strncpy(out->base_url, APP_CONFIG_MUSE_DEFAULT_BASE_URL, sizeof(out->base_url) - 1);
        out->base_url[sizeof(out->base_url) - 1] = '\0';
    } else if (err != ESP_OK || !ascii_token_valid(out->base_url)) {
        mbedtls_platform_zeroize(out, sizeof(*out));
        return (err == ESP_OK) ? ESP_ERR_INVALID_ARG : err;
    }

    /* Strip a single trailing slash so callers can append /chat/completions cleanly. */
    const size_t url_len = strlen(out->base_url);
    if (url_len > 1 && out->base_url[url_len - 1] == '/') {
        out->base_url[url_len - 1] = '\0';
    }

    return ESP_OK;
}
