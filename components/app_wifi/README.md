# app_wifi

Manages ESP32-S31 Wi-Fi STA connectivity using credentials provisioned in Vibe Mode.

- Uses `WIFI_STORAGE_RAM` so credentials are not duplicated into a second NVS store.
- Retries up to 8 times on disconnect before reporting `APP_WIFI_STATE_FAILED`.
- `app_wifi_is_connected()` is lock-free and safe to call from any task.
- `on_state` callbacks fire on the ESP-IDF default event loop task.
