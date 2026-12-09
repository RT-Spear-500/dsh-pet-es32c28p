/**
 * @file provisioning_web.h
 * @brief 配网的"网页模式"部分（SoftAP + HTTP 配置页）——**编译开关默认关闭**。
 *
 * 默认构建走串口（`net/serial_config.c`）和 TF 卡（`wifi.conf`），不需要额外 flash；
 * 需要"手机连热点配网页"时用 `idf.py -DDSH_WEB_PROVISION=ON build` 打开，
 * 由 `provisioning.c` 在配网模式里调用。
 */

#pragma once

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 启动 SoftAP + HTTP 配置页 + 一次 STA 尝试。
 *
 * @param ap_ssid SoftAP 名称（`DSH-PET-XXXX`，由 provisioning.c 生成）
 * @param ap_pass SoftAP 密码（`dshpetXXXX`）
 * @return ESP_OK 表示网页已就绪；失败时调用方仍保留串口/TF 卡配网
 */
esp_err_t provisioning_web_start(const char *ap_ssid, const char *ap_pass);

/** @brief 网页上是否已经保存了配置（配网主循环据此重启）。 */
bool provisioning_web_restart_requested(void);

#ifdef __cplusplus
}
#endif
