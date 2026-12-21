// SPDX-License-Identifier: Apache-2.0
#include "app_muse_client.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app_muse_audio.h"
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_websocket_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"
#include "mbedtls/platform_util.h"

static const char *TAG = "app_muse_client";

#define MUSE_WORKER_STACK_BYTES   8192
#define MUSE_WORKER_PRIO          5
#define MUSE_QUEUE_LEN            4
#define MUSE_HTTP_TIMEOUT_MS      30000
#define MUSE_VOICE_TTS_TIMEOUT_MS 18000
#define MUSE_RESP_BUF_BYTES       (16 * 1024)
#define MUSE_WS_RX_BUF_BYTES      (128 * 1024)
#define MUSE_PCM_DEC_BUF_BYTES    (96 * 1024)
#define MUSE_PCM_PLAY_BUF_BYTES   (1536 * 1024) /* 1.5 MB PSRAM ~= 32s of 24 kHz mono PCM */
#define MUSE_IMAGE_URI_CAP        (360 * 1024)  /* data:image/jpeg;base64,... for up to 256 KB JPEG */
#define MUSE_MAX_PROMPT_LEN       256
#define MUSE_MAX_REPLY_LEN        512
#define MUSE_HISTORY_TURNS        4
#define MUSE_TRANSCRIBE_MODEL     "muse-voice-transcribe-1.0"
#define MUSE_REALTIME_VOICE_MODEL "muse-realtime-voice-1.0"
#define MUSE_REALTIME_VOICE_URL   "wss://api.meta.ai/v1/voice/realtime"
#define MUSE_MULTIPART_BOUNDARY   "----EspMosaicoMuseBoundary7a3f"

static const char *MUSE_SYSTEM_PROMPT =
    "You are Muse by Meta on an ESP-Mosaico pocket assistant with an optional camera. "
    "Always reply in the exact same language the user used (including English or Hebrew). "
    "When an image is attached, describe or answer questions about it accurately. "
    "Answer clearly and warmly in 1 to 2 short sentences without markdown.";

typedef enum {
    MUSE_JOB_TEXT = 0,
    MUSE_JOB_VOICE,
    MUSE_JOB_CLEAR,
    MUSE_JOB_STOP,
} muse_job_type_t;

typedef struct {
    muse_job_type_t type;
    char prompt[MUSE_MAX_PROMPT_LEN];
} muse_job_t;

typedef struct {
    char user[MUSE_MAX_PROMPT_LEN];
    char assistant[MUSE_MAX_REPLY_LEN];
} muse_turn_t;

typedef struct {
    char *buf;
    size_t cap;
    size_t len;
} http_accum_t;

typedef struct {
    struct app_muse_client *client;
    esp_websocket_client_handle_t ws;
    SemaphoreHandle_t done_sem;
    const char *text_to_speak;
    char *rx_buf;
    size_t rx_len;
    uint8_t *pcm_buf;
    uint8_t *play_buf;
    size_t play_len;
    bool response_sent;
    bool finished;
} tts_ws_session_t;

struct app_muse_client {
    char api_key[257];
    char auth_header[272];
    char model[65];
    char base_url[129];
    char url_buf[192];
    char prompt_scratch[MUSE_MAX_PROMPT_LEN];
    char reply_scratch[MUSE_MAX_REPLY_LEN];

    app_muse_wifi_ready_fn_t wifi_ready;
    void *wifi_ctx;
    app_muse_response_cb_t on_response;
    void *response_ctx;
    app_muse_phase_cb_t on_phase;
    void *phase_ctx;
    void (*on_image_cleared)(void *user_ctx);
    void *image_cleared_ctx;

    app_muse_audio_handle_t audio;
    atomic_bool stop_recording;
    atomic_bool keep_photo;
    QueueHandle_t queue;
    TaskHandle_t task;

    SemaphoreHandle_t image_lock;
    char *image_data_uri;
    bool has_image;

    char *http_buf;
    char *ws_rx_buf;
    uint8_t *pcm_dec_buf;
    uint8_t *pcm_play_buf;
    muse_turn_t history[MUSE_HISTORY_TURNS];
    size_t history_count;
};

static esp_err_t http_event_handler(esp_http_client_event_t *evt)
{
    http_accum_t *acc = (http_accum_t *)evt->user_data;
    if (!acc || !acc->buf) {
        return ESP_OK;
    }
    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->data && evt->data_len > 0) {
        const size_t avail = (acc->cap > acc->len + 1) ? (acc->cap - acc->len - 1) : 0;
        const size_t to_copy = ((size_t)evt->data_len < avail) ? (size_t)evt->data_len : avail;
        if (to_copy > 0) {
            memcpy(acc->buf + acc->len, evt->data, to_copy);
            acc->len += to_copy;
            acc->buf[acc->len] = '\0';
        }
    }
    return ESP_OK;
}

static void emit_phase(struct app_muse_client *ctx, app_muse_phase_t phase)
{
    if (ctx && ctx->on_phase) {
        ctx->on_phase(phase, ctx->phase_ctx);
    }
}

