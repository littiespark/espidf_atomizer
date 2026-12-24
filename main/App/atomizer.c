#include "atomizer.h"

#include "board.h"
#include "driver/mcpwm_prelude.h"
#include "esp_check.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "atomizer";

// 用 MCPWM 而不是 LEDC: 108 kHz 下每步约 0.15 kHz, 没有小数分频抖动,
// 而且每路有独立定时器, 可以各自对准雾化片的谐振频率.
#define TICK_HZ 80000000u

// ESP32-S3 每个 MCPWM 单元有 3 个定时器. IDF 6.0 删除了对应的 SOC_ 宏, 所以写在这里.
#define TIMERS_PER_GROUP 3

typedef struct {
    mcpwm_timer_handle_t timer;
    mcpwm_cmpr_handle_t cmpr;
    mcpwm_gen_handle_t gen;
    uint32_t period;    // 当前周期 (tick)
    uint32_t duty_pct;
    bool on;
} channel_t;

static channel_t s_ch[BOARD_CH_COUNT];
static SemaphoreHandle_t s_lock;
static bool s_inhibit;

static uint32_t period_for(uint32_t freq_hz)
{
    return (TICK_HZ + freq_hz / 2) / freq_hz;
}

static bool valid_ch(int ch)
{
    return ch >= 0 && ch < BOARD_CH_COUNT;
}

static void lock(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
}

static void unlock(void)
{
    xSemaphoreGive(s_lock);
}

// 强制低电平使 MOS 保持关断; 定时器一直运行.
static esp_err_t output_locked(channel_t *c, bool on)
{
    esp_err_t err = mcpwm_generator_set_force_level(c->gen, on ? -1 : 0, true);
    if (err == ESP_OK) {
        c->on = on;
    }
    return err;
}

// 周期和比较值都在计数归零时生效, 两次写入可能落在不同周期.
// 按下面的顺序写, 中间状态的比较值始终小于周期, MOS 不会整周期导通.
static esp_err_t apply_locked(channel_t *c, uint32_t period, uint32_t duty_pct)
{
    uint32_t compare = period * duty_pct / 100;
    if (period < c->period) {
        ESP_RETURN_ON_ERROR(mcpwm_comparator_set_compare_value(c->cmpr, compare), TAG, "compare");
        ESP_RETURN_ON_ERROR(mcpwm_timer_set_period(c->timer, period), TAG, "period");
    } else {
        ESP_RETURN_ON_ERROR(mcpwm_timer_set_period(c->timer, period), TAG, "period");
        ESP_RETURN_ON_ERROR(mcpwm_comparator_set_compare_value(c->cmpr, compare), TAG, "compare");
    }
    c->period = period;
    c->duty_pct = duty_pct;
    return ESP_OK;
}

