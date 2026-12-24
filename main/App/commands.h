#pragma once
#include "esp_err.h"

// 启动串口命令行 (UART0, 115200).
esp_err_t commands_start(void);

// 依次打开四路, 每路间隔 50 ms, 减小 5 V 的启动冲击.
esp_err_t commands_all_on(void);