static void emit_response(struct app_muse_client *ctx, app_muse_result_code_t code,
                          int http_status, const char *prompt, const char *reply)
{
    if (!ctx->on_response) {
        return;
    }
    const app_muse_response_t resp = {
        .code = code,
        .http_status = http_status,
        .prompt = prompt ? prompt : "",
        .reply = reply ? reply : "",
    };
    ctx->on_response(&resp, ctx->response_ctx);
}

static void push_history(struct app_muse_client *ctx, const char *user, const char *assistant)
{
    if (ctx->history_count == MUSE_HISTORY_TURNS) {
        memmove(&ctx->history[0], &ctx->history[1],
                sizeof(ctx->history[0]) * (MUSE_HISTORY_TURNS - 1));
        ctx->history_count = MUSE_HISTORY_TURNS - 1;
    }
    muse_turn_t *slot = &ctx->history[ctx->history_count++];
    snprintf(slot->user, sizeof(slot->user), "%s", user);
    snprintf(slot->assistant, sizeof(slot->assistant), "%s", assistant);
}

static char *build_chat_payload(struct app_muse_client *ctx, const char *prompt,
                                bool *out_included_image)
{
    if (out_included_image) {
        *out_included_image = false;
    }
    cJSON *root = cJSON_CreateObject();
    cJSON *messages = cJSON_CreateArray();
    if (!root || !messages) {
        cJSON_Delete(root);
        cJSON_Delete(messages);
        return NULL;
    }

    cJSON_AddStringToObject(root, "model", ctx->model);
    cJSON_AddStringToObject(root, "reasoning_effort", "low");
    cJSON_AddNumberToObject(root, "max_tokens", 1024);
    cJSON_AddItemToObject(root, "messages", messages);

    cJSON *sys_msg = cJSON_CreateObject();
    cJSON_AddStringToObject(sys_msg, "role", "system");
    cJSON_AddStringToObject(sys_msg, "content", MUSE_SYSTEM_PROMPT);
    cJSON_AddItemToArray(messages, sys_msg);

    for (size_t i = 0; i < ctx->history_count; ++i) {
        cJSON *u = cJSON_CreateObject();
        cJSON_AddStringToObject(u, "role", "user");
        cJSON_AddStringToObject(u, "content", ctx->history[i].user);
        cJSON_AddItemToArray(messages, u);

        cJSON *a = cJSON_CreateObject();
        cJSON_AddStringToObject(a, "role", "assistant");
        cJSON_AddStringToObject(a, "content", ctx->history[i].assistant);
        cJSON_AddItemToArray(messages, a);
    }

    cJSON *cur = cJSON_CreateObject();
    cJSON_AddStringToObject(cur, "role", "user");

    bool attached = false;
    if (ctx->image_lock && xSemaphoreTake(ctx->image_lock, pdMS_TO_TICKS(500)) == pdTRUE) {
        if (ctx->has_image && ctx->image_data_uri && ctx->image_data_uri[0]) {
            cJSON *parts = cJSON_CreateArray();
            cJSON *text_part = cJSON_CreateObject();
            cJSON *img_part = cJSON_CreateObject();
            cJSON *img_url = cJSON_CreateObject();
            if (parts && text_part && img_part && img_url) {
                cJSON_AddStringToObject(text_part, "type", "text");
                cJSON_AddStringToObject(text_part, "text", prompt);
                cJSON_AddItemToArray(parts, text_part);

                cJSON_AddStringToObject(img_url, "url", ctx->image_data_uri);
                cJSON_AddStringToObject(img_part, "type", "image_url");
                cJSON_AddItemToObject(img_part, "image_url", img_url);
                cJSON_AddItemToArray(parts, img_part);

                cJSON_AddItemToObject(cur, "content", parts);
                attached = true;
            } else {
                cJSON_Delete(parts);
                cJSON_Delete(text_part);
                cJSON_Delete(img_part);
                cJSON_Delete(img_url);
            }
        }
        xSemaphoreGive(ctx->image_lock);
    }
    if (!attached) {
        cJSON_AddStringToObject(cur, "content", prompt);
    }
    if (out_included_image) {
        *out_included_image = attached;
    }
    cJSON_AddItemToArray(messages, cur);

    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return body;
}

static bool extract_chat_reply(const char *json_str, char *out, size_t out_cap)
{
    cJSON *root = cJSON_Parse(json_str);
    if (!root) {
        return false;
    }
    bool ok = false;
    const cJSON *choices = cJSON_GetObjectItemCaseSensitive(root, "choices");
    if (cJSON_IsArray(choices) && cJSON_GetArraySize(choices) > 0) {
        const cJSON *first = cJSON_GetArrayItem(choices, 0);
        const cJSON *msg = cJSON_GetObjectItemCaseSensitive(first, "message");
        const cJSON *content = cJSON_GetObjectItemCaseSensitive(msg, "content");
        if (cJSON_IsString(content) && content->valuestring && content->valuestring[0]) {
            snprintf(out, out_cap, "%s", content->valuestring);
            ok = true;
        }
    }
    cJSON_Delete(root);
    return ok;
}

