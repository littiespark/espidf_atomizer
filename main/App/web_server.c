#include "web_server.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "auth.h"
#include "automation.h"
#include "board.h"
#include "cJSON.h"
#include "control.h"
#include "esp_app_desc.h"
#include "esp_chip_info.h"
#include "esp_check.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_idf_version.h"
#include "esp_image_format.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "event_log.h"
#include "led.h"
#include "lwip/sockets.h"
#include "sdkconfig.h"
#include "sensor.h"
#include "settings_store.h"
#include "timekeeper.h"
#include "wifi_manager.h"
#if CONFIG_SPIRAM
#include "esp_psram.h"
#endif

static const char *TAG = "web";

#define BODY_MAX        512             // 请求体上限 (字节)
#define CLIENT_HEADER   "wuhuaqi"       // 网页请求必须带 X-Requested-With: wuhuaqi
#define OTA_CHUNK       4096            // 固件升级: 每次收这么多再写 Flash
#define OTA_MIN_SIZE    (64 * 1024)     // 比这还小的文件不可能是本工程的固件
#define OTA_RECV_TRIES  4               // 连续这么多次收不到数据 (每次 5 秒) 就放弃

#define ST_200  "200 OK"
#define ST_202  "202 Accepted"
#define ST_400  "400 Bad Request"
#define ST_401  "401 Unauthorized"
#define ST_403  "403 Forbidden"
#define ST_404  "404 Not Found"
#define ST_408  "408 Request Timeout"
#define ST_409  "409 Conflict"
#define ST_413  "413 Content Too Large"
#define ST_415  "415 Unsupported Media Type"
#define ST_500  "500 Internal Server Error"
#define ST_503  "503 Service Unavailable"

// 网页文件编进固件 (main/CMakeLists.txt 的 EMBED_FILES).
extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[] asm("_binary_index_html_end");
extern const char style_css_start[] asm("_binary_style_css_start");
extern const char style_css_end[] asm("_binary_style_css_end");
extern const char app_js_start[] asm("_binary_app_js_start");
extern const char app_js_end[] asm("_binary_app_js_end");

static const int s_gpios[BOARD_CH_COUNT] = BOARD_PWM_GPIOS;
static uint32_t s_image_len;            // 固件镜像大小, 读不到为 0
static uint32_t s_app_part_size;

// ---- 应答 ------------------------------------------------------------------

static void set_common_headers(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");
}

// 发送并释放 root. root 为 NULL (内存不足) 时回 500.
static esp_err_t send_json(httpd_req_t *req, const char *status, cJSON *root)
{
    char *text = root ? cJSON_PrintUnformatted(root) : NULL;
    cJSON_Delete(root);
    set_common_headers(req);
    httpd_resp_set_type(req, "application/json");
    if (!text) {
        httpd_resp_set_status(req, ST_500);
        return httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"no_memory\",\"message\":\"设备内存不足\"}");
    }
    httpd_resp_set_status(req, status);
    const esp_err_t err = httpd_resp_sendstr(req, text);
    cJSON_free(text);
    return err;
}

static esp_err_t send_error(httpd_req_t *req, const char *status, const char *code, const char *message)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", false);
    cJSON_AddStringToObject(root, "error", code);
    cJSON_AddStringToObject(root, "message", message);
    return send_json(req, status, root);
}

static esp_err_t send_ok(httpd_req_t *req, const char *status)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    return send_json(req, status, root);
}

// ---- 请求来源检查 ----------------------------------------------------------

static bool is_ipv4_literal(const char *s)
{
    int dots = 0, digits = 0;
    for (; *s; s++) {
        if (*s == '.') {
            if (digits == 0) {
                return false;
            }
            dots++;
            digits = 0;
        } else if (*s >= '0' && *s <= '9') {
            if (++digits > 3) {
                return false;
            }
        } else {
            return false;
        }
    }
    return dots == 3 && digits > 0;
}

// Host 必须是 IP 地址或设备自己的两个域名. 别的域名指到本机 (DNS 重绑定) 时拒绝.
// 成功时 host 里是请求头原文 (可能带端口).
static bool host_allowed(httpd_req_t *req, char *host, size_t size)
{
    if (httpd_req_get_hdr_value_str(req, "Host", host, size) != ESP_OK) {
        return false;
    }
    char name[64];
    snprintf(name, sizeof(name), "%s", host);
    char *colon = strchr(name, ':');
    if (colon) {
        *colon = '\0';
    }
    return is_ipv4_literal(name) || strcasecmp(name, WIFI_MGR_AP_DOMAIN) == 0 ||
           strcasecmp(name, WIFI_MGR_HOSTNAME ".local") == 0;
}

// 连接的本机地址和对端地址 (IPv4, 网络字节序). 取不到为 0.
static void socket_ips(httpd_req_t *req, uint32_t *local, uint32_t *peer)
{
    const int fd = httpd_req_to_sockfd(req);
    uint32_t *const out[2] = { local, peer };
    for (int i = 0; i < 2; i++) {
        struct sockaddr_storage addr;
        socklen_t len = sizeof(addr);
        *out[i] = 0;
        const int rc = i == 0 ? getsockname(fd, (struct sockaddr *)&addr, &len)
                              : getpeername(fd, (struct sockaddr *)&addr, &len);
        if (rc != 0) {
            continue;
        }
        if (addr.ss_family == AF_INET) {
            *out[i] = ((struct sockaddr_in *)&addr)->sin_addr.s_addr;
        }
#if CONFIG_LWIP_IPV6
        else if (addr.ss_family == AF_INET6) {
            // IPv4 连接在双栈 socket 上显示为 ::ffff:a.b.c.d
            memcpy(out[i], &((struct sockaddr_in6 *)&addr)->sin6_addr.s6_addr[12], sizeof(uint32_t));
        }
#endif
    }
}

static void ip_to_text(uint32_t ip, char *buf, size_t size)
{
    const uint8_t *b = (const uint8_t *)&ip;
    snprintf(buf, size, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
}

// 所有 /api/ 请求都过这里. 返回 false 时已经应答.
// POST 额外要求:
//  - 有 Origin 时必须和 Host 一致 (拦别的网站发来的请求);
//  - 带自定义请求头和 JSON 类型 (跨站请求带这两项会先触发预检, 本机不应答预检, 浏览器就不会发出).
// type: POST 请求体必须是这个类型.
static bool guard(httpd_req_t *req, bool is_post, const char *type);

static bool api_guard(httpd_req_t *req, bool is_post)
{
    return guard(req, is_post, "application/json");
}

static bool guard(httpd_req_t *req, bool is_post, const char *type)
{
    char host[64];
    if (!host_allowed(req, host, sizeof(host))) {
        send_error(req, ST_403, "bad_host", "请用设备的 IP 地址, wuhuaqi.com 或 wuhuaqi.local 访问");
        return false;
    }
    if (!is_post) {
        return true;
    }
    char value[96];
    const esp_err_t origin_err = httpd_req_get_hdr_value_str(req, "Origin", value, sizeof(value));
    if (origin_err != ESP_ERR_NOT_FOUND) {
        char expect[80];
        snprintf(expect, sizeof(expect), "http://%s", host);
        if (origin_err != ESP_OK || strcasecmp(value, expect) != 0) {
            send_error(req, ST_403, "bad_origin", "拒绝来自其他网站的请求");
            return false;
        }
    }
    if (httpd_req_get_hdr_value_str(req, "X-Requested-With", value, sizeof(value)) != ESP_OK ||
        strcmp(value, CLIENT_HEADER) != 0) {
        send_error(req, ST_403, "bad_client", "缺少 X-Requested-With 请求头");
        return false;
    }
    if (httpd_req_get_hdr_value_str(req, "Content-Type", value, sizeof(value)) != ESP_OK ||
        strncasecmp(value, type, strlen(type)) != 0) {
        send_error(req, ST_415, "bad_type", "请求体的 Content-Type 不对");
        return false;
    }
    return true;
}

static bool check_ota_key(httpd_req_t *req)
{
    char key[AUTH_KEY_LEN + 2];     // 多一个字节: 超长的口令能被认出来而不是被截断后误判
    const esp_err_t key_err = httpd_req_get_hdr_value_str(req, "X-Admin-Key", key, sizeof(key));
    if (key_err == ESP_ERR_NOT_FOUND) {
        send_error(req, ST_401, "auth_required", "需要管理口令. 口令用串口命令 admin 查看");
        return false;
    }
    const bool pass = key_err == ESP_OK && auth_check(key);
    memset(key, 0, sizeof(key));
    if (!pass) {
        send_error(req, ST_401, "bad_key", "管理口令不对");
        return false;
    }
    return true;
}

// ---- 请求体 ----------------------------------------------------------------

// 读出并解析 JSON 对象. 失败时已经应答, 返回 NULL. buf 至少 BODY_MAX + 1 字节.
static cJSON *read_json(httpd_req_t *req, char *buf)
{
    const size_t total = req->content_len;
    if (total == 0) {
        send_error(req, ST_400, "empty_body", "请求体为空");
        return NULL;
    }
    if (total > BODY_MAX) {
        send_error(req, ST_413, "too_large", "请求体过长");
        return NULL;
    }
    size_t got = 0;
    while (got < total) {
        const int n = httpd_req_recv(req, buf + got, total - got);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            send_error(req, ST_408, "timeout", "读取请求超时");
            return NULL;
        }
        if (n <= 0) {
            return NULL;                // 连接已断, 没法应答
        }
        got += n;
    }
    buf[got] = '\0';
    cJSON *root = cJSON_ParseWithLength(buf, got);
    if (!root || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        send_error(req, ST_400, "bad_json", "请求体不是合法的 JSON 对象");
        return NULL;
    }
    return root;
}

