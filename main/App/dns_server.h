#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

// 热点模式下的本地 DNS: 把所有 A 记录查询解析到热点自己的地址, 不转发到外部 DNS.
// 这样连上热点后 wuhuaqi.com 能打开, 手机的联网检测也会弹出管理页面.

// ip 为网络字节序的热点地址. 只创建一次任务, 默认不应答.
esp_err_t dns_server_start(uint32_t ip);

// 热点关闭时停止应答, 避免在路由器网络里充当 DNS.
void dns_server_set_enabled(bool enabled);
