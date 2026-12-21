idf_component_register(SRCS "main.c"
    PRIV_REQUIRES app_camera app_config app_display app_muse_client app_muse_ui app_wifi
        esp-mosaico-bsp esp_driver_gpio esp_iris esp_mosaico_app_recovery
        esp_mosaico_gsp_bundle esp_mosaico_gsp_iris freertos mbedtls nvs_flash log)