typedef enum { FIELD_ABSENT, FIELD_OK, FIELD_BAD } field_t;

// 取整数字段并检查范围. 不是数字, 有小数, 超范围都算 FIELD_BAD.
static field_t get_int(const cJSON *obj, const char *key, long min, long max, long *out)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!v) {
        return FIELD_ABSENT;
    }
    if (!cJSON_IsNumber(v)) {
        return FIELD_BAD;
    }
    const double d = v->valuedouble;
    if (!(d >= (double)min && d <= (double)max)) {      // NaN 和溢出也在这里被拒绝
        return FIELD_BAD;
    }
    const long l = (long)d;
    if ((double)l != d) {
        return FIELD_BAD;
    }
    *out = l;
    return FIELD_OK;
}

static field_t get_bool(const cJSON *obj, const char *key, bool *out)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!v) {
        return FIELD_ABSENT;
    }
    if (!cJSON_IsBool(v)) {
        return FIELD_BAD;
    }
    *out = cJSON_IsTrue(v);
    return FIELD_OK;
}

// 字符串字段: 长度不超过 max_len, 复制到 out (至少 max_len + 1 字节).
static field_t get_string(const cJSON *obj, const char *key, size_t max_len, char *out)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!v) {
        return FIELD_ABSENT;
    }
    if (!cJSON_IsString(v) || !v->valuestring) {
        return FIELD_BAD;
    }
    const size_t len = strlen(v->valuestring);
    if (len > max_len) {
        return FIELD_BAD;
    }
    memcpy(out, v->valuestring, len + 1);
    return FIELD_OK;
}

// ---- JSON 内容 -------------------------------------------------------------

static const char *channel_state(const control_channel_t *c, bool blocked)
{
    if (!c->on) {
        return !c->enabled ? "disabled" : blocked ? "blocked" : c->automatic ? "resting" : "off";
    }
    return c->params.power_pct == 0 ? "zero_power" : "running";
}

static cJSON *channel_json(const control_status_t *st, int ch)
{
    const control_channel_t *c = &st->ch[ch];
    cJSON *o = cJSON_CreateObject();
    char name[16];      // 编译器按 int 的最大位数检查长度, 所以留足
    snprintf(name, sizeof(name), "P%d", ch + 1);
    cJSON_AddNumberToObject(o, "ch", ch);
    cJSON_AddStringToObject(o, "name", name);
    cJSON_AddNumberToObject(o, "gpio", s_gpios[ch]);
    cJSON_AddBoolToObject(o, "on", c->on);
    cJSON_AddBoolToObject(o, "enabled", c->enabled);
    cJSON_AddBoolToObject(o, "automatic", c->automatic);
    cJSON_AddBoolToObject(o, "output", c->output);
    cJSON_AddStringToObject(o, "state", st->waiting ? "resting" : st->engine ? "running" : channel_state(c, st->blocked));
    cJSON_AddNumberToObject(o, "freq_hz", c->params.freq_hz);
    cJSON_AddNumberToObject(o, "freq_actual_hz", c->freq_actual_hz);
    cJSON_AddNumberToObject(o, "duty_pct", c->params.duty_pct);
    cJSON_AddNumberToObject(o, "power_pct", c->params.power_pct);
    cJSON_AddNumberToObject(o, "timer_min", c->params.timer_min);
    cJSON_AddNumberToObject(o, "remaining_s", c->remaining_s);
    cJSON_AddStringToObject(o, "stop_reason", control_stop_name(c->stop_reason));
    return o;
}

static cJSON *channels_json(const control_status_t *st)
{
    cJSON *a = cJSON_CreateArray();
    for (int ch = 0; ch < BOARD_CH_COUNT; ch++) {
        cJSON_AddItemToArray(a, channel_json(st, ch));
    }
    return a;
}

static cJSON *limits_json(void)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "freq_min_hz", BOARD_MIN_FREQ_HZ);
    cJSON_AddNumberToObject(o, "freq_max_hz", BOARD_MAX_FREQ_HZ);
    cJSON_AddNumberToObject(o, "duty_min_pct", BOARD_MIN_DUTY_PCT);
    cJSON_AddNumberToObject(o, "duty_max_pct", BOARD_MAX_DUTY_PCT);
    cJSON_AddNumberToObject(o, "power_max_pct", CONTROL_POWER_MAX_PCT);
    cJSON_AddNumberToObject(o, "timer_max_min", CONTROL_TIMER_MAX_MIN);
    cJSON_AddNumberToObject(o, "burst_period_ms", BOARD_BURST_PERIOD_MS);
    return o;
}

static cJSON *water_json(const control_status_t *st)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "sensor", "digital");    // 只有有水/缺水两种读数, 没有水位百分比
    cJSON_AddBoolToObject(o, "level_ok", st->water_ok);
    cJSON_AddBoolToObject(o, "protection", st->guard);
    cJSON_AddBoolToObject(o, "blocked", st->blocked);
    cJSON_AddBoolToObject(o, "can_start", !st->blocked);
    cJSON_AddNumberToObject(o, "trip_count", st->trip_count);
    if (st->last_trip_ms >= 0) {
        cJSON_AddNumberToObject(o, "last_trip_uptime_s", (double)(st->last_trip_ms / 1000));
    } else {
        cJSON_AddNullToObject(o, "last_trip_uptime_s");
    }
    return o;
}

static cJSON *led_json(bool alarm)
{
    const led_config_t cfg = led_get();
    cJSON *o = cJSON_CreateObject();
    char color[12];
    snprintf(color, sizeof(color), "#%06X", (unsigned)(cfg.color & 0xFFFFFF));
    cJSON_AddStringToObject(o, "mode", led_mode_name((led_mode_t)cfg.mode));
    cJSON_AddStringToObject(o, "color", color);
    cJSON_AddNumberToObject(o, "brightness", cfg.brightness);
    cJSON_AddNumberToObject(o, "brightness_max", 255);
    cJSON_AddNumberToObject(o, "gpio", BOARD_RGB_GPIO);
    cJSON_AddBoolToObject(o, "on", cfg.mode != LED_OFF && cfg.brightness > 0);
    cJSON_AddBoolToObject(o, "alarm", alarm);           // 缺水保护生效时固定显示红闪
    cJSON *modes = cJSON_AddArrayToObject(o, "modes");
    for (int i = 0; i < LED_MODE_COUNT; i++) {
        cJSON_AddItemToArray(modes, cJSON_CreateString(led_mode_name((led_mode_t)i)));
    }
    return o;
}

static const char *try_state_name(wifi_try_state_t state)
{
    switch (state) {
    case WIFI_TRY_CONNECTING: return "connecting";
    case WIFI_TRY_SUCCESS:    return "success";
    case WIFI_TRY_FAILED:     return "failed";
    default:                  return "idle";
    }
}

