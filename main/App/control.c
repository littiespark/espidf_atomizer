#include "control.h"
#include "sensor.h"
#include "nvs.h"

#include "atomizer.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "event_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "water.h"

static const char *TAG = "control";

#define TICK_MS         1       // 间歇调制的时间分辨率: 功率 1% = 周期的 1/100
#define WATER_POLL_MS   20
#define TASK_STACK      4096
// 高于网页, 串口, 保存任务, 低于 esp_timer 和 WiFi 驱动.
#define TASK_PRIORITY   20

// 1 ms 的节拍靠系统节拍实现. 带着旧的 sdkconfig (100 Hz) 构建时在这里报错, 而不是悄悄变成 10 ms.
_Static_assert(CONFIG_FREERTOS_HZ == 1000, "control.c needs CONFIG_FREERTOS_HZ=1000");

typedef struct {
    control_params_t params;
    bool on;                // 用户或自动运行要求开启
    bool member;            // 被自动运行接管
    bool gate;              // 已经放开 PWM 输出
    int64_t start_us;       // 这个时刻之后才允许输出 (全部开启时错开)
    int64_t deadline_us;    // 定时到期时刻; 0 = 不定时
    control_stop_t reason;
} channel_t;

static channel_t s_ch[BOARD_CH_COUNT];
static struct {
    bool run, slow, cruise, gear, waiting, sensor_fault;
    int target;
    int64_t check_us;
    int rpm, throttle, pulse, slot;
    int64_t phase, last, lease, until;
} motor;
typedef struct { int low, high, min_rpm, max_rpm; } gear_config_t;
static gear_config_t gear_cfg = {50, 60, 800, 8000};

static bool gear_valid(gear_config_t c)
{
    return c.low >= 30 && c.high <= 80 && c.low < c.high &&
           c.min_rpm >= 800 && c.max_rpm <= 8000 && c.min_rpm < c.max_rpm;
}

static void gear_load(void)
{
    nvs_handle_t h;
    if (nvs_open("engine", NVS_READONLY, &h) != ESP_OK) return;
    gear_config_t c;
    size_t len = sizeof(c);
    if (nvs_get_blob(h, "range", &c, &len) == ESP_OK && len == sizeof(c) && gear_valid(c)) gear_cfg = c;
    nvs_close(h);
}

static void gear_save(gear_config_t c)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open("engine", NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_blob(h, "range", &c, sizeof(c));
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    if (err != ESP_OK) ESP_LOGE(TAG, "自动挡范围保存失败 %s", esp_err_to_name(err));
}

static int read_rh(void)
{
    sensor_reading_t r;
    sensor_get(&r);
    if (!r.valid || !r.fresh_us || esp_timer_get_time() - r.fresh_us > 3500000 ||
        !(r.rh_pct >= 0 && r.rh_pct <= 100)) return -1;
    return (int)(r.rh_pct * 100 + 0.5f);
}

static void gear_target(int rh, int64_t now)
{
    const int top = gear_cfg.high * 100, bottom = gear_cfg.low * 100;
    motor.check_us = now + 100000;
    if (rh >= top || (motor.waiting && rh > bottom)) {
        motor.waiting = true;
        motor.rpm = motor.throttle = 0;
        motor.until = 0;
        return;
    }
    if (motor.waiting) {
        motor.waiting = false;
        motor.phase = motor.slot = 0;
        motor.last = now;
        motor.until = now + motor.pulse * 1000;
    }
    int span = 2 * (top - bottom);
    int demand = top - rh;
    if (demand > span) demand = span;
    motor.throttle = (100 * demand + span/2) / span;
    const int limit = 30000 / motor.pulse;
    const int high = gear_cfg.max_rpm < limit ? gear_cfg.max_rpm : limit;
    const int low = gear_cfg.min_rpm;
    motor.target = low + (high - low) * demand / span;
}

static SemaphoreHandle_t s_lock;
static uint32_t s_enabled = BOARD_DEFAULT_CH_MASK;
static uint32_t s_off_count;
static uint32_t s_generation;
static uint32_t s_trip_count;
static int64_t s_last_trip_ms = -1;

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

static bool blocked(void)
{
    return water_guard() && !water_ok();
}

