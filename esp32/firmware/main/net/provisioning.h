/**
 * @file provisioning.h
 * @brief 运行时配网主流程（首次启动 / 设置页「WiFi 配网」）。
 *
 * 配网有两条默认通道（第 20 批起默认不再开热点）：
 *   1. **USB 串口**：`net/serial_config.c`，PC 脚本 `esp32/scripts/provision.ps1`
 *      随时可下发 JSON 配置（自动取本机 bridge IP/token，零手填）；
 *   2. **TF 卡**：根目录 `wifi.conf`（`ssid/...` 键值），插卡重启即生效，
 *      见 `net_config_try_sd()`。
 * 另外保留可编译开关的网页通道：`-DDSH_WEB_PROVISION=ON` 时才会开 SoftAP
 * （`DSH-PET-XXXX` / `dshpetXXXX`）+ http://192.168.4.1 配置页，默认关闭。
 *
 * 三种方式保存后都写 NVS（settings/net_config.h）并**整体重启**进正常模式，
 * 不做运行期热切 WiFi。
 */

#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 进入配网模式（启动 SoftAP + HTTP 配置页）。
 *
 * **正常路径不返回**：保存配置后重启；10 分钟没人配置也重启
 * （若仍没有可用配置，下次启动会再进配网，相当于重试）。
 *
 * @param reason 日志用的原因（"首次启动"/"设置页请求"等）
 */
void provisioning_start(const char *reason);

/** @brief 是否正在配网模式（UI/LED 用）。 */
bool provisioning_active(void);

/**
 * @brief 屏幕气泡提示（轮换两条：AP 名称/密码 ↔ 配置页地址）。
 * @note 只能在 LVGL 任务里调用（内部只改静态字符串，不碰 LVGL）。
 */
const char *provisioning_hint(void);

#ifdef __cplusplus
}
#endif
