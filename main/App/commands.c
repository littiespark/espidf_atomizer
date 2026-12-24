#include "commands.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "atomizer.h"
#include "board.h"
#include "esp_check.h"
#include "esp_console.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "led.h"
#include "water.h"

static const char *TAG = "cmd";

// "1".."4" 或 "all" -> [first, last]
static bool parse_channels(const char *s, int *first, int *last)
{
    if (strcmp(s, "all") == 0) {
        *first = 0;
        *last = BOARD_CH_COUNT - 1;
        return true;
    }
    if (s[0] >= '1' && s[0] < '1' + BOARD_CH_COUNT && s[1] == '\0') {
        *first = *last = s[0] - '1';
        return true;
    }
    printf("通道应为 1~%d 或 all\n", BOARD_CH_COUNT);
    return false;
}

static bool parse_number(const char *s, uint32_t *value)
{
    char *end = NULL;
    unsigned long v = strtoul(s, &end, 10);
    if (s[0] < '0' || s[0] > '9' || *end != '\0') {
        printf("不是有效的数字: %s\n", s);
        return false;
    }
    *value = v;
    return true;
}

static void print_channel(int ch)
{
    atomizer_state_t st = atomizer_get(ch);
    printf("CH%d  %s  %" PRIu32 " Hz  %" PRIu32 "%%\n", ch + 1, st.on ? "开" : "关",
           st.freq_hz, st.duty_pct);
}

static esp_err_t turn_on(int first, int last)
{
    for (int ch = first; ch <= last; ch++) {
        if (ch > first) {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        esp_err_t err = atomizer_set_on(ch, true);
        if (err == ESP_ERR_INVALID_STATE) {
            printf("缺水或探头开路, 没有打开. 没装探头时可用 guard off 关闭保护\n");
        }
        if (err != ESP_OK) {
            return err;
        }
    }
    return ESP_OK;
}

esp_err_t commands_all_on(void)
{
    return turn_on(0, BOARD_CH_COUNT - 1);
}

static int cmd_status(int argc, char **argv)
{
    for (int ch = 0; ch < BOARD_CH_COUNT; ch++) {
        print_channel(ch);
    }
    printf("水位: %s, 缺水保护: %s\n", water_ok() ? "有水" : "缺水或探头开路",
           water_guard() ? "开" : "关");
    return 0;
}

static int cmd_on(int argc, char **argv)
{
    int first, last;
    if (argc != 2 || !parse_channels(argv[1], &first, &last)) {
        printf("用法: on <1-4|all>\n");
        return 1;
    }
    return turn_on(first, last) == ESP_OK ? 0 : 1;
}

static int cmd_off(int argc, char **argv)
{
    int first, last;
    if (argc != 2 || !parse_channels(argv[1], &first, &last)) {
        printf("用法: off <1-4|all>\n");
        return 1;
    }
    for (int ch = first; ch <= last; ch++) {
        ESP_ERROR_CHECK(atomizer_set_on(ch, false));
    }
    return 0;
}

static int set_param(int argc, char **argv, esp_err_t (*set)(int, uint32_t), const char *usage)
{
    int first, last;
    uint32_t value;
    if (argc != 3 || !parse_channels(argv[1], &first, &last) || !parse_number(argv[2], &value)) {
        printf("用法: %s\n", usage);
        return 1;
    }
    for (int ch = first; ch <= last; ch++) {
        if (set(ch, value) != ESP_OK) {
            printf("设置失败, 检查范围: %s\n", usage);
            return 1;
        }
        print_channel(ch);
    }
    return 0;
}

#define STR_(x) #x
#define STR(x) STR_(x)

static int cmd_freq(int argc, char **argv)
{
    return set_param(argc, argv, atomizer_set_freq,
                     "freq <1-4|all> <" STR(BOARD_MIN_FREQ_HZ) "-" STR(BOARD_MAX_FREQ_HZ) " Hz>");
}

static int cmd_duty(int argc, char **argv)
{
    return set_param(argc, argv, atomizer_set_duty,
                     "duty <1-4|all> <" STR(BOARD_MIN_DUTY_PCT) "-" STR(BOARD_MAX_DUTY_PCT) " %>");
}

static int cmd_guard(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "on") == 0) {
        water_set_guard(true);
    } else if (argc == 2 && strcmp(argv[1], "off") == 0) {
        water_set_guard(false);
    } else {
        printf("用法: guard <on|off>\n");
        return 1;
    }
    printf("缺水保护: %s\n", water_guard() ? "开" : "关, 干烧可能损坏雾化片");
    return 0;
}

static int cmd_led(int argc, char **argv)
{
    led_config_t cfg = led_get();
    bool ok = true;

    if (argc == 2) {
        led_mode_t mode = led_mode_from_name(argv[1]);
        ok = mode != LED_MODE_COUNT;
        cfg.mode = mode;
    } else if (argc == 3 && strcmp(argv[1], "color") == 0) {
        char *end = NULL;
        cfg.color = strtoul(argv[2], &end, 16);
        ok = strlen(argv[2]) == 6 && *end == '\0';
        if (cfg.mode != LED_BREATHE) {
            cfg.mode = LED_SOLID;
        }
    } else if (argc == 3 && strcmp(argv[1], "bright") == 0) {
        ok = parse_number(argv[2], &cfg.brightness) && cfg.brightness <= 255;
    } else if (argc != 1) {
        ok = false;
    }
    if (!ok) {
        printf("用法: led <灯光> | led color <RRGGBB> | led bright <0-255>\n灯光:");
        for (int i = 0; i < LED_MODE_COUNT; i++) {
            printf(" %s", led_mode_name((led_mode_t)i));
        }
        printf("\n");
        return 1;
    }
    if (argc > 1 && led_set(&cfg) != ESP_OK) {
        printf("灯光已切换, 但保存失败, 重启后会丢失\n");
    }
    printf("灯光 %s, 颜色 %06" PRIX32 ", 亮度 %" PRIu32 "\n",
           led_mode_name((led_mode_t)cfg.mode), cfg.color, cfg.brightness);
    return 0;
}

esp_err_t commands_start(void)
{
    esp_console_repl_t *repl = NULL;
    esp_console_repl_config_t repl_cfg = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
    repl_cfg.prompt = "atomizer>";
    const esp_console_dev_uart_config_t uart_cfg = ESP_CONSOLE_DEV_UART_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_console_new_repl_uart(&uart_cfg, &repl_cfg, &repl), TAG, "repl");

    static const esp_console_cmd_t cmds[] = {
        { .command = "status", .help = "显示四路状态和水位", .func = cmd_status },
        { .command = "on", .help = "打开雾化: on <1-4|all>", .func = cmd_on },
        { .command = "off", .help = "关闭雾化: off <1-4|all>", .func = cmd_off },
        { .command = "freq", .help = "设置频率 (Hz): freq <1-4|all> <Hz>", .func = cmd_freq },
        { .command = "duty", .help = "设置占空比 (%): duty <1-4|all> <百分比>", .func = cmd_duty },
        { .command = "guard", .help = "缺水保护: guard <on|off>", .func = cmd_guard },
        { .command = "led", .help = "灯光: led <名字> | led color <RRGGBB> | led bright <0-255>", .func = cmd_led },
    };
    for (size_t i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++) {
        ESP_RETURN_ON_ERROR(esp_console_cmd_register(&cmds[i]), TAG, "register");
    }
    return esp_console_start_repl(repl);
}
