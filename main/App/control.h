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
    bool output;                // 此刻 PWM 是否在输出 (间歇调制的瞬时状态)
    control_params_t params;
    uint32_t freq_actual_hz;    // 定时器取整后的实际频率
    uint32_t remaining_s;       // 定时剩余秒数; 不定时或未开启时为 0
    control_stop_t stop_reason; // 最近一次停止的原因
} control_channel_t;

typedef struct {
    control_channel_t ch[BOARD_CH_COUNT];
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

// 缺水保护生效时开启返回 ESP_ERR_INVALID_STATE. 关闭总是允许.
esp_err_t control_set_on(int ch, bool on);
esp_err_t control_all_on(void);
void control_all_off(void);
bool control_any_on(void);

// 超范围返回 ESP_ERR_INVALID_ARG. 运行中可以直接改.
esp_err_t control_set_freq(int ch, uint32_t freq_hz);
esp_err_t control_set_duty(int ch, uint32_t duty_pct);
esp_err_t control_set_power(int ch, uint32_t power_pct);
// 运行中修改时, 从修改的时刻起按新时长重新计时.
esp_err_t control_set_timer(int ch, uint32_t timer_min);

// 缺水保护开关. 上电默认开, 不保存.
void control_set_guard(bool enable);

void control_get_status(control_status_t *out);
void control_get_params(control_params_t out[BOARD_CH_COUNT]);

// 每次参数 (频率, 占空比, 功率, 定时) 变化时加一, 供保存模块判断是否需要写入.
uint32_t control_params_generation(void);

const char *control_stop_name(control_stop_t reason);
