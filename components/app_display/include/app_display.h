// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "esp_err.h"
#include "esp_gsp_esp_lcd.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Initialize the BSP display and optional touch; fill non-NULL out_config.
 * Call once at boot before GSP; hardware ownership and timing: ../README.md.
 * Returns ESP_OK or an initialization error; output unchanged on failure. */
esp_err_t app_display_init(esp_gsp_esp_lcd_config_t *out_config);

/* Put CO5300 OLED into low-power blank sleep (Display OFF + Sleep IN). Idempotent. */
esp_err_t app_display_sleep(void);

/* Wake CO5300 OLED from sleep (Sleep OUT + Display ON) and restore brightness. Idempotent. */
esp_err_t app_display_wake(void);

/* Return true while the display is in low-power sleep. Thread-safe. */
bool app_display_is_sleeping(void);

#ifdef __cplusplus
}
#endif
