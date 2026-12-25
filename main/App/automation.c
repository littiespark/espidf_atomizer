#include "automation.h"

#include <string.h>
#include <time.h>

#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "event_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "sensor.h"
#include "timekeeper.h"

static const char *TAG = "auto";

#define STEP_MS             200
#define MIN_REST_US         (30 * 1000000LL)    // 恒湿: 停下后至少歇这么久, 避免频繁开关
#define SAVE_DELAY_US       (2 * 1000000LL)     // 设置停止变化这么久才写入
#define SAVE_RETRY_US       (10 * 1000000LL)
#define USAGE_SAVE_US       (600 * 1000000LL)   // 运行中每 10 分钟写一次运行时长
#define USAGE_STOP_SAVE_US  (60 * 1000000LL)    // 有通道停下时补存, 但两次至少隔这么久
#define SLOT_REPEAT_US      (12 * 3600 * 1000000LL) // 同一条计划这段时间内不重复启动 (时钟可能往回调)
#define SLOT_JOIN_US        (5 * 1000000LL)     // 上一条计划剩余不到这么久时, 直接接着启动下一条
#define MIN_US              (60 * 1000000LL)

#define NVS_NAMESPACE       "auto"
#define NVS_KEY             "cfg"
#define NVS_KEY_USAGE       "usage"
#define BLOB_VERSION        1

typedef struct {
    uint32_t version;
    auto_config_t config;
    auto_preset_t preset[AUTO_PRESET_COUNT][BOARD_CH_COUNT];
} blob_t;

// 当前这一次自动运行
typedef struct {
    auto_mode_t mode;
    auto_phase_t phase;
    int64_t start_us;
    int64_t end_us;         // 每日计划的结束时刻, 0 = 没有
    bool misting;
    int64_t changed_us;     // misting 上次变化的时刻
} run_t;

typedef struct {
    auto_sweep_t s;
    bool opened;            // 这一路是扫频打开的
    uint32_t step_hz;
    int64_t dwell_us;
    int64_t next_us;
} sweep_t;

static SemaphoreHandle_t s_lock;        // 先拿它再进 control.c, 反过来的情况不存在
static blob_t s_cfg;
static uint32_t s_used_s[BOARD_CH_COUNT];
static run_t s_run;
static auto_end_t s_last_end;
static sweep_t s_sweep;
static bool s_schedule_on;
static int s_schedule_key = -1;         // 已经检查过的那一分钟
static bool s_nvs_ok;
static bool s_save_failed;
static int64_t s_save_due_us;           // 0 = 没有要保存的设置
static bool s_usage_dirty;
static bool s_usage_stopped;            // 有通道刚停下, 尽快补存
static bool s_usage_now;                // 用户点了"已清洗", 立即写
static int64_t s_slot_started_us[AUTO_SLOT_COUNT];  // 0 = 可以启动

static void lock(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
}

static void unlock(void)
{
    xSemaphoreGive(s_lock);
}

// ---- 名称 ------------------------------------------------------------------

const char *automation_mode_name(auto_mode_t mode)
{
    static const char *const names[AUTO_MODE_COUNT] = { "off", "humidity", "cycle", "spray" };
    return (unsigned)mode < AUTO_MODE_COUNT ? names[mode] : "off";
}

auto_mode_t automation_mode_from_name(const char *name)
{
    int i = 0;
    while (i < AUTO_MODE_COUNT && strcmp(name, automation_mode_name((auto_mode_t)i)) != 0) {
        i++;
    }
    return (auto_mode_t)i;
}

const char *automation_phase_name(auto_phase_t phase)
{
    switch (phase) {
    case AUTO_MISTING:   return "misting";
    case AUTO_RESTING:   return "resting";
    case AUTO_NO_SENSOR: return "no_sensor";
    default:             return "idle";
    }
}

const char *automation_end_name(auto_end_t end)
{
    switch (end) {
    case AUTO_END_USER:     return "user";
    case AUTO_END_WATER:    return "water";
    case AUTO_END_CHANNELS: return "channels";
    case AUTO_END_LIMIT:    return "limit";
    case AUTO_END_SCHEDULE: return "schedule";
    default:                return "none";
    }
}

// ---- 设置和保存 ------------------------------------------------------------