static cJSON *wifi_json(void)
{
    wifi_mgr_status_t w;
    wifi_mgr_get_status(&w);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "started", w.started);
    cJSON_AddStringToObject(o, "mode", w.mode);
    cJSON_AddBoolToObject(o, "sta_configured", w.sta_configured);
    cJSON_AddBoolToObject(o, "sta_connected", w.sta_connected);
    cJSON_AddStringToObject(o, "sta_ssid", w.sta_ssid);
    cJSON *saved = cJSON_AddArrayToObject(o, "saved_ssids");
    for (int i = 0; saved && i < WIFI_MGR_MAX_PROFILES && w.saved_ssids[i][0]; ++i) {
        cJSON_AddItemToArray(saved, cJSON_CreateString(w.saved_ssids[i]));
    }
    cJSON_AddStringToObject(o, "sta_ip", w.sta_ip);
    if (w.sta_connected) {
        cJSON_AddNumberToObject(o, "rssi", w.rssi);
    } else {
        cJSON_AddNullToObject(o, "rssi");
    }
    cJSON_AddNumberToObject(o, "retry_in_s", w.retry_in_s);
    cJSON_AddBoolToObject(o, "ap_on", w.ap_on);
    cJSON_AddStringToObject(o, "ap_ssid", w.ap_ssid);
    cJSON_AddStringToObject(o, "ap_ip", w.ap_ip);
    cJSON_AddNumberToObject(o, "ap_clients", w.ap_clients);
    cJSON_AddNumberToObject(o, "ap_off_in_s", w.ap_off_in_s);
    cJSON_AddStringToObject(o, "ap_domain", WIFI_MGR_AP_DOMAIN);
    cJSON_AddStringToObject(o, "mdns_host", w.mdns ? WIFI_MGR_HOSTNAME ".local" : "");
    cJSON *t = cJSON_AddObjectToObject(o, "connect");
    cJSON_AddStringToObject(t, "state", try_state_name(w.try_state));
    cJSON_AddStringToObject(t, "ssid", w.try_ssid);
    cJSON_AddNumberToObject(t, "reason", w.try_reason);
    cJSON_AddStringToObject(t, "message", wifi_mgr_reason_text(w.try_reason));
    return o;
}

static const char *reset_reason_text(esp_reset_reason_t reason)
{
    switch (reason) {
    case ESP_RST_POWERON:   return "上电";
    case ESP_RST_EXT:       return "复位引脚";
    case ESP_RST_SW:        return "软件重启";
    case ESP_RST_PANIC:     return "程序异常";
    case ESP_RST_INT_WDT:   return "中断看门狗";
    case ESP_RST_TASK_WDT:  return "任务看门狗";
    case ESP_RST_WDT:       return "其他看门狗";
    case ESP_RST_DEEPSLEEP: return "深度睡眠唤醒";
    case ESP_RST_BROWNOUT:  return "欠压";
    case ESP_RST_USB:       return "USB 复位";
    default:                return "未知";
    }
}

static cJSON *sensor_json(void)
{
    sensor_reading_t r;
    sensor_get(&r);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "model", sensor_model_name(r.model));
    cJSON_AddBoolToObject(o, "valid", r.valid);
    if (r.valid) {
        cJSON_AddNumberToObject(o, "temp_c", (double)lroundf(r.temp_c * 10.0f) / 10.0);
        cJSON_AddNumberToObject(o, "rh_pct", (double)lroundf(r.rh_pct * 10.0f) / 10.0);
    } else {
        cJSON_AddNullToObject(o, "temp_c");
        cJSON_AddNullToObject(o, "rh_pct");
    }
    return o;
}

static cJSON *clock_json(void)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "source", timekeeper_source_name());
    cJSON_AddNumberToObject(o, "epoch", (double)timekeeper_epoch());
    return o;
}

static cJSON *auto_json(void)
{
    automation_status_t a;
    automation_get_status(&a);
    const auto_config_t *c = &a.config;
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "mode", automation_mode_name(a.mode));
    cJSON_AddStringToObject(o, "phase", automation_phase_name(a.phase));
    cJSON_AddStringToObject(o, "last_end", automation_end_name(a.last_end));
    cJSON_AddNumberToObject(o, "phase_left_s", a.phase_left_s);
    cJSON_AddNumberToObject(o, "ends_in_s", a.ends_in_s);
    cJSON_AddNumberToObject(o, "channels", c->channels);
    cJSON_AddNumberToObject(o, "target_rh", c->target_rh);
    cJSON_AddNumberToObject(o, "hyst_rh", c->hyst_rh);
    cJSON_AddNumberToObject(o, "cycle_on_min", c->cycle_on_min);
    cJSON_AddNumberToObject(o, "cycle_off_min", c->cycle_off_min);
    cJSON_AddNumberToObject(o, "clean_hours", c->clean_hours);
    cJSON_AddBoolToObject(o, "save_failed", a.save_failed);
    cJSON_AddBoolToObject(o, "schedule_on", a.schedule_on);
    cJSON *slots = cJSON_AddArrayToObject(o, "slots");
    for (int i = 0; i < AUTO_SLOT_COUNT; i++) {
        const auto_slot_t *s = &c->slot[i];
        cJSON *j = cJSON_CreateObject();
        cJSON_AddBoolToObject(j, "on", s->on);
        cJSON_AddStringToObject(j, "mode", automation_mode_name((auto_mode_t)s->mode));
        cJSON_AddNumberToObject(j, "days", s->days);
        cJSON_AddNumberToObject(j, "start_min", s->start_min);
        cJSON_AddNumberToObject(j, "end_min", s->end_min);
        cJSON_AddItemToArray(slots, j);
    }
    cJSON *presets = cJSON_AddArrayToObject(o, "presets");
    for (int i = 0; i < AUTO_PRESET_COUNT; i++) {
        cJSON *row = cJSON_CreateArray();
        for (int ch = 0; ch < BOARD_CH_COUNT; ch++) {
            const auto_preset_t *p = &a.preset[i][ch];
            cJSON *j = cJSON_CreateObject();
            cJSON_AddNumberToObject(j, "duty_pct", p->duty_pct);
            cJSON_AddNumberToObject(j, "power_pct", p->power_pct);
            cJSON_AddNumberToObject(j, "timer_min", p->timer_min);
            cJSON_AddItemToArray(row, j);
        }
        cJSON_AddItemToArray(presets, row);
    }
    cJSON *used = cJSON_AddArrayToObject(o, "used_s");
    for (int ch = 0; ch < BOARD_CH_COUNT; ch++) {
        cJSON_AddItemToArray(used, cJSON_CreateNumber(a.used_s[ch]));
    }
    cJSON *sweep = cJSON_AddObjectToObject(o, "sweep");
    cJSON_AddBoolToObject(sweep, "active", a.sweep.active);
    cJSON_AddNumberToObject(sweep, "ch", a.sweep.ch);
    cJSON_AddNumberToObject(sweep, "freq_hz", a.sweep.freq_hz);
    cJSON_AddNumberToObject(sweep, "from_hz", a.sweep.from_hz);
    cJSON_AddNumberToObject(sweep, "to_hz", a.sweep.to_hz);
    return o;
}