static esp_err_t channel_init(channel_t *c, int index, int gpio)
{
    // CH1~CH3 用单元 0, CH4 用单元 1.
    const int group = index / TIMERS_PER_GROUP;
    c->period = period_for(BOARD_DEFAULT_FREQ_HZ);

    const mcpwm_timer_config_t timer_cfg = {
        .group_id = group,
        .clk_src = MCPWM_TIMER_CLK_SRC_DEFAULT,
        .resolution_hz = TICK_HZ,
        .count_mode = MCPWM_TIMER_COUNT_MODE_UP,
        .period_ticks = c->period,
        .flags.update_period_on_empty = true,
    };
    ESP_RETURN_ON_ERROR(mcpwm_new_timer(&timer_cfg, &c->timer), TAG, "timer");

    mcpwm_oper_handle_t oper = NULL;
    const mcpwm_operator_config_t oper_cfg = { .group_id = group };
    ESP_RETURN_ON_ERROR(mcpwm_new_operator(&oper_cfg, &oper), TAG, "operator");
    ESP_RETURN_ON_ERROR(mcpwm_operator_connect_timer(oper, c->timer), TAG, "connect");

    const mcpwm_comparator_config_t cmpr_cfg = { .flags.update_cmp_on_tez = true };
    ESP_RETURN_ON_ERROR(mcpwm_new_comparator(oper, &cmpr_cfg, &c->cmpr), TAG, "comparator");

    const mcpwm_generator_config_t gen_cfg = { .gen_gpio_num = gpio };
    ESP_RETURN_ON_ERROR(mcpwm_new_generator(oper, &gen_cfg, &c->gen), TAG, "generator");
    ESP_RETURN_ON_ERROR(output_locked(c, false), TAG, "force low");

    ESP_RETURN_ON_ERROR(apply_locked(c, c->period, BOARD_DEFAULT_DUTY_PCT), TAG, "defaults");
    ESP_RETURN_ON_ERROR(mcpwm_generator_set_action_on_timer_event(c->gen,
        MCPWM_GEN_TIMER_EVENT_ACTION(MCPWM_TIMER_DIRECTION_UP, MCPWM_TIMER_EVENT_EMPTY,
                                     MCPWM_GEN_ACTION_HIGH)), TAG, "action high");
    ESP_RETURN_ON_ERROR(mcpwm_generator_set_action_on_compare_event(c->gen,
        MCPWM_GEN_COMPARE_EVENT_ACTION(MCPWM_TIMER_DIRECTION_UP, c->cmpr,
                                       MCPWM_GEN_ACTION_LOW)), TAG, "action low");
    ESP_RETURN_ON_ERROR(mcpwm_timer_enable(c->timer), TAG, "enable");
    return mcpwm_timer_start_stop(c->timer, MCPWM_TIMER_START_NO_STOP);
}

esp_err_t atomizer_init(void)
{
    static const int gpios[BOARD_CH_COUNT] = BOARD_PWM_GPIOS;

    s_lock = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_lock, ESP_ERR_NO_MEM, TAG, "mutex");
    for (int i = 0; i < BOARD_CH_COUNT; i++) {
        ESP_RETURN_ON_ERROR(channel_init(&s_ch[i], i, gpios[i]), TAG, "CH%d init", i + 1);
    }
    return ESP_OK;
}

esp_err_t atomizer_set_on(int ch, bool on)
{
    if (!valid_ch(ch)) {
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    esp_err_t err = (on && s_inhibit) ? ESP_ERR_INVALID_STATE : output_locked(&s_ch[ch], on);
    unlock();
    return err;
}

void atomizer_all_off(void)
{
    lock();
    for (int i = 0; i < BOARD_CH_COUNT; i++) {
        ESP_ERROR_CHECK(output_locked(&s_ch[i], false));
    }
    unlock();
}

bool atomizer_any_on(void)
{
    bool any = false;
    lock();
    for (int i = 0; i < BOARD_CH_COUNT; i++) {
        any |= s_ch[i].on;
    }
    unlock();
    return any;
}

esp_err_t atomizer_set_freq(int ch, uint32_t freq_hz)
{
    if (!valid_ch(ch) || freq_hz < BOARD_MIN_FREQ_HZ || freq_hz > BOARD_MAX_FREQ_HZ) {
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    esp_err_t err = apply_locked(&s_ch[ch], period_for(freq_hz), s_ch[ch].duty_pct);
    unlock();
    return err;
}

esp_err_t atomizer_set_duty(int ch, uint32_t duty_pct)
{
    if (!valid_ch(ch) || duty_pct < BOARD_MIN_DUTY_PCT || duty_pct > BOARD_MAX_DUTY_PCT) {
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    esp_err_t err = apply_locked(&s_ch[ch], s_ch[ch].period, duty_pct);
    unlock();
    return err;
}

atomizer_state_t atomizer_get(int ch)
{
    atomizer_state_t st = { 0 };
    if (valid_ch(ch)) {
        lock();
        st.on = s_ch[ch].on;
        st.freq_hz = TICK_HZ / s_ch[ch].period;
        st.duty_pct = s_ch[ch].duty_pct;
        unlock();
    }
    return st;
}

void atomizer_set_inhibit(bool inhibit)
{
    lock();
    s_inhibit = inhibit;
    unlock();
    if (inhibit) {
        atomizer_all_off();
    }
}