static void set_defaults(blob_t *b)
{
    memset(b, 0, sizeof(*b));
    b->version = BLOB_VERSION;
    b->config.channels = BOARD_DEFAULT_CH_MASK;
    b->config.target_rh = 55;
    b->config.hyst_rh = 3;
    b->config.cycle_on_min = 5;
    b->config.cycle_off_min = 10;
    b->config.clean_hours = 20;
    for (int i = 0; i < AUTO_SLOT_COUNT; i++) {
        b->config.slot[i] = (auto_slot_t) {
            .mode = AUTO_CYCLE, .days = 0x7F, .start_min = 8 * 60, .end_min = 9 * 60,
        };
    }
    // 睡眠, 日常, 强力
    static const auto_preset_t presets[AUTO_PRESET_COUNT] = {
        { .power_pct = 25, .timer_min = 480 },
        { .power_pct = 60, .timer_min = 0 },
        { .power_pct = 100, .timer_min = 60 },
    };
    for (int i = 0; i < AUTO_PRESET_COUNT; i++) {
        for (int ch = 0; ch < BOARD_CH_COUNT; ch++) {
            b->preset[i][ch] = presets[i];
        }
    }
}

bool automation_config_valid(const auto_config_t *c)
{
    if (c->channels >= 1u << BOARD_CH_COUNT || c->target_rh < AUTO_RH_MIN ||
        c->target_rh > AUTO_RH_MAX || c->hyst_rh < AUTO_HYST_MIN || c->hyst_rh > AUTO_HYST_MAX ||
        c->cycle_on_min < 1 || c->cycle_on_min > AUTO_CYCLE_MAX_MIN || c->cycle_off_min < 1 ||
        c->cycle_off_min > AUTO_CYCLE_MAX_MIN || c->clean_hours > AUTO_CLEAN_MAX_H) {
        return false;
    }
    for (int i = 0; i < AUTO_SLOT_COUNT; i++) {
        const auto_slot_t *s = &c->slot[i];
        if (s->on > 1 || s->mode <= AUTO_OFF || s->mode >= AUTO_MODE_COUNT || s->days == 0 ||
            s->days > 0x7F || s->start_min >= 1440 || s->end_min >= 1440 ||
            s->start_min == s->end_min) {
            return false;
        }
    }
    return true;
}

static bool presets_valid(const blob_t *b)
{
    for (int i = 0; i < AUTO_PRESET_COUNT; i++) {
        for (int ch = 0; ch < BOARD_CH_COUNT; ch++) {
            const auto_preset_t *p = &b->preset[i][ch];
            if ((p->duty_pct && (p->duty_pct < BOARD_MIN_DUTY_PCT || p->duty_pct > BOARD_MAX_DUTY_PCT)) ||
                p->power_pct > CONTROL_POWER_MAX_PCT || p->timer_min > CONTROL_TIMER_MAX_MIN) {
                return false;
            }
        }
    }
    return true;
}

static void load(void)
{
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs) != ESP_OK) {
        return;                         // 从未保存过
    }
    blob_t b;
    size_t len = sizeof(b);
    if (nvs_get_blob(nvs, NVS_KEY, &b, &len) == ESP_OK) {
        if (len == sizeof(b) && b.version == BLOB_VERSION && automation_config_valid(&b.config) &&
            presets_valid(&b)) {
            s_cfg = b;
        } else {
            ESP_LOGW(TAG, "保存的自动运行设置无效或版本不符, 使用默认值");
        }
    }
    uint32_t used[BOARD_CH_COUNT];
    len = sizeof(used);
    if (nvs_get_blob(nvs, NVS_KEY_USAGE, used, &len) == ESP_OK && len == sizeof(used)) {
        memcpy(s_used_s, used, sizeof(used));
    }
    nvs_close(nvs);
}

static esp_err_t write_blob(const char *key, const void *data, size_t len)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_blob(nvs, key, data, len);
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);
    return err;
}

static void mark_dirty(void)
{
    s_save_due_us = esp_timer_get_time() + SAVE_DELAY_US;
}

