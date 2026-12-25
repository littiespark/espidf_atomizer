#include "wifi_manager.h"

#include <stdio.h>
#include <string.h>

#include "dns_server.h"
#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mdns.h"
#include "nvs.h"

static const char *TAG = "wifi";

#define NVS_NAMESPACE       "wifimgr"
#define KEY_STA             "sta"       // 路由器名称和密码, 一个 blob 一次写入
#define KEY_AP_PASS         "ap_pass"

#define LOOP_MS             500
#define CONNECT_TIMEOUT_MS  20000   // 一次连接最长等这么久
#define TRIAL_ATTEMPTS      2       // 网页配网: 试这么多次还连不上就算失败
#define AP_AFTER_FAILS      1       // 保存的路由器第一次连不上就开备用热点 (找不到路由器时约 5 秒, 最长 20 秒)
#define BACKOFF_BASE_MS     2000    // 重连间隔 4, 8, 16, 32, 60, 60... 秒
#define BACKOFF_MAX_MS      60000
#define AP_GRACE_MS         120000  // 连上路由器后热点再保留这么久, 让配网页面拿到结果和新地址
#define SCAN_TIMEOUT_MS     15000
#define SCAN_START_TRIES    6       // 连接进行中时扫描启动不了, 先断开再重试这么多次
#define REASON_TIMEOUT      (-1)

typedef enum {
    MSG_CONNECT,            // 凭据在 s_pending 里
    MSG_CLEAR,
    MSG_SCAN,
    MSG_EVT_DISCONNECTED,
    MSG_EVT_GOT_IP,
    MSG_EVT_SCAN_DONE,
} msg_type_t;

typedef struct {
    msg_type_t type;
    int reason;
} msg_t;

typedef enum { PH_IDLE, PH_CONNECTING, PH_CONNECTED } phase_t;

// 只在 WiFi 任务里读写 (启动阶段在任务创建之前).
static struct {
    bool have_saved;
    char ssid[WIFI_MGR_SSID_MAX + 1];
    char pass[WIFI_MGR_PASS_MAX + 1];
    bool trial;                         // 正在试网页提交的新路由器
    char t_ssid[WIFI_MGR_SSID_MAX + 1];
    char t_pass[WIFI_MGR_PASS_MAX + 1];
    phase_t phase;
    int fails;                          // 当前目标连续失败次数
    int64_t next_try_ms;                // PH_IDLE 且有目标时, 这个时刻再连
    int64_t connect_started_ms;
    bool ap_on;
    int64_t ap_off_at_ms;               // 0 = 不自动关闭
    bool scanning;
    bool scan_wanted;
    int scan_tries;
    int64_t scan_started_ms;
    wifi_try_state_t try_state;
    char try_ssid[WIFI_MGR_SSID_MAX + 1];
    int try_reason;
} s;

static QueueHandle_t s_queue;
static SemaphoreHandle_t s_lock;        // 保护下面这几项
static wifi_mgr_status_t s_pub;
static wifi_mgr_ap_t s_scan[WIFI_MGR_SCAN_MAX];
static int s_scan_count;
static wifi_scan_state_t s_scan_state;
static struct {
    bool valid;
    char ssid[WIFI_MGR_SSID_MAX + 1];
    char pass[WIFI_MGR_PASS_MAX + 1];
} s_pending;

static nvs_handle_t s_nvs;
static esp_netif_t *s_sta_netif;
static esp_netif_t *s_ap_netif;
static char s_ap_ssid[WIFI_MGR_SSID_MAX + 1];
static char s_ap_pass[WIFI_MGR_AP_PASS_LEN + 1];
static bool s_mdns;
static bool s_started;

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static void lock(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
}

static void unlock(void)
{
    xSemaphoreGive(s_lock);
}

static void set_scan_state(wifi_scan_state_t state)
{
    lock();
    s_scan_state = state;
    unlock();
}