static cJSON *memory_json(void)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "uptime_s", (double)(esp_timer_get_time() / 1000000));
    cJSON_AddNumberToObject(o, "heap_free", heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(o, "heap_min_free", heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(o, "psram_free", heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    return o;
}

static cJSON *system_json(void)
{
    cJSON *o = memory_json();
    esp_chip_info_t chip;
    esp_chip_info(&chip);
    cJSON_AddStringToObject(o, "chip", chip.model == CHIP_ESP32S3 ? "ESP32-S3" : "未知");
    cJSON_AddNumberToObject(o, "chip_revision", chip.revision);
    cJSON_AddNumberToObject(o, "cores", chip.cores);
    cJSON_AddStringToObject(o, "firmware", esp_app_get_description()->version);
    cJSON_AddStringToObject(o, "idf", esp_get_idf_version());

    uint32_t flash_size = 0;
    if (esp_flash_get_size(NULL, &flash_size) == ESP_OK) {
        cJSON_AddNumberToObject(o, "flash_size", flash_size);
    } else {
        cJSON_AddNullToObject(o, "flash_size");
    }
#if CONFIG_SPIRAM
    cJSON_AddNumberToObject(o, "psram_size", esp_psram_is_initialized() ? esp_psram_get_size() : 0);
#else
    cJSON_AddNumberToObject(o, "psram_size", 0);
#endif
    if (s_image_len) {
        cJSON_AddNumberToObject(o, "app_size", s_image_len);
    } else {
        cJSON_AddNullToObject(o, "app_size");
    }
    if (s_app_part_size) {
        cJSON_AddNumberToObject(o, "app_partition_size", s_app_part_size);
    } else {
        cJSON_AddNullToObject(o, "app_partition_size");
    }
    cJSON_AddStringToObject(o, "reset_reason", reset_reason_text(esp_reset_reason()));

    // 无线升级: 新固件写到另一个应用分区, 所以上限是那个分区的大小.
    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
    cJSON_AddStringToObject(o, "app_partition", running ? running->label : "未知");
    cJSON_AddStringToObject(o, "project", esp_app_get_description()->project_name);
    if (next) {
        cJSON_AddNumberToObject(o, "ota_max_size", next->size);
    } else {
        cJSON_AddNullToObject(o, "ota_max_size");
    }
    return o;
}

// ---- GET -------------------------------------------------------------------

static esp_err_t get_status(httpd_req_t *req)
{
    if (!api_guard(req, false)) {
        return ESP_OK;
    }
    control_status_t st;
    control_get_status(&st);
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "device", "雾化器");
    cJSON_AddStringToObject(root, "firmware", esp_app_get_description()->version);
    cJSON_AddItemToObject(root, "channels", channels_json(&st));
    cJSON_AddItemToObject(root, "limits", limits_json());
    cJSON_AddItemToObject(root, "water", water_json(&st));
    cJSON_AddItemToObject(root, "led", led_json(st.blocked));
    cJSON_AddItemToObject(root, "wifi", wifi_json());
    cJSON_AddItemToObject(root, "sensor", sensor_json());
    cJSON_AddItemToObject(root, "clock", clock_json());
    cJSON_AddItemToObject(root, "auto", auto_json());
    cJSON_AddNumberToObject(root, "event_seq", event_log_seq());
    cJSON_AddItemToObject(root, "sys", memory_json());
    cJSON_AddStringToObject(root, "save", settings_state_name(settings_state()));
    cJSON *engine = cJSON_AddObjectToObject(root, "engine");
    if (engine) {
        cJSON_AddBoolToObject(engine, "run", st.engine);
        cJSON_AddBoolToObject(engine, "gear", st.automatic_gear);
        cJSON_AddBoolToObject(engine, "waiting", st.waiting);
        cJSON_AddBoolToObject(engine, "sensor_fault", st.sensor_fault);
        cJSON_AddNumberToObject(engine, "low", st.low);
        cJSON_AddNumberToObject(engine, "high", st.high);
        cJSON_AddNumberToObject(engine, "min_rpm", st.min_rpm);
        cJSON_AddNumberToObject(engine, "max_rpm", st.max_rpm);
        cJSON_AddNumberToObject(engine, "rpm", st.rpm);
        cJSON_AddNumberToObject(engine, "slot", st.slot);
        cJSON_AddNumberToObject(engine, "pulse", st.pulse_ms);
        cJSON_AddNumberToObject(engine, "throttle", st.throttle);
        cJSON_AddBoolToObject(engine, "slow", st.slow);
        cJSON_AddBoolToObject(engine, "cruise", st.cruise);
    }
    cJSON_AddBoolToObject(root, "auth_required", false);
    return send_json(req, ST_200, root);
}

static esp_err_t get_system(httpd_req_t *req)
{
    if (!api_guard(req, false)) {
        return ESP_OK;
    }
    cJSON *root = system_json();
    cJSON_AddBoolToObject(root, "ok", true);
    return send_json(req, ST_200, root);
}

static esp_err_t get_channels(httpd_req_t *req)
{
    if (!api_guard(req, false)) {
        return ESP_OK;
    }
    control_status_t st;
    control_get_status(&st);
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddItemToObject(root, "channels", channels_json(&st));
    cJSON_AddItemToObject(root, "limits", limits_json());
    cJSON_AddStringToObject(root, "save", settings_state_name(settings_state()));
    return send_json(req, ST_200, root);
}

static esp_err_t get_water(httpd_req_t *req)
{
    if (!api_guard(req, false)) {
        return ESP_OK;
    }
    control_status_t st;
    control_get_status(&st);
    cJSON *root = water_json(&st);
    cJSON_AddBoolToObject(root, "ok", true);
    return send_json(req, ST_200, root);
}

static esp_err_t get_led(httpd_req_t *req)
{
    if (!api_guard(req, false)) {
        return ESP_OK;
    }
    control_status_t st;
    control_get_status(&st);
    cJSON *root = led_json(st.blocked);
    cJSON_AddBoolToObject(root, "ok", true);
    return send_json(req, ST_200, root);
}

static esp_err_t get_wifi_status(httpd_req_t *req)
{
    if (!api_guard(req, false)) {
        return ESP_OK;
    }
    cJSON *root = wifi_json();
    cJSON_AddBoolToObject(root, "ok", true);
    return send_json(req, ST_200, root);
}

static esp_err_t get_scan_results(httpd_req_t *req)
{
    if (!api_guard(req, false)) {
        return ESP_OK;
    }
    static const char *const names[] = { "idle", "scanning", "done", "failed" };
    wifi_mgr_ap_t *list = calloc(WIFI_MGR_SCAN_MAX, sizeof(wifi_mgr_ap_t));
    if (!list) {
        return send_json(req, ST_500, NULL);
    }
    wifi_scan_state_t state = WIFI_SCAN_IDLE;
    const int count = wifi_mgr_scan_results(list, WIFI_MGR_SCAN_MAX, &state);
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "state", names[state]);
    cJSON *arr = cJSON_AddArrayToObject(root, "results");
    for (int i = 0; i < count; i++) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "ssid", list[i].ssid);
        cJSON_AddNumberToObject(o, "rssi", list[i].rssi);
        cJSON_AddNumberToObject(o, "channel", list[i].channel);
        cJSON_AddStringToObject(o, "auth", wifi_mgr_auth_name(list[i].auth));
        cJSON_AddBoolToObject(o, "secure", list[i].auth != 0);
        cJSON_AddItemToArray(arr, o);
    }
    free(list);
    return send_json(req, ST_200, root);
}

// 事件的 arg 换成有意义的名字.
static const char *event_detail(const event_t *e)
{
    switch (e->type) {
    case EV_BOOT:       return reset_reason_text((esp_reset_reason_t)e->arg);
    case EV_OFF:        return control_stop_name((control_stop_t)e->arg);
    case EV_AUTO_START: return automation_mode_name((auto_mode_t)e->arg);
    case EV_AUTO_END:   return automation_end_name((auto_end_t)e->arg);
    default:            return "";
    }
}

static esp_err_t get_events(httpd_req_t *req)
{
    static event_t list[EVENT_LOG_SIZE];    // HTTP 服务只有一个任务, 不会重入
    if (!api_guard(req, false)) {
        return ESP_OK;
    }
    const int count = event_log_get(list, EVENT_LOG_SIZE);
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON *arr = cJSON_AddArrayToObject(root, "events");
    for (int i = 0; i < count; i++) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "seq", list[i].seq);
        cJSON_AddNumberToObject(o, "uptime_s", list[i].uptime_s);
        cJSON_AddStringToObject(o, "type", event_log_type_name(list[i].type));
        cJSON_AddNumberToObject(o, "ch", list[i].ch);
        cJSON_AddNumberToObject(o, "arg", list[i].arg);
        cJSON_AddStringToObject(o, "detail", event_detail(&list[i]));
        cJSON_AddItemToArray(arr, o);
    }
    return send_json(req, ST_200, root);
}

// ---- POST ------------------------------------------------------------------

static esp_err_t send_water_blocked(httpd_req_t *req)
{
    return send_error(req, ST_409, "water_low", "缺水或探头开路, 缺水保护已禁止开启. 请加水后重试");
}

// 开启失败时的应答.
static esp_err_t send_start_error(httpd_req_t *req, esp_err_t err)
{
    switch (err) {
    case ESP_ERR_INVALID_STATE:
        return send_water_blocked(req);
    case ESP_ERR_NOT_ALLOWED:
        return send_error(req, ST_409, "not_enabled", "通道没有标记为已接雾化片, 不能开启");
    case ESP_ERR_NOT_FOUND:
        return send_error(req, ST_409, "no_sensor", "没有读到温湿度传感器, 不能启动恒湿");
    case ESP_ERR_INVALID_VERSION:
        return send_error(req, ST_409, "stopped", "启动过程中有人按了关闭, 没有打开");
    case ESP_ERR_NOT_SUPPORTED:
        return send_error(req, ST_409, "auto_running", "请先停止自动运行");
    case ESP_ERR_INVALID_ARG:
        return send_error(req, ST_400, "bad_value", "参数超范围");
    default:
        return send_error(req, ST_500, "driver_error", "开启失败");
    }
}