void control_default_params(control_params_t *p)
{
    p->freq_hz = BOARD_DEFAULT_FREQ_HZ;
    p->duty_pct = BOARD_DEFAULT_DUTY_PCT;
    p->power_pct = CONTROL_POWER_MAX_PCT;
    p->timer_min = 0;
}

bool control_params_valid(const control_params_t *p)
{
    return p->freq_hz >= BOARD_MIN_FREQ_HZ && p->freq_hz <= BOARD_MAX_FREQ_HZ &&
           p->duty_pct >= BOARD_MIN_DUTY_PCT && p->duty_pct <= BOARD_MAX_DUTY_PCT &&
           p->power_pct <= CONTROL_POWER_MAX_PCT && p->timer_min <= CONTROL_TIMER_MAX_MIN;
}

const char *control_stop_name(control_stop_t reason)
{
    switch (reason) {
    case CONTROL_STOP_USER:  return "user";
    case CONTROL_STOP_TIMER: return "timer";
    case CONTROL_STOP_WATER: return "water";
    case CONTROL_STOP_FAULT: return "fault";
    case CONTROL_STOP_AUTO:  return "auto";
    default:                 return "none";
    }
}

// 先关 PWM, 再改状态. 关闭失败时 gate 保持为 true, tick() 每个节拍都会再关一次.
static void stop_locked(int ch, control_stop_t reason)
{
    if (motor.run) {
        motor.run = false;
        for (int i = 0; i < 4; ++i) stop_locked(i, reason);
        return;
    }
    channel_t *c = &s_ch[ch];
    if (atomizer_set_on(ch, false) == ESP_OK) {
        c->gate = false;
    }
    if (c->on || (c->member && reason != CONTROL_STOP_AUTO)) {
        event_log_add(EV_OFF, ch, reason);
    }
    c->on = false;
    c->reason = reason;
    if (reason != CONTROL_STOP_AUTO) {
        c->member = false;
    }
    if (!c->member) {
        c->deadline_us = 0;         // 自动运行的间歇不清: 定时按接管的时刻算
    }
}

static int64_t deadline_from(int64_t start_us, uint32_t timer_min)
{
    return timer_min ? start_us + (int64_t)timer_min * 60 * 1000000 : 0;
}

static void start_locked(int ch, int64_t start_us)
{
    channel_t *c = &s_ch[ch];
    c->on = true;
    c->reason = CONTROL_STOP_NONE;
    c->start_us = start_us;
    if (!c->member) {
        c->deadline_us = deadline_from(start_us, c->params.timer_min);
    }
    event_log_add(EV_ON, ch, c->member);
}

// 四冲程每半转点火一次。phase 的单位为 RPM·微秒，保留余数避免整毫秒舍入漂移。
static void engine_tick(int64_t now)
{

    if ((!motor.gear && !motor.cruise && now >= motor.lease) || !water_ok() || s_enabled != 15) {
        stop_locked(0, !water_ok() ? CONTROL_STOP_WATER : CONTROL_STOP_USER);
        return;
    }
    if (motor.gear) {
        if (now >= motor.check_us) {
            int rh = read_rh();
            if (rh < 0) {
                motor.sensor_fault = true;
                stop_locked(0, CONTROL_STOP_FAULT);
                return;
            }
            gear_target(rh, now);
        }
        if (motor.waiting) return;
    }
    if (!motor.until) {
        motor.last = now;
        motor.until = now + motor.pulse * 1000;
    }
    int64_t dt = now - motor.last;
    motor.last = now;
    if (dt > 3000) dt = 3000; // 调度延误时不补发一串脉冲
    const int limit = 30000 / motor.pulse;
    int target = motor.slow ? 60 + motor.throttle * 24 / 10 :
                 800 + ((limit - 800) * motor.throttle + 50) / 100;
    if (motor.gear) target = motor.target;
    if (motor.rpm > limit) motor.rpm = limit;
    int step = motor.slow ? 1 : (target > motor.rpm ? 4 : 3);
    int delta = target - motor.rpm;
    motor.rpm += delta > step ? step : delta < -step ? -step : delta;
    motor.phase += dt * motor.rpm;
    // 脉宽改变时也要等旧脉冲结束，不积压点火请求。
    if (motor.phase >= 30000000 && now >= motor.until) {
        motor.phase %= 30000000;
        motor.slot = (motor.slot + 1) % 4;
        motor.until = now + motor.pulse * 1000;
    }

}

