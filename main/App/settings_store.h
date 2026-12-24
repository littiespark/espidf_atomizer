#pragma once
#include "control.h"
#include "esp_err.h"

// 雾化参数 (每路的频率, 占空比, 功率, 定时时长) 的 NVS 保存.
// 用独立的命名空间 "atomizer", 与灯光 ("led") 和 WiFi ("wifimgr") 互不影响.

typedef enum {
    SETTINGS_SAVED = 0,     // 内存里的参数已经写入
    SETTINGS_PENDING,       // 有改动, 等待延迟写入
    SETTINGS_ERROR,         // 最近一次写入失败, 会自动重试
} settings_state_t;

// 读出保存的参数. 缺失, 版本不认识或超范围的项用默认值代替, 不擦除任何数据.
// 需要先初始化 NVS; NVS 不可用时全部返回默认值.
void settings_load(control_params_t out[BOARD_CH_COUNT]);

// 启动保存任务: 参数停止变化 2 秒后合并写入一次.
esp_err_t settings_start(void);

settings_state_t settings_state(void);
const char *settings_state_name(settings_state_t state);