// {"ch":0, "on":true, "freq_hz":108000, "duty_pct":30, "power_pct":75, "timer_min":10}
// ch 必填, 其余至少给一项. 全部校验通过后才开始改.
static esp_err_t post_channel(httpd_req_t *req)
{
    if (!api_guard(req, true)) {
        return ESP_OK;
    }
    char buf[BODY_MAX + 1];
    cJSON *body = read_json(req, buf);
    if (!body) {
        return ESP_OK;
    }
    long ch = 0, freq = 0, duty = 0, power = 0, timer = 0;
    bool on = false;
    const field_t f_ch = get_int(body, "ch", 0, BOARD_CH_COUNT - 1, &ch);
    const field_t f_on = get_bool(body, "on", &on);
    const field_t f_freq = get_int(body, "freq_hz", BOARD_MIN_FREQ_HZ, BOARD_MAX_FREQ_HZ, &freq);
    const field_t f_duty = get_int(body, "duty_pct", BOARD_MIN_DUTY_PCT, BOARD_MAX_DUTY_PCT, &duty);
    const field_t f_power = get_int(body, "power_pct", 0, CONTROL_POWER_MAX_PCT, &power);
    const field_t f_timer = get_int(body, "timer_min", 0, CONTROL_TIMER_MAX_MIN, &timer);
    cJSON_Delete(body);

    if (f_ch != FIELD_OK) {
        return send_error(req, ST_400, "bad_channel", "ch 必填, 取值 0~3");
    }
    if (f_on == FIELD_BAD) {
        return send_error(req, ST_400, "bad_on", "on 必须是 true 或 false");
    }
    if (f_freq == FIELD_BAD) {
        return send_error(req, ST_400, "bad_freq", "freq_hz 必须是 90000~200000 的整数");
    }
    if (f_duty == FIELD_BAD) {
        return send_error(req, ST_400, "bad_duty", "duty_pct 必须是 5~50 的整数");
    }
    if (f_power == FIELD_BAD) {
        return send_error(req, ST_400, "bad_power", "power_pct 必须是 0~100 的整数");
    }
    if (f_timer == FIELD_BAD) {
        return send_error(req, ST_400, "bad_timer", "timer_min 必须是 0~1440 的整数");
    }
    if (f_on == FIELD_ABSENT && f_freq == FIELD_ABSENT && f_duty == FIELD_ABSENT &&
        f_power == FIELD_ABSENT && f_timer == FIELD_ABSENT) {
        return send_error(req, ST_400, "no_change", "没有要修改的项");
    }

    // 先关再改, 改完再开.
    esp_err_t err = ESP_OK;
    if (f_on == FIELD_OK && !on) {
        err = control_set_on(ch, false);
    }
    if (err == ESP_OK && f_freq == FIELD_OK) {
        err = control_set_freq(ch, freq);
    }
    if (err == ESP_OK && f_duty == FIELD_OK) {
        err = control_set_duty(ch, duty);
    }
    if (err == ESP_OK && f_power == FIELD_OK) {
        err = control_set_power(ch, power);
    }
    if (err == ESP_OK && f_timer == FIELD_OK) {
        err = control_set_timer(ch, timer);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "P%ld 参数设置失败: %s", ch + 1, esp_err_to_name(err));
        return send_error(req, ST_500, "driver_error", "PWM 驱动返回错误, 参数没有全部生效");
    }
    if (f_on == FIELD_OK && on) {
        err = control_set_on(ch, true);
        if (err != ESP_OK) {
            return send_start_error(req, err);
        }
    }
    control_status_t st;
    control_get_status(&st);
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddItemToObject(root, "channel", channel_json(&st, ch));
    return send_json(req, ST_200, root);
}

// {"on":true} 或 {"on":false}
static esp_err_t post_engine(httpd_req_t *req)
{
    if (!api_guard(req, true)) return ESP_OK;
    char buf[BODY_MAX + 1];
    cJSON *body = read_json(req, buf);
    if (!body) return ESP_OK;
    long action = 0, throttle = 0, pulse = 12;
    long low = 50, high = 60, min_rpm = 800, max_rpm = 8000;
    bool gear = false;
    bool slow = false, cruise = false;
    bool valid = get_int(body, "action", 0, 2, &action) == FIELD_OK &&
        (!action || (get_int(body, "throttle", 0, 100, &throttle) == FIELD_OK &&
         get_int(body, "pulse", 10, 30, &pulse) == FIELD_OK &&
         get_bool(body, "slow", &slow) == FIELD_OK && get_bool(body, "cruise", &cruise) == FIELD_OK));
    if (valid && action) {
        valid = get_bool(body, "gear", &gear) != FIELD_BAD &&
            (!gear || (get_int(body,"low",30,79,&low)==FIELD_OK &&
              get_int(body,"high",31,80,&high)==FIELD_OK && low < high &&
              get_int(body,"min_rpm",800,7999,&min_rpm)==FIELD_OK &&
              get_int(body,"max_rpm",801,8000,&max_rpm)==FIELD_OK && min_rpm < max_rpm));
    }
    cJSON_Delete(body);
    if (!valid) return send_error(req, ST_400, "bad_engine", "引擎参数无效");
    if (control_engine(action, throttle, pulse, slow, cruise, gear, low, high, min_rpm, max_rpm) != ESP_OK)
        return send_error(req, "409 Conflict", "engine_busy", "请确认有水、四路已接并停止其他模式");
    return send_ok(req, ST_200);
}

static esp_err_t post_channels_all(httpd_req_t *req)
{
    if (!api_guard(req, true)) {
        return ESP_OK;
    }
    char buf[BODY_MAX + 1];
    cJSON *body = read_json(req, buf);
    if (!body) {
        return ESP_OK;
    }
    bool on = false;
    const field_t f_on = get_bool(body, "on", &on);
    cJSON_Delete(body);
    if (f_on != FIELD_OK) {
        return send_error(req, ST_400, "bad_on", "on 必填, 必须是 true 或 false");
    }
    if (!on) {
        control_all_off();
    } else {
        const esp_err_t err = control_all_on();
        if (err != ESP_OK) {
            return send_start_error(req, err);
        }
    }
    return send_ok(req, ST_200);
}

// ---- 自动运行 ----

// {"mode":"humidity" | "cycle" | "off"}
static esp_err_t post_auto_run(httpd_req_t *req)
{
    if (!api_guard(req, true)) {
        return ESP_OK;
    }
    char buf[BODY_MAX + 1];
    cJSON *body = read_json(req, buf);
    if (!body) {
        return ESP_OK;
    }
    char name[12] = "";
    const field_t f = get_string(body, "mode", sizeof(name) - 1, name);
    cJSON_Delete(body);
    const auto_mode_t mode = automation_mode_from_name(name);
    if (f != FIELD_OK || (mode != AUTO_OFF && mode != AUTO_HUMIDITY && mode != AUTO_CYCLE)) {
        return send_error(req, ST_400, "bad_mode", "mode 必须是 humidity, cycle 或 off");
    }
    if (mode == AUTO_OFF) {
        automation_stop();
        return send_ok(req, ST_200);
    }
    const esp_err_t err = automation_run(mode);
    return err == ESP_OK ? send_ok(req, ST_200) : send_start_error(req, err);
}

// 改动设置里给出的项, 没给的保持不变:
// {"channels":1, "target_rh":55, "hyst_rh":3, "cycle_on_min":5, "cycle_off_min":10, "clean_hours":20}
static esp_err_t post_auto_config(httpd_req_t *req)
{
    if (!api_guard(req, true)) {
        return ESP_OK;
    }
    char buf[BODY_MAX + 1];
    cJSON *body = read_json(req, buf);
    if (!body) {
        return ESP_OK;
    }
    automation_status_t a;
    automation_get_status(&a);
    auto_config_t c = a.config;
    static const struct {
        const char *key;
        long min;
        long max;
    } items[] = {
        { "channels", 0, (1 << BOARD_CH_COUNT) - 1 },
        { "target_rh", AUTO_RH_MIN, AUTO_RH_MAX },
        { "hyst_rh", AUTO_HYST_MIN, AUTO_HYST_MAX },
        { "cycle_on_min", 1, AUTO_CYCLE_MAX_MIN },
        { "cycle_off_min", 1, AUTO_CYCLE_MAX_MIN },
        { "clean_hours", 0, AUTO_CLEAN_MAX_H },
    };
    long v[6] = { c.channels, c.target_rh, c.hyst_rh, c.cycle_on_min, c.cycle_off_min, c.clean_hours };
    int given = 0;
    bool bad = false;
    for (int i = 0; i < 6; i++) {
        const field_t f = get_int(body, items[i].key, items[i].min, items[i].max, &v[i]);
        given += f == FIELD_OK;
        bad |= f == FIELD_BAD;
    }
    cJSON_Delete(body);
    if (bad || given == 0) {
        return send_error(req, ST_400, "bad_value", bad ? "参数超范围" : "没有要修改的项");
    }
    c.channels = (uint8_t)v[0];
    c.target_rh = (uint8_t)v[1];
    c.hyst_rh = (uint8_t)v[2];
    c.cycle_on_min = (uint16_t)v[3];
    c.cycle_off_min = (uint16_t)v[4];
    c.clean_hours = (uint16_t)v[5];
    return automation_set_config(&c) == ESP_OK ? send_ok(req, ST_200)
                                               : send_error(req, ST_400, "bad_value", "参数超范围");
}