static bool extract_transcription_text(const char *json_str, char *out, size_t out_cap)
{
    cJSON *root = cJSON_Parse(json_str);
    if (!root) {
        return false;
    }
    bool ok = false;
    const cJSON *text = cJSON_GetObjectItemCaseSensitive(root, "text");
    if (!cJSON_IsString(text)) {
        text = cJSON_GetObjectItemCaseSensitive(root, "transcript");
    }
    if (!cJSON_IsString(text)) {
        const cJSON *results = cJSON_GetObjectItemCaseSensitive(root, "results");
        if (cJSON_IsArray(results) && cJSON_GetArraySize(results) > 0) {
            const cJSON *first = cJSON_GetArrayItem(results, 0);
            text = cJSON_GetObjectItemCaseSensitive(first, "transcript");
            if (!cJSON_IsString(text)) {
                text = cJSON_GetObjectItemCaseSensitive(first, "text");
            }
        }
    }
    if (cJSON_IsString(text) && text->valuestring && text->valuestring[0]) {
        snprintf(out, out_cap, "%s", text->valuestring);
        ok = true;
    }
    cJSON_Delete(root);
    return ok;
}

static char *build_tts_handshake(const struct app_muse_client *ctx, const char *text)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *auth = cJSON_CreateObject();
    cJSON *session = cJSON_CreateObject();
    cJSON *audio = cJSON_CreateObject();
    cJSON *output = cJSON_CreateObject();
    cJSON *fmt = cJSON_CreateObject();
    if (!root || !auth || !session || !audio || !output || !fmt) {
        cJSON_Delete(root);
        cJSON_Delete(auth);
        cJSON_Delete(session);
        cJSON_Delete(audio);
        cJSON_Delete(output);
        cJSON_Delete(fmt);
        return NULL;
    }

    const size_t instr_cap = strlen(text) + 140;
    char *instr = malloc(instr_cap);
    if (!instr) {
        cJSON_Delete(root);
        cJSON_Delete(auth);
        cJSON_Delete(session);
        cJSON_Delete(audio);
        cJSON_Delete(output);
        cJSON_Delete(fmt);
        return NULL;
    }
    snprintf(instr, instr_cap,
             "You are a text-to-speech voice. Immediately read this exact text aloud "
             "in its original language and say nothing else: %s",
             text);

    cJSON_AddStringToObject(root, "model", MUSE_REALTIME_VOICE_MODEL);
    cJSON_AddStringToObject(auth, "access_token", ctx->api_key);
    cJSON_AddItemToObject(root, "authorization", auth);

    cJSON_AddStringToObject(fmt, "type", "audio/pcm");
    cJSON_AddNumberToObject(fmt, "rate", APP_MUSE_AUDIO_SAMPLE_RATE);
    cJSON_AddItemToObject(output, "format", fmt);
    cJSON_AddItemToObject(audio, "output", output);
    cJSON_AddStringToObject(session, "instructions", instr);
    cJSON_AddItemToObject(session, "audio", audio);
    cJSON_AddItemToObject(root, "session", session);

    free(instr);
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return json;
}

static void handle_tts_ws_message(tts_ws_session_t *s, const char *json_str)
{
    cJSON *root = cJSON_Parse(json_str);
    if (!root) {
        return;
    }
    const cJSON *type = cJSON_GetObjectItemCaseSensitive(root, "type");
    if (!cJSON_IsString(type) || !type->valuestring) {
        cJSON_Delete(root);
        return;
    }

    if (strcmp(type->valuestring, "session.created") == 0 && !s->response_sent) {
        s->response_sent = true;
        static const char *req =
            "{\"type\":\"response.create\",\"message\":{\"type\":\"response.create\"}}";
        esp_websocket_client_send_text(s->ws, req, (int)strlen(req), pdMS_TO_TICKS(3000));
    } else if (strcmp(type->valuestring, "response.output_audio.delta") == 0) {
        const cJSON *msg = cJSON_GetObjectItemCaseSensitive(root, "message");
        const cJSON *delta = cJSON_GetObjectItemCaseSensitive(msg, "delta");
        if (cJSON_IsString(delta) && delta->valuestring && delta->valuestring[0]) {
            size_t out_len = 0;
            const int rc = mbedtls_base64_decode(
                s->pcm_buf, MUSE_PCM_DEC_BUF_BYTES, &out_len,
                (const unsigned char *)delta->valuestring, strlen(delta->valuestring));
            if (rc == 0 && out_len > 0) {
                const size_t avail = MUSE_PCM_PLAY_BUF_BYTES - s->play_len;
                const size_t copy_len = (out_len < avail) ? out_len : avail;
                if (copy_len > 0) {
                    memcpy(s->play_buf + s->play_len, s->pcm_buf, copy_len);
                    s->play_len += copy_len;
                }
            }
        }
    } else if (strcmp(type->valuestring, "response.done") == 0 ||
               strcmp(type->valuestring, "error") == 0) {
        if (strcmp(type->valuestring, "error") == 0) {
            ESP_LOGW(TAG, "Muse realtime voice returned error");
        }
        s->finished = true;
        xSemaphoreGive(s->done_sem);
    }

    cJSON_Delete(root);
}