const char *wifi_mgr_auth_name(int auth)
{
    switch (auth) {
    case WIFI_AUTH_OPEN:            return "开放";
    case WIFI_AUTH_WEP:             return "WEP";
    case WIFI_AUTH_WPA_PSK:         return "WPA";
    case WIFI_AUTH_WPA2_PSK:        return "WPA2";
    case WIFI_AUTH_WPA_WPA2_PSK:    return "WPA/WPA2";
    case WIFI_AUTH_WPA3_PSK:        return "WPA3";
    case WIFI_AUTH_WPA2_WPA3_PSK:   return "WPA2/WPA3";
    case WIFI_AUTH_WPA2_ENTERPRISE: return "企业级";
    default:                        return "其他";
    }
}

const char *wifi_mgr_reason_text(int reason)
{
    switch (reason) {
    case 0:                                 return "";
    case REASON_TIMEOUT:                    return "连接超时";
    case WIFI_REASON_NO_AP_FOUND:           return "找不到这个 WiFi, 请检查名称和距离";
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_MIC_FAILURE:           return "密码错误";
    case WIFI_REASON_AUTH_EXPIRE:           return "认证超时, 可能是密码错误或信号太弱";
    case WIFI_REASON_ASSOC_FAIL:            return "路由器拒绝接入";
    case WIFI_REASON_BEACON_TIMEOUT:        return "信号丢失";
    case WIFI_REASON_CONNECTION_FAIL:       return "连接失败";
    default:                                return "连接失败, 见原因码";
    }
}

bool wifi_mgr_credentials_valid(const char *ssid, const char *password)
{
    if (!ssid || !password) {
        return false;
    }
    const size_t ssid_len = strlen(ssid);
    const size_t pass_len = strlen(password);
    if (ssid_len < 1 || ssid_len > WIFI_MGR_SSID_MAX) {
        return false;
    }
    for (size_t i = 0; i < ssid_len; i++) {
        const unsigned char c = (unsigned char)ssid[i];
        if (c < 0x20 || c == 0x7F) {
            return false;           // 控制字符. 0x80 以上是 UTF-8 (中文名称), 允许
        }
    }
    if (pass_len == 0) {
        return true;                // 开放网络
    }
    if (pass_len == 64) {           // 64 位十六进制的 PSK
        for (size_t i = 0; i < pass_len; i++) {
            const char c = password[i];
            const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
            if (!hex) {
                return false;
            }
        }
        return true;
    }
    if (pass_len < 8 || pass_len > 63) {
        return false;
    }
    for (size_t i = 0; i < pass_len; i++) {
        const unsigned char c = (unsigned char)password[i];
        if (c < 0x20 || c > 0x7E) {
            return false;
        }
    }
    return true;
}

// ---- NVS -------------------------------------------------------------------

static bool load_str(const char *key, char *buf, size_t size)
{
    size_t len = size;
    if (nvs_get_str(s_nvs, key, buf, &len) != ESP_OK) {
        buf[0] = '\0';
        return false;
    }
    return true;
}

// 名称和密码放在一个 blob 里: NVS 对单个键的更新是原子的, 断电不会留下"新名称 + 旧密码".
typedef struct {
    char ssid[WIFI_MGR_SSID_MAX + 1];
    char pass[WIFI_MGR_PASS_MAX + 1];
} sta_blob_t;

static esp_err_t save_credentials(const char *ssid, const char *pass)
{
    sta_blob_t blob = { 0 };
    snprintf(blob.ssid, sizeof(blob.ssid), "%s", ssid);
    snprintf(blob.pass, sizeof(blob.pass), "%s", pass);
    esp_err_t err = nvs_set_blob(s_nvs, KEY_STA, &blob, sizeof(blob));
    if (err == ESP_OK) {
        err = nvs_commit(s_nvs);
    }
    memset(&blob, 0, sizeof(blob));
    return err;
}

