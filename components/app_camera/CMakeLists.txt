idf_component_register(
    SRCS "app_camera.c"
    INCLUDE_DIRS "include"
    REQUIRES mosaico_module_camera esp_driver_ppa esp_new_jpeg
    PRIV_REQUIRES esp_mm freertos
)