static void tts_ws_event_handler(void *arg, esp_event_base_t base,
                                 int32_t event_id, void *event_data)
{
    (void)base;
    tts_ws_session_t *s = (tts_ws_session_t *)arg;
    const esp_websocket_event_data_t *data = (const esp_websocket_event_data_t *)event_data;

    switch (event_id) {
    case WEBSOCKET_EVENT_CONNECTED: {
        char *hs = build_tts_handshake(s->client, s->text_to_speak);
        if (hs) {
            esp_websocket_client_send_text(s->ws, hs, (int)strlen(hs), pdMS_TO_TICKS(3000));
            mbedtls_platform_zeroize(hs, strlen(hs));
            free(hs);
        } else {
            s->finished = true;
            xSemaphoreGive(s->done_sem);
        }
        break;
    }
    case WEBSOCKET_EVENT_DATA:
        if (data && data->op_code == 0x01 && data->data_ptr && data->data_len > 0) {
            if (data->payload_offset == 0) {
                s->rx_len = 0;
            }
            if (s->rx_len + (size_t)data->data_len + 1 <= MUSE_WS_RX_BUF_BYTES) {
                memcpy(s->rx_buf + s->rx_len, data->data_ptr, (size_t)data->data_len);
                s->rx_len += (size_t)data->data_len;
                s->rx_buf[s->rx_len] = '\0';
            }
            if (data->payload_offset + data->data_len >= data->payload_len && data->fin) {
                handle_tts_ws_message(s, s->rx_buf);
                s->rx_len = 0;
            }
        }
        break;
    case WEBSOCKET_EVENT_ERROR:
    case WEBSOCKET_EVENT_DISCONNECTED:
    case WEBSOCKET_EVENT_CLOSED:
        if (!s->finished) {
            s->finished = true;
            xSemaphoreGive(s->done_sem);
        }
        break;
    default:
        break;
    }
}

static void speak_via_realtime_voice(struct app_muse_client *ctx, const char *text)
{
    if (!ctx || !text || !text[0] || !app_muse_audio_has_speaker(ctx->audio) ||
        !ctx->ws_rx_buf || !ctx->pcm_dec_buf || !ctx->pcm_play_buf) {
        return;
    }

    tts_ws_session_t *session = calloc(1, sizeof(*session));
    if (!session) {
        return;
    }
    session->done_sem = xSemaphoreCreateBinary();
    if (!session->done_sem) {
        free(session);
        return;
    }
    session->client = ctx;
    session->text_to_speak = text;
    session->rx_buf = ctx->ws_rx_buf;
    session->pcm_buf = ctx->pcm_dec_buf;
    session->play_buf = ctx->pcm_play_buf;
    session->play_len = 0;

    const esp_websocket_client_config_t ws_cfg = {
        .uri = MUSE_REALTIME_VOICE_URL,
        .buffer_size = 16384,
        .task_stack = 6144,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .network_timeout_ms = 8000,
        .disable_auto_reconnect = true,
    };

    session->ws = esp_websocket_client_init(&ws_cfg);
    if (session->ws) {
        esp_websocket_register_events(session->ws, WEBSOCKET_EVENT_ANY,
                                      tts_ws_event_handler, session);
        if (esp_websocket_client_start(session->ws) == ESP_OK) {
            xSemaphoreTake(session->done_sem, pdMS_TO_TICKS(MUSE_VOICE_TTS_TIMEOUT_MS));
        }
        esp_websocket_client_close(session->ws, pdMS_TO_TICKS(1000));
        esp_websocket_client_destroy(session->ws);
    }

    const size_t total_pcm = session->play_len;
    vSemaphoreDelete(session->done_sem);
    free(session);

    /* Play the entire contiguous PCM buffer without network jitter or DMA underruns. */
    if (total_pcm > 0) {
        ESP_LOGI(TAG, "Playing %u bytes of buffered Muse voice audio", (unsigned)total_pcm);
        emit_phase(ctx, APP_MUSE_PHASE_SPEAKING);
        app_muse_audio_play_pcm(ctx->audio, ctx->pcm_play_buf, total_pcm);
    }
    emit_phase(ctx, APP_MUSE_PHASE_IDLE);
}

