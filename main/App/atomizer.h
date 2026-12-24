#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

// 通道号 ch 从 0 开始. 以下函数可以在不同任务里调用.
typedef struct {
    bool on;
    uint32_t freq_hz;   // 实际输出频率 (取整后)
    uint32_t duty_pct;
} atomizer_state_t;

// 初始化后四路输出都是低电平 (关).
esp_err_t atomizer_init(void);

// 缺水保护生效时打开会返回 ESP_ERR_INVALID_STATE. 关闭总是允许.
esp_err_t atomizer_set_on(int ch, bool on);
void atomizer_all_off(void);
bool atomizer_any_on(void);

// 超出 board.h 限值返回 ESP_ERR_INVALID_ARG. 运行中可以直接改.
esp_err_t atomizer_set_freq(int ch, uint32_t freq_hz);
esp_err_t atomizer_set_duty(int ch, uint32_t duty_pct);
atomizer_state_t atomizer_get(int ch);

// 禁止输出: 置 true 时立即关闭四路, 并拒绝再打开; 置 false 后不会自动恢复.
void atomizer_set_inhibit(bool inhibit);