// 读不到或长度不对返回 false, ssid 和 pass 置空. 缓冲区大小同 sta_blob_t 的两个成员.
static bool load_credentials(char *ssid, char *pass)
{
    sta_blob_t blob = { 0 };
    size_t len = sizeof(blob);
    const bool ok = nvs_get_blob(s_nvs, KEY_STA, &blob, &len) == ESP_OK && len == sizeof(blob);
    if (ok) {
        blob.ssid[WIFI_MGR_SSID_MAX] = '\0';
        blob.pass[WIFI_MGR_PASS_MAX] = '\0';
        memcpy(ssid, blob.ssid, sizeof(blob.ssid));
        memcpy(pass, blob.pass, sizeof(blob.pass));
    } else {
        ssid[0] = '\0';
        pass[0] = '\0';
    }
    memset(&blob, 0, sizeof(blob));
    return ok;
}

// 只删路由器的名称和密码. 热点密码, 雾化参数, 灯光都不动.
static esp_err_t erase_credentials(void)
{
    esp_err_t err = nvs_erase_key(s_nvs, KEY_STA);
    if (err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND) {
        err = nvs_commit(s_nvs);
    }
    return err;
}

// 需要在 esp_wifi_start() 之后调用: 射频开启后 esp_fill_random 才是真随机数.
static void load_or_create_ap_password(void)
{
    // 去掉了容易看错的 0 o 1 l i.
    static const char charset[] = "abcdefghjkmnpqrstuvwxyz23456789";
    if (load_str(KEY_AP_PASS, s_ap_pass, sizeof(s_ap_pass)) &&
        strlen(s_ap_pass) == WIFI_MGR_AP_PASS_LEN) {
        return;
    }
    uint8_t rnd[WIFI_MGR_AP_PASS_LEN];
    esp_fill_random(rnd, sizeof(rnd));
    for (int i = 0; i < WIFI_MGR_AP_PASS_LEN; i++) {
        s_ap_pass[i] = charset[rnd[i] % (sizeof(charset) - 1)];
    }
    s_ap_pass[WIFI_MGR_AP_PASS_LEN] = '\0';
    esp_err_t err = nvs_set_str(s_nvs, KEY_AP_PASS, s_ap_pass);
    if (err == ESP_OK) {
        err = nvs_commit(s_nvs);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "热点密码保存失败, 下次上电会重新生成");
    }
    ESP_LOGI(TAG, "已为本机生成热点密码, 用串口命令 wifi 查看");
}

// ---- 热点 ------------------------------------------------------------------

static esp_err_t ap_apply_config(void)
{
    wifi_config_t cfg = { 0 };
    const size_t ssid_len = strlen(s_ap_ssid);
    memcpy(cfg.ap.ssid, s_ap_ssid, ssid_len);
    cfg.ap.ssid_len = ssid_len;
    memcpy(cfg.ap.password, s_ap_pass, strlen(s_ap_pass));
    cfg.ap.channel = 1;                     // STA 连上路由器后, 热点会跟着换到路由器的信道
    cfg.ap.authmode = WIFI_AUTH_WPA2_PSK;
    cfg.ap.max_connection = 4;
    const esp_err_t err = esp_wifi_set_config(WIFI_IF_AP, &cfg);
    memset(&cfg, 0, sizeof(cfg));
    return err;
}

static void ap_set(bool on)
{
    if (s.ap_on == on) {
        return;
    }
    esp_err_t err = esp_wifi_set_mode(on ? WIFI_MODE_APSTA : WIFI_MODE_STA);
    if (err == ESP_OK && on) {
        err = ap_apply_config();
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "热点%s失败: %s", on ? "开启" : "关闭", esp_err_to_name(err));
        return;
    }
    s.ap_on = on;
    s.ap_off_at_ms = 0;
    dns_server_set_enabled(on);
    ESP_LOGI(TAG, "热点 %s %s", s_ap_ssid, on ? "已开启" : "已关闭");
}

// ---- 连接 ------------------------------------------------------------------

static bool has_target(void)
{
    return s.trial || s.have_saved;
}

