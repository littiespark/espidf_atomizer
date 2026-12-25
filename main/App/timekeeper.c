#include "timekeeper.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <sys/time.h>

#include "esp_log.h"
#include "esp_netif_sntp.h"

static const char *TAG = "time";

#define TIMEZONE    "CST-8"             // 北京时间, 没有夏令时
#define NTP_SERVER  "ntp.aliyun.com"

static atomic_int s_source = CLOCK_NONE;

static void on_sync(struct timeval *tv)
{
    if (atomic_exchange(&s_source, CLOCK_NETWORK) != CLOCK_NETWORK) {
        ESP_LOGI(TAG, "网络校时成功");
    }
}

esp_err_t timekeeper_start(void)
{
    setenv("TZ", TIMEZONE, 1);
    tzset();
    esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG(NTP_SERVER);
    config.wait_for_sync = false;
    config.sync_cb = on_sync;
    return esp_netif_sntp_init(&config);    // 没有网络时在后台一直重试
}

clock_source_t timekeeper_source(void)
{
    return (clock_source_t)atomic_load(&s_source);
}

const char *timekeeper_source_name(void)
{
    switch (timekeeper_source()) {
    case CLOCK_BROWSER: return "browser";
    case CLOCK_NETWORK: return "network";
    default:            return "none";
    }
}

esp_err_t timekeeper_set(int64_t epoch_s)
{
    if (timekeeper_source() == CLOCK_NETWORK) {
        return ESP_ERR_INVALID_STATE;
    }
    const struct timeval tv = { .tv_sec = (time_t)epoch_s };
    if (settimeofday(&tv, NULL) != 0) {
        return ESP_FAIL;
    }
    int expected = CLOCK_NONE;      // 刚好同时完成网络校时的话, 不改回 "browser"
    atomic_compare_exchange_strong(&s_source, &expected, CLOCK_BROWSER);
    return ESP_OK;
}

int64_t timekeeper_epoch(void)
{
    return timekeeper_source() == CLOCK_NONE ? 0 : (int64_t)time(NULL);
}

bool timekeeper_local(struct tm *out)
{
    const time_t now = (time_t)timekeeper_epoch();
    if (now == 0) {
        return false;
    }
    localtime_r(&now, out);
    return true;
}
