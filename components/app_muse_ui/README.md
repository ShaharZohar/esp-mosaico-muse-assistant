# app_muse_ui

Portable C UI controller and 480×480 R60-safe dark AMOLED GSP scene for the
ESP-Mosaico Meta Muse Assistant. Runs identically on ESP32-S31 and the PC `sim_bridge`.

- Keeps all interactive controls and text clear of the physical R60 corner arcs.
- Uses an injected `app_muse_ui_backend_t` vtable so networking/audio stay outside the UI.
- Drains asynchronous `app_muse_ui_post_status()` and `app_muse_ui_post_reply()` updates
  on the GSP timer tick so worker tasks never mutate GSP widgets from another thread.
