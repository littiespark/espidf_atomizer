#pragma once
#include <stdint.h>

// 运行记录: 只放在内存里的环形缓冲, 重启后清空. 可以在任何任务里调用.

#define EVENT_LOG_SIZE  60

typedef enum {
    EV_BOOT = 0,        // arg: esp_reset_reason_t
    EV_ON,              // 某一路打开
    EV_OFF,             // 某一路停止, arg: control_stop_t
    EV_GUARD,           // 缺水保护开关, arg: 1 开 / 0 关
    EV_AUTO_START,      // arg: auto_mode_t
    EV_AUTO_END,        // arg: auto_end_t
    EV_SENSOR,          // 温湿度传感器, arg: 1 接上 / 0 断开
    EV_SCHEDULE_SKIP,   // 到了计划时间但没有启动, arg: 第几条 (从 0 开始)
    EV_PRESET,          // 应用一键模式, arg: 编号
    EV_CLEANED,         // 某一路标记为已清洗
} event_type_t;

typedef struct {
    uint32_t seq;       // 从 1 开始递增
    uint32_t uptime_s;
    uint8_t type;
    int8_t ch;          // 通道 0~3, 与通道无关为 -1
    int16_t arg;
} event_t;

void event_log_add(event_type_t type, int ch, int arg);
uint32_t event_log_seq(void);                   // 最新一条的编号, 没有为 0
int event_log_get(event_t *out, int max);       // 从新到旧
const char *event_log_type_name(int type);