static void run_chat_request(struct app_muse_client *ctx, const char *prompt)
{
    if (!ctx->api_key[0]) {
        emit_response(ctx, APP_MUSE_RESULT_NO_API_KEY, 0, prompt,
                      "Set muse_api_key in Vibe Mode > Settings > Shared info.");
        return;
    }
    if (ctx->wifi_ready && !ctx->wifi_ready(ctx->wifi_ctx)) {
        emit_response(ctx, APP_MUSE_RESULT_NO_WIFI, 0, prompt,
                      "Wi-Fi offline. Configure Wi-Fi in Vibe Mode settings.");
        return;
    }

    bool included_image = false;
    char *payload = build_chat_payload(ctx, prompt, &included_image);
    if (!payload) {
        emit_response(ctx, APP_MUSE_RESULT_PARSE_ERR, 0, prompt,
                      "Out of memory building Muse request.");
        return;
    }
    if (included_image) {
        ESP_LOGI(TAG, "Sending multimodal chat request (%u bytes JSON)", (unsigned)strlen(payload));
    }

    snprintf(ctx->url_buf, sizeof(ctx->url_buf), "%s/chat/completions", ctx->base_url);
    ctx->http_buf[0] = '\0';
    http_accum_t acc = {
        .buf = ctx->http_buf,
        .cap = MUSE_RESP_BUF_BYTES,
        .len = 0,
    };

    esp_http_client_config_t cfg = {
        .url = ctx->url_buf,
        .method = HTTP_METHOD_POST,
        .timeout_ms = MUSE_HTTP_TIMEOUT_MS,
        .event_handler = http_event_handler,
        .user_data = &acc,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };

    esp_http_client_handle_t http = esp_http_client_init(&cfg);
    if (!http) {
        free(payload);
        emit_response(ctx, APP_MUSE_RESULT_HTTP_ERR, 0, prompt,
                      "Failed to initialize HTTPS client.");
        return;
    }

    esp_http_client_set_header(http, "Authorization", ctx->auth_header);
    esp_http_client_set_header(http, "Content-Type", "application/json");
    esp_http_client_set_post_field(http, payload, (int)strlen(payload));

    const esp_err_t err = esp_http_client_perform(http);
    const int status = esp_http_client_get_status_code(http);
    esp_http_client_cleanup(http);
    free(payload);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Muse chat HTTPS error: %s", esp_err_to_name(err));
        snprintf(ctx->reply_scratch, sizeof(ctx->reply_scratch),
                 "Network error (%s). Check Wi-Fi and try again.", esp_err_to_name(err));
        emit_response(ctx, APP_MUSE_RESULT_HTTP_ERR, status, prompt, ctx->reply_scratch);
        return;
    }

    if (status < 200 || status >= 300) {
        ESP_LOGE(TAG, "Muse chat HTTP status=%d", status);
        snprintf(ctx->reply_scratch, sizeof(ctx->reply_scratch),
                 "Muse API returned HTTP %d. Verify muse_api_key and billing.", status);
        emit_response(ctx, APP_MUSE_RESULT_HTTP_ERR, status, prompt, ctx->reply_scratch);
        return;
    }

    if (!extract_chat_reply(ctx->http_buf, ctx->reply_scratch, sizeof(ctx->reply_scratch))) {
        ESP_LOGE(TAG, "Failed to parse Muse chat response");
        emit_response(ctx, APP_MUSE_RESULT_PARSE_ERR, status, prompt,
                      "Could not parse Muse response.");
        return;
    }

    push_history(ctx, prompt, ctx->reply_scratch);
    if (included_image && !atomic_load(&ctx->keep_photo)) {
        (void)app_muse_client_clear_image(ctx);
        if (ctx->on_image_cleared) {
            ctx->on_image_cleared(ctx->image_cleared_ctx);
        }
    }
    emit_response(ctx, APP_MUSE_RESULT_OK, status, prompt, ctx->reply_scratch);

    /* Speak the reply aloud through the ES8311 speaker via Muse Realtime Voice 1.0. */
    speak_via_realtime_voice(ctx, ctx->reply_scratch);
}

