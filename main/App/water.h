#pragma once
#include <stdbool.h>
#include "esp_err.h"

// 上电后先按"缺水"处理, 连续读到有水才放行.
esp_err_t water_init(void);

// 每 period_ms 调用一次: 去抖, 并在缺水时关闭雾化.
void water_poll(int period_ms);

bool water_ok(void);

// 缺水保护开关, 上电默认开.
void water_set_guard(bool enable);
bool water_guard(void);
