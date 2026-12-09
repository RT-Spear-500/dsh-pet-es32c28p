/**
 * @file provisioning.c
 * @brief 运行时配网主流程：串口 / TF 卡为主，网页模式可编译开关（实现见 provisioning.h）。
 *
 * 第 20 批起默认不再开 SoftAP 热点：
 *   - **USB 串口**：插着电脑就能配（PC 脚本自动填 bridge IP/token），零手填、不占 flash；
 *   - **TF 卡**：根目录放 `wifi.conf`，插卡重启即生效（手机读卡器/电脑写卡都行）；
 *   - **网页（可选）**：`-DDSH_WEB_PROVISION=ON` 编进来的 SoftAP 配置页，
 *     作为"既没电脑也没读卡器"时的兜底，默认关闭以省 flash/功耗。
 *
 * 无论哪种方式，保存后都整体重启（WiFi/net_task/UI 从头来，避免运行期热切）。
 */

#include "net/provisioning.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "settings/net_config.h"
#include "storage/sd_card.h"

#if DSH_WEB_PROVISION
#include "esp_mac.h"

#include "net/provisioning_web.h"
#endif

static const char *TAG = "prov";

#define PROV_TIMEOUT_US (10u * 60u * 1000u * 1000u) /**< 没人来配就重启（有配置则回正常模式） */
#define PROV_TICK_MS 100
#define PROV_SD_POLL_US (2 * 1000 * 1000)
#define PROV_LOG_US (30 * 1000 * 1000)

static volatile bool s_active;

#if DSH_WEB_PROVISION
static char s_ap_ssid[33];
static char s_ap_pass[16];
#endif

void provisioning_start(const char *reason)
{
    s_active = true;

    ESP_LOGW(TAG, "======== 配网模式（%s）========", reason != NULL ? reason : "未说明");
    const net_config_t *cfg = net_config_get();
    ESP_LOGW(TAG, "  当前配置：SSID \"%s\" → bridge %s:%u（保存后重启生效）", cfg->ssid, cfg->host,
             (unsigned)cfg->port);
#if DSH_WEB_PROVISION
    uint8_t mac[6] = {0};
    (void)esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    snprintf(s_ap_ssid, sizeof(s_ap_ssid), "DSH-PET-%02X%02X", mac[4], mac[5]);
    snprintf(s_ap_pass, sizeof(s_ap_pass), "dshpet%02x%02x", mac[4], mac[5]);
    ESP_LOGW(TAG, "  网页配网：SoftAP %s 密码 %s → http://192.168.4.1", s_ap_ssid, s_ap_pass);
    if (provisioning_web_start(s_ap_ssid, s_ap_pass) != ESP_OK) {
        ESP_LOGW(TAG, "  网页配网未就绪（串口 / TF 卡配网仍然可用）");
    }
#else
    ESP_LOGW(TAG, "  网页配网未编译（DSH_WEB_PROVISION=0）→ 用 USB 串口或 TF 卡配置");
#endif
    ESP_LOGW(TAG, "  USB 配网：电脑运行 esp32/scripts/provision.ps1（随时可用）");
    ESP_LOGW(TAG, "  TF 卡配网：卡根目录 wifi.conf（ssid/pass/host/port/token），插卡 2 秒内生效");
    ESP_LOGW(TAG, "  10 分钟无人配置自动重启（有配置回正常模式）");

    const int64_t t0 = esp_timer_get_time();
    int64_t last_log = t0;
    int64_t last_sd = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(PROV_TICK_MS));
        const int64_t now = esp_timer_get_time();

#if DSH_WEB_PROVISION
        if (provisioning_web_restart_requested()) {
            ESP_LOGI(TAG, "网页配置已保存，重启进入正常模式…");
            vTaskDelay(pdMS_TO_TICKS(300));
            esp_restart();
        }
#endif

        /* TF 卡：插卡/写文件都可能在配网过程中发生，每 2 秒试一次。 */
        if (now - last_sd >= PROV_SD_POLL_US) {
            last_sd = now;
            if (sd_card_mounted() && net_config_try_sd()) {
                ESP_LOGI(TAG, "TF 卡配网配置已应用，重启进入正常模式…");
                vTaskDelay(pdMS_TO_TICKS(300));
                esp_restart();
            }
        }

        if ((uint64_t)(now - t0) > PROV_TIMEOUT_US) {
            ESP_LOGW(TAG, "配网超时（%u 分钟没人保存），重启", (unsigned)(PROV_TIMEOUT_US / 60000000u));
            vTaskDelay(pdMS_TO_TICKS(300));
            esp_restart();
        }

        if (now - last_log > PROV_LOG_US) {
            last_log = now;
            ESP_LOGI(TAG, "配网等待中：串口就绪；TF 卡%s", sd_card_mounted() ? "已挂载" : "未挂载");
        }
    }
}

bool provisioning_active(void) { return s_active; }

const char *provisioning_hint(void)
{
    static char buf[128];
    static bool flip;
    if (!s_active) {
        return "";
    }
    flip = !flip;
#if DSH_WEB_PROVISION
    if (flip) {
        snprintf(buf, sizeof(buf), "配网中：WiFi 名称 %s，密码 %s", s_ap_ssid, s_ap_pass);
    } else {
        snprintf(buf, sizeof(buf), "浏览器打开 http://192.168.4.1 填 WiFi 和 bridge");
    }
#else
    if (flip) {
        snprintf(buf, sizeof(buf), "配网中：USB 连电脑运行 provision.ps1");
    } else {
        snprintf(buf, sizeof(buf), "或把 wifi.conf 放 TF 卡，插卡重启");
    }
#endif
    return buf;
}
