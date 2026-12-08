/**
 * @file provisioning.h
 * @brief 运行时配网：SoftAP + 网页配置（首次启动 / 设置页「WiFi 配网」）。
 *
 * 流程：设备起一个开放配置页（AP 名 `DSH-PET-XXXX`，WPA2 密码 `dshpetXXXX`），
 * 用户用手机/电脑连上后打开 http://192.168.4.1 填 WiFi + bridge 地址/token；
 * 保存后写 NVS（见 settings/net_config.h）并重启进正常模式。
 *
 * 为了自动化验证（也方便"设备连不上旧 WiFi"时在本机局域网里救回来），
 * 配网模式会**同时**尝试用当前配置连一次 STA：连上就多一个局域网入口，
 * 连不上也不影响 AP/网页。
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
