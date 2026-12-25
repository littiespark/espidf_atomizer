#include "commands.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "auth.h"
#include "automation.h"
#include "board.h"
#include "control.h"
#include "esp_check.h"
#include "esp_console.h"
#include "led.h"
#include "sensor.h"
#include "settings_store.h"
#include "wifi_manager.h"

static const char *TAG = "cmd";

// 串口和网页都通过 control.h 操作, 两边看到的是同一份状态.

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

static const char *stop_text(control_stop_t reason)
{
    switch (reason) {
    case CONTROL_STOP_USER:  return "手动关闭";
    case CONTROL_STOP_TIMER: return "定时结束";
    case CONTROL_STOP_WATER: return "缺水停机";
    case CONTROL_STOP_FAULT: return "驱动错误";
    case CONTROL_STOP_AUTO:  return "自动暂停";
    default:                 return "-";
    }
}

static void print_channel(const control_status_t *st, int ch)
{
    const control_channel_t *c = &st->ch[ch];
    printf("CH%d  %s  %" PRIu32 " Hz  %" PRIu32 "%%  功率 %" PRIu32 "%%  定时 %" PRIu32 " 分",
           ch + 1, c->on ? "开" : "关", c->freq_actual_hz, c->params.duty_pct,
           c->params.power_pct, c->params.timer_min);
    if (c->on && c->remaining_s) {
        printf("  剩余 %" PRIu32 " 秒", c->remaining_s);
    }
    if (!c->on && c->stop_reason != CONTROL_STOP_NONE) {
        printf("  (%s)", stop_text(c->stop_reason));
    }
    printf("\n");
}

static void print_channels(int first, int last)
{
    control_status_t st;
    control_get_status(&st);
    for (int ch = first; ch <= last; ch++) {
        print_channel(&st, ch);
    }
}

static esp_err_t turn_on(int first, int last)
{
    const esp_err_t err = first == last ? control_set_on(first, true) : control_all_on();
    if (err == ESP_ERR_INVALID_STATE) {
        printf("缺水或探头开路, 没有打开. 没装探头时可用 guard off 关闭保护\n");
    } else if (err == ESP_ERR_NOT_ALLOWED) {
        printf("这一路没有标记为已接雾化片, 没有打开. 接好后在网页的雾化控制页启用\n");
    }
    return err;
}

// 四路依次打开, 每路间隔 BOARD_START_STAGGER_MS (由控制层错开, 不阻塞调用者).
esp_err_t commands_all_on(void)
{
    return control_all_on();
}

static int cmd_status(int argc, char **argv)
{
    control_status_t st;
    control_get_status(&st);
    for (int ch = 0; ch < BOARD_CH_COUNT; ch++) {
        print_channel(&st, ch);
    }
    printf("水位: %s, 缺水保护: %s, 参数保存: %s\n", st.water_ok ? "有水" : "缺水或探头开路",
           st.guard ? "开" : "关", settings_state_name(settings_state()));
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
        control_set_on(ch, false);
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
    }
    print_channels(first, last);
    return 0;
}

#define STR_(x) #x
#define STR(x) STR_(x)

static int cmd_freq(int argc, char **argv)
{
    return set_param(argc, argv, control_set_freq,
                     "freq <1-4|all> <" STR(BOARD_MIN_FREQ_HZ) "-" STR(BOARD_MAX_FREQ_HZ) " Hz>");
}

static int cmd_duty(int argc, char **argv)
{
    return set_param(argc, argv, control_set_duty,
                     "duty <1-4|all> <" STR(BOARD_MIN_DUTY_PCT) "-" STR(BOARD_MAX_DUTY_PCT) " %>");
}

static int cmd_power(int argc, char **argv)
{
    return set_param(argc, argv, control_set_power,
                     "power <1-4|all> <0-" STR(CONTROL_POWER_MAX_PCT) " %>");
}

static int cmd_timer(int argc, char **argv)
{
    return set_param(argc, argv, control_set_timer,
                     "timer <1-4|all> <0-" STR(CONTROL_TIMER_MAX_MIN) " 分钟, 0 = 不定时>");
}

static int cmd_guard(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "on") == 0) {
        control_set_guard(true);
    } else if (argc == 2 && strcmp(argv[1], "off") == 0) {
        control_set_guard(false);
    } else {
        printf("用法: guard <on|off>\n");
        return 1;
    }
    control_status_t st;
    control_get_status(&st);
    printf("缺水保护: %s\n", st.guard ? "开" : "关, 干烧可能损坏雾化片. 重启后恢复为开");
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
        printf("灯光参数无效, 没有切换\n");
    }
    printf("灯光 %s, 颜色 %06" PRIX32 ", 亮度 %" PRIu32 "\n",
           led_mode_name((led_mode_t)cfg.mode), cfg.color, cfg.brightness);
    return 0;
}

