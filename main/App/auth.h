#pragma once
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

// 网页管理口令. 每台设备首次上电时随机生成, 存在独立的 NVS 命名空间 "auth",
// 只通过串口命令 admin 显示. 经路由器访问时, 所有修改类请求都要带上它.

#define AUTH_KEY_LEN    10

// 需要先初始化 NVS, 并且在 WiFi 启动之后调用 (射频开启后随机数才是真随机).
esp_err_t auth_init(void);

// key 为 NULL 或不相符返回 false. 比较耗时与内容无关.
bool auth_check(const char *key);

// buf 至少 AUTH_KEY_LEN + 1 字节.
void auth_get_key(char *buf, size_t size);

// 换一个新口令并保存. 已经在浏览器里保存的旧口令随即失效.
esp_err_t auth_regenerate(void);
