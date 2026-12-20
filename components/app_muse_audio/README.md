# app_muse_audio

Captures 16 kHz, 16-bit mono PCM audio from the ESP-Mosaico ES8311 MEMS microphone
into a PSRAM-backed RIFF/WAVE buffer (1..5 s) for Meta Muse voice transcription.

- Not thread-safe: invoke `app_muse_audio_record_wav()` from a single worker task.
- Returns `ESP_ERR_NOT_FOUND` cleanly if microphone initialization fails so the UI
  can continue in touch/quick-prompt mode.