esp_err_t control_engine(int action, int throttle, int pulse_ms, bool slow, bool cruise,
                         bool gear, int low, int high, int min_rpm, int max_rpm)
{
    gear_config_t requested = {low, high, min_rpm, max_rpm};
    if (gear && (action != 1 || slow || cruise || !gear_valid(requested))) return ESP_ERR_INVALID_ARG;
    if (action < 0 || action > 2 || throttle < 0 || throttle > 100 ||
        pulse_ms < 10 || pulse_ms > 30) return ESP_ERR_INVALID_ARG;
    if (gear && min_rpm >= 30000 / pulse_ms) return ESP_ERR_INVALID_ARG;
    lock();
    esp_err_t err = ESP_OK;
    const int64_t now = esp_timer_get_time();
    if (!action) {
        if (motor.run) stop_locked(0, CONTROL_STOP_USER);
        s_off_count++;
    } else if (!water_ok() || s_enabled != 15 || (action == 2 && (!motor.run || motor.gear))) {
        err = ESP_ERR_INVALID_STATE;
    } else {
        int rh = gear ? read_rh() : 0;
        if (rh < 0) err = ESP_ERR_INVALID_STATE;
        if (action == 1) {
            for (int i = 0; i < 4; ++i) {
                if (s_ch[i].on || s_ch[i].member || s_ch[i].gate) err = ESP_ERR_INVALID_STATE;
            }
            if (err == ESP_OK) {
                motor.gear = gear;
                motor.waiting = motor.sensor_fault = false;
                motor.run = true;
                motor.phase = 0;
                motor.slot = 0;
                motor.last = now;
                motor.rpm = slow ? 60 : 200;
                motor.until = 0; // 首次在控制任务内实际开启时计时
                for (int i = 0; i < 4; ++i) {
                    start_locked(i, now);
                }
            }
        }
        if (err == ESP_OK) {
            motor.throttle = throttle;
            motor.pulse = pulse_ms;
            motor.slow = slow;
            motor.cruise = cruise;
            motor.lease = now + 3000000;
            if (gear) {
                gear_cfg = requested;
                gear_target(rh, now);
            }
        }
    }
    unlock();
    if (gear && err == ESP_OK) gear_save(requested); // Flash 写入不占控制锁
    return err;
}

// 间歇调制: 一个周期内前 power% 的时间输出. 各路的窗口错开 周期/通道数.
static bool burst_window(int ch, uint32_t power_pct, int64_t now_us)
{
    if (power_pct == 0) {
        return false;
    }
    if (power_pct >= CONTROL_POWER_MAX_PCT) {
        return true;
    }
    const int64_t period_us = (int64_t)BOARD_BURST_PERIOD_MS * 1000;
    const int64_t offset_us = period_us / BOARD_CH_COUNT * ch;
    const int64_t phase_us = (now_us + period_us - offset_us) % period_us;
    return phase_us < period_us * power_pct / CONTROL_POWER_MAX_PCT;
}

