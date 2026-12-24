idf_component_register(
    SRCS "app_main.c" "App/atomizer.c" "App/water.c" "App/commands.c" "App/led.c"
    INCLUDE_DIRS "App" "Board"
    PRIV_REQUIRES esp_driver_mcpwm esp_driver_gpio esp_driver_rmt nvs_flash console esp_app_format)
