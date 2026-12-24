#include "settings_store.h"

#include <stdatomic.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"

static const char *TAG = "settings";

#define NVS_NAMESPACE   "atomizer"
#define NVS_KEY         "cfg"
#define BLOB_VERSION    1

#define POLL_MS         250
#define SETTLE_MS       2000    // 参数停止变化这么久才写入, 拖动滑块时不会反复写 Flash
#define RETRY_MS        10000   // 写入失败后的重试间隔

// 版本 1 的布局. 以后加字段时增大 version, 读取时按 version 分别处理.
typedef struct {
    uint16_t version;
    uint16_t ch_count;
    control_params_t ch[BOARD_CH_COUNT];
} settings_blob_t;

static settings_blob_t s_saved;     // 最近一次读出或写入的内容, 用来跳过没有变化的写入
static bool s_saved_valid;
static atomic_int s_state = SETTINGS_SAVED;

const char *settings_state_name(settings_state_t state)
{
    switch (state) {
    case SETTINGS_PENDING: return "pending";
    case SETTINGS_ERROR:   return "error";
    default:               return "saved";
    }
}

settings_state_t settings_state(void)
{
    return (settings_state_t)atomic_load(&s_state);
}

void settings_load(control_params_t out[BOARD_CH_COUNT])
{
    for (int i = 0; i < BOARD_CH_COUNT; i++) {
        control_default_params(&out[i]);
    }

    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs) != ESP_OK) {
        return;     // 从未保存过, 或 NVS 不可用
    }
    settings_blob_t blob;
    size_t len = sizeof(blob);
    const esp_err_t err = nvs_get_blob(nvs, NVS_KEY, &blob, &len);
    nvs_close(nvs);

    if (err != ESP_OK || len != sizeof(blob) || blob.version != BLOB_VERSION ||
        blob.ch_count != BOARD_CH_COUNT) {
        ESP_LOGW(TAG, "保存的雾化参数缺失或版本不符, 使用默认值 (原数据保留, 下次修改参数时覆盖)");
        return;
    }
    for (int i = 0; i < BOARD_CH_COUNT; i++) {
        // 逐项校验: 一项超范围只把这一项换成默认值.
        const control_params_t *in = &blob.ch[i];
        control_params_t p = out[i];
        control_params_t probe = p;
        probe.freq_hz = in->freq_hz;
        if (control_params_valid(&probe)) {
            p.freq_hz = in->freq_hz;
        }
        probe = p;
        probe.duty_pct = in->duty_pct;
        if (control_params_valid(&probe)) {
            p.duty_pct = in->duty_pct;
        }
        probe = p;
        probe.power_pct = in->power_pct;
        if (control_params_valid(&probe)) {
            p.power_pct = in->power_pct;
        }
        probe = p;
        probe.timer_min = in->timer_min;
        if (control_params_valid(&probe)) {
            p.timer_min = in->timer_min;
        }
        if (memcmp(&p, in, sizeof(p)) != 0) {
            ESP_LOGW(TAG, "P%d 保存的参数有超范围的项, 已换成默认值", i + 1);
        }
        out[i] = p;
    }
    memset(&s_saved, 0, sizeof(s_saved));
    s_saved.version = BLOB_VERSION;
    s_saved.ch_count = BOARD_CH_COUNT;
    memcpy(s_saved.ch, out, sizeof(s_saved.ch));
    s_saved_valid = memcmp(&s_saved, &blob, sizeof(blob)) == 0;
}

static esp_err_t write_now(void)
{
    settings_blob_t blob;
    memset(&blob, 0, sizeof(blob));
    blob.version = BLOB_VERSION;
    blob.ch_count = BOARD_CH_COUNT;
    control_get_params(blob.ch);
    if (s_saved_valid && memcmp(&blob, &s_saved, sizeof(blob)) == 0) {
        return ESP_OK;      // 改了又改回去, 不用写
    }

    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_blob(nvs, NVS_KEY, &blob, sizeof(blob));
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);
    if (err == ESP_OK) {
        s_saved = blob;
        s_saved_valid = true;
    }
    return err;
}

static void settings_task(void *arg)
{
    uint32_t saved_gen = control_params_generation();
    uint32_t seen_gen = saved_gen;
    TickType_t due = 0;
    bool failed = false;

    while (true) {
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
        const uint32_t gen = control_params_generation();
        if (gen == saved_gen) {
            continue;
        }
        const TickType_t now = xTaskGetTickCount();
        if (gen != seen_gen) {
            seen_gen = gen;
            due = now + pdMS_TO_TICKS(SETTLE_MS);
            failed = false;
            atomic_store(&s_state, SETTINGS_PENDING);
            continue;
        }
        if ((int32_t)(now - due) < 0) {
            continue;
        }
        // 写入前再取一次代数: 写入期间又有改动的话, 下一轮会再写.
        const uint32_t writing_gen = control_params_generation();
        const esp_err_t err = write_now();
        if (err == ESP_OK) {
            saved_gen = writing_gen;
            seen_gen = writing_gen;
            failed = false;
            atomic_store(&s_state, control_params_generation() == writing_gen ? SETTINGS_SAVED
                                                                               : SETTINGS_PENDING);
        } else {
            if (!failed) {
                ESP_LOGE(TAG, "雾化参数保存失败: %s, 稍后重试", esp_err_to_name(err));
            }
            failed = true;
            due = now + pdMS_TO_TICKS(RETRY_MS);
            atomic_store(&s_state, SETTINGS_ERROR);
        }
    }
}

esp_err_t settings_start(void)
{
    // 优先级低: 写 Flash 不能抢在控制任务和网页前面.
    return xTaskCreate(settings_task, "settings", 4096, NULL, 2, NULL) == pdPASS ? ESP_OK
                                                                                 : ESP_ERR_NO_MEM;
}