// 每 TICK_MS 执行一次. 顺序: 缺水 > 定时 > 间歇调制.
static void tick(void)
{
    static int water_ms;
    if ((water_ms += TICK_MS) >= WATER_POLL_MS) {
        water_ms = 0;
        water_poll(WATER_POLL_MS);      // 缺水时这里已经在驱动层关闭四路并禁止输出
    }

    lock();
    const int64_t now_us = esp_timer_get_time();
    if (blocked() || (motor.run && !water_ok())) {
        bool tripped = false;
        for (int i = 0; i < BOARD_CH_COUNT; i++) {
            if (s_ch[i].on || s_ch[i].member) {
                stop_locked(i, CONTROL_STOP_WATER);
                tripped = true;
            }
        }
        if (tripped) {
            s_trip_count++;
            s_last_trip_ms = now_us / 1000;
        }
    }
    int selected = -1;
    if (motor.run) {
        static const int order[] = {0, 2, 3, 1};
        engine_tick(now_us);
        if (motor.run && !motor.waiting && now_us < motor.until) selected = order[motor.slot];
        // 先关后开。即使 P4 切换到 P2，也不能按编号先开启下一路。
        for (int i = 0; motor.run && i < BOARD_CH_COUNT; ++i) {
            if (s_ch[i].deadline_us && now_us >= s_ch[i].deadline_us) {
                stop_locked(i, CONTROL_STOP_TIMER);
                break;
            }
            if (i == selected || !s_ch[i].gate) continue;
            if (atomizer_set_on(i, false) != ESP_OK) {
                stop_locked(i, CONTROL_STOP_FAULT);
                break;
            }
            s_ch[i].gate = false;
        }
    }
    for (int i = 0; i < BOARD_CH_COUNT; i++) {
        channel_t *c = &s_ch[i];
        if ((c->on || c->member) && c->deadline_us && now_us >= c->deadline_us) {
            stop_locked(i, CONTROL_STOP_TIMER);
            ESP_LOGI(TAG, "P%d 定时结束", i + 1);
        }
        const bool want = c->on && now_us >= c->start_us &&
                          (motor.run ? i == selected : burst_window(i, c->params.power_pct, now_us));
        if (want == c->gate) {
            continue;
        }
        const esp_err_t err = atomizer_set_on(i, want);
        if (err == ESP_OK) {
            c->gate = want;
        } else if (motor.run) {
            stop_locked(i, CONTROL_STOP_FAULT);
        } else if (!want) {
            // gate 保持为 true: 下一个节拍还会再关. 日志每秒最多一条.
            static int64_t last_log_us;
            if (now_us - last_log_us >= 1000000) {
                last_log_us = now_us;
                ESP_LOGE(TAG, "P%d 关闭失败: %s, 正在重试", i + 1, esp_err_to_name(err));
            }
        } else if (err != ESP_ERR_INVALID_STATE) {
            stop_locked(i, CONTROL_STOP_FAULT);
            ESP_LOGE(TAG, "P%d 打开失败: %s", i + 1, esp_err_to_name(err));
        }
        // ESP_ERR_INVALID_STATE: 驱动层还在禁止输出 (刚关闭缺水保护, 水位轮询还没放行), 下个节拍再试.
    }
    unlock();
}

static void control_task(void *arg)
{
    TickType_t step = pdMS_TO_TICKS(TICK_MS);
    if (step == 0) {
        step = 1;
    }
    while (true) {
        tick();
        vTaskDelay(step);
    }
}

esp_err_t control_init(const control_params_t params[BOARD_CH_COUNT])
{
    gear_load();
    s_lock = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_lock, ESP_ERR_NO_MEM, TAG, "mutex");
    for (int i = 0; i < BOARD_CH_COUNT; i++) {
        channel_t *c = &s_ch[i];
        c->params = params[i];
        if (!control_params_valid(&c->params)) {
            control_default_params(&c->params);
        }
        ESP_RETURN_ON_ERROR(atomizer_set_on(i, false), TAG, "P%d off", i + 1);
        ESP_RETURN_ON_ERROR(atomizer_set_freq(i, c->params.freq_hz), TAG, "P%d freq", i + 1);
        ESP_RETURN_ON_ERROR(atomizer_set_duty(i, c->params.duty_pct), TAG, "P%d duty", i + 1);
    }
    return ESP_OK;
}