// 写 Flash 时不拿锁, 网页和串口不用等.
static void save_if_due(int64_t now_us)
{
    static int64_t usage_saved_us;
    static blob_t cfg;                  // 只有本任务使用
    uint32_t used[BOARD_CH_COUNT];

    if (!s_nvs_ok) {
        return;
    }
    lock();
    const int64_t due = s_save_due_us;
    const bool save_cfg = due && now_us >= due;
    const int64_t usage_age_us = now_us - usage_saved_us;
    const bool save_usage = s_usage_now ||
        (s_usage_dirty && usage_age_us >= (s_usage_stopped ? USAGE_STOP_SAVE_US : USAGE_SAVE_US));
    if (save_cfg) {
        cfg = s_cfg;
    }
    if (save_usage) {
        memcpy(used, s_used_s, sizeof(used));
        s_usage_dirty = false;
        s_usage_stopped = false;
        s_usage_now = false;
        usage_saved_us = now_us;
    }
    unlock();

    if (save_cfg) {
        const esp_err_t err = write_blob(NVS_KEY, &cfg, sizeof(cfg));
        lock();
        s_save_failed = err != ESP_OK;
        if (s_save_due_us == due) {     // 写入期间又有改动的话, 保留新的时刻
            s_save_due_us = err == ESP_OK ? 0 : now_us + SAVE_RETRY_US;
        }
        unlock();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "自动运行设置保存失败: %s", esp_err_to_name(err));
        }
    }
    if (save_usage && write_blob(NVS_KEY_USAGE, used, sizeof(used)) != ESP_OK) {
        lock();
        s_usage_dirty = true;           // 过一会儿再试
        unlock();
        ESP_LOGW(TAG, "运行时长保存失败");
    }
}

// ---- 自动运行 (以下 *_locked 都要先拿锁) ------------------------------------

static void finish_locked(auto_end_t end)
{
    if (s_run.mode == AUTO_OFF) {
        return;
    }
    control_auto_end();
    memset(&s_run, 0, sizeof(s_run));
    s_last_end = end;
    event_log_add(EV_AUTO_END, -1, end);
}

static void sweep_end_locked(bool mark)
{
    if (!s_sweep.s.active) {
        return;
    }
    const int ch = s_sweep.s.ch;
    s_sweep.s.active = false;
    if (mark && control_set_freq(ch, s_sweep.s.freq_hz) == ESP_OK) {
        return;                         // 保持打开, 方便继续微调
    }
    control_status_t st;
    control_get_status(&st);
    if (s_sweep.opened && st.ch[ch].on) {   // 已经停了的不再关一次, 保留真正的停机原因
        control_set_on(ch, false);
    }
    control_params_t params[BOARD_CH_COUNT];
    control_get_params(params);
    control_try_freq(ch, params[ch].freq_hz);
}

static esp_err_t run_locked(auto_mode_t mode, int64_t end_us)
{
    if (mode == AUTO_HUMIDITY) {
        sensor_reading_t r;
        sensor_get(&r);
        if (!r.valid) {
            return ESP_ERR_NOT_FOUND;
        }
    }
    sweep_end_locked(false);
    finish_locked(AUTO_END_USER);       // 换一种模式时先结束原来的
    const esp_err_t err = control_auto_begin();
    if (err != ESP_OK) {
        return err;
    }
    const int64_t now_us = esp_timer_get_time();
    s_run = (run_t) {
        .mode = mode, .phase = AUTO_RESTING, .start_us = now_us, .end_us = end_us,
        .changed_us = now_us - MIN_REST_US,
    };
    s_last_end = AUTO_END_NONE;
    event_log_add(EV_AUTO_START, -1, mode);
    return ESP_OK;
}

static bool want_humidity(int64_t now_us)
{
    sensor_reading_t r;
    sensor_get(&r);
    if (!r.valid) {
        s_run.phase = AUTO_NO_SENSOR;   // 没有读数时不喷. 传感器恢复后继续
        return false;
    }
    const float target = s_cfg.config.target_rh;
    if (r.rh_pct >= target) {
        return false;
    }
    if (s_run.misting) {
        return true;
    }
    return r.rh_pct <= target - s_cfg.config.hyst_rh && now_us - s_run.changed_us >= MIN_REST_US;
}

static bool want_cycle(int64_t now_us)
{
    const int64_t on_us = s_cfg.config.cycle_on_min * MIN_US;
    const int64_t off_us = s_cfg.config.cycle_off_min * MIN_US;
    return (now_us - s_run.start_us) % (on_us + off_us) < on_us;
}

