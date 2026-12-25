#include "led.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "control.h"
#include "board.h"
#include "driver/rmt_tx.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "nvs.h"
#include "water.h"

static const char *TAG = "led";

#define RMT_HZ      10000000    // 0.1 us/tick
#define BLINK_MS    500
#define SAVE_DELAY_MS   2000
#define SAVE_RETRY_MS   10000
#define REFRESH_MS  1000        // 定时重发, 灯受干扰变色后能自己恢复

typedef struct {
    uint8_t r, g, b;
} rgb_t;

static const char *const s_names[LED_MODE_COUNT] = {
    [LED_STATUS] = "status",   [LED_OFF] = "off",       [LED_SOLID] = "solid",
    [LED_BREATHE] = "breathe", [LED_RAINBOW] = "rainbow", [LED_AURORA] = "aurora",
    [LED_OCEAN] = "ocean",     [LED_CANDLE] = "candle", [LED_SUNSET] = "sunset",
};

static rmt_channel_handle_t s_chan;
static rmt_encoder_handle_t s_encoder;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static int s_save_in_ms;                // 还有多久写入 Flash, 0 = 没有要保存的
static led_config_t s_cfg = {
    .mode = LED_STATUS,
    .color = 0x20A0FF,
    .brightness = BOARD_RGB_BRIGHTNESS,
};

static bool valid(const led_config_t *cfg)
{
    return cfg->mode < LED_MODE_COUNT && cfg->color <= 0xFFFFFF && cfg->brightness <= 255;
}

static void load(void)
{
    nvs_handle_t nvs;
    if (nvs_open("led", NVS_READONLY, &nvs) != ESP_OK) {
        return;     // 从未保存过
    }
    led_config_t cfg;
    size_t len = sizeof(cfg);
    if (nvs_get_blob(nvs, "cfg", &cfg, &len) == ESP_OK && len == sizeof(cfg) && valid(&cfg)) {
        s_cfg = cfg;
    }
    nvs_close(nvs);
}

static esp_err_t save(const led_config_t *cfg)
{
    nvs_handle_t nvs;
    ESP_RETURN_ON_ERROR(nvs_open("led", NVS_READWRITE, &nvs), TAG, "nvs open");
    esp_err_t err = nvs_set_blob(nvs, "cfg", cfg, sizeof(*cfg));
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);
    return err;
}

esp_err_t led_init(void)
{
    load();

    rmt_channel_handle_t chan = NULL;
    const rmt_tx_channel_config_t chan_cfg = {
        .gpio_num = BOARD_RGB_GPIO,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = RMT_HZ,
        .mem_block_symbols = SOC_RMT_MEM_WORDS_PER_CHANNEL,
        .trans_queue_depth = 1,
    };
    ESP_RETURN_ON_ERROR(rmt_new_tx_channel(&chan_cfg, &chan), TAG, "channel");

    // WS2812: 0 = 高 0.3 us + 低 0.9 us, 1 = 高 0.9 us + 低 0.3 us.
    const rmt_bytes_encoder_config_t enc_cfg = {
        .bit0 = { .level0 = 1, .duration0 = 3, .level1 = 0, .duration1 = 9 },
        .bit1 = { .level0 = 1, .duration0 = 9, .level1 = 0, .duration1 = 3 },
        .flags.msb_first = 1,
    };
    ESP_RETURN_ON_ERROR(rmt_new_bytes_encoder(&enc_cfg, &s_encoder), TAG, "encoder");
    ESP_RETURN_ON_ERROR(rmt_enable(chan), TAG, "enable");
    s_chan = chan;
    return ESP_OK;
}

led_config_t led_get(void)
{
    portENTER_CRITICAL(&s_mux);
    led_config_t cfg = s_cfg;
    portEXIT_CRITICAL(&s_mux);
    return cfg;
}

esp_err_t led_set(const led_config_t *cfg)
{
    if (!valid(cfg)) {
        return ESP_ERR_INVALID_ARG;
    }
    portENTER_CRITICAL(&s_mux);
    if (memcmp(&s_cfg, cfg, sizeof(s_cfg)) != 0) {
        s_cfg = *cfg;
        s_save_in_ms = SAVE_DELAY_MS;
    }
    portEXIT_CRITICAL(&s_mux);
    return ESP_OK;
}

static void save_if_due(int period_ms)
{
    portENTER_CRITICAL(&s_mux);
    const bool pending = s_save_in_ms > 0;
    s_save_in_ms = s_save_in_ms > period_ms ? s_save_in_ms - period_ms : 0;
    const bool due = pending && s_save_in_ms == 0;
    const led_config_t cfg = s_cfg;
    portEXIT_CRITICAL(&s_mux);
    if (due && save(&cfg) != ESP_OK) {
        ESP_LOGW(TAG, "灯光设置保存失败, 稍后重试");
        portENTER_CRITICAL(&s_mux);
        if (s_save_in_ms == 0) {
            s_save_in_ms = SAVE_RETRY_MS;
        }
        portEXIT_CRITICAL(&s_mux);
    }
}

const char *led_mode_name(led_mode_t mode)
{
    return mode < LED_MODE_COUNT ? s_names[mode] : "?";
}

