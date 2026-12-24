#include "auth.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "nvs.h"

static const char *TAG = "auth";

#define NVS_NAMESPACE   "auth"
#define NVS_KEY         "admin"

static char s_key[AUTH_KEY_LEN + 1];
static bool s_ready;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

static void copy_key(char out[AUTH_KEY_LEN + 1])
{
    portENTER_CRITICAL(&s_mux);
    memcpy(out, s_key, AUTH_KEY_LEN + 1);
    portEXIT_CRITICAL(&s_mux);
}

static esp_err_t store(const char *key)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(nvs, NVS_KEY, key);
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);
    return err;
}

esp_err_t auth_regenerate(void)
{
    // 去掉了容易看错的 0 o 1 l i. 31 个字符取 10 位, 约 5e14 种, 逐个试不现实.
    static const char charset[] = "abcdefghjkmnpqrstuvwxyz23456789";
    char key[AUTH_KEY_LEN + 1];
    uint8_t rnd[AUTH_KEY_LEN];
    esp_fill_random(rnd, sizeof(rnd));
    for (int i = 0; i < AUTH_KEY_LEN; i++) {
        key[i] = charset[rnd[i] % (sizeof(charset) - 1)];
    }
    key[AUTH_KEY_LEN] = '\0';

    portENTER_CRITICAL(&s_mux);
    memcpy(s_key, key, sizeof(s_key));
    s_ready = true;
    portEXIT_CRITICAL(&s_mux);

    const esp_err_t err = store(key);
    memset(key, 0, sizeof(key));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "管理口令保存失败 (%s), 下次上电会重新生成", esp_err_to_name(err));
    }
    return err;
}

esp_err_t auth_init(void)
{
    char key[AUTH_KEY_LEN + 1] = "";
    size_t len = sizeof(key);
    nvs_handle_t nvs;
    bool loaded = false;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs) == ESP_OK) {
        loaded = nvs_get_str(nvs, NVS_KEY, key, &len) == ESP_OK && strlen(key) == AUTH_KEY_LEN;
        nvs_close(nvs);
    }
    if (loaded) {
        portENTER_CRITICAL(&s_mux);
        memcpy(s_key, key, sizeof(s_key));
        s_ready = true;
        portEXIT_CRITICAL(&s_mux);
        memset(key, 0, sizeof(key));
        return ESP_OK;
    }
    ESP_LOGI(TAG, "已为本机生成网页管理口令, 用串口命令 admin 查看");
    auth_regenerate();      // 保存失败时口令仍然有效, 只是重启后会变
    return ESP_OK;
}

bool auth_check(const char *key)
{
    char real[AUTH_KEY_LEN + 1];
    portENTER_CRITICAL(&s_mux);
    const bool ready = s_ready;
    memcpy(real, s_key, sizeof(real));
    portEXIT_CRITICAL(&s_mux);

    // 长度不对也走完整个循环, 不让响应时间泄露口令内容.
    const size_t len = key ? strnlen(key, AUTH_KEY_LEN + 1) : 0;
    unsigned char diff = (unsigned char)(len != AUTH_KEY_LEN);
    for (size_t i = 0; i < AUTH_KEY_LEN; i++) {
        const char c = (key && i < len) ? key[i] : '\0';
        diff |= (unsigned char)(c ^ real[i]);
    }
    memset(real, 0, sizeof(real));
    return ready && diff == 0;
}

void auth_get_key(char *buf, size_t size)
{
    char real[AUTH_KEY_LEN + 1];
    copy_key(real);
    snprintf(buf, size, "%s", real);
    memset(real, 0, sizeof(real));
}
