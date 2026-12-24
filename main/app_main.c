#include "atomizer.h"
#include "board.h"
#include "commands.h"
#include "control.h"
#include "driver/gpio.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "led.h"
#include "nvs_flash.h"
#include "settings_store.h"
#include "water.h"
#include "web_server.h"
#include "wifi_manager.h"

static const char *TAG = "main";

#define POLL_MS 20

// BOOT 键: 有任意一路开着就全关, 否则全开. 连续两次读到按下才算.
static void button_poll(void)
{
    static int pressed_count;
    if (gpio_get_level(BOARD_BUTTON_GPIO) != 0) {
        pressed_count = 0;
        return;
    }
    if (pressed_count < 2 && ++pressed_count == 2) {
        if (control_any_on()) {
            control_all_off();
            ESP_LOGI(TAG, "按键: 全部关闭");
        } else if (control_all_on() == ESP_OK) {
            ESP_LOGI(TAG, "按键: 全部打开");
        } else {
            ESP_LOGW(TAG, "按键: 缺水保护生效, 没有打开");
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

    // NVS 分区损坏或格式版本不符时不擦除: 里面有灯光, 雾化参数和 WiFi 配置.
    // 此时本次上电用默认参数运行, 设置无法保存, 由用户决定是否执行 idf.py erase-flash.
    const esp_err_t nvs_err = nvs_flash_init();
    if (nvs_err != ESP_OK) {
        ESP_LOGE(TAG, "NVS 初始化失败 (%s): 使用默认参数, 设置无法保存, 不启动 WiFi",
                 esp_err_to_name(nvs_err));
    }

    // 读回参数, 四路保持关闭. 控制任务从这里开始负责缺水保护, 之后的初始化失败都不影响它.
    control_params_t params[BOARD_CH_COUNT];
    settings_load(params);
    ESP_ERROR_CHECK(control_init(params));
    ESP_ERROR_CHECK(control_start());
    if (nvs_err == ESP_OK && settings_start() != ESP_OK) {
        ESP_LOGW(TAG, "保存任务启动失败, 雾化参数无法保存");
    }

    // 灯只作指示, 初始化失败不影响雾化.
    if (led_init() != ESP_OK) {
        ESP_LOGW(TAG, "三色灯初始化失败");
    }
    ESP_ERROR_CHECK(commands_start());

    // 网络是附加功能: 失败时串口和按键照常可用.
    if (nvs_err == ESP_OK) {
        if (wifi_mgr_start() != ESP_OK) {
            ESP_LOGE(TAG, "WiFi 启动失败, 只能用串口和按键控制");
        } else if (web_server_start() != ESP_OK) {
            ESP_LOGE(TAG, "网页服务启动失败");
        }
    }

    while (true) {
        button_poll();
        led_poll(POLL_MS);
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
}