// 总开关 {"enabled":true}, 或者改一条:
// {"index":0, "on":true, "mode":"cycle", "days":127, "start_min":480, "end_min":540}
static esp_err_t post_auto_schedule(httpd_req_t *req)
{
    if (!api_guard(req, true)) {
        return ESP_OK;
    }
    char buf[BODY_MAX + 1];
    cJSON *body = read_json(req, buf);
    if (!body) {
        return ESP_OK;
    }
    bool enabled = false, on = false;
    long index = 0, days = 0, start = 0, end = 0;
    char name[12] = "";
    const field_t f_enabled = get_bool(body, "enabled", &enabled);
    const bool slot_ok = get_int(body, "index", 0, AUTO_SLOT_COUNT - 1, &index) == FIELD_OK &&
                         get_bool(body, "on", &on) == FIELD_OK &&
                         get_string(body, "mode", sizeof(name) - 1, name) == FIELD_OK &&
                         get_int(body, "days", 1, 0x7F, &days) == FIELD_OK &&
                         get_int(body, "start_min", 0, 1439, &start) == FIELD_OK &&
                         get_int(body, "end_min", 0, 1439, &end) == FIELD_OK;
    cJSON_Delete(body);
    if (f_enabled == FIELD_OK) {
        automation_set_schedule(enabled);
        return send_ok(req, ST_200);
    }
    if (f_enabled == FIELD_BAD || !slot_ok) {
        return send_error(req, ST_400, "bad_slot", "计划的内容不完整或超范围, 至少选一天");
    }
    automation_status_t a;
    automation_get_status(&a);
    auto_config_t c = a.config;
    c.slot[index] = (auto_slot_t) {
        .on = on, .mode = (uint8_t)automation_mode_from_name(name), .days = (uint8_t)days,
        .start_min = (uint16_t)start, .end_min = (uint16_t)end,
    };
    return automation_set_config(&c) == ESP_OK
               ? send_ok(req, ST_200)
               : send_error(req, ST_400, "bad_slot", "开始和结束时间不能相同, 模式必须有效");
}

// {"index":0, "action":"start" | "save"}
static esp_err_t post_preset(httpd_req_t *req)
{
    if (!api_guard(req, true)) {
        return ESP_OK;
    }
    char buf[BODY_MAX + 1];
    cJSON *body = read_json(req, buf);
    if (!body) {
        return ESP_OK;
    }
    long index = 0;
    char action[8] = "";
    const field_t f_index = get_int(body, "index", 0, AUTO_PRESET_COUNT - 1, &index);
    const field_t f_action = get_string(body, "action", sizeof(action) - 1, action);
    cJSON_Delete(body);
    const bool save = strcmp(action, "save") == 0;
    if (f_index != FIELD_OK || f_action != FIELD_OK || (!save && strcmp(action, "start") != 0)) {
        return send_error(req, ST_400, "bad_preset", "index 应为 0~2, action 应为 start 或 save");
    }
    const esp_err_t err = save ? automation_preset_save(index) : automation_preset_start(index);
    return err == ESP_OK ? send_ok(req, ST_200) : send_start_error(req, err);
}

// {"ch":0}
static esp_err_t post_cleaned(httpd_req_t *req)
{
    if (!api_guard(req, true)) {
        return ESP_OK;
    }
    char buf[BODY_MAX + 1];
    cJSON *body = read_json(req, buf);
    if (!body) {
        return ESP_OK;
    }
    long ch = 0;
    const field_t f = get_int(body, "ch", 0, BOARD_CH_COUNT - 1, &ch);
    cJSON_Delete(body);
    if (f != FIELD_OK) {
        return send_error(req, ST_400, "bad_channel", "ch 必填, 取值 0~3");
    }
    return automation_cleaned(ch) == ESP_OK
               ? send_ok(req, ST_200)
               : send_error(req, ST_500, "save_failed", "计时已清零, 但没有保存成功");
}

// {"action":"start", "ch":0, "from_hz":100000, "to_hz":120000, "step_hz":1000, "dwell_ms":3000}
// {"action":"mark"}  存下正在试的频率       {"action":"stop"}  放弃, 恢复原频率
static esp_err_t post_sweep(httpd_req_t *req)
{
    if (!api_guard(req, true)) {
        return ESP_OK;
    }
    char buf[BODY_MAX + 1];
    cJSON *body = read_json(req, buf);
    if (!body) {
        return ESP_OK;
    }
    char action[8] = "";
    long ch = 0, from = 0, to = 0, step = 0, dwell = 0;
    const field_t f_action = get_string(body, "action", sizeof(action) - 1, action);
    const bool args_ok = get_int(body, "ch", 0, BOARD_CH_COUNT - 1, &ch) == FIELD_OK &&
                         get_int(body, "from_hz", BOARD_MIN_FREQ_HZ, BOARD_MAX_FREQ_HZ, &from) == FIELD_OK &&
                         get_int(body, "to_hz", BOARD_MIN_FREQ_HZ, BOARD_MAX_FREQ_HZ, &to) == FIELD_OK &&
                         get_int(body, "step_hz", 100, 5000, &step) == FIELD_OK &&
                         get_int(body, "dwell_ms", 1000, 10000, &dwell) == FIELD_OK;
    cJSON_Delete(body);
    if (f_action == FIELD_OK && strcmp(action, "start") == 0) {
        if (!args_ok) {
            return send_error(req, ST_400, "bad_value", "扫频参数不完整或超范围");
        }
        const esp_err_t err = automation_sweep_start(ch, from, to, step, dwell);
        return err == ESP_OK ? send_ok(req, ST_200) : send_start_error(req, err);
    }
    const bool mark = strcmp(action, "mark") == 0;
    if (f_action != FIELD_OK || (!mark && strcmp(action, "stop") != 0)) {
        return send_error(req, ST_400, "bad_action", "action 应为 start, mark 或 stop");
    }
    return automation_sweep_end(mark) == ESP_OK
               ? send_ok(req, ST_200)
               : send_error(req, ST_409, "not_sweeping", "扫频已经结束, 没有可以保存的频率");
}

// {"epoch":1782345600}  网页用手机的时间给设备校时. 已经有网络时间时不改, 也算成功.
static esp_err_t post_clock(httpd_req_t *req)
{
    if (!api_guard(req, true)) {
        return ESP_OK;
    }
    char buf[BODY_MAX + 1];
    cJSON *body = read_json(req, buf);
    if (!body) {
        return ESP_OK;
    }
    long epoch = 0;
    const field_t f = get_int(body, "epoch", 1767225600L, 2147483647L, &epoch);     // 2026 年起
    cJSON_Delete(body);
    if (f != FIELD_OK) {
        return send_error(req, ST_400, "bad_time", "时间无效");
    }
    const esp_err_t err = timekeeper_set(epoch);
    return err == ESP_OK || err == ESP_ERR_INVALID_STATE
               ? send_ok(req, ST_200)
               : send_error(req, ST_500, "time_failed", "校时失败");
}

// {"enabled":true} 或 {"enabled":false,"confirm":true}
static esp_err_t post_water_protection(httpd_req_t *req)
{
    if (!api_guard(req, true)) {
        return ESP_OK;
    }
    char buf[BODY_MAX + 1];
    cJSON *body = read_json(req, buf);
    if (!body) {
        return ESP_OK;
    }
    bool enabled = true, confirm = false;
    const field_t f_enabled = get_bool(body, "enabled", &enabled);
    const field_t f_confirm = get_bool(body, "confirm", &confirm);
    cJSON_Delete(body);
    if (f_enabled != FIELD_OK) {
        return send_error(req, ST_400, "bad_enabled", "enabled 必填, 必须是 true 或 false");
    }
    if (!enabled && (f_confirm != FIELD_OK || !confirm)) {
        return send_error(req, ST_400, "confirm_required",
                          "关闭缺水保护可能导致雾化片干烧损坏, 必须同时带 \"confirm\":true");
    }
    control_set_guard(enabled);
    return send_ok(req, ST_200);
}

static bool parse_color(const char *text, uint32_t *color)
{
    if (text[0] == '#') {
        text++;
    }
    if (strlen(text) != 6) {
        return false;
    }
    for (int i = 0; i < 6; i++) {
        if (!isxdigit((unsigned char)text[i])) {
            return false;
        }
    }
    *color = strtoul(text, NULL, 16);
    return true;
}

