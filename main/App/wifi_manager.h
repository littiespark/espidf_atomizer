#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

// WiFi 配网, 自动重连和备用热点. 配置存在独立的 NVS 命名空间 "wifimgr",
// 清除 WiFi 不影响雾化参数和灯光.
//
// - 没有保存过路由器: 开热点 (Wuhuaqi-XXXX, WPA2), 等待网页配网.
// - 保存过: 开机连接; 连续失败后开热点, 同时按退避间隔继续重连; 连上 2 分钟后关热点.
// - 新路由器只有连上并拿到 IP 才保存; 失败时原来的配置不变.

#define WIFI_MGR_SSID_MAX       32
#define WIFI_MGR_PASS_MAX       64      // 8~63 个字符, 或 64 位十六进制
#define WIFI_MGR_AP_PASS_LEN    10
#define WIFI_MGR_SCAN_MAX       24
#define WIFI_MGR_HOSTNAME       "wuhuaqi"
#define WIFI_MGR_AP_DOMAIN      "wuhuaqi.com"

typedef enum {
    WIFI_TRY_IDLE = 0,      // 没有进行中的配网
    WIFI_TRY_CONNECTING,
    WIFI_TRY_SUCCESS,
    WIFI_TRY_FAILED,
} wifi_try_state_t;

typedef enum {
    WIFI_SCAN_IDLE = 0,
    WIFI_SCAN_RUNNING,
    WIFI_SCAN_DONE,
    WIFI_SCAN_FAILED,
} wifi_scan_state_t;

typedef struct {
    bool started;
    char mode[8];                           // "AP", "STA", "AP+STA"
    bool sta_configured;                    // 有保存的路由器
    bool sta_connected;                     // 已连接并拿到 IP
    char sta_ssid[WIFI_MGR_SSID_MAX + 1];   // 保存的路由器名称
    char sta_ip[16];
    int rssi;                               // dBm, 仅已连接时有效
    bool ap_on;
    char ap_ssid[WIFI_MGR_SSID_MAX + 1];
    char ap_ip[16];
    int ap_clients;
    int ap_off_in_s;                        // 热点还有多少秒自动关闭; 0 = 不会自动关闭
    int retry_in_s;                         // 距离下一次重连的秒数; 0 = 正在连或不需要
    wifi_try_state_t try_state;             // 最近一次网页配网的结果
    char try_ssid[WIFI_MGR_SSID_MAX + 1];
    int try_reason;                         // WiFi 驱动给的断开原因码, 0 = 没有
    bool mdns;
} wifi_mgr_status_t;

typedef struct {
    char ssid[WIFI_MGR_SSID_MAX + 1];
    int8_t rssi;
    uint8_t channel;
    uint8_t auth;                           // wifi_auth_mode_t
} wifi_mgr_ap_t;

// 需要先初始化 NVS.
esp_err_t wifi_mgr_start(void);

void wifi_mgr_get_status(wifi_mgr_status_t *out);

// 下面三个只是把请求交给 WiFi 任务, 立刻返回. 结果从 wifi_mgr_get_status / wifi_mgr_scan_results 读.
// 未启动返回 ESP_ERR_INVALID_STATE, 队列满返回 ESP_ERR_TIMEOUT, 参数格式不对返回 ESP_ERR_INVALID_ARG.
esp_err_t wifi_mgr_connect(const char *ssid, const char *password);
esp_err_t wifi_mgr_clear(void);
esp_err_t wifi_mgr_scan(void);

// 返回复制到 out 的条数 (按信号从强到弱, 同名只留最强的一条).
int wifi_mgr_scan_results(wifi_mgr_ap_t *out, int max, wifi_scan_state_t *state);

// 检查名称和密码的格式 (长度, 控制字符).
bool wifi_mgr_credentials_valid(const char *ssid, const char *password);

// 热点密码: 每台设备首次启动时随机生成, 只通过串口 wifi 命令显示.
void wifi_mgr_get_ap_password(char *buf, size_t size);

const char *wifi_mgr_auth_name(int auth);
// 断开原因码对应的说明; 0 返回空字符串.
const char *wifi_mgr_reason_text(int reason);
