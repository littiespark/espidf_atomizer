#pragma once
#include <stdint.h>
#include "esp_err.h"

// 板载三色灯. 缺水保护生效时, 不管选了哪种灯光都显示红闪.
typedef enum {
    LED_STATUS = 0, // 状态指示: 绿 = 待机, 蓝 = 雾化中, 黄 = 待机且缺水保护已关
    LED_OFF,
    LED_SOLID,      // 单色常亮
    LED_BREATHE,    // 单色呼吸
    LED_RAINBOW,    // 彩虹循环
    LED_AURORA,     // 极光: 绿、青、紫缓慢变化
    LED_OCEAN,      // 海浪: 蓝、青缓慢起伏
    LED_CANDLE,     // 烛光: 暖色随机闪动
    LED_SUNSET,     // 日落: 红、橙、粉紫缓慢变化
    LED_MODE_COUNT,
} led_mode_t;

typedef struct {
    uint32_t mode;          // led_mode_t
    uint32_t color;         // 0xRRGGBB, 用于 LED_SOLID 和 LED_BREATHE
    uint32_t brightness;    // 0~255
} led_config_t;

// 需要先初始化 NVS. 会读回上次保存的灯光设置.
esp_err_t led_init(void);

// 每 period_ms 调用一次. 初始化失败时只负责保存设置.
void led_poll(int period_ms);

led_config_t led_get(void);

// 立即生效, 停止变化 2 秒后由 led_poll 写入 Flash (网页拖动滑块时每秒会改十来次).
// 参数超范围返回 ESP_ERR_INVALID_ARG.
esp_err_t led_set(const led_config_t *cfg);

// 命令行用的名字, 如 "aurora". 查不到返回 LED_MODE_COUNT.
const char *led_mode_name(led_mode_t mode);
led_mode_t led_mode_from_name(const char *name);
