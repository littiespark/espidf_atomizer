#include "water.h"

#include <stdatomic.h>

#include "atomizer.h"
#include "board.h"
#include "driver/gpio.h"
#include "esp_log.h"

static const char *TAG = "water";

#define DEBOUNCE_MS 500

static atomic_bool s_ok;                // 初值 false: 缺水
static atomic_bool s_guard = true;

esp_err_t water_init(void)
{
    const gpio_config_t cfg = {
        .pin_bit_mask = 1ULL << BOARD_WATER_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    esp_err_t err = gpio_config(&cfg);
    atomizer_set_inhibit(true);
    return err;
}

void water_poll(int period_ms)
{
    static int changed_ms;
    static bool inhibited = true;

    bool ok = s_ok;
    bool raw = gpio_get_level(BOARD_WATER_GPIO) != 0;
    if (raw == ok) {
        changed_ms = 0;
    } else if ((changed_ms += period_ms) >= DEBOUNCE_MS) {
        changed_ms = 0;
        s_ok = ok = raw;
        ESP_LOGW(TAG, "%s", ok ? "有水" : "缺水或探头开路");
    }

    bool inhibit = s_guard && !ok;
    if (inhibit != inhibited) {
        inhibited = inhibit;
        atomizer_set_inhibit(inhibit);
        if (inhibit) {
            ESP_LOGW(TAG, "缺水保护: 四路雾化已关闭, 加水后需要重新打开");
        }
    }
}

bool water_ok(void)
{
    return s_ok;
}

void water_set_guard(bool enable)
{
    s_guard = enable;
}

bool water_guard(void)
{
    return s_guard;
}