static bool run_voice_transcribe(struct app_muse_client *ctx, const uint8_t *wav, size_t wav_len,
                                 int *out_status)
{
    static const char *part_head =
        "--" MUSE_MULTIPART_BOUNDARY "\r\n"
        "Content-Disposition: form-data; name=\"request\"\r\n"
        "Content-Type: application/json\r\n\r\n"
        "{\"model\":\"" MUSE_TRANSCRIBE_MODEL "\",\"audioEncoding\":\"WAV\",\"mode\":\"PUSH_TO_TALK\"}\r\n"
        "--" MUSE_MULTIPART_BOUNDARY "\r\n"
        "Content-Disposition: form-data; name=\"audio\"; filename=\"voice.wav\"\r\n"
        "Content-Type: audio/wav\r\n\r\n";
    static const char *part_tail = "\r\n--" MUSE_MULTIPART_BOUNDARY "--\r\n";

    const size_t head_len = strlen(part_head);
    const size_t tail_len = strlen(part_tail);
    const size_t total_len = head_len + wav_len + tail_len;

    snprintf(ctx->url_buf, sizeof(ctx->url_buf), "%s/asr/transcribe", ctx->base_url);
    ctx->http_buf[0] = '\0';
    http_accum_t acc = {
        .buf = ctx->http_buf,
        .cap = MUSE_RESP_BUF_BYTES,
        .len = 0,
    };

    esp_http_client_config_t cfg = {
        .url = ctx->url_buf,
        .method = HTTP_METHOD_POST,
        .timeout_ms = MUSE_HTTP_TIMEOUT_MS,
        .event_handler = http_event_handler,
        .user_data = &acc,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    esp_http_client_handle_t http = esp_http_client_init(&cfg);
    if (!http) {
        return false;
    }

    esp_http_client_set_header(http, "Authorization", ctx->auth_header);
    esp_http_client_set_header(http, "Accept", "application/json");
    esp_http_client_set_header(http, "Content-Type",
                               "multipart/form-data; boundary=" MUSE_MULTIPART_BOUNDARY);

    esp_err_t err = esp_http_client_open(http, (int)total_len);
    if (err == ESP_OK) {
        if (esp_http_client_write(http, part_head, (int)head_len) < 0 ||
            esp_http_client_write(http, (const char *)wav, (int)wav_len) < 0 ||
            esp_http_client_write(http, part_tail, (int)tail_len) < 0) {
            err = ESP_FAIL;
        }
    }
    if (err == ESP_OK) {
        esp_http_client_fetch_headers(http);
        int read_len = 0;
        while ((read_len = esp_http_client_read(http, ctx->http_buf + acc.len,
                                                (int)(acc.cap - acc.len - 1))) > 0) {
            acc.len += (size_t)read_len;
            ctx->http_buf[acc.len] = '\0';
            if (acc.len + 1 >= acc.cap) {
                break;
            }
        }
    }
    const int status = esp_http_client_get_status_code(http);
    esp_http_client_close(http);
    esp_http_client_cleanup(http);

    if (out_status) {
        *out_status = status;
    }
    if (err != ESP_OK || status < 200 || status >= 300) {
        return false;
    }
    return extract_transcription_text(ctx->http_buf, ctx->prompt_scratch,
                                      sizeof(ctx->prompt_scratch));
}

static void run_voice_job(struct app_muse_client *ctx)
{
    if (!app_muse_audio_has_mic(ctx->audio)) {
        emit_response(ctx, APP_MUSE_RESULT_AUDIO_ERR, 0, "Voice",
                      "Microphone unavailable.");
        return;
    }
    if (!ctx->api_key[0]) {
        emit_response(ctx, APP_MUSE_RESULT_NO_API_KEY, 0, "Voice",
                      "Set muse_api_key in Vibe Mode > Settings > Shared info.");
        return;
    }
    if (ctx->wifi_ready && !ctx->wifi_ready(ctx->wifi_ctx)) {
        emit_response(ctx, APP_MUSE_RESULT_NO_WIFI, 0, "Voice",
                      "Wi-Fi offline. Check Vibe Mode Wi-Fi settings.");
        return;
    }

    atomic_store(&ctx->stop_recording, false);
    emit_phase(ctx, APP_MUSE_PHASE_LISTENING);

    const uint8_t *wav = NULL;
    size_t wav_len = 0;
    if (app_muse_audio_record_wav_vad(ctx->audio, &ctx->stop_recording, &wav, &wav_len) != ESP_OK) {
        emit_response(ctx, APP_MUSE_RESULT_AUDIO_ERR, 0, "Voice",
                      "Could not capture microphone audio.");
        return;
    }

    emit_phase(ctx, APP_MUSE_PHASE_THINKING);

    int status = 0;
    if (!run_voice_transcribe(ctx, wav, wav_len, &status)) {
        snprintf(ctx->reply_scratch, sizeof(ctx->reply_scratch),
                 (status == 200) ? "Didn't catch that. Tap Talk to Muse to try again."
                                 : "Voice transcription failed (HTTP %d).",
                 status);
        emit_response(ctx, APP_MUSE_RESULT_HTTP_ERR, status, "Voice", ctx->reply_scratch);
        return;
    }

    run_chat_request(ctx, ctx->prompt_scratch);
}

static void muse_worker_task(void *arg)
{
    struct app_muse_client *ctx = (struct app_muse_client *)arg;
    muse_job_t *job = calloc(1, sizeof(*job));
    if (!job) {
        ESP_LOGE(TAG, "Worker failed to allocate job buffer");
        vTaskDelete(NULL);
        return;
    }

    while (true) {
        if (xQueueReceive(ctx->queue, job, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        if (job->type == MUSE_JOB_STOP) {
            break;
        }
        if (job->type == MUSE_JOB_CLEAR) {
            ctx->history_count = 0;
            (void)app_muse_client_clear_image(ctx);
            continue;
        }
        if (job->type == MUSE_JOB_TEXT) {
            emit_phase(ctx, APP_MUSE_PHASE_THINKING);
            run_chat_request(ctx, job->prompt);
        } else if (job->type == MUSE_JOB_VOICE) {
            run_voice_job(ctx);
        }
    }

    free(job);
    ctx->task = NULL;
    vTaskDelete(NULL);
}

esp_err_t app_muse_client_create(const app_muse_client_config_t *config,
                                 app_muse_client_handle_t *out_handle)
{
    if (!config || !out_handle) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_handle = NULL;

    struct app_muse_client *ctx = heap_caps_calloc(1, sizeof(*ctx), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!ctx) {
        ctx = calloc(1, sizeof(*ctx));
    }
    if (!ctx) {
        return ESP_ERR_NO_MEM;
    }

    ctx->http_buf = heap_caps_malloc(MUSE_RESP_BUF_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    ctx->ws_rx_buf = heap_caps_malloc(MUSE_WS_RX_BUF_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    ctx->pcm_dec_buf = heap_caps_malloc(MUSE_PCM_DEC_BUF_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    ctx->pcm_play_buf = heap_caps_malloc(MUSE_PCM_PLAY_BUF_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    ctx->image_data_uri = heap_caps_malloc(MUSE_IMAGE_URI_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    ctx->image_lock = xSemaphoreCreateMutex();
    if (!ctx->http_buf || !ctx->ws_rx_buf || !ctx->pcm_dec_buf || !ctx->pcm_play_buf ||
        !ctx->image_data_uri || !ctx->image_lock) {
        if (ctx->image_lock) {
            vSemaphoreDelete(ctx->image_lock);
        }
        heap_caps_free(ctx->image_data_uri);
        heap_caps_free(ctx->http_buf);
        heap_caps_free(ctx->ws_rx_buf);
        heap_caps_free(ctx->pcm_dec_buf);
        heap_caps_free(ctx->pcm_play_buf);
        free(ctx);
        return ESP_ERR_NO_MEM;
    }
    ctx->image_data_uri[0] = '\0';

    if (config->api_key && config->api_key[0]) {
        snprintf(ctx->api_key, sizeof(ctx->api_key), "%s", config->api_key);
        snprintf(ctx->auth_header, sizeof(ctx->auth_header), "Bearer %s", ctx->api_key);
    }
    snprintf(ctx->model, sizeof(ctx->model), "%s",
             (config->model && config->model[0]) ? config->model : "muse-spark-1.3");
    snprintf(ctx->base_url, sizeof(ctx->base_url), "%s",
             (config->base_url && config->base_url[0]) ? config->base_url : "https://api.meta.ai/v1");

    ctx->wifi_ready = config->wifi_ready;
    ctx->wifi_ctx = config->wifi_ctx;
    ctx->on_response = config->on_response;
    ctx->response_ctx = config->response_ctx;
    ctx->on_phase = config->on_phase;
    ctx->phase_ctx = config->phase_ctx;
    ctx->on_image_cleared = config->on_image_cleared;
    ctx->image_cleared_ctx = config->image_cleared_ctx;
    atomic_init(&ctx->stop_recording, false);
    atomic_init(&ctx->keep_photo, config->keep_photo);

    if (config->enable_voice) {
        if (app_muse_audio_create(&ctx->audio) != ESP_OK) {
            ctx->audio = NULL;
        }
    }

    ctx->queue = xQueueCreate(MUSE_QUEUE_LEN, sizeof(muse_job_t));
    if (!ctx->queue) {
        app_muse_audio_destroy(&ctx->audio);
        heap_caps_free(ctx->http_buf);
        heap_caps_free(ctx->ws_rx_buf);
        heap_caps_free(ctx->pcm_dec_buf);
        heap_caps_free(ctx->pcm_play_buf);
        mbedtls_platform_zeroize(ctx, sizeof(*ctx));
        free(ctx);
        return ESP_ERR_NO_MEM;
    }

    if (xTaskCreate(muse_worker_task, "muse_worker", MUSE_WORKER_STACK_BYTES,
                    ctx, MUSE_WORKER_PRIO, &ctx->task) != pdPASS) {
        vQueueDelete(ctx->queue);
        app_muse_audio_destroy(&ctx->audio);
        heap_caps_free(ctx->http_buf);
        heap_caps_free(ctx->ws_rx_buf);
        heap_caps_free(ctx->pcm_dec_buf);
        heap_caps_free(ctx->pcm_play_buf);
        mbedtls_platform_zeroize(ctx, sizeof(*ctx));
        free(ctx);
        return ESP_ERR_NO_MEM;
    }

    *out_handle = ctx;
    return ESP_OK;
}

esp_err_t app_muse_client_ask_text(app_muse_client_handle_t handle, const char *prompt)
{
    if (!handle || !prompt || !prompt[0]) {
        return ESP_ERR_INVALID_ARG;
    }
    muse_job_t *job = calloc(1, sizeof(*job));
    if (!job) {
        return ESP_ERR_NO_MEM;
    }
    job->type = MUSE_JOB_TEXT;
    snprintf(job->prompt, sizeof(job->prompt), "%s", prompt);
    const BaseType_t sent = xQueueSend(handle->queue, job, 0);
    free(job);
    return (sent == pdTRUE) ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t app_muse_client_ask_voice(app_muse_client_handle_t handle)
{
    if (!handle) {
        return ESP_ERR_INVALID_ARG;
    }
    muse_job_t *job = calloc(1, sizeof(*job));
    if (!job) {
        return ESP_ERR_NO_MEM;
    }
    job->type = MUSE_JOB_VOICE;
    const BaseType_t sent = xQueueSend(handle->queue, job, 0);
    free(job);
    return (sent == pdTRUE) ? ESP_OK : ESP_ERR_TIMEOUT;
}

void app_muse_client_stop_listening(app_muse_client_handle_t handle)
{
    if (handle) {
        atomic_store(&handle->stop_recording, true);
    }
}

esp_err_t app_muse_client_set_volume(app_muse_client_handle_t handle, int volume)
{
    if (!handle || !handle->audio) {
        return ESP_ERR_INVALID_ARG;
    }
    return app_muse_audio_set_volume(handle->audio, volume);
}

int app_muse_client_get_volume(app_muse_client_handle_t handle)
{
    if (!handle || !handle->audio) {
        return 95;
    }
    return app_muse_audio_get_volume(handle->audio);
}

esp_err_t app_muse_client_clear(app_muse_client_handle_t handle)
{
    if (!handle) {
        return ESP_ERR_INVALID_ARG;
    }
    muse_job_t *job = calloc(1, sizeof(*job));
    if (!job) {
        return ESP_ERR_NO_MEM;
    }
    job->type = MUSE_JOB_CLEAR;
    const BaseType_t sent = xQueueSend(handle->queue, job, 0);
    free(job);
    return (sent == pdTRUE) ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t app_muse_client_attach_image(app_muse_client_handle_t handle,
                                       const uint8_t *jpeg_data, size_t jpeg_len)
{
    if (!handle || !jpeg_data || jpeg_len == 0 || !handle->image_data_uri || !handle->image_lock) {
        return ESP_ERR_INVALID_ARG;
    }
    static const char prefix[] = "data:image/jpeg;base64,";
    const size_t prefix_len = sizeof(prefix) - 1U;
    const size_t b64_cap = MUSE_IMAGE_URI_CAP - prefix_len;
    const size_t needed = ((jpeg_len + 2U) / 3U) * 4U + 1U;
    if (needed > b64_cap) {
        ESP_LOGE(TAG, "JPEG too large for base64 buffer (%u bytes)", (unsigned)jpeg_len);
        return ESP_ERR_NO_MEM;
    }

    if (xSemaphoreTake(handle->image_lock, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    memcpy(handle->image_data_uri, prefix, prefix_len);
    size_t out_len = 0;
    const int rc = mbedtls_base64_encode(
        (unsigned char *)(handle->image_data_uri + prefix_len), b64_cap, &out_len,
        jpeg_data, jpeg_len);
    if (rc != 0) {
        handle->has_image = false;
        handle->image_data_uri[0] = '\0';
        xSemaphoreGive(handle->image_lock);
        return ESP_FAIL;
    }
    handle->image_data_uri[prefix_len + out_len] = '\0';
    handle->has_image = true;
    xSemaphoreGive(handle->image_lock);
    ESP_LOGI(TAG, "Attached JPEG photo to Muse session (%u bytes -> %u b64 chars)",
             (unsigned)jpeg_len, (unsigned)out_len);
    return ESP_OK;
}

esp_err_t app_muse_client_clear_image(app_muse_client_handle_t handle)
{
    if (!handle || !handle->image_lock) {
        return ESP_ERR_INVALID_ARG;
    }
    if (xSemaphoreTake(handle->image_lock, pdMS_TO_TICKS(500)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    handle->has_image = false;
    if (handle->image_data_uri) {
        handle->image_data_uri[0] = '\0';
    }
    xSemaphoreGive(handle->image_lock);
    return ESP_OK;
}

bool app_muse_client_has_image(app_muse_client_handle_t handle)
{
    if (!handle || !handle->image_lock) {
        return false;
    }
    bool attached = false;
    if (xSemaphoreTake(handle->image_lock, pdMS_TO_TICKS(200)) == pdTRUE) {
        attached = handle->has_image;
        xSemaphoreGive(handle->image_lock);
    }
    return attached;
}

void app_muse_client_set_keep_photo(app_muse_client_handle_t handle, bool keep_photo)
{
    if (handle) {
        atomic_store(&handle->keep_photo, keep_photo);
    }
}

bool app_muse_client_has_key(app_muse_client_handle_t handle)
{
    return handle && handle->api_key[0] != '\0';
}

esp_err_t app_muse_client_set_api_key(app_muse_client_handle_t handle, const char *api_key)
{
    if (!handle || !api_key || !api_key[0]) {
        return ESP_ERR_INVALID_ARG;
    }
    snprintf(handle->api_key, sizeof(handle->api_key), "%s", api_key);
    snprintf(handle->auth_header, sizeof(handle->auth_header), "Bearer %s", handle->api_key);
    return ESP_OK;
}

bool app_muse_client_has_voice(app_muse_client_handle_t handle)
{
    return handle && app_muse_audio_has_mic(handle->audio);
}

esp_err_t app_muse_client_destroy(app_muse_client_handle_t *handle)
{
    if (!handle) {
        return ESP_ERR_INVALID_ARG;
    }
    struct app_muse_client *ctx = *handle;
    if (!ctx) {
        return ESP_OK;
    }
    if (ctx->task && ctx->queue) {
        muse_job_t *stop = calloc(1, sizeof(*stop));
        if (stop) {
            stop->type = MUSE_JOB_STOP;
            xQueueSend(ctx->queue, stop, pdMS_TO_TICKS(100));
            free(stop);
        }
        for (int i = 0; i < 50 && ctx->task != NULL; ++i) {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }
    if (ctx->queue) {
        vQueueDelete(ctx->queue);
    }
    if (ctx->image_lock) {
        vSemaphoreDelete(ctx->image_lock);
    }
    app_muse_audio_destroy(&ctx->audio);
    heap_caps_free(ctx->image_data_uri);
    heap_caps_free(ctx->http_buf);
    heap_caps_free(ctx->ws_rx_buf);
    heap_caps_free(ctx->pcm_dec_buf);
    heap_caps_free(ctx->pcm_play_buf);
    mbedtls_platform_zeroize(ctx, sizeof(*ctx));
    free(ctx);
    *handle = NULL;
    return ESP_OK;
}