static void wipe_trial(void)
{
    memset(s.t_pass, 0, sizeof(s.t_pass));
    memset(s.t_ssid, 0, sizeof(s.t_ssid));
    s.trial = false;
}

static void on_connect_failed(int reason)
{
    s.fails++;
    if (s.trial) {
        if (s.fails < TRIAL_ATTEMPTS) {
            s.next_try_ms = now_ms() + 1000;
            return;
        }
        ESP_LOGW(TAG, "配网失败: %s (原因码 %d), 原配置不变", s.t_ssid, reason);
        s.try_state = WIFI_TRY_FAILED;
        s.try_reason = reason;
        wipe_trial();
        s.fails = 0;
        s.next_try_ms = now_ms() + 1000;    // 有保存的路由器就回去连它
        return;
    }
    if (s.fails >= AP_AFTER_FAILS) {
        if (!s.ap_on) {
            ESP_LOGW(TAG, "连不上 %s, 开启备用热点 %s (密码用串口命令 wifi 查看)", s.ssid, s_ap_ssid);
        }
        ap_set(true);                       // 备用热点; 已经开着时只是取消自动关闭
        s.ap_off_at_ms = 0;
    }
    const int shift = s.fails < 5 ? s.fails : 5;
    int64_t delay_ms = (int64_t)BACKOFF_BASE_MS << shift;
    if (delay_ms > BACKOFF_MAX_MS) {
        delay_ms = BACKOFF_MAX_MS;
    }
    s.next_try_ms = now_ms() + delay_ms;
    ESP_LOGW(TAG, "连接 %s 失败 (原因码 %d), %d 秒后重试", s.ssid, reason, (int)(delay_ms / 1000));
}

static void start_connect(void)
{
    const char *ssid = s.trial ? s.t_ssid : s.ssid;
    const char *pass = s.trial ? s.t_pass : s.pass;

    wifi_config_t cfg = { 0 };
    memcpy(cfg.sta.ssid, ssid, strlen(ssid));
    memcpy(cfg.sta.password, pass, strlen(pass));
    // 全信道扫描后选信号最强的同名热点; 带名称的主动探测对隐藏 SSID 同样有效.
    cfg.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    cfg.sta.threshold.authmode = pass[0] ? WIFI_AUTH_WEP : WIFI_AUTH_OPEN;
    cfg.sta.pmf_cfg.capable = true;
    cfg.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &cfg);
    memset(&cfg, 0, sizeof(cfg));
    if (err == ESP_OK) {
        err = esp_wifi_connect();
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "发起连接失败: %s", esp_err_to_name(err));
        on_connect_failed(0);
        return;
    }
    s.phase = PH_CONNECTING;
    s.connect_started_ms = now_ms();
    ESP_LOGI(TAG, "正在连接 %s", ssid);
}

// 主动断开. 之后到来的断开事件因为 phase 已经是 PH_IDLE 而被忽略.
static void drop_link(void)
{
    if (s.phase != PH_IDLE) {
        s.phase = PH_IDLE;
        esp_wifi_disconnect();
    }
}

// ---- 扫描 ------------------------------------------------------------------

static void try_start_scan(void)
{
    if (s.phase == PH_CONNECTING) {
        // 连接进行中不能扫描: 先停下重连, 扫完再继续.
        drop_link();
        if (s.next_try_ms < now_ms() + 8000) {
            s.next_try_ms = now_ms() + 8000;
        }
    }
    const wifi_scan_config_t cfg = { .show_hidden = false };
    if (esp_wifi_scan_start(&cfg, false) == ESP_OK) {
        s.scanning = true;
        s.scan_wanted = false;
        s.scan_started_ms = now_ms();
        return;
    }
    if (++s.scan_tries >= SCAN_START_TRIES) {
        s.scan_wanted = false;
        set_scan_state(WIFI_SCAN_FAILED);
        ESP_LOGW(TAG, "扫描启动失败");
    }
}