static int cmd_wifi(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "clear") == 0) {
        if (wifi_mgr_clear() != ESP_OK) {
            printf("WiFi 未启动或正忙\n");
            return 1;
        }
        printf("已清除保存的 WiFi, 进入热点配网\n");
        return 0;
    }
    if (argc != 1) {
        printf("用法: wifi | wifi clear\n");
        return 1;
    }
    wifi_mgr_status_t st;
    wifi_mgr_get_status(&st);
    if (!st.started) {
        printf("WiFi 未启动\n");
        return 0;
    }
    printf("模式 %s\n", st.mode);
    if (st.sta_configured) {
        printf("路由器 %s: %s", st.sta_ssid, st.sta_connected ? "已连接" : "未连接");
        if (st.sta_connected) {
            printf(", http://%s 或 http://wuhuaqi.local, 信号 %d dBm", st.sta_ip, st.rssi);
        }
        printf("\n");
    } else {
        printf("没有保存的路由器\n");
    }
    // 热点密码只在这里显示: 要拿到它必须接上本机串口.
    char pass[WIFI_MGR_AP_PASS_LEN + 1];
    wifi_mgr_get_ap_password(pass, sizeof(pass));
    printf("热点 %s (%s), 密码 %s, http://wuhuaqi.com 或 http://%s\n", st.ap_ssid,
           st.ap_on ? "已开启" : "已关闭", pass, st.ap_ip);
    memset(pass, 0, sizeof(pass));
    return 0;
}

// 管理口令只在这里显示: 要拿到它必须接上本机串口.
static int cmd_admin(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "new") == 0) {
        if (auth_regenerate() != ESP_OK) {
            printf("新口令已生效, 但保存失败, 重启后会再换一个\n");
        }
    } else if (argc != 1) {
        printf("用法: admin | admin new\n");
        return 1;
    }
    char key[AUTH_KEY_LEN + 1];
    auth_get_key(key, sizeof(key));
    if (key[0] == '\0') {
        printf("网页服务没有启动, 没有管理口令\n");
        return 1;
    }
    printf("网页管理口令: %s\n经路由器访问网页时, 第一次修改设置要输入它. 从本机热点访问不需要.\n", key);
    memset(key, 0, sizeof(key));
    return 0;
}

static int cmd_sensor(int argc, char **argv)
{
    sensor_reading_t r;
    sensor_get(&r);
    if (r.valid) {
        printf("%s: %.1f C, %.1f %%RH\n", sensor_model_name(r.model), (double)r.temp_c,
               (double)r.rh_pct);
    } else {
        printf("没有读到温湿度传感器. 接线: 红 GPIO%d, 黑 GPIO%d, 白 GPIO%d, 黄 GPIO%d\n",
               BOARD_SENSOR_VCC_GPIO, BOARD_SENSOR_GND_GPIO, BOARD_SENSOR_SDA_GPIO,
               BOARD_SENSOR_SCL_GPIO);
    }
    return 0;
}

static int cmd_auto(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "off") == 0) {
        automation_stop();
    } else if (argc == 2) {
        const auto_mode_t mode = strcmp(argv[1], "humidity") == 0 ? AUTO_HUMIDITY
                                 : strcmp(argv[1], "cycle") == 0  ? AUTO_CYCLE
                                                                  : AUTO_OFF;
        if (mode == AUTO_OFF) {
            printf("用法: auto | auto <humidity|cycle|off>\n");
            return 1;
        }
        const esp_err_t err = automation_run(mode);
        if (err != ESP_OK) {
            printf("%s\n", err == ESP_ERR_INVALID_STATE ? "缺水或探头开路, 没有启动"
                           : err == ESP_ERR_NOT_FOUND    ? "没有读到温湿度传感器, 没有启动"
                                                         : "没有启用的通道, 没有启动");
            return 1;
        }
    }
    automation_status_t st;
    automation_get_status(&st);
    printf("自动运行: %s, 目标湿度 %u%%, 循环 开 %u 分 / 停 %u 分, 每日计划 %s\n",
           automation_mode_name(st.mode), st.config.target_rh, st.config.cycle_on_min,
           st.config.cycle_off_min, st.schedule_on ? "开" : "关");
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
        { .command = "power", .help = "设置功率 (%): power <1-4|all> <0-100>", .func = cmd_power },
        { .command = "timer", .help = "定时关闭 (分钟): timer <1-4|all> <0-1440>", .func = cmd_timer },
        { .command = "guard", .help = "缺水保护: guard <on|off>", .func = cmd_guard },
        { .command = "led", .help = "灯光: led <名字> | led color <RRGGBB> | led bright <0-255>", .func = cmd_led },
        { .command = "sensor", .help = "温湿度读数", .func = cmd_sensor },
        { .command = "auto", .help = "自动运行: auto | auto <humidity|cycle|off>", .func = cmd_auto },
        { .command = "wifi", .help = "网络状态和热点密码: wifi | wifi clear", .func = cmd_wifi },
        { .command = "admin", .help = "网页管理口令: admin | admin new (换新口令)", .func = cmd_admin },
    };
    for (size_t i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++) {
        ESP_RETURN_ON_ERROR(esp_console_cmd_register(&cmds[i]), TAG, "register");
    }
    return esp_console_start_repl(repl);
}