static void run_step_locked(int64_t now_us)
{
    if (s_run.mode == AUTO_OFF) {
        return;
    }
    if (control_auto_members() == 0) {
        control_status_t st;
        control_get_status(&st);
        finish_locked(st.blocked ? AUTO_END_WATER : AUTO_END_CHANNELS);
        return;
    }
    if (s_run.end_us && now_us >= s_run.end_us) {
        finish_locked(AUTO_END_SCHEDULE);
        return;
    }
    s_run.phase = AUTO_RESTING;
    const bool want = s_run.mode == AUTO_HUMIDITY ? want_humidity(now_us)
                      : s_run.mode == AUTO_CYCLE  ? want_cycle(now_us)
                                                  : true;
    if (want) {
        s_run.phase = AUTO_MISTING;
        if (s_run.mode == AUTO_HUMIDITY && s_run.misting &&
            now_us - s_run.changed_us >= AUTO_LIMIT_MIN * MIN_US) {
            ESP_LOGW(TAG, "恒湿连续喷雾 %d 分钟仍没有达到目标, 停止", AUTO_LIMIT_MIN);
            finish_locked(AUTO_END_LIMIT);
            return;
        }
    }
    if (want != s_run.misting) {
        s_run.misting = want;
        s_run.changed_us = now_us;
    }
    control_auto_drive(want);
}

// 每日计划: 每到新的一分钟检查一次, 只在开始的那一分钟启动. 错过了 (没校时, 刚上电) 不补.
static void schedule_step_locked(int64_t now_us)
{
    struct tm tm;
    if (!s_schedule_on || !timekeeper_local(&tm)) {
        return;
    }
    const int minute = tm.tm_hour * 60 + tm.tm_min;
    const int key = tm.tm_yday * 1440 + minute;
    if (key == s_schedule_key) {
        return;
    }
    s_schedule_key = key;
    for (int i = 0; i < AUTO_SLOT_COUNT; i++) {
        const auto_slot_t *slot = &s_cfg.config.slot[i];
        if (!slot->on || !(slot->days & 1u << tm.tm_wday) || slot->start_min != minute) {
            continue;
        }
        if (s_slot_started_us[i] && now_us - s_slot_started_us[i] < SLOT_REPEAT_US) {
            continue;                   // 时钟往回调了, 这一条今天已经启动过
        }
        // 上一条计划正好在这一刻结束: 先收尾, 再启动这一条.
        if (s_run.mode != AUTO_OFF && s_run.end_us && s_run.end_us - now_us <= SLOT_JOIN_US) {
            finish_locked(AUTO_END_SCHEDULE);
        }
        // 结束时刻换算成单调时钟: 运行期间校时跳变也不会多喷.
        const int minutes = (slot->end_min - slot->start_min + 1440) % 1440;
        const int64_t end_us = now_us + minutes * MIN_US - tm.tm_sec * 1000000LL;
        // 已经在自动运行, 或者用户手动开着: 不去改变它.
        if (s_run.mode != AUTO_OFF || control_any_on() ||
            run_locked((auto_mode_t)slot->mode, end_us) != ESP_OK) {
            event_log_add(EV_SCHEDULE_SKIP, -1, i);
            ESP_LOGW(TAG, "第 %d 条计划到了时间但没有启动", i + 1);
        } else {
            s_slot_started_us[i] = now_us;
        }
        return;
    }
}

static void sweep_step_locked(int64_t now_us, const control_status_t *st)
{
    if (!s_sweep.s.active) {
        return;
    }
    if (!st->ch[s_sweep.s.ch].on) {     // 被用户, 定时或缺水关掉了
        sweep_end_locked(false);
        return;
    }
    if (now_us < s_sweep.next_us) {
        return;
    }
    const uint32_t next = s_sweep.s.freq_hz + s_sweep.step_hz;
    if (next > s_sweep.s.to_hz || control_try_freq(s_sweep.s.ch, next) != ESP_OK) {
        sweep_end_locked(false);
        return;
    }
    s_sweep.s.freq_hz = next;
    s_sweep.next_us = now_us + s_sweep.dwell_us;
}

