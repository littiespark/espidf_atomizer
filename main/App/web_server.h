#pragma once
#include "esp_err.h"

// 网页管理界面和 REST API (HTTP, 80 端口). 接口说明见 WEB_CONTROL_README.md.
// 需要先调用 wifi_mgr_start().
esp_err_t web_server_start(void);
