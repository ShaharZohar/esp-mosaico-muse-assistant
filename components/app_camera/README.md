# `app_camera`

Manages the ESP-Mosaico left-slot DVP camera subboard (OV3640 / SC101IOT) via
`mosaico_module_camera`, hardware PPA rotation/cropping/mirroring, optional
GPIO34 flash LED control, and `esp_new_jpeg` RGB565 → JPEG still encoding.

- **Ownership:** Single internal FreeRTOS task (`app_cam`) owns all camera and PPA
  operations; preview frames (`280×280` RGB565) are double-buffered in PSRAM and
  borrowed by GSP until released via `on_release`.
- **Power:** Keeps the sensor in PWDN sleep when the viewfinder is closed and
  releases the slot if disabled in Settings.
- **Dependencies:** `mosaico_module_camera`, `esp_driver_ppa`, `esp_new_jpeg`.