static void collect_scan_results(void)
{
    static wifi_ap_record_t records[WIFI_MGR_SCAN_MAX];
    uint16_t count = WIFI_MGR_SCAN_MAX;
    // 不管要不要结果都得取一次, 驱动才会释放扫描结果占的内存.
    const esp_err_t err = esp_wifi_scan_get_ap_records(&count, records);
    if (!s.scanning) {
        return;
    }
    s.scanning = false;
    if (err != ESP_OK) {
        set_scan_state(WIFI_SCAN_FAILED);
        return;
    }
    lock();
    s_scan_count = 0;
    for (int i = 0; i < count && s_scan_count < WIFI_MGR_SCAN_MAX; i++) {
        const char *ssid = (const char *)records[i].ssid;
        const size_t len = strnlen(ssid, WIFI_MGR_SSID_MAX);
        if (len == 0) {
            continue;
        }
        bool seen = false;
        for (int k = 0; k < s_scan_count; k++) {
            if (strlen(s_scan[k].ssid) == len && memcmp(s_scan[k].ssid, ssid, len) == 0) {
                seen = true;        // 结果按信号排序, 先出现的更强
                break;
            }
        }
        if (seen) {
            continue;
        }
        wifi_mgr_ap_t *out = &s_scan[s_scan_count++];
        memcpy(out->ssid, ssid, len);
        out->ssid[len] = '\0';
        out->rssi = records[i].rssi;
        out->channel = records[i].primary;
        out->auth = (uint8_t)records[i].authmode;
    }
    s_scan_state = WIFI_SCAN_DONE;
    unlock();
}

// ---- 消息处理 --------------------------------------------------------------

static void handle_connect_request(void)
{
    lock();
    const bool valid = s_pending.valid;
    if (valid) {
        memcpy(s.t_ssid, s_pending.ssid, sizeof(s.t_ssid));
        memcpy(s.t_pass, s_pending.pass, sizeof(s.t_pass));
        memset(&s_pending, 0, sizeof(s_pending));
    }
    unlock();
    if (!valid) {
        return;
    }
    s.trial = true;
    s.fails = 0;
    s.try_state = WIFI_TRY_CONNECTING;
    s.try_reason = 0;
    memcpy(s.try_ssid, s.t_ssid, sizeof(s.try_ssid));
    // 试新路由器要先离开现在的网络: 开着热点, 失败时还能从热点回来看结果.
    ap_set(true);
    s.ap_off_at_ms = 0;
    // 扫描无论是进行中还是还在等待启动, 都取消并把对外状态复位, 否则以后再也扫不了.
    if (s.scanning || s.scan_wanted) {
        if (s.scanning) {
            esp_wifi_scan_stop();
            s.scanning = false;
        }
        s.scan_wanted = false;
        set_scan_state(WIFI_SCAN_IDLE);
    }
    drop_link();
    s.next_try_ms = now_ms() + 500;     // 留出时间让上面的断开完成
}

static void handle_clear_request(void)
{
    const esp_err_t err = erase_credentials();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "清除 WiFi 配置失败: %s", esp_err_to_name(err));
    }
    s.have_saved = false;
    memset(s.ssid, 0, sizeof(s.ssid));
    memset(s.pass, 0, sizeof(s.pass));
    wipe_trial();
    s.try_state = WIFI_TRY_IDLE;
    s.try_reason = 0;
    s.try_ssid[0] = '\0';
    s.fails = 0;
    s.next_try_ms = 0;
    drop_link();
    wifi_config_t empty = { 0 };
    esp_wifi_set_config(WIFI_IF_STA, &empty);
    ap_set(true);
    s.ap_off_at_ms = 0;
    ESP_LOGI(TAG, "已清除保存的 WiFi, 进入热点配网");
}