static void usage_step_locked(int64_t now_us, const control_status_t *st)
{
    static int64_t last_us;
    static int64_t acc_us[BOARD_CH_COUNT];
    static bool was_on[BOARD_CH_COUNT];
    const int64_t dt_us = last_us ? now_us - last_us : 0;
    last_us = now_us;
    for (int i = 0; i < BOARD_CH_COUNT; i++) {
        s_usage_stopped |= was_on[i] && !st->ch[i].on;
        was_on[i] = st->ch[i].on;
        if (!st->ch[i].on || st->ch[i].params.power_pct == 0) {
            continue;
        }
        acc_us[i] += dt_us;
        while (acc_us[i] >= 1000000) {
            acc_us[i] -= 1000000;
            s_used_s[i]++;
            s_usage_dirty = true;
        }
    }
}

static void automation_task(void *arg)
{
    while (true) {
        lock();
        const int64_t now_us = esp_timer_get_time();
        control_status_t st;
        control_get_status(&st);
        usage_step_locked(now_us, &st);
        sweep_step_locked(now_us, &st);
        run_step_locked(now_us);
        schedule_step_locked(now_us);
        unlock();
        save_if_due(now_us);
        vTaskDelay(pdMS_TO_TICKS(STEP_MS));
    }
}

esp_err_t automation_start(bool nvs_ok)
{
    s_lock = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_lock, ESP_ERR_NO_MEM, TAG, "mutex");
    set_defaults(&s_cfg);
    s_nvs_ok = nvs_ok;
    if (nvs_ok) {
        load();
    }
    control_set_enabled(s_cfg.config.channels);
    if (xTaskCreate(automation_task, "auto", 4096, NULL, 4, NULL) != pdPASS) {
        vSemaphoreDelete(s_lock);       // 没有任务就不提供自动功能: 各接口看到 s_lock 为空会拒绝
        s_lock = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

// ---- 对外接口 --------------------------------------------------------------

void automation_get_status(automation_status_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!s_lock) {
        return;
    }
    lock();
    const int64_t now_us = esp_timer_get_time();
    out->mode = s_run.mode;
    out->phase = s_run.phase;
    out->last_end = s_last_end;
    if (s_run.mode == AUTO_CYCLE) {
        const int64_t on_us = s_cfg.config.cycle_on_min * MIN_US;
        const int64_t period_us = on_us + s_cfg.config.cycle_off_min * MIN_US;
        const int64_t t = (now_us - s_run.start_us) % period_us;
        out->phase_left_s = (uint32_t)(((t < on_us ? on_us : period_us) - t) / 1000000);
    }
    if (s_run.end_us > now_us) {
        out->ends_in_s = (uint32_t)((s_run.end_us - now_us) / 1000000);
    }
    out->schedule_on = s_schedule_on;
    out->save_failed = s_save_failed;
    out->config = s_cfg.config;
    memcpy(out->preset, s_cfg.preset, sizeof(out->preset));
    memcpy(out->used_s, s_used_s, sizeof(out->used_s));
    out->sweep = s_sweep.s;
    unlock();
}

