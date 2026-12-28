#include "sensor.h"
#include "esp_timer.h"

#include <stdint.h>

#include "board.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_check.h"
#include "esp_log.h"
#include "event_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "sensor";

#define I2C_ADDR        0x44
#define I2C_SPEED_HZ    20000   // 探头带线, 上拉可能只有芯片内部的约 45k, 所以用低速
#define I2C_TIMEOUT_MS  50
#define PERIOD_MS       2000
#define MAX_FAILS       3       // 连续这么多次读不到就当作断开 (约 6 秒)

static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_dev;
static sensor_reading_t s_reading;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

const char *sensor_model_name(sensor_model_t model)
{
    switch (model) {
    case SENSOR_SHT4X: return "SHT4x";
    case SENSOR_SHT3X: return "SHT3x";
    default:           return "";
    }
}

void sensor_get(sensor_reading_t *out)
{
    portENTER_CRITICAL(&s_mux);
    *out = s_reading;
    portEXIT_CRITICAL(&s_mux);
}

static void publish(const sensor_reading_t *r)
{
    portENTER_CRITICAL(&s_mux);
    s_reading = *r;
    portEXIT_CRITICAL(&s_mux);
}

// 两个系列相同: 多项式 0x31, 初值 0xFF.
static uint8_t crc8(const uint8_t *data, int len)
{
    uint8_t crc = 0xFF;
    for (int i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x31) : (uint8_t)(crc << 1);
        }
    }
    return crc;
}

// 发命令, 等待, 读两个 16 位数 (各带一个校验字节).
static esp_err_t transact(const uint8_t *cmd, size_t cmd_len, int wait_ms, uint16_t out[2])
{
    uint8_t rx[6];
    esp_err_t err = i2c_master_transmit(s_dev, cmd, cmd_len, I2C_TIMEOUT_MS);
    if (err != ESP_OK) {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(wait_ms));
    err = i2c_master_receive(s_dev, rx, sizeof(rx), I2C_TIMEOUT_MS);
    if (err != ESP_OK) {
        return err;
    }
    if (crc8(&rx[0], 2) != rx[2] || crc8(&rx[3], 2) != rx[5]) {
        return ESP_ERR_INVALID_CRC;
    }
    out[0] = (uint16_t)(rx[0] << 8 | rx[1]);
    out[1] = (uint16_t)(rx[3] << 8 | rx[4]);
    return ESP_OK;
}

// 重新上电, 再用读序列号的命令分辨型号. 两个系列地址相同, 命令不同.
static sensor_model_t detect(void)
{
    static const uint8_t sht4x_serial[] = { 0x89 };
    static const uint8_t sht3x_serial[] = { 0x37, 0x80 };
    uint16_t raw[2];

    gpio_set_level(BOARD_SENSOR_VCC_GPIO, 0);
    vTaskDelay(pdMS_TO_TICKS(50));
    gpio_set_level(BOARD_SENSOR_VCC_GPIO, 1);
    vTaskDelay(pdMS_TO_TICKS(20));
    // 不用 i2c_master_probe: 它固定跑 100 kHz, 上拉弱时可能误判为没有接.
    if (transact(sht4x_serial, sizeof(sht4x_serial), 10, raw) == ESP_OK) {
        return SENSOR_SHT4X;
    }
    if (transact(sht3x_serial, sizeof(sht3x_serial), 10, raw) == ESP_OK) {
        return SENSOR_SHT3X;
    }
    return SENSOR_NONE;
}

static esp_err_t measure(sensor_model_t model, float *temp_c, float *rh_pct)
{
    static const uint8_t sht4x_measure[] = { 0xFD };        // 高精度, 最长 8.3 ms
    static const uint8_t sht3x_measure[] = { 0x24, 0x00 };  // 高精度, 不拉低时钟, 最长 15 ms
    uint16_t raw[2];
    const esp_err_t err = model == SENSOR_SHT4X
                              ? transact(sht4x_measure, sizeof(sht4x_measure), 12, raw)
                              : transact(sht3x_measure, sizeof(sht3x_measure), 20, raw);
    if (err != ESP_OK) {
        return err;
    }
    *temp_c = -45.0f + 175.0f * raw[0] / 65535.0f;
    float rh = model == SENSOR_SHT4X ? -6.0f + 125.0f * raw[1] / 65535.0f
                                     : 100.0f * raw[1] / 65535.0f;
    *rh_pct = rh < 0.0f ? 0.0f : rh > 100.0f ? 100.0f : rh;
    return ESP_OK;
}

static void sensor_task(void *arg)
{
    sensor_reading_t r = { 0 };
    bool present = false;
    int fails = 0;
    while (true) {
        if (!present) {
            const sensor_model_t model = detect();
            if (model != SENSOR_NONE) {
                present = true;
                fails = 0;
                r.model = model;
            }
        }
        if (present) {
            if (measure(r.model, &r.temp_c, &r.rh_pct) == ESP_OK) {
                fails = 0;
                if (!r.valid) {
                    r.valid = true;
                    event_log_add(EV_SENSOR, -1, 1);
                    ESP_LOGI(TAG, "%s 已接上: %.1f C, %.1f %%RH", sensor_model_name(r.model),
                             (double)r.temp_c, (double)r.rh_pct);
                }
            } else if (++fails >= MAX_FAILS) {
                present = false;
                if (r.valid) {
                    r.valid = false;
                    event_log_add(EV_SENSOR, -1, 0);
                    ESP_LOGW(TAG, "温湿度传感器断开");
                }
            }
            r.fresh_us = fails ? 0 : esp_timer_get_time();
            publish(&r);
        }
        vTaskDelay(pdMS_TO_TICKS(PERIOD_MS));
    }
}

esp_err_t sensor_start(void)
{
    // 先把电平定下来再切成输出, 供电脚不会有毛刺.
    gpio_set_level(BOARD_SENSOR_GND_GPIO, 0);
    gpio_set_level(BOARD_SENSOR_VCC_GPIO, 0);
    const gpio_config_t power_cfg = {
        .pin_bit_mask = 1ULL << BOARD_SENSOR_GND_GPIO | 1ULL << BOARD_SENSOR_VCC_GPIO,
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&power_cfg), TAG, "power pins");

    const i2c_master_bus_config_t bus_cfg = {
        .i2c_port = -1,
        .sda_io_num = BOARD_SENSOR_SDA_GPIO,
        .scl_io_num = BOARD_SENSOR_SCL_GPIO,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&bus_cfg, &s_bus), TAG, "bus");
    const i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = I2C_ADDR,
        .scl_speed_hz = I2C_SPEED_HZ,
    };
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(s_bus, &dev_cfg, &s_dev), TAG, "device");
    // 没插传感器时每次读取都会失败, 不让驱动反复打印错误.
    esp_log_level_set("i2c.master", ESP_LOG_NONE);
    return xTaskCreate(sensor_task, "sensor", 4096, NULL, 3, NULL) == pdPASS ? ESP_OK
                                                                             : ESP_ERR_NO_MEM;
}