static void handle_got_ip(void)
{
    if (s.phase != PH_CONNECTING) {
        return;
    }
    s.phase = PH_CONNECTED;
    s.fails = 0;
    if (s.trial) {
        // 连上并拿到地址才算有效配置, 到这里才写入.
        const esp_err_t err = save_credentials(s.t_ssid, s.t_pass);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "WiFi 配置保存失败: %s, 本次上电仍可使用", esp_err_to_name(err));
        }
        memcpy(s.ssid, s.t_ssid, sizeof(s.ssid));
        memcpy(s.pass, s.t_pass, sizeof(s.pass));
        s.have_saved = true;
        wipe_trial();
        s.try_state = WIFI_TRY_SUCCESS;
        s.try_reason = 0;
    }
    if (s.ap_on) {
        s.ap_off_at_ms = now_ms() + AP_GRACE_MS;
    }
    ESP_LOGI(TAG, "已连接 %s", s.ssid);
}

static void handle_disconnected(int reason)
{
    if (s.phase == PH_IDLE) {
        return;                         // 自己断开的, 或者已经处理过
    }
    if (s.phase == PH_CONNECTING && reason == WIFI_REASON_ASSOC_LEAVE) {
        return;                         // 上一次主动断开迟到的事件; 真失败由连接超时兜底
    }
    const bool was_connected = s.phase == PH_CONNECTED;
    s.phase = PH_IDLE;
    if (was_connected) {
        ESP_LOGW(TAG, "与 %s 的连接断开 (原因码 %d)", s.ssid, reason);
        s.fails = 0;
        s.next_try_ms = now_ms() + 1000;
    } else {
        on_connect_failed(reason);
    }
}

static void handle(const msg_t *m)
{
    switch (m->type) {
    case MSG_CONNECT:
        handle_connect_request();
        break;
    case MSG_CLEAR:
        handle_clear_request();
        break;
    case MSG_SCAN:
        if (!s.scanning) {
            s.scan_wanted = true;
            s.scan_tries = 0;
        }
        break;
    case MSG_EVT_DISCONNECTED:
        handle_disconnected(m->reason);
        break;
    case MSG_EVT_GOT_IP:
        handle_got_ip();
        break;
    case MSG_EVT_SCAN_DONE:
        collect_scan_results();
        break;
    }
}

static void periodic(void)
{
    const int64_t now = now_ms();

    if (s.phase == PH_CONNECTING && now - s.connect_started_ms >= CONNECT_TIMEOUT_MS) {
        drop_link();
        on_connect_failed(REASON_TIMEOUT);
    }
    if (s.scanning && now - s.scan_started_ms >= SCAN_TIMEOUT_MS) {
        esp_wifi_scan_stop();
        s.scanning = false;
        set_scan_state(WIFI_SCAN_FAILED);
    }
    if (s.scan_wanted && !s.scanning) {
        try_start_scan();
    }
    if (s.phase == PH_IDLE && has_target() && !s.scanning && !s.scan_wanted && now >= s.next_try_ms) {
        start_connect();
    }
    // 配网还在进行时不关热点; 断线期间也不关.
    if (s.ap_on && s.ap_off_at_ms && now >= s.ap_off_at_ms) {
        if (s.phase == PH_CONNECTED && !s.trial) {
            ap_set(false);
        } else {
            s.ap_off_at_ms = 0;
        }
    }
}

