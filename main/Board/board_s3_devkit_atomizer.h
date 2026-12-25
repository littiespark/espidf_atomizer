#pragma once
// ESP32-S3-N16R8 最小系统板 + 嘉立创 EDA 工程"雾化驱动板".
// 不要改用: GPIO35/36/37 (N16R8 的八线 PSRAM 占用), GPIO0/3/45/46 (启动配置),
//           GPIO19/20 (USB), GPIO43/44 (串口命令行).

#define BOARD_CH_COUNT          4
// 依次接驱动板 J8 的 3/4/5/6 脚 (CH1_PWM..CH4_PWM). 高电平 MOS 导通.
#define BOARD_PWM_GPIOS         { 14, 13, 12, 11 }

// 从未设置过"已接雾化片"时, 只允许打开 P1 (位 0 = P1).
// 没接雾化片的通道不能输出: 电感的能量没有去处, MOS 管会反复雪崩发热.
#define BOARD_DEFAULT_CH_MASK   0x1

// 接驱动板 J4 的 1 脚 (WATER_OK). LMV331 开漏输出, 用 ESP32 内部上拉到 3.3 V.
// 低 = 缺水或探头开路; 高 = 有水 (J4 没接线时也读到高).
#define BOARD_WATER_GPIO        15

// 板载 BOOT 按键, 按下为低.
#define BOARD_BUTTON_GPIO       0

// 板载三色灯 (按 WS2812 时序驱动, 颜色顺序 GRB). 默认亮度 0~255, 全亮很刺眼.
#define BOARD_RGB_GPIO          48
#define BOARD_RGB_BRIGHTNESS    24

// 温湿度探头 (SHT40 系列, 四根线) 直接插在连续的四个排针上, 由两个 GPIO 供电.
// 红 VCC, 黑 GND, 白 SDA, 黄 SCL. 探头只要零点几 mA, GPIO 带得动.
// 供电两脚相邻且不在两端: 排线插反或错一位时, 电源不会直接反接.
#define BOARD_SENSOR_VCC_GPIO   4
#define BOARD_SENSOR_GND_GPIO   5
#define BOARD_SENSOR_SDA_GPIO   6
#define BOARD_SENSOR_SCL_GPIO   7

// 默认频率: 雾化片标称 108 kHz (用户 2026-12-24 确认). 个体有偏差, 可用 freq 命令微调后改这里.
#define BOARD_DEFAULT_FREQ_HZ   108000
#define BOARD_DEFAULT_DUTY_PCT  30

// 限值按电感 25uH 侧估算: 峰值电流 = 5 V x 导通时间 / 25 uH.
// 最坏情况 90 kHz, 50% 时约 1.1 A, 低于标称饱和电流 1.5 A. 放宽前先重新计算.
#define BOARD_MIN_FREQ_HZ       90000
#define BOARD_MAX_FREQ_HZ       200000
#define BOARD_MIN_DUTY_PCT      5
#define BOARD_MAX_DUTY_PCT      50

// 功率调节: 高频 PWM 不变, 再按下面的周期间歇输出 (功率 75% = 输出 75 ms, 停 25 ms).
// 100 ms 是初始设计值, 未经硬件验证. 四路的输出窗口依次错开 周期/通道数.
#define BOARD_BURST_PERIOD_MS   100
// 同时打开多路时, 每路依次延后这么久再开始输出, 减小 5 V 的启动冲击.
#define BOARD_START_STAGGER_MS  50
