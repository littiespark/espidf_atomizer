#include "atomizer.h"
#include "board.h"
#include "commands.h"
#include "driver/gpio.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "led.h"
#include "nvs_flash.h"
#include "water.h"

static const char *TAG = "main";

#define POLL_MS 20

// BOOT 键: 有任意一路在工作就全关, 否则全开. 连续两次读到按下才算.
static void button_poll(void)
{
    static int pressed_count;
    if (gpio_get_level(BOARD_BUTTON_GPIO) != 0) {
        pressed_count = 0;
        return;
    }
    if (pressed_count < 2 && ++pressed_count == 2) {
        if (atomizer_any_on()) {
            atomizer_all_off();
            ESP_LOGI(TAG, "按键: 全部关闭");
        } else if (commands_all_on() == ESP_OK) {
            ESP_LOGI(TAG, "按键: 全部打开");
        }
    }
}

void app_main(void)
{
    ESP_LOGI(TAG, "雾化控制 %s", esp_app_get_description()->version);

    // 先把四路输出拉低, 再做其他初始化.
    ESP_ERROR_CHECK(atomizer_init());
    ESP_ERROR_CHECK(water_init());

    const gpio_config_t button_cfg = {
        .pin_bit_mask = 1ULL << BOARD_BUTTON_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&button_cfg));
    ESP_ERROR_CHECK(commands_start());

    esp_err_t nvs_err = nvs_flash_init();
    if (nvs_err == ESP_ERR_NVS_NO_FREE_PAGES || nvs_err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        nvs_err = nvs_flash_init();
    }
    if (nvs_err != ESP_OK) {
        ESP_LOGW(TAG, "NVS 初始化失败, 灯光设置无法保存");
    }

    // 灯只作指示, 初始化失败不影响雾化.
    if (led_init() != ESP_OK) {
        ESP_LOGW(TAG, "三色灯初始化失败");
    }

    while (true) {
        water_poll(POLL_MS);
        button_poll();
        led_poll(POLL_MS);
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
}