esp_err_t control_start(void)
{
    // 固定在 1 号核: WiFi 协议栈在 0 号核.
    const BaseType_t ok = xTaskCreatePinnedToCore(control_task, "control", TASK_STACK, NULL,
                                                  TASK_PRIORITY, NULL, 1);
    return ok == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

esp_err_t control_set_on(int ch, bool on)
{
    if (!valid_ch(ch)) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = ESP_OK;
    lock();
    if (!on) {
        s_off_count++;
        stop_locked(ch, CONTROL_STOP_USER);
    } else if (motor.run || blocked()) {
        err = ESP_ERR_INVALID_STATE;
    } else if (!(s_enabled & 1u << ch)) {
        err = ESP_ERR_NOT_ALLOWED;
    } else if (!s_ch[ch].on) {
        s_ch[ch].member = false;
        start_locked(ch, esp_timer_get_time());
    }
    unlock();
    return err;
}

static esp_err_t all_on_locked(void)
{
    esp_err_t err = ESP_OK;
    if (motor.run || blocked()) {
        err = ESP_ERR_INVALID_STATE;
    } else if (s_enabled == 0) {
        err = ESP_ERR_NOT_ALLOWED;
    } else {
        const int64_t now_us = esp_timer_get_time();
        int order = 0;
        for (int i = 0; i < BOARD_CH_COUNT; i++) {
            if (!s_ch[i].on && (s_enabled & 1u << i)) {
                s_ch[i].member = false;
                start_locked(i, now_us + (int64_t)BOARD_START_STAGGER_MS * 1000 * order++);
            }
        }
    }
    return err;
}

esp_err_t control_all_on(void)
{
    lock();
    const esp_err_t err = all_on_locked();
    unlock();
    return err;
}

uint32_t control_off_count(void)
{
    lock();
    const uint32_t count = s_off_count;
    unlock();
    return count;
}

esp_err_t control_all_on_if(uint32_t off_count)
{
    lock();
    const esp_err_t err = s_off_count == off_count ? all_on_locked() : ESP_ERR_INVALID_VERSION;
    unlock();
    return err;
}

void control_all_off(void)
{
    lock();
    s_off_count++;
    for (int i = 0; i < BOARD_CH_COUNT; i++) {
        stop_locked(i, CONTROL_STOP_USER);
    }
    unlock();
}

bool control_any_on(void)
{
    bool any = false;
    lock();
    for (int i = 0; i < BOARD_CH_COUNT; i++) {
        any |= s_ch[i].on || s_ch[i].member;
    }
    unlock();
    return any;
}

esp_err_t control_set_freq(int ch, uint32_t freq_hz)
{
    if (!valid_ch(ch) || freq_hz < BOARD_MIN_FREQ_HZ || freq_hz > BOARD_MAX_FREQ_HZ) {
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    const esp_err_t err = atomizer_set_freq(ch, freq_hz);
    if (err == ESP_OK && s_ch[ch].params.freq_hz != freq_hz) {
        s_ch[ch].params.freq_hz = freq_hz;
        s_generation++;
    }
    unlock();
    return err;
}

esp_err_t control_set_duty(int ch, uint32_t duty_pct)
{
    if (!valid_ch(ch) || duty_pct < BOARD_MIN_DUTY_PCT || duty_pct > BOARD_MAX_DUTY_PCT) {
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    const esp_err_t err = atomizer_set_duty(ch, duty_pct);
    if (err == ESP_OK && s_ch[ch].params.duty_pct != duty_pct) {
        s_ch[ch].params.duty_pct = duty_pct;
        s_generation++;
    }
    unlock();
    return err;
}

esp_err_t control_set_power(int ch, uint32_t power_pct)
{
    if (!valid_ch(ch) || power_pct > CONTROL_POWER_MAX_PCT) {
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    if (s_ch[ch].params.power_pct != power_pct) {
        s_ch[ch].params.power_pct = power_pct;
        s_generation++;
    }
    unlock();
    return ESP_OK;
}

esp_err_t control_set_timer(int ch, uint32_t timer_min)
{
    if (!valid_ch(ch) || timer_min > CONTROL_TIMER_MAX_MIN) {
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    channel_t *c = &s_ch[ch];
    if (c->params.timer_min != timer_min) {
        c->params.timer_min = timer_min;
        s_generation++;
        if (c->on || c->member) {
            c->deadline_us = deadline_from(esp_timer_get_time(), timer_min);
        }
    }
    unlock();
    return ESP_OK;
}

esp_err_t control_try_freq(int ch, uint32_t freq_hz)
{
    if (!valid_ch(ch) || freq_hz < BOARD_MIN_FREQ_HZ || freq_hz > BOARD_MAX_FREQ_HZ) {
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    const esp_err_t err = atomizer_set_freq(ch, freq_hz);
    unlock();
    return err;
}

void control_set_enabled(uint32_t mask)
{
    lock();
    s_enabled = mask & ((1u << BOARD_CH_COUNT) - 1);
    for (int i = 0; i < BOARD_CH_COUNT; i++) {
        if (!(s_enabled & 1u << i) && (s_ch[i].on || s_ch[i].member)) {
            stop_locked(i, CONTROL_STOP_USER);
        }
    }
    unlock();
}

uint32_t control_enabled(void)
{
    lock();
    const uint32_t mask = s_enabled;
    unlock();
    return mask;
}

esp_err_t control_auto_begin(void)
{
    esp_err_t err = ESP_OK;
    lock();
    if (motor.run || blocked()) {
        err = ESP_ERR_INVALID_STATE;
    } else if (s_enabled == 0) {
        err = ESP_ERR_NOT_ALLOWED;
    } else {
        const int64_t now_us = esp_timer_get_time();
        for (int i = 0; i < BOARD_CH_COUNT; i++) {
            if (s_enabled & 1u << i) {
                s_ch[i].member = true;
                s_ch[i].reason = CONTROL_STOP_NONE;
                s_ch[i].deadline_us = deadline_from(now_us, s_ch[i].params.timer_min);
            }
        }
    }
    unlock();
    return err;
}

void control_auto_drive(bool on)
{
    lock();
    const int64_t now_us = esp_timer_get_time();
    int order = 0;
    for (int i = 0; i < BOARD_CH_COUNT; i++) {
        if (!s_ch[i].member || s_ch[i].on == on) {
            continue;
        }
        if (!on) {
            stop_locked(i, CONTROL_STOP_AUTO);
        } else if (!blocked()) {
            start_locked(i, now_us + (int64_t)BOARD_START_STAGGER_MS * 1000 * order++);
        }
    }
    unlock();
}

void control_auto_end(void)
{
    lock();
    for (int i = 0; i < BOARD_CH_COUNT; i++) {
        if (s_ch[i].member) {
            stop_locked(i, CONTROL_STOP_AUTO);
            s_ch[i].member = false;
            s_ch[i].deadline_us = 0;
        }
    }
    unlock();
}

uint32_t control_auto_members(void)
{
    uint32_t mask = 0;
    lock();
    for (int i = 0; i < BOARD_CH_COUNT; i++) {
        mask |= s_ch[i].member ? 1u << i : 0;
    }
    unlock();
    return mask;
}

void control_set_guard(bool enable)
{
    // 重新启用且此时缺水: 控制任务在下一个节拍 (1 ms 内) 停掉四路.
    if (water_guard() != enable) {
        event_log_add(EV_GUARD, -1, enable);
    }
    water_set_guard(enable);
    ESP_LOGW(TAG, "缺水保护: %s", enable ? "开" : "关");
}

void control_get_status(control_status_t *out)
{
    lock();
    out->engine = motor.run;
    out->automatic_gear = motor.run && motor.gear;
    out->waiting = out->automatic_gear && motor.waiting;
    out->sensor_fault = motor.sensor_fault;
    out->low = gear_cfg.low;
    out->high = gear_cfg.high;
    out->min_rpm = gear_cfg.min_rpm;
    out->max_rpm = gear_cfg.max_rpm;
    out->rpm = motor.run ? motor.rpm : 0;
    out->slot = motor.slot;
    out->pulse_ms = motor.pulse ? motor.pulse : 12;
    out->throttle = motor.throttle;
    out->slow = motor.slow;
    out->cruise = motor.run && motor.cruise;
    const int64_t now_us = esp_timer_get_time();
    for (int i = 0; i < BOARD_CH_COUNT; i++) {
        const channel_t *c = &s_ch[i];
        control_channel_t *o = &out->ch[i];
        o->on = c->on;
        o->enabled = (s_enabled & 1u << i) != 0;
        o->automatic = c->member;
        o->output = c->gate;
        o->params = c->params;
        o->freq_actual_hz = atomizer_get(i).freq_hz;
        o->stop_reason = c->reason;
        o->remaining_s = 0;
        if ((c->on || c->member) && c->deadline_us > now_us) {
            o->remaining_s = (uint32_t)((c->deadline_us - now_us + 999999) / 1000000);
        }
    }
    out->water_ok = water_ok();
    out->guard = water_guard();
    out->blocked = out->guard && !out->water_ok;
    out->trip_count = s_trip_count;
    out->last_trip_ms = s_last_trip_ms;
    unlock();
}

void control_get_params(control_params_t out[BOARD_CH_COUNT])
{
    lock();
    for (int i = 0; i < BOARD_CH_COUNT; i++) {
        out[i] = s_ch[i].params;
    }
    unlock();
}

uint32_t control_params_generation(void)
{
    lock();
    const uint32_t generation = s_generation;
    unlock();
    return generation;
}
