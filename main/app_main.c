#include "atomizer.h"
#include "automation.h"
#include "board.h"
#include "commands.h"
#include "control.h"
#include "driver/gpio.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "event_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "led.h"
#include "nvs_flash.h"
#include "sensor.h"
#include "settings_store.h"
#include "timekeeper.h"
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
            ESP_LOGW(TAG, "按键: 没有打开 (缺水保护生效, 或者没有启用的通道)");
        }
    }
}

// 无线升级后第一次启动: 网页服务能起来才把新固件标记为有效.
// 没标记的话, 下次重启时 bootloader 会退回升级前的固件 (需要 CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE).
// 这样新固件即使连网页都起不来, 重新上电一次就能回到旧固件再升级.
static void confirm_new_firmware(bool web_ok)
{
    esp_ota_img_states_t state;
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (!running || esp_ota_get_state_partition(running, &state) != ESP_OK ||
        state != ESP_OTA_IMG_PENDING_VERIFY) {
        return;
    }
    if (!web_ok) {
        ESP_LOGE(TAG, "新固件的网页服务没有起来: 不确认, 下次重启将退回旧固件");
        return;
    }
    if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) {
        ESP_LOGI(TAG, "无线升级成功, 新固件已确认 (分区 %s)", running->label);
    }
}

void app_main(void)
{
    ESP_LOGI(TAG, "雾化控制 %s", esp_app_get_description()->version);

    event_log_add(EV_BOOT, -1, esp_reset_reason());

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
    // 在串口和按键可用之前读回"已接雾化片"的设置. 自动运行上电后都是停止的.
    if (automation_start(nvs_err == ESP_OK) != ESP_OK) {
        ESP_LOGE(TAG, "自动运行启动失败");
    }
    if (nvs_err == ESP_OK && settings_start() != ESP_OK) {
        ESP_LOGW(TAG, "保存任务启动失败, 雾化参数无法保存");
    }

    // 灯只作指示, 初始化失败不影响雾化.
    if (led_init() != ESP_OK) {
        ESP_LOGW(TAG, "三色灯初始化失败");
    }
    if (sensor_start() != ESP_OK) {
        ESP_LOGW(TAG, "温湿度传感器初始化失败");
    }
    ESP_ERROR_CHECK(commands_start());

    // 网络是附加功能: 失败时串口和按键照常可用.
    bool web_ok = false;
    if (nvs_err == ESP_OK) {
        if (wifi_mgr_start() != ESP_OK) {
            // 网络协议栈可能没有起来, 这时不能启动校时, 否则会崩溃重启.
            ESP_LOGE(TAG, "WiFi 启动失败, 只能用串口和按键控制");
        } else {
            if (timekeeper_start() != ESP_OK) {
                ESP_LOGW(TAG, "网络校时启动失败, 每日计划要先在网页上校时");
            }
            if (web_server_start() != ESP_OK) {
                ESP_LOGE(TAG, "网页服务启动失败");
            } else {
                web_ok = true;
            }
        }
    }

    confirm_new_firmware(web_ok);

    while (true) {
        button_poll();
        led_poll(POLL_MS);
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
}