// {"mode":"aurora", "color":"#20A0FF", "brightness":24}  三项都可省, 至少给一项.
static esp_err_t post_led(httpd_req_t *req)
{
    if (!api_guard(req, true)) {
        return ESP_OK;
    }
    char buf[BODY_MAX + 1];
    cJSON *body = read_json(req, buf);
    if (!body) {
        return ESP_OK;
    }
    char mode_name[16] = "", color_text[8] = "";
    long brightness = 0;
    const field_t f_mode = get_string(body, "mode", sizeof(mode_name) - 1, mode_name);
    const field_t f_color = get_string(body, "color", sizeof(color_text) - 1, color_text);
    const field_t f_bright = get_int(body, "brightness", 0, 255, &brightness);
    cJSON_Delete(body);

    led_config_t cfg = led_get();
    if (f_mode == FIELD_OK) {
        const led_mode_t mode = led_mode_from_name(mode_name);
        if (mode == LED_MODE_COUNT) {
            return send_error(req, ST_400, "bad_mode", "没有这个灯光模式");
        }
        cfg.mode = mode;
    } else if (f_mode == FIELD_BAD) {
        return send_error(req, ST_400, "bad_mode", "mode 必须是灯光模式的名字");
    }
    if (f_color == FIELD_BAD || (f_color == FIELD_OK && !parse_color(color_text, &cfg.color))) {
        return send_error(req, ST_400, "bad_color", "color 必须是 #RRGGBB");
    }
    if (f_bright == FIELD_BAD) {
        return send_error(req, ST_400, "bad_brightness", "brightness 必须是 0~255 的整数");
    }
    if (f_bright == FIELD_OK) {
        cfg.brightness = brightness;
    }
    if (f_mode == FIELD_ABSENT && f_color == FIELD_ABSENT && f_bright == FIELD_ABSENT) {
        return send_error(req, ST_400, "no_change", "没有要修改的项");
    }

    if (led_set(&cfg) != ESP_OK) {              // 立即生效, 稍后由灯光模块自己保存
        return send_error(req, ST_400, "bad_led", "灯光参数超范围");
    }
    control_status_t st;
    control_get_status(&st);
    cJSON *root = led_json(st.blocked);
    cJSON_AddBoolToObject(root, "ok", true);
    return send_json(req, ST_200, root);
}

static esp_err_t send_wifi_error(httpd_req_t *req, esp_err_t err)
{
    if (err == ESP_ERR_INVALID_STATE) {
        return send_error(req, ST_503, "wifi_off", "WiFi 没有启动");
    }
    return send_error(req, ST_503, "busy", "WiFi 正忙, 请稍后再试");
}

// 升级前验证口令。
static esp_err_t post_auth_check(httpd_req_t *req)
{
    if (!api_guard(req, true) || !check_ota_key(req)) {
        return ESP_OK;
    }
    char buf[BODY_MAX + 1];
    cJSON *body = read_json(req, buf);
    if (!body) {
        return ESP_OK;
    }
    cJSON_Delete(body);
    return send_ok(req, ST_200);
}

static esp_err_t post_wifi_scan(httpd_req_t *req)
{
    if (!api_guard(req, true)) {
        return ESP_OK;
    }
    // 没有参数, 但仍要求 JSON 请求体 (可以是 {}), 和其他接口一致.
    char buf[BODY_MAX + 1];
    cJSON *body = read_json(req, buf);
    if (!body) {
        return ESP_OK;
    }
    cJSON_Delete(body);
    const esp_err_t err = wifi_mgr_scan();
    return err == ESP_OK ? send_ok(req, ST_202) : send_wifi_error(req, err);
}

// {"ssid":"...", "password":"..."}  密码只能放在请求体里. 开放网络给空字符串.
static esp_err_t post_wifi_connect(httpd_req_t *req)
{
    if (!api_guard(req, true)) {
        return ESP_OK;
    }
    char buf[BODY_MAX + 1];
    cJSON *body = read_json(req, buf);
    if (!body) {
        return ESP_OK;
    }
    char ssid[WIFI_MGR_SSID_MAX + 1] = "";
    char pass[WIFI_MGR_PASS_MAX + 1] = "";
    const bool saved = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(body, "saved"));
    const field_t f_ssid = get_string(body, "ssid", WIFI_MGR_SSID_MAX, ssid);
    const field_t f_pass = get_string(body, "password", WIFI_MGR_PASS_MAX, pass);
    // 密码用完就清掉: 请求体, 解析结果, 本地副本.
    cJSON *pw = cJSON_GetObjectItemCaseSensitive(body, "password");
    if (cJSON_IsString(pw) && pw->valuestring) {
        memset(pw->valuestring, 0, strlen(pw->valuestring));
    }
    cJSON_Delete(body);
    memset(buf, 0, sizeof(buf));

    esp_err_t err = ESP_ERR_INVALID_ARG;
    if (f_ssid == FIELD_OK && f_pass != FIELD_BAD) {
        err = wifi_mgr_connect(ssid, pass, saved);
    }
    memset(pass, 0, sizeof(pass));
    if (err == ESP_ERR_INVALID_ARG) {
        return send_error(req, ST_400, "bad_credentials",
                          "名称应为 1~32 字节且不含控制字符; 密码应为 8~63 个字符, 开放网络留空");
    }
    return err == ESP_OK ? send_ok(req, ST_202) : send_wifi_error(req, err);
}

// {"confirm":true}
static esp_err_t post_wifi_clear(httpd_req_t *req)
{
    if (!api_guard(req, true)) {
        return ESP_OK;
    }
    char buf[BODY_MAX + 1];
    cJSON *body = read_json(req, buf);
    if (!body) {
        return ESP_OK;
    }
    bool confirm = false;
    const field_t f_confirm = get_bool(body, "confirm", &confirm);
    cJSON_Delete(body);
    if (f_confirm != FIELD_OK || !confirm) {
        return send_error(req, ST_400, "confirm_required", "清除 WiFi 必须带 \"confirm\":true");
    }
    const esp_err_t err = wifi_mgr_clear();
    return err == ESP_OK ? send_ok(req, ST_200) : send_wifi_error(req, err);
}

// ---- 网页文件 --------------------------------------------------------------

// ---- 无线升级 --------------------------------------------------------------

static void restart_cb(void *arg)
{
    esp_restart();
}

// 收满 want 字节或者出错. 返回收到的字节数; 中途断开或超时返回 -1.
static int ota_recv(httpd_req_t *req, char *buf, size_t want)
{
    size_t got = 0;
    int idle = 0;
    while (got < want) {
        const int n = httpd_req_recv(req, buf + got, want - got);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++idle >= OTA_RECV_TRIES) {
                return -1;
            }
            continue;
        }
        if (n <= 0) {
            return -1;
        }
        idle = 0;
        got += n;
    }
    return (int)got;
}

// 检查文件开头: 是不是 ESP 应用镜像, 是不是本工程的固件. 完整性由 esp_ota_end() 校验.
static const char *ota_check_header(const char *buf, size_t len)
{
    const size_t desc_at = sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t);
    if (len < desc_at + sizeof(esp_app_desc_t)) {
        return "文件太小, 不是固件";
    }
    esp_image_header_t header;
    memcpy(&header, buf, sizeof(header));
    if (header.magic != ESP_IMAGE_HEADER_MAGIC) {
        return "不是 ESP 固件文件 (请选 build 目录下的 espidf_atomizer.bin)";
    }
    if (header.chip_id != CONFIG_IDF_FIRMWARE_CHIP_ID) {
        return "这个固件不是给 ESP32-S3 编译的";
    }
    esp_app_desc_t desc;
    memcpy(&desc, buf + desc_at, sizeof(desc));
    if (desc.magic_word != ESP_APP_DESC_MAGIC_WORD) {
        return "固件文件里没有应用信息 (不要选 bootloader.bin 或分区表)";
    }
    const esp_app_desc_t *mine = esp_app_get_description();
    if (strncmp(desc.project_name, mine->project_name, sizeof(desc.project_name)) != 0) {
        return "这不是本设备的固件 (工程名不一致)";
    }
    return NULL;
}