static void publish(void)
{
    wifi_mgr_status_t st = { 0 };
    const int64_t now = now_ms();

    st.started = true;
    st.sta_configured = s.have_saved;
    st.sta_connected = s.phase == PH_CONNECTED;
    memcpy(st.sta_ssid, s.ssid, sizeof(st.sta_ssid));
    st.ap_on = s.ap_on;
    memcpy(st.ap_ssid, s_ap_ssid, sizeof(st.ap_ssid));
    snprintf(st.mode, sizeof(st.mode), "%s",
             s.ap_on ? (has_target() ? "AP+STA" : "AP") : "STA");

    esp_netif_ip_info_t ip;
    if (st.sta_connected && esp_netif_get_ip_info(s_sta_netif, &ip) == ESP_OK) {
        esp_ip4addr_ntoa(&ip.ip, st.sta_ip, sizeof(st.sta_ip));
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            st.rssi = ap.rssi;
        }
    }
    if (esp_netif_get_ip_info(s_ap_netif, &ip) == ESP_OK) {
        esp_ip4addr_ntoa(&ip.ip, st.ap_ip, sizeof(st.ap_ip));
    }
    if (s.ap_on) {
        wifi_sta_list_t list;
        if (esp_wifi_ap_get_sta_list(&list) == ESP_OK) {
            st.ap_clients = list.num;
        }
        if (s.ap_off_at_ms > now) {
            st.ap_off_in_s = (int)((s.ap_off_at_ms - now + 999) / 1000);
        }
    }
    if (s.phase == PH_IDLE && has_target() && s.next_try_ms > now) {
        st.retry_in_s = (int)((s.next_try_ms - now + 999) / 1000);
    }
    st.try_state = s.try_state;
    memcpy(st.try_ssid, s.try_ssid, sizeof(st.try_ssid));
    st.try_reason = s.try_reason;
    st.mdns = s_mdns;

    lock();
    s_pub = st;
    unlock();
}

static void wifi_task(void *arg)
{
    while (true) {
        msg_t m;
        if (xQueueReceive(s_queue, &m, pdMS_TO_TICKS(LOOP_MS)) == pdTRUE) {
            handle(&m);
        }
        periodic();
        publish();
    }
}

// 在系统事件任务里执行: 只转发, 不做事.
static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    msg_t m = { 0 };
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        m.type = MSG_EVT_DISCONNECTED;
        m.reason = ((const wifi_event_sta_disconnected_t *)data)->reason;
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_SCAN_DONE) {
        m.type = MSG_EVT_SCAN_DONE;
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        m.type = MSG_EVT_GOT_IP;
    } else {
        return;
    }
    if (xQueueSend(s_queue, &m, pdMS_TO_TICKS(100)) != pdTRUE) {
        ESP_LOGW(TAG, "事件队列已满, 丢弃事件 %d", (int)m.type);
    }
}

static esp_err_t post(msg_type_t type)
{
    if (!s_started) {
        return ESP_ERR_INVALID_STATE;
    }
    const msg_t m = { .type = type };
    return xQueueSend(s_queue, &m, 0) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}

// ---- 对外接口 --------------------------------------------------------------

esp_err_t wifi_mgr_connect(const char *ssid, const char *password)
{
    if (!s_started) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!wifi_mgr_credentials_valid(ssid, password)) {
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    memset(&s_pending, 0, sizeof(s_pending));
    memcpy(s_pending.ssid, ssid, strlen(ssid));
    memcpy(s_pending.pass, password, strlen(password));
    s_pending.valid = true;
    unlock();
    const esp_err_t err = post(MSG_CONNECT);
    if (err != ESP_OK) {
        lock();
        memset(&s_pending, 0, sizeof(s_pending));
        unlock();
    }
    return err;
}

esp_err_t wifi_mgr_clear(void)
{
    return post(MSG_CLEAR);
}

esp_err_t wifi_mgr_scan(void)
{
    if (!s_started) {
        return ESP_ERR_INVALID_STATE;
    }
    lock();
    const bool running = s_scan_state == WIFI_SCAN_RUNNING;
    s_scan_state = WIFI_SCAN_RUNNING;
    unlock();
    if (running) {
        return ESP_OK;                  // 已经在扫, 不重复发起
    }
    const esp_err_t err = post(MSG_SCAN);
    if (err != ESP_OK) {
        set_scan_state(WIFI_SCAN_FAILED);
    }
    return err;
}

int wifi_mgr_scan_results(wifi_mgr_ap_t *out, int max, wifi_scan_state_t *state)
{
    if (!s_started) {
        *state = WIFI_SCAN_IDLE;
        return 0;
    }
    lock();
    *state = s_scan_state;
    const int count = s_scan_count < max ? s_scan_count : max;
    memcpy(out, s_scan, sizeof(out[0]) * count);
    unlock();
    return count;
}