esp_err_t automation_run(auto_mode_t mode)
{
    if (!s_lock || (mode != AUTO_HUMIDITY && mode != AUTO_CYCLE)) {
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    const esp_err_t err = run_locked(mode, 0);
    unlock();
    return err;
}

void automation_stop(void)
{
    if (!s_lock) {
        return;
    }
    lock();
    finish_locked(AUTO_END_USER);
    unlock();
}

void automation_set_schedule(bool on)
{
    if (!s_lock) {
        return;
    }
    lock();
    if (on && !s_schedule_on) {
        s_schedule_key = -1;
        memset(s_slot_started_us, 0, sizeof(s_slot_started_us));
    }
    s_schedule_on = on;
    unlock();
}

void automation_shutdown(void)
{
    if (!s_lock) {
        return;
    }
    lock();
    s_schedule_on = false;
    sweep_end_locked(false);
    finish_locked(AUTO_END_USER);
    unlock();
}

esp_err_t automation_set_config(const auto_config_t *c)
{
    if (!s_lock || !automation_config_valid(c)) {
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    if (memcmp(&s_cfg.config, c, sizeof(*c)) != 0) {
        for (int i = 0; i < AUTO_SLOT_COUNT; i++) {
            if (memcmp(&s_cfg.config.slot[i], &c->slot[i], sizeof(c->slot[i])) != 0) {
                s_slot_started_us[i] = 0;
            }
        }
        s_cfg.config = *c;
        control_set_enabled(c->channels);
        mark_dirty();
    }
    unlock();
    return ESP_OK;
}

esp_err_t automation_preset_start(int index)
{
    if (!s_lock || index < 0 || index >= AUTO_PRESET_COUNT) {
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    // 开不了的时候不动参数.
    control_status_t st;
    control_get_status(&st);
    esp_err_t err = st.blocked ? ESP_ERR_INVALID_STATE
                    : s_cfg.config.channels == 0 ? ESP_ERR_NOT_ALLOWED : ESP_OK;
    if (err == ESP_OK) {
        sweep_end_locked(false);
        finish_locked(AUTO_END_USER);
        uint32_t off_count = control_off_count();
        for (int ch = 0; ch < BOARD_CH_COUNT && err == ESP_OK; ch++) {
            if (!(s_cfg.config.channels & 1u << ch)) {
                continue;
            }
            const auto_preset_t *p = &s_cfg.preset[index][ch];
            control_set_on(ch, false);  // 先关: 重新打开时按新的定时计时
            off_count++;
            if (p->duty_pct) {
                err = control_set_duty(ch, p->duty_pct);
            }
            if (err == ESP_OK) {
                err = control_set_power(ch, p->power_pct);
            }
            if (err == ESP_OK) {
                err = control_set_timer(ch, p->timer_min);
            }
        }
        if (err == ESP_OK) {
            event_log_add(EV_PRESET, -1, index);
            err = control_all_on_if(off_count);
        }
    }
    unlock();
    return err;
}

esp_err_t automation_preset_save(int index)
{
    if (!s_lock || index < 0 || index >= AUTO_PRESET_COUNT) {
        return ESP_ERR_INVALID_ARG;
    }
    control_params_t params[BOARD_CH_COUNT];
    lock();
    control_get_params(params);
    for (int ch = 0; ch < BOARD_CH_COUNT; ch++) {
        s_cfg.preset[index][ch] = (auto_preset_t) {
            .duty_pct = (uint16_t)params[ch].duty_pct,
            .power_pct = (uint16_t)params[ch].power_pct,
            .timer_min = (uint16_t)params[ch].timer_min,
        };
    }
    mark_dirty();
    unlock();
    return ESP_OK;
}

esp_err_t automation_cleaned(int ch)
{
    if (!s_lock || ch < 0 || ch >= BOARD_CH_COUNT) {
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    s_used_s[ch] = 0;
    s_usage_now = true;                 // 由 auto 任务统一写, 不会被它手里的旧数据盖掉
    unlock();
    event_log_add(EV_CLEANED, ch, 0);
    return s_nvs_ok ? ESP_OK : ESP_FAIL;
}

esp_err_t automation_sweep_start(int ch, uint32_t from_hz, uint32_t to_hz, uint32_t step_hz,
                                 uint32_t dwell_ms)
{
    if (!s_lock || ch < 0 || ch >= BOARD_CH_COUNT || from_hz < BOARD_MIN_FREQ_HZ ||
        to_hz > BOARD_MAX_FREQ_HZ || from_hz >= to_hz || step_hz < 100 ||
        (to_hz - from_hz) / step_hz > AUTO_SWEEP_MAX_STEPS || dwell_ms < 1000 || dwell_ms > 10000) {
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    esp_err_t err = ESP_ERR_NOT_SUPPORTED;
    if (s_run.mode == AUTO_OFF) {
        sweep_end_locked(false);
        control_status_t st;
        control_get_status(&st);
        const bool opened = !st.ch[ch].on;
        err = control_set_on(ch, true);
        if (err == ESP_OK) {
            err = control_try_freq(ch, from_hz);
            if (err != ESP_OK && opened) {
                control_set_on(ch, false);
            }
        }
        if (err == ESP_OK) {
            s_sweep = (sweep_t) {
                .s = { .active = true, .ch = ch, .freq_hz = from_hz, .from_hz = from_hz, .to_hz = to_hz },
                .opened = opened,
                .step_hz = step_hz,
                .dwell_us = dwell_ms * 1000LL,
                .next_us = esp_timer_get_time() + dwell_ms * 1000LL,
            };
        }
    }
    unlock();
    return err;
}

esp_err_t automation_sweep_end(bool mark)
{
    if (!s_lock) {
        return ESP_ERR_INVALID_STATE;
    }
    lock();
    const bool active = s_sweep.s.active;
    sweep_end_locked(mark);
    unlock();
    return active || !mark ? ESP_OK : ESP_ERR_INVALID_STATE;
}
