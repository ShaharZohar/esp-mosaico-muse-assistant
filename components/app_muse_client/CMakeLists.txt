idf_component_register(SRCS "app_muse_client.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES app_muse_audio esp_http_client esp_websocket_client esp-tls cjson log mbedtls freertos)
