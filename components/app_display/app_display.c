// SPDX-License-Identifier: Apache-2.0

#include "app_display.h"

#include <stdatomic.h>

#include "bsp/esp_mosaico.h"
#include "esp_check.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#define CO5300_QSPI_CMD(cmd) ((0x02 << 24) | (((cmd) & 0xFF) << 8))
#define CO5300_CMD_SLPIN     0x10
#define CO5300_CMD_SLPOUT    0x11

static const char *TAG = "gsp_board";
static esp_lcd_panel_handle_t s_panel = NULL;
static esp_lcd_panel_io_handle_t s_panel_io = NULL;
static atomic_bool s_display_sleeping = false;

static esp_err_t board_display_init(esp_display_present_target_config_t *out_target)
{
    ESP_RETURN_ON_FALSE(out_target != NULL, ESP_ERR_INVALID_ARG, TAG,
                        "present target is null");

    const bsp_display_config_t config = BSP_DISPLAY_DEFAULT_CONFIG();
    esp_lcd_panel_handle_t panel = NULL;
    ESP_RETURN_ON_ERROR(bsp_display_new(&config, &panel), TAG,
                        "initialize CO5300");
    ESP_RETURN_ON_FALSE(panel != NULL && bsp_display_get_panel_io() != NULL,
                        ESP_ERR_INVALID_STATE, TAG, "panel/io missing");
    s_panel = panel;
    s_panel_io = bsp_display_get_panel_io();

    *out_target = (esp_display_present_target_config_t) {
        .hw = {
            .panel = panel,
            .io = bsp_display_get_panel_io(),
            .panel_type = ESP_DISPLAY_PRESENT_PANEL_IO,
            .input_pixel_format = ESP_DISPLAY_PRESENT_PIXEL_FORMAT_RGB565,
            .rotation = ESP_DISPLAY_PRESENT_ROTATE_0,
            .swap_bytes = true,
#if CONFIG_BSP_CO5300_ENABLE_TE
            .te_enabled = true,
            .te_sync = {
                .gpio_num = BSP_LCD_TE,
                .bus_freq_hz = BSP_LCD_PIXEL_CLOCK_HZ,
                .data_lines = BSP_LCD_DATA_WIDTH,
            },
#endif
        },
        .fb = {
            .mode = ESP_DISPLAY_PRESENT_MODE_AUTO,
        },
    };
    const char *te_mode = "off";
    int te_gpio = -1;
#if CONFIG_BSP_CO5300_ENABLE_TE
    te_mode = "on";
    te_gpio = BSP_LCD_TE;
#endif
    ESP_LOGI(TAG, "GSP present target %dx%d RGB565 TE=%s GPIO=%d",
             BSP_LCD_H_RES, BSP_LCD_V_RES, te_mode, te_gpio);
    return ESP_OK;
}

static esp_err_t board_touch_init(esp_lcd_touch_handle_t *out_touch)
{
    ESP_RETURN_ON_FALSE(out_touch != NULL, ESP_ERR_INVALID_ARG, TAG,
                        "touch output is null");
    const esp_err_t err = bsp_touch_new(BSP_LCD_ROTATION_DEFAULT, out_touch);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "touch unavailable (%s); continuing without it",
                 esp_err_to_name(err));
        *out_touch = NULL;
        return ESP_OK;
    }
    return ESP_OK;
}

esp_err_t app_display_init(esp_gsp_esp_lcd_config_t *out_config)
{
    ESP_RETURN_ON_FALSE(out_config != NULL, ESP_ERR_INVALID_ARG, TAG, "output is null");
    esp_gsp_esp_lcd_config_t config = ESP_GSP_ESP_LCD_CONFIG_INIT();
    /* CO5300 QSPI requires both the X origin and width in multiples of 4 pixels.
     * GSP defaults to no expansion; the BSP rounder only covers LVGL. */
    config.render_alignment = (esp_display_present_render_alignment_t) {
        .x_pixels = 4,
        .width_pixels = 4,
    };
    ESP_RETURN_ON_ERROR(board_display_init(&config.display), TAG, "display initialization");
    ESP_RETURN_ON_ERROR(board_touch_init(&config.touch), TAG, "touch initialization");
    atomic_store(&s_display_sleeping, false);
    *out_config = config;
    return ESP_OK;
}

esp_err_t app_display_sleep(void)
{
    if (atomic_load(&s_display_sleeping)) {
        return ESP_OK;
    }
    ESP_RETURN_ON_FALSE(s_panel != NULL && s_panel_io != NULL,
                        ESP_ERR_INVALID_STATE, TAG, "display not initialized");

    /* Use Display Off + Sleep In (without Deep Standby/DSTBON) so the CO5300
     * powers down the AMOLED emitters while preserving GRAM and panel config.
     * Avoids the BSP handoff-init reset path that omits SLPOUT on wake. */
    (void)bsp_display_brightness_set(0);
    esp_err_t err = esp_lcd_panel_disp_on_off(s_panel, false);
    if (err == ESP_OK) {
        err = esp_lcd_panel_io_tx_param(s_panel_io, CO5300_QSPI_CMD(CO5300_CMD_SLPIN), NULL, 0);
    }
    if (err == ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(120));
        atomic_store(&s_display_sleeping, true);
        ESP_LOGI(TAG, "Display entered battery-saver sleep (DISPOFF + SLPIN)");
    }
    return err;
}

esp_err_t app_display_wake(void)
{
    if (!atomic_load(&s_display_sleeping)) {
        return ESP_OK;
    }
    ESP_RETURN_ON_FALSE(s_panel != NULL && s_panel_io != NULL,
                        ESP_ERR_INVALID_STATE, TAG, "display not initialized");

    esp_err_t err = esp_lcd_panel_io_tx_param(s_panel_io, CO5300_QSPI_CMD(CO5300_CMD_SLPOUT),
                                              NULL, 0);
    if (err == ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(120));
        err = esp_lcd_panel_disp_on_off(s_panel, true);
    }
    if (err == ESP_OK) {
        (void)bsp_display_brightness_set(80);
        atomic_store(&s_display_sleeping, false);
        ESP_LOGI(TAG, "Display woke from battery-saver sleep (SLPOUT + DISPON)");
    }
    return err;
}

bool app_display_is_sleeping(void)
{
    return atomic_load(&s_display_sleeping);
}
