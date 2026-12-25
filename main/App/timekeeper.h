#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <time.h>
#include "esp_err.h"

// 实际时间 (北京时间), 只用于每日计划和运行记录. 定时关闭等安全功能用单调时钟, 不依赖它.
// 来源: 能上网时用网络校时; 不能上网时由网页把手机的时间发过来. 断电后要重新校时.

typedef enum {
    CLOCK_NONE = 0,     // 上电后还没有校时
    CLOCK_BROWSER,
    CLOCK_NETWORK,
} clock_source_t;

// 在 WiFi 启动之后调用.
esp_err_t timekeeper_start(void);

clock_source_t timekeeper_source(void);
const char *timekeeper_source_name(void);

// 用网页给的时间 (Unix 秒) 校时. 已经有网络时间时返回 ESP_ERR_INVALID_STATE.
esp_err_t timekeeper_set(int64_t epoch_s);

// 当前 Unix 秒; 没有校时返回 0.
int64_t timekeeper_epoch(void);

// 当地时间; 没有校时返回 false.
bool timekeeper_local(struct tm *out);
