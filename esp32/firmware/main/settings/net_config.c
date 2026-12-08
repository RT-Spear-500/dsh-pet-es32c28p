/**
 * @file net_config.c
 * @brief 运行时网络配置：NVS 优先、出厂头文件兜底（实现见 net_config.h）。
 */

#include "settings/net_config.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

/* 出厂默认值：本地私有的 wifi_credentials.h（gitignore）。缺失时也能编过、能开机。 */
#if defined(__has_include)
#if __has_include("net/wifi_credentials.h")
#include "net/wifi_credentials.h"
#define NET_CFG_FACTORY_PRESENT 1
#endif
#endif
#ifndef NET_CFG_FACTORY_PRESENT
#define NET_CFG_FACTORY_PRESENT 0
#endif

static const char *TAG = "netcfg";

#define NVS_NS "pet_net"
#define KEY_SSID "ssid"
#define KEY_PASS "pass"
#define KEY_HOST "host"
#define KEY_PORT "port"
#define KEY_TOKEN "token"
#define KEY_PROV_REQ "provreq"

static net_config_t s_cfg;
static bool s_have_any;
static bool s_from_nvs;
static bool s_inited;

/** 模板里的占位值（照抄 wifi_credentials.h.example 没填真值）不算有效配置。 */
static bool is_placeholder(const char *s)
{
    if (s == NULL || s[0] == '\0') {
        return true;
    }
    return strstr(s, "your-") != NULL || strstr(s, "YOUR_") != NULL ||
           strcmp(s, "0123456789abcdef0123456789abcdef") == 0 ||
           strcmp(s, "192.168.1.100") == 0; /* 示例 bridge 地址 */
}

static void factory_defaults(net_config_t *out)
{
    memset(out, 0, sizeof(*out));
#if NET_CFG_FACTORY_PRESENT
    snprintf(out->ssid, sizeof(out->ssid), "%s", DSH_WIFI_SSID);
    snprintf(out->pass, sizeof(out->pass), "%s", DSH_WIFI_PASS);
    snprintf(out->host, sizeof(out->host), "%s", DSH_BRIDGE_HOST);
    out->port = (uint16_t)DSH_BRIDGE_PORT;
    snprintf(out->token, sizeof(out->token), "%s", DSH_BRIDGE_TOKEN);
#endif
}

/** 最少要有的字段：SSID 与 bridge 地址/端口；密码允许空（开放网络）。 */
static bool config_usable(const net_config_t *c)
{
    return c != NULL && !is_placeholder(c->ssid) && !is_placeholder(c->host) && c->port != 0;
}

static esp_err_t load_nvs(net_config_t *out)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READONLY, &h);
    if (err != ESP_OK) {
        return err;
    }
    memset(out, 0, sizeof(*out));
    size_t len = sizeof(out->ssid);
    err = nvs_get_str(h, KEY_SSID, out->ssid, &len);
    if (err == ESP_OK) {
        len = sizeof(out->pass);
        (void)nvs_get_str(h, KEY_PASS, out->pass, &len);
        len = sizeof(out->host);
        (void)nvs_get_str(h, KEY_HOST, out->host, &len);
        (void)nvs_get_u16(h, KEY_PORT, &out->port);
        len = sizeof(out->token);
        (void)nvs_get_str(h, KEY_TOKEN, out->token, &len);
    }
    nvs_close(h);
    return err;
}

esp_err_t net_config_init(void)
{
    if (s_inited) {
        return s_have_any ? ESP_OK : ESP_ERR_NOT_FOUND;
    }
    s_inited = true;

    factory_defaults(&s_cfg);
    net_config_t nvs = {0};
    const esp_err_t nerr = load_nvs(&nvs);
    if (nerr == ESP_OK && config_usable(&nvs)) {
        s_cfg = nvs;
        s_from_nvs = true;
        s_have_any = true;
        ESP_LOGI(TAG, "配网配置已载入（NVS pet_net）：SSID \"%s\" → bridge %s:%u（token %u 字节）",
                 s_cfg.ssid, s_cfg.host, (unsigned)s_cfg.port, (unsigned)strlen(s_cfg.token));
    } else if (config_usable(&s_cfg)) {
        s_have_any = true;
        ESP_LOGW(TAG, "没有运行时配网记录（NVS pet_net 空），使用出厂默认：SSID \"%s\" → bridge %s:%u",
                 s_cfg.ssid, s_cfg.host, (unsigned)s_cfg.port);
        ESP_LOGW(TAG, "  换 WiFi / PC IP 变了：设置页「WiFi 配网」或首次配网改，不用重烧固件");
    } else {
        s_have_any = false;
        ESP_LOGW(TAG, "没有可用网络配置（NVS 与出厂默认都为空）→ 开机进 SoftAP 配网模式");
    }
    return s_have_any ? ESP_OK : ESP_ERR_NOT_FOUND;
}

const net_config_t *net_config_get(void) { return &s_cfg; }

bool net_config_has_any(void) { return s_have_any; }

bool net_config_from_nvs(void) { return s_from_nvs; }

esp_err_t net_config_save(const net_config_t *cfg)
{
    if (!config_usable(cfg)) {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "打开 NVS(%s) 失败：%s", NVS_NS, esp_err_to_name(err));
        return err;
    }
    err = nvs_set_str(h, KEY_SSID, cfg->ssid);
    if (err == ESP_OK) {
        err = nvs_set_str(h, KEY_PASS, cfg->pass);
    }
    if (err == ESP_OK) {
        err = nvs_set_str(h, KEY_HOST, cfg->host);
    }
    if (err == ESP_OK) {
        err = nvs_set_u16(h, KEY_PORT, cfg->port);
    }
    if (err == ESP_OK) {
        err = nvs_set_str(h, KEY_TOKEN, cfg->token);
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "保存网络配置失败：%s", esp_err_to_name(err));
        return err;
    }
    s_cfg = *cfg;
    s_have_any = true;
    s_from_nvs = true;
    ESP_LOGI(TAG, "配网配置已保存（NVS pet_net）：SSID \"%s\" → bridge %s:%u（token %u 字节）",
             s_cfg.ssid, s_cfg.host, (unsigned)s_cfg.port, (unsigned)strlen(s_cfg.token));
    return ESP_OK;
}

bool net_config_request_provision(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return false;
    }
    err = nvs_set_u8(h, KEY_PROV_REQ, 1);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "登记配网请求失败：%s", esp_err_to_name(err));
        return false;
    }
    ESP_LOGW(TAG, "已登记配网请求：下次启动进 SoftAP 配网模式");
    return true;
}

bool net_config_take_provision_request(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    uint8_t v = 0;
    const esp_err_t err = nvs_get_u8(h, KEY_PROV_REQ, &v);
    bool requested = false;
    if (err == ESP_OK && v != 0) {
        requested = true;
        (void)nvs_erase_key(h, KEY_PROV_REQ);
        (void)nvs_commit(h);
    }
    nvs_close(h);
    return requested;
}

bool net_config_boot_needs_provision(void)
{
    const bool requested = net_config_take_provision_request();
    if (requested) {
        ESP_LOGW(TAG, "开机原因：设置页请求重新配网");
        return true;
    }
    if (!s_have_any) {
        ESP_LOGW(TAG, "开机原因：没有任何可用网络配置（首次配网）");
        return true;
    }
    if (DSH_FORCE_PROVISION) {
        ESP_LOGW(TAG, "开机原因：开发期强制配网（DSH_FORCE_PROVISION=1）");
        return true;
    }
    return false;
}
