idf_component_register(
    SRCS "app_main.c"
         "App/atomizer.c" "App/water.c" "App/led.c" "App/commands.c"
         "App/control.c" "App/settings_store.c" "App/auth.c"
         "App/sensor.c" "App/automation.c" "App/timekeeper.c" "App/event_log.c"
         "App/wifi_manager.c" "App/dns_server.c" "App/web_server.c"
    INCLUDE_DIRS "App" "Board"
    # 网页文件原样编进固件 (不加结尾的 0, 长度就是文件长度).
    EMBED_FILES "www/index.html" "www/style.css" "www/app.js"
    PRIV_REQUIRES esp_driver_mcpwm esp_driver_gpio esp_driver_i2c esp_driver_rmt nvs_flash console
                  esp_app_format esp_timer esp_event esp_netif esp_wifi lwip
                  esp_http_server esp_system esp_hw_support heap spi_flash
                  esp_partition app_update bootloader_support esp_psram)
# mdns 和 cjson 来自组件仓库, 在 idf_component.yml 里声明, 构建时自动加入依赖.
