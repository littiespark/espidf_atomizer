#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "board.h"
#include "esp_err.h"

// 统一控制层: 串口, 按键和网页都通过这里操作四路雾化.
// 负责 用户开关状态, 功率间歇调制, 定时关闭, 缺水停机. 底层 PWM 仍由 atomizer.c 输出.
// 以下函数可以在不同任务里调用.

#define CONTROL_POWER_MAX_PCT   100
#define CONTROL_TIMER_MAX_MIN   1440    // 0 = 不定时

typedef enum {
    CONTROL_STOP_NONE = 0,  // 上电后还没有停过, 或者正在运行
    CONTROL_STOP_USER,      // 用户关闭 (网页, 串口, 按键)
    CONTROL_STOP_TIMER,     // 定时结束
    CONTROL_STOP_WATER,     // 缺水保护
    CONTROL_STOP_FAULT,     // PWM 驱动返回错误
    CONTROL_STOP_AUTO,      // 自动运行的间歇 (湿度已到, 循环停歇) 或自动运行结束
} control_stop_t;

// 会保存到 NVS 的参数.
typedef struct {
    uint32_t freq_hz;       // BOARD_MIN_FREQ_HZ ~ BOARD_MAX_FREQ_HZ
    uint32_t duty_pct;      // BOARD_MIN_DUTY_PCT ~ BOARD_MAX_DUTY_PCT
    uint32_t power_pct;     // 0 ~ 100, 相对输出量, 不是实测功率
    uint32_t timer_min;     // 0 ~ CONTROL_TIMER_MAX_MIN
} control_params_t;

typedef struct {
    bool on;                    // 用户要求开启. 间歇调制暂停输出时仍为 true
    bool enabled;               // 已接雾化片, 允许打开
    bool automatic;             // 正由自动运行接管 (可能正处在间歇中)
    bool output;                // 此刻 PWM 是否在输出 (间歇调制的瞬时状态)
    control_params_t params;
    uint32_t freq_actual_hz;    // 定时器取整后的实际频率
    uint32_t remaining_s;       // 定时剩余秒数; 不定时或未开启时为 0
    control_stop_t stop_reason; // 最近一次停止的原因
} control_channel_t;

typedef struct {
    control_channel_t ch[BOARD_CH_COUNT];
    bool engine, automatic_gear, waiting, sensor_fault;
    int low, high, min_rpm, max_rpm;
    int rpm, pulse_ms, slot, throttle;
    bool slow, cruise;
    bool water_ok;              // 探头读数: 有水
    bool guard;                 // 缺水保护已启用
    bool blocked;               // 保护启用且缺水: 禁止开启
    uint32_t trip_count;        // 上电以来因缺水而停机的次数
    int64_t last_trip_ms;       // 最近一次缺水停机时的上电时长 (ms); 没有发生过为 -1
} control_status_t;

void control_default_params(control_params_t *p);
bool control_params_valid(const control_params_t *p);

// 在 atomizer_init() 和 water_init() 之后调用. params 为每路的初始参数 (已校验).
// 四路保持关闭.
esp_err_t control_init(const control_params_t params[BOARD_CH_COUNT]);

// 启动控制任务 (水位轮询, 定时, 间歇调制).
esp_err_t control_start(void);

// 哪些通道接了雾化片 (位 0 = P1). 没接的通道任何方式都打不开; 正在运行的会立刻关闭.
void control_set_enabled(uint32_t mask);
uint32_t control_enabled(void);

// 缺水保护生效时开启返回 ESP_ERR_INVALID_STATE, 通道没有启用返回 ESP_ERR_NOT_ALLOWED.
// 关闭总是允许. control_all_on 只打开已启用的通道.
esp_err_t control_set_on(int ch, bool on);
esp_err_t control_all_on(void);
// 用户关闭的次数. control_all_on_if 只在次数仍等于 off_count 时打开, 否则不动并返回
// ESP_ERR_INVALID_VERSION: 准备参数期间用户按了关闭, 不能再打开.
uint32_t control_off_count(void);
esp_err_t control_all_on_if(uint32_t off_count);
void control_all_off(void);
bool control_any_on(void);   // 自动运行接管的通道处在间歇中也算

// 超范围返回 ESP_ERR_INVALID_ARG. 运行中可以直接改.
esp_err_t control_set_freq(int ch, uint32_t freq_hz);
esp_err_t control_set_duty(int ch, uint32_t duty_pct);
esp_err_t control_set_power(int ch, uint32_t power_pct);
// 运行中修改时, 从修改的时刻起按新时长重新计时.
esp_err_t control_set_timer(int ch, uint32_t timer_min);

// 临时改输出频率, 不改保存的参数 (扫频用).
esp_err_t control_try_freq(int ch, uint32_t freq_hz);

// ---- 自动运行 (automation.c) 接管通道 ----
// 接管所有已启用的通道. 已经开着的直接接管; 每路的定时从这一刻起计时.
// 被接管的通道一旦因用户, 定时, 缺水或故障停止, 就退出接管, 自动运行不能再打开它.
// 用户在间歇时手动打开某一路, 这一路也退出接管, 变成普通的手动开启.
esp_err_t control_auto_begin(void);             // 返回值同 control_set_on
void control_auto_drive(bool on);               // 打开或暂停所有仍被接管的通道
void control_auto_end(void);                    // 关闭并放开所有被接管的通道
uint32_t control_auto_members(void);            // 仍被接管的通道

// 缺水保护开关. 上电默认开, 不保存.
void control_set_guard(bool enable);

void control_get_status(control_status_t *out);
void control_get_params(control_params_t out[BOARD_CH_COUNT]);

// 每次参数 (频率, 占空比, 功率, 定时) 变化时加一, 供保存模块判断是否需要写入.
uint32_t control_params_generation(void);

const char *control_stop_name(control_stop_t reason);

// 所有控制命令均在控制锁下处理，更新命令不能重新启动已停机的引擎。
esp_err_t control_engine(int action, int throttle, int pulse_ms, bool slow, bool cruise, bool gear, int low, int high, int min_rpm, int max_rpm);