led_mode_t led_mode_from_name(const char *name)
{
    for (int i = 0; i < LED_MODE_COUNT; i++) {
        if (strcmp(name, s_names[i]) == 0) {
            return (led_mode_t)i;
        }
    }
    return LED_MODE_COUNT;
}

static rgb_t from_hex(uint32_t color)
{
    return (rgb_t){ color >> 16, color >> 8, color };
}

static rgb_t scale(rgb_t c, uint32_t level)
{
    return (rgb_t){ c.r * level / 255, c.g * level / 255, c.b * level / 255 };
}

static uint8_t mix8(uint8_t a, uint8_t b, uint32_t t)
{
    return (a * (255 - t) + b * t) / 255;
}

// 三角波 0~255~0
static uint32_t triangle(uint32_t ms, uint32_t cycle_ms)
{
    uint32_t p = (ms % cycle_ms) * 510 / cycle_ms;
    return p <= 255 ? p : 510 - p;
}

// 在一圈颜色之间平滑过渡, cycle_ms 走完一圈
static rgb_t palette(const uint32_t *colors, uint32_t count, uint32_t ms, uint32_t cycle_ms)
{
    uint32_t pos = (uint64_t)(ms % cycle_ms) * count * 256 / cycle_ms;
    rgb_t a = from_hex(colors[pos / 256]);
    rgb_t b = from_hex(colors[(pos / 256 + 1) % count]);
    uint32_t t = pos % 256;
    return (rgb_t){ mix8(a.r, b.r, t), mix8(a.g, b.g, t), mix8(a.b, b.b, t) };
}

static uint32_t candle_level(void)
{
    static int level = 200, target = 200;
    if (abs(target - level) < 8) {
        target = 110 + esp_random() % 146;
    }
    level += (target - level) / 4 + (target > level ? 1 : -1);
    return level < 0 ? 0 : level > 255 ? 255 : level;
}

static rgb_t render(const led_config_t *cfg, uint32_t ms)
{
    static const uint32_t rainbow[] = { 0xFF0000, 0xFFFF00, 0x00FF00, 0x00FFFF, 0x0000FF, 0xFF00FF };
    static const uint32_t aurora[] = { 0x00FF60, 0x00C8A0, 0x2040FF, 0x9020E0, 0x00E080 };
    static const uint32_t ocean[] = { 0x0010A0, 0x0060FF, 0x00C0C0, 0x0040D0 };
    static const uint32_t sunset[] = { 0xFF3000, 0xFF7000, 0xFF2050, 0x9010A0 };
#define PALETTE(p, cycle_ms) palette(p, sizeof(p) / sizeof(p[0]), ms, cycle_ms)

    switch (cfg->mode) {
    case LED_STATUS:
        return control_any_on() ? from_hex(0x0000FF)
               : water_guard()   ? from_hex(0x00FF00)
                                 : from_hex(0xFFFF00);
    case LED_SOLID:
        return from_hex(cfg->color);
    case LED_BREATHE: {
        // 平方后更接近人眼感受到的均匀变化
        uint32_t t = triangle(ms, 4000);
        return scale(from_hex(cfg->color), 8 + t * t * 247 / (255 * 255));
    }
    case LED_RAINBOW:
        return PALETTE(rainbow, 12000);
    case LED_AURORA:
        return scale(PALETTE(aurora, 20000), 130 + triangle(ms, 7000) * 125 / 255);
    case LED_OCEAN:
        return scale(PALETTE(ocean, 14000), 90 + triangle(ms, 5000) * 165 / 255);
    case LED_CANDLE:
        return scale(from_hex(0xFF6A10), candle_level());
    case LED_SUNSET:
        return PALETTE(sunset, 24000);
    default:
        return (rgb_t){ 0 };
    }
#undef PALETTE
}

void led_poll(int period_ms)
{
    static uint8_t sent[3];     // 发送期间驱动直接读这里, 必须是静态的
    static uint32_t now_ms;
    static int since_sent_ms = REFRESH_MS;

    save_if_due(period_ms);
    if (!s_chan) {
        return;
    }
    now_ms += period_ms;
    since_sent_ms += period_ms;

    const led_config_t cfg = led_get();
    rgb_t c;
    if (water_guard() && !water_ok()) {
        // 报警用固定亮度, 灯光调暗或关闭时也看得见
        c = scale(from_hex(now_ms / BLINK_MS % 2 ? 0 : 0xFF0000), BOARD_RGB_BRIGHTNESS);
    } else {
        c = scale(render(&cfg, now_ms), cfg.brightness);
    }

    const uint8_t grb[3] = { c.g, c.r, c.b };
    if (memcmp(grb, sent, sizeof(sent)) == 0 && since_sent_ms < REFRESH_MS) {
        return;
    }
    // 一帧约 30 us, 轮询间隔远大于它, 上一帧必定已发完; 间隔同时充当复位时间.
    memcpy(sent, grb, sizeof(sent));
    const rmt_transmit_config_t tx_cfg = { .flags.queue_nonblocking = 1 };
    if (rmt_transmit(s_chan, s_encoder, sent, sizeof(sent), &tx_cfg) == ESP_OK) {
        since_sent_ms = 0;
    } else {
        since_sent_ms = REFRESH_MS;
    }
}
