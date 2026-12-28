#pragma once
#include <stdbool.h>
#include "esp_err.h"

// SHT40 系列 (SHT40/41/45) 温湿度传感器, 也能认出地址相同的 SHT30 系列.
// 四根线直接插在连续的 GPIO4~7 上, 其中两根由 GPIO 供电 (见 board.h). 可以随时插拔.

typedef enum {
    SENSOR_NONE = 0,
    SENSOR_SHT4X,
    SENSOR_SHT3X,
} sensor_model_t;

typedef struct {
    sensor_model_t model;   // 最近一次认出的型号; 断开后保留
    bool valid;             // 读数是最新的. 为 false 时下面两项不可用
    long long fresh_us; // 自动挡只接受最近一次成功采样
    float temp_c;
    float rh_pct;
} sensor_reading_t;

esp_err_t sensor_start(void);
void sensor_get(sensor_reading_t *out);
const char *sensor_model_name(sensor_model_t model);
