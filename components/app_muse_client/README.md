# app_muse_client

Asynchronous HTTPS client for Meta's **Muse** Model API (`https://api.meta.ai/v1`).

- Calls `POST /v1/chat/completions` with `muse-spark-1.3` (configurable via `muse_model`).
- Optionally captures ES8311 microphone WAV audio and calls `POST /v1/audio/transcriptions`
  with `muse-voice-transcribe-1.0`, then feeds the transcript into chat completions.
- Maintains a rolling 4-turn conversation history in PSRAM/heap.
- Executes all TLS/HTTP work on a dedicated `muse_worker` FreeRTOS task so the GSP UI
  loop remains responsive.
- Zeroizes the stored Bearer token on `app_muse_client_destroy()`.