void wifi_mgr_get_status(wifi_mgr_status_t *out)
{
    if (!s_started) {
        memset(out, 0, sizeof(*out));
        return;
    }
    lock();
    *out = s_pub;
    unlock();
}

void wifi_mgr_get_ap_password(char *buf, size_t size)
{
    snprintf(buf, size, "%s", s_ap_pass);
}

esp_err_t wifi_mgr_start(void)
{
    s_queue = xQueueCreate(8, sizeof(msg_t));
    s_lock = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_queue && s_lock, ESP_ERR_NO_MEM, TAG, "queue");
    ESP_RETURN_ON_ERROR(nvs_open(NVS_NAMESPACE, NVS_READWRITE, &s_nvs), TAG, "nvs");

    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "netif");
    ESP_RETURN_ON_ERROR(esp_event_loop_create_default(), TAG, "event loop");
    s_sta_netif = esp_netif_create_default_wifi_sta();
    s_ap_netif = esp_netif_create_default_wifi_ap();
    ESP_RETURN_ON_FALSE(s_sta_netif && s_ap_netif, ESP_ERR_NO_MEM, TAG, "netif create");
    esp_netif_set_hostname(s_sta_netif, WIFI_MGR_HOSTNAME);

    const wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&init_cfg), TAG, "wifi init");
    // 路由器配置由本模块自己存, 驱动不写 NVS: 这样连上之前不会覆盖原来的配置.
    ESP_RETURN_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_RAM), TAG, "storage");
    ESP_RETURN_ON_ERROR(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event,
                                                            NULL, NULL), TAG, "wifi event");
    ESP_RETURN_ON_ERROR(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event,
                                                            NULL, NULL), TAG, "ip event");
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "mode");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "start");
    esp_wifi_set_ps(WIFI_PS_NONE);      // 插电设备, 关掉省电换网页响应速度

    uint8_t mac[6] = { 0 };
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_ap_ssid, sizeof(s_ap_ssid), "Wuhuaqi-%02X%02X", mac[4], mac[5]);
    load_or_create_ap_password();

    s.have_saved = load_credentials(s.ssid, s.pass) && s.ssid[0] != '\0';
    if (s.have_saved && !wifi_mgr_credentials_valid(s.ssid, s.pass)) {
        ESP_LOGW(TAG, "保存的 WiFi 配置格式不对, 本次不使用 (数据保留, 重新配网时覆盖)");
        s.have_saved = false;
        memset(s.ssid, 0, sizeof(s.ssid));
        memset(s.pass, 0, sizeof(s.pass));
    }

    esp_netif_ip_info_t ap_ip = { 0 };
    esp_netif_get_ip_info(s_ap_netif, &ap_ip);
    if (dns_server_start(ap_ip.ip.addr) != ESP_OK) {
        ESP_LOGW(TAG, "本地 DNS 启动失败, 热点下只能用 IP 地址访问");
    }

    s_mdns = mdns_init() == ESP_OK && mdns_hostname_set(WIFI_MGR_HOSTNAME) == ESP_OK;
    if (s_mdns) {
        mdns_instance_name_set("Wuhuaqi Atomizer");
        mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);
    } else {
        ESP_LOGW(TAG, "mDNS 启动失败, 路由器模式下只能用 IP 地址访问");
    }

    if (s.have_saved) {
        s.next_try_ms = now_ms();
        ESP_LOGI(TAG, "已保存路由器 %s, 开始连接", s.ssid);
    } else {
        ap_set(true);
        ESP_LOGI(TAG, "没有保存的 WiFi: 请连接热点 %s, 密码用串口命令 wifi 查看", s_ap_ssid);
    }
    publish();
    ESP_RETURN_ON_FALSE(xTaskCreate(wifi_task, "wifi_mgr", 5120, NULL, 5, NULL) == pdPASS,
                        ESP_ERR_NO_MEM, TAG, "task");
    s_started = true;
    return ESP_OK;
}