// POST /api/ota, 请求体就是固件文件本身 (application/octet-stream).
// 出错时返回 ESP_FAIL: 请求体还没读完, 让服务器直接关掉这条连接.
static esp_err_t post_ota(httpd_req_t *req)
{
    static char buf[OTA_CHUNK];             // HTTP 服务只有一个任务, 不会重入

    if (!guard(req, true, "application/octet-stream") || !check_ota_key(req)) {
        return ESP_FAIL;
    }
    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    if (!part) {
        send_error(req, ST_500, "no_partition", "分区表里没有可用于升级的应用分区");
        return ESP_FAIL;
    }
    const size_t total = req->content_len;
    if (total < OTA_MIN_SIZE) {
        send_error(req, ST_400, "too_small", "文件太小, 不是固件");
        return ESP_FAIL;
    }
    if (total > part->size) {
        send_error(req, ST_413, "too_large", "固件比应用分区还大");
        return ESP_FAIL;
    }

    // 第一块先检查再动 Flash: 选错文件时什么都不会被改.
    int n = ota_recv(req, buf, OTA_CHUNK);
    if (n < 0) {
        return ESP_FAIL;
    }
    const char *problem = ota_check_header(buf, n);
    if (problem) {
        send_error(req, ST_400, "bad_image", problem);
        return ESP_FAIL;
    }

    // 写 Flash 期间控制任务的节拍会被拖慢, 所以先把四路关掉. 升级完会重启, 重启后本来也是全关.
    automation_shutdown();                  // 上传期间计划也不能启动雾化
    control_all_off();
    ESP_LOGW(TAG, "开始无线升级: %u 字节 -> 分区 %s", (unsigned)total, part->label);

    esp_ota_handle_t handle = 0;
    esp_err_t err = esp_ota_begin(part, OTA_WITH_SEQUENTIAL_WRITES, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin: %s", esp_err_to_name(err));
        send_error(req, ST_500, "ota_begin", "无法开始写入升级分区");
        return ESP_FAIL;
    }
    size_t done = 0;
    while (true) {
        err = esp_ota_write(handle, buf, n);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_write: %s", esp_err_to_name(err));
            esp_ota_abort(handle);
            send_error(req, ST_500, "ota_write", "写入 Flash 失败, 原固件没有受影响");
            return ESP_FAIL;
        }
        done += n;
        if (done >= total) {
            break;
        }
        const size_t want = total - done < OTA_CHUNK ? total - done : OTA_CHUNK;
        n = ota_recv(req, buf, want);
        if (n < 0) {
            ESP_LOGE(TAG, "升级中断: 收到 %u / %u 字节", (unsigned)done, (unsigned)total);
            esp_ota_abort(handle);
            send_error(req, ST_408, "timeout", "上传中断, 原固件没有受影响");
            return ESP_FAIL;
        }
    }

    // esp_ota_end 会校验整个镜像 (校验和与 SHA-256), 不通过就不会切换启动分区.
    err = esp_ota_end(handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_end: %s", esp_err_to_name(err));
        send_error(req, ST_400, "bad_image", "固件校验不通过 (文件损坏或不完整), 原固件没有受影响");
        return ESP_OK;                      // 请求体已经读完, 连接可以保留
    }
    err = esp_ota_set_boot_partition(part);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_set_boot_partition: %s", esp_err_to_name(err));
        send_error(req, ST_500, "ota_boot", "无法切换启动分区, 原固件没有受影响");
        return ESP_OK;
    }
    ESP_LOGW(TAG, "升级写入完成, 1.5 秒后重启");

    // 先把应答发出去再重启.
    static esp_timer_handle_t timer;
    const esp_timer_create_args_t args = { .callback = restart_cb, .name = "ota_restart" };
    if (timer || esp_timer_create(&args, &timer) == ESP_OK) {
        esp_timer_start_once(timer, 1500 * 1000);
    }
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "partition", part->label);
    cJSON_AddNumberToObject(root, "restart_in_ms", 1500);
    return send_json(req, ST_200, root);
}

static esp_err_t send_file(httpd_req_t *req, const char *type, const char *start, const char *end)
{
    httpd_resp_set_type(req, type);
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");
    httpd_resp_set_hdr(req, "X-Frame-Options", "DENY");
    httpd_resp_set_hdr(req, "Referrer-Policy", "no-referrer");
    // 只允许加载本机的脚本和样式: 页面里没有任何外部资源.
    httpd_resp_set_hdr(req, "Content-Security-Policy",
                       "default-src 'self'; img-src 'self' data:; style-src 'self' 'unsafe-inline'; "
                       "frame-ancestors 'none'; base-uri 'none'; form-action 'none'");
    return httpd_resp_send(req, start, end - start);
}

// 用别的域名访问 (热点下手机的联网检测, 或者 DNS 重绑定): 跳到本机地址.
static esp_err_t redirect_to_self(httpd_req_t *req)
{
    char location[40] = "http://192.168.4.1/";
    uint32_t local = 0, peer = 0;
    socket_ips(req, &local, &peer);
    if (local) {
        char text[16];
        ip_to_text(local, text, sizeof(text));
        snprintf(location, sizeof(location), "http://%s/", text);
    }
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", location);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t get_static(httpd_req_t *req)
{
    char host[64];
    if (!host_allowed(req, host, sizeof(host))) {
        return redirect_to_self(req);
    }
    // 去掉查询串再比较.
    char path[32];
    const size_t n = strcspn(req->uri, "?");
    if (n >= sizeof(path)) {
        return send_error(req, ST_404, "not_found", "没有这个地址");
    }
    memcpy(path, req->uri, n);
    path[n] = '\0';

    if (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0) {
        return send_file(req, "text/html; charset=utf-8", index_html_start, index_html_end);
    }
    if (strcmp(path, "/style.css") == 0) {
        return send_file(req, "text/css; charset=utf-8", style_css_start, style_css_end);
    }
    if (strcmp(path, "/app.js") == 0) {
        return send_file(req, "application/javascript; charset=utf-8", app_js_start, app_js_end);
    }
    if (strcmp(path, "/favicon.ico") == 0) {
        httpd_resp_set_status(req, "204 No Content");
        return httpd_resp_send(req, NULL, 0);
    }
    return send_error(req, ST_404, "not_found", "没有这个地址");
}

// 没有注册的方法或地址 (包括跨站预检 OPTIONS): 不带任何跨域许可的 404.
static esp_err_t on_not_found(httpd_req_t *req, httpd_err_code_t error)
{
    send_error(req, ST_404, "not_found", "没有这个接口");
    return ESP_OK;
}

// ---- 启动 ------------------------------------------------------------------

static void read_app_size(void)
{
    static esp_image_metadata_t meta;
    const esp_partition_t *part = esp_ota_get_running_partition();
    if (!part) {
        return;
    }
    s_app_part_size = part->size;
    const esp_partition_pos_t pos = { .offset = part->address, .size = part->size };
    if (esp_image_get_metadata(&pos, &meta) == ESP_OK) {
        s_image_len = meta.image_len;
    }
}

esp_err_t web_server_start(void)
{
    static const httpd_uri_t routes[] = {
        { .uri = "/api/status", .method = HTTP_GET, .handler = get_status },
        { .uri = "/api/system", .method = HTTP_GET, .handler = get_system },
        { .uri = "/api/channels", .method = HTTP_GET, .handler = get_channels },
        { .uri = "/api/water", .method = HTTP_GET, .handler = get_water },
        { .uri = "/api/led", .method = HTTP_GET, .handler = get_led },
        { .uri = "/api/wifi/status", .method = HTTP_GET, .handler = get_wifi_status },
        { .uri = "/api/wifi/scan/results", .method = HTTP_GET, .handler = get_scan_results },
        { .uri = "/api/channel", .method = HTTP_POST, .handler = post_channel },
        { .uri = "/api/engine", .method = HTTP_POST, .handler = post_engine },
        { .uri = "/api/channels/all", .method = HTTP_POST, .handler = post_channels_all },
        { .uri = "/api/water/protection", .method = HTTP_POST, .handler = post_water_protection },
        { .uri = "/api/led", .method = HTTP_POST, .handler = post_led },
        { .uri = "/api/auth/check", .method = HTTP_POST, .handler = post_auth_check },
        { .uri = "/api/wifi/scan", .method = HTTP_POST, .handler = post_wifi_scan },
        { .uri = "/api/wifi/connect", .method = HTTP_POST, .handler = post_wifi_connect },
        { .uri = "/api/wifi/clear", .method = HTTP_POST, .handler = post_wifi_clear },
        { .uri = "/api/events", .method = HTTP_GET, .handler = get_events },
        { .uri = "/api/auto/run", .method = HTTP_POST, .handler = post_auto_run },
        { .uri = "/api/auto/config", .method = HTTP_POST, .handler = post_auto_config },
        { .uri = "/api/auto/schedule", .method = HTTP_POST, .handler = post_auto_schedule },
        { .uri = "/api/preset", .method = HTTP_POST, .handler = post_preset },
        { .uri = "/api/cleaned", .method = HTTP_POST, .handler = post_cleaned },
        { .uri = "/api/sweep", .method = HTTP_POST, .handler = post_sweep },
        { .uri = "/api/clock", .method = HTTP_POST, .handler = post_clock },
        { .uri = "/api/ota", .method = HTTP_POST, .handler = post_ota },
        // 放在最后: 上面都不匹配的 GET.
        { .uri = "/*", .method = HTTP_GET, .handler = get_static },
    };

    read_app_size();
    ESP_RETURN_ON_ERROR(auth_init(), TAG, "auth");

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size = 8192;
    config.max_uri_handlers = sizeof(routes) / sizeof(routes[0]) + 2;
    config.max_open_sockets = 7;
    config.lru_purge_enable = true;         // 连接满了就关掉最久没用的, 多台设备同时访问不会卡死
    config.recv_wait_timeout = 5;
    config.send_wait_timeout = 5;
    config.uri_match_fn = httpd_uri_match_wildcard;

    httpd_handle_t server = NULL;
    ESP_RETURN_ON_ERROR(httpd_start(&server, &config), TAG, "httpd_start");
    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &routes[i]), TAG, "route %s",
                            routes[i].uri);
    }
    httpd_register_err_handler(server, HTTPD_404_NOT_FOUND, on_not_found);
    httpd_register_err_handler(server, HTTPD_405_METHOD_NOT_ALLOWED, on_not_found);
    ESP_LOGI(TAG, "网页服务已启动, 端口 80");
    return ESP_OK;
}
