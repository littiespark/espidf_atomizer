#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "board.h"
#include "control.h"
#include "esp_err.h"

// 自动运行: 恒湿, 循环喷雾, 每日计划. 另外还有一键模式, 扫频和清洗提醒.
// 只通过 control.h 的接管接口开关通道, 缺水保护, 手动关闭和定时关闭都优先于它.
// 上电后自动运行和每日计划都是停止的 (只保存设置), 和"上电四路全关"一致.
// 只作用于标记为"已接雾化片"的通道.

#define AUTO_SLOT_COUNT     4
#define AUTO_PRESET_COUNT   3
#define AUTO_RH_MIN         30
#define AUTO_RH_MAX         80      // 再高容易结露
#define AUTO_HYST_MIN       2
#define AUTO_HYST_MAX       10
#define AUTO_CYCLE_MAX_MIN  240
#define AUTO_CLEAN_MAX_H    500
#define AUTO_SWEEP_MAX_STEPS 120

typedef enum {
    AUTO_OFF = 0,
    AUTO_HUMIDITY,          // 恒湿
    AUTO_CYCLE,             // 循环喷雾
    AUTO_SPRAY,             // 一直喷, 只由每日计划使用
    AUTO_MODE_COUNT,
} auto_mode_t;

typedef enum {
    AUTO_IDLE = 0,          // 没有自动运行
    AUTO_MISTING,           // 正在喷
    AUTO_RESTING,           // 间歇: 湿度已到或循环停歇
    AUTO_NO_SENSOR,         // 恒湿中传感器断开, 已暂停
} auto_phase_t;

typedef enum {
    AUTO_END_NONE = 0,
    AUTO_END_USER,          // 用户停止
    AUTO_END_WATER,         // 缺水
    AUTO_END_CHANNELS,      // 各路都已退出 (手动关闭或定时结束)
    AUTO_END_LIMIT,         // 恒湿连续喷了 AUTO_LIMIT_MIN 分钟仍没有达到目标
    AUTO_END_SCHEDULE,      // 每日计划到了结束时间
} auto_end_t;

#define AUTO_LIMIT_MIN      120

// 以下三个结构直接存进 NVS, 改动时要加大 automation.c 的 BLOB_VERSION.
typedef struct {
    uint8_t on;
    uint8_t mode;           // auto_mode_t
    uint8_t days;           // 位 0 = 星期日 ... 位 6 = 星期六
    uint8_t reserved;
    uint16_t start_min;     // 当天第几分钟
    uint16_t end_min;       // 小于 start_min 表示到第二天
} auto_slot_t;

typedef struct {
    uint8_t channels;       // 已接雾化片的通道
    uint8_t target_rh;
    uint8_t hyst_rh;        // 低于 目标 - hyst 才重新开始喷
    uint8_t reserved;
    uint16_t cycle_on_min;
    uint16_t cycle_off_min;
    uint16_t clean_hours;   // 每运行这么久提醒清洗, 0 = 不提醒
    uint16_t reserved2;
    auto_slot_t slot[AUTO_SLOT_COUNT];
} auto_config_t;

typedef struct {
    uint16_t duty_pct;      // 0 = 不改占空比
    uint16_t power_pct;
    uint16_t timer_min;
    uint16_t reserved;
} auto_preset_t;

typedef struct {
    bool active;
    int ch;
    uint32_t freq_hz;       // 正在试的频率
    uint32_t from_hz;
    uint32_t to_hz;
} auto_sweep_t;

typedef struct {
    auto_mode_t mode;
    auto_phase_t phase;
    auto_end_t last_end;
    uint32_t phase_left_s;  // 循环: 这一段还剩多久
    uint32_t ends_in_s;     // 每日计划启动的: 离结束还有多久; 其他为 0
    bool schedule_on;
    bool save_failed;
    auto_config_t config;
    auto_preset_t preset[AUTO_PRESET_COUNT][BOARD_CH_COUNT];
    uint32_t used_s[BOARD_CH_COUNT];    // 上次清洗后累计运行的秒数
    auto_sweep_t sweep;
} automation_status_t;

// 在 control_init() 之后调用一次. nvs_ok 为 false 时用默认设置, 不保存.
esp_err_t automation_start(bool nvs_ok);

void automation_get_status(automation_status_t *out);

// 启动恒湿或循环. ESP_ERR_INVALID_STATE: 缺水; ESP_ERR_NOT_FOUND: 没有传感器读数;
// ESP_ERR_NOT_ALLOWED: 没有启用的通道.
esp_err_t automation_run(auto_mode_t mode);
void automation_stop(void);
void automation_set_schedule(bool on);
// 无线升级前调用: 停止自动运行和每日计划.
void automation_shutdown(void);

bool automation_config_valid(const auto_config_t *c);
// 整体替换设置, 超范围返回 ESP_ERR_INVALID_ARG.
esp_err_t automation_set_config(const auto_config_t *c);

// 一键模式: 把保存的占空比, 功率, 定时写到已启用的通道并打开它们. 不改频率.
esp_err_t automation_preset_start(int index);
esp_err_t automation_preset_save(int index);    // 把当前参数存进去

esp_err_t automation_cleaned(int ch);

// 扫频: 打开一路, 从 from 到 to 每隔 dwell_ms 加 step. 不改保存的频率.
// 自动运行中返回 ESP_ERR_NOT_SUPPORTED, 其余错误同 control_set_on.
esp_err_t automation_sweep_start(int ch, uint32_t from_hz, uint32_t to_hz, uint32_t step_hz,
                                 uint32_t dwell_ms);
// mark: 把正在试的频率存为这一路的频率, 保持打开. 否则恢复原频率并关闭.
esp_err_t automation_sweep_end(bool mark);

const char *automation_mode_name(auto_mode_t mode);
auto_mode_t automation_mode_from_name(const char *name);    // 不认识返回 AUTO_MODE_COUNT
const char *automation_phase_name(auto_phase_t phase);
const char *automation_end_name(auto_end_t end);
