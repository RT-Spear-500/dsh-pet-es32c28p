/**
 * @file net_config.h
 * @brief 网络配置（运行时配网）：WiFi 凭据 + bridge 地址/端口/token 的 NVS 存储。
 *
 * 历史包袱：这些值原本写在编译期私有头文件 `net/wifi_credentials.h` 里，
 * 换 WiFi / 换 PC 就要重新烧固件。现在改为：
 *   - **NVS "pet_net" 优先**：设置页「WiFi 配网」/ 首次配网保存的值；
 *   - **出厂默认次之**：`wifi_credentials.h`（开发机默认值，依然 gitignore）；
 *   - 两者都没有 → 开机进配网模式（USB 串口 / TF 卡 / 可选网页，见 net/provisioning.c）。
 *
 * 注意：token 不进日志（只打长度），密码也不打。
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NET_CFG_SSID_MAX 33
#define NET_CFG_PASS_MAX 65
#define NET_CFG_HOST_MAX 64
#define NET_CFG_TOKEN_MAX 48

/** 一份完整的网络配置（字段都以 '\0' 结尾）。 */
typedef struct net_config {
    char ssid[NET_CFG_SSID_MAX];   /**< 2.4G WLAN 名称 */
    char pass[NET_CFG_PASS_MAX];   /**< WLAN 密码（开放网络可为空） */
    char host[NET_CFG_HOST_MAX];   /**< bridge 所在 PC 的局域网 IP */
    uint16_t port;                 /**< bridge WebSocket 端口 */
    char token[NET_CFG_TOKEN_MAX]; /**< 与 bridge/config.local.json 一致的 token */
} net_config_t;

/**
 * @brief 载入配置（NVS 优先，其次出厂默认）。可重复调用，第二次起直接返回缓存。
 *
 * @return ESP_OK = 有可用配置；ESP_ERR_NOT_FOUND = 没有任何可用配置（应进配网模式）。
 */
esp_err_t net_config_init(void);

/** @brief 当前生效的配置（未初始化前不要调用）。 */
const net_config_t *net_config_get(void);

/** @brief 是否已有可用配置（NVS 或出厂默认都算）。 */
bool net_config_has_any(void);

/** @brief 当前配置是否来自 NVS（false = 用出厂默认 / 无配置）。 */
bool net_config_from_nvs(void);

/**
 * @brief 保存一份新配置到 NVS（下次启动生效；本函数不重启）。
 * @return ESP_OK 成功；ESP_ERR_INVALID_ARG 配置不完整。
 */
esp_err_t net_config_save(const net_config_t *cfg);

/**
 * @brief 尝试应用 TF 卡上的配网文件 `/sdcard/wifi.conf`。
 *
 * 文件格式（一行一个 `key=value`，`#` 开头为注释）：
 * ```
 * ssid=RMi-1600
 * pass=xxxx
 * host=10.217.235.36
 * port=8790
 * token=xxxx
 * ```
 * 只覆盖文件里出现的字段（`pass` / `token` 可省略 = 沿用旧值）。
 * 文件完整时写 NVS，然后删除 `wifi.conf`（避免每次启动重复应用；换配置重新放卡即可）。
 *
 * @return true = 已应用（调用方应重启进正常模式）；false = 没卡/没文件/内容不完整。
 * @note 需要 SD 已挂载（见 storage/sd_card.h）；应用后会更新 net_config_get() 的内容。
 */
bool net_config_try_sd(void);

/** @brief 登记"下次启动进配网模式"（设置页按钮用；写 NVS，掉电也有效）。 */
bool net_config_request_provision(void);

/** @brief 读取并清除"下次启动进配网"标记。 */
bool net_config_take_provision_request(void);

/**
 * @brief 本次启动是否应该进配网模式。
 *
 * 条件（任一）：NVS 里有配网请求标记 / 没有任何可用配置 / 开发期强制
 * （编译时 -DDSH_FORCE_PROVISION=1，只用于验证 SoftAP 流程）。
 *
 * @note 会**消费**掉配网请求标记，只调用一次。
 */
bool net_config_boot_needs_provision(void);

/* 开发期强制进配网（正常构建不要定义）。 */
#ifndef DSH_FORCE_PROVISION
#define DSH_FORCE_PROVISION 0
#endif

#ifdef __cplusplus
}
#endif
