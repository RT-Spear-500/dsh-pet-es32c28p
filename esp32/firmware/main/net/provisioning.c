/**
 * @file provisioning.c
 * @brief 运行时配网（SoftAP + 网页），实现见 provisioning.h。
 *
 * 设计取舍：
 *   - 只做 **AP 模式 + 一个网页**，不依赖蓝牙/手机 App；
 *   - 保存后整体重启：WiFi 模式、net_task、UI 状态都从头来一遍，
 *     比"运行期热切 WiFi 配置"简单可靠（热切要处理 net_task 重入、掉线风暴）。
 *   - 配网时额外尝试一次 STA：设备原 WiFi 还在时，PC 可以通过局域网 IP
 *     打开同一个配置页（也方便自动化测试）；连不上就纯 AP 兜底。
 */

#include "net/provisioning.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_check.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "settings/net_config.h"

static const char *TAG = "prov";

#define PROV_AP_PASS_PREFIX "dshpet"
#define PROV_TIMEOUT_US (10u * 60u * 1000u * 1000u) /**< 没人来配就重启（有配置则回正常模式） */
#define PROV_HTTP_STACK 8192
#define PROV_PAGE_MAX 4600

static volatile bool s_active;
static volatile bool s_restart;
static char s_ap_ssid[33];
static char s_ap_pass[16];
static char s_sta_ip[16];
static char s_page[PROV_PAGE_MAX];
static httpd_handle_t s_server;
static esp_netif_t *s_netif_ap;
static uint8_t s_sta_fails;

/*────────────────────────────────────────────────────────────────────────────
 * 小工具：转义 / URL 解码 / 表单字段
 *──────────────────────────────────────────────────────────────────────────*/

/** 有界字符串拷贝（避免 -Werror=format-truncation / stringop-truncation）。 */
static void copy_field(char *dst, size_t dstsz, const char *src)
{
    if (dstsz == 0) {
        return;
    }
    size_t n = strlen(src);
    if (n >= dstsz) {
        n = dstsz - 1;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static void html_escape(char *dst, size_t dstsz, const char *src)
{
    size_t d = 0;
    if (dstsz == 0) {
        return;
    }
    for (; src != NULL && *src != '\0' && d + 1 < dstsz; src++) {
        const char *rep = NULL;
        switch (*src) {
            case '&': rep = "&amp;"; break;
            case '<': rep = "&lt;"; break;
            case '>': rep = "&gt;"; break;
            case '"': rep = "&quot;"; break;
            default: break;
        }
        if (rep != NULL) {
            const size_t n = strlen(rep);
            if (d + n + 1 > dstsz) {
                break;
            }
            memcpy(dst + d, rep, n);
            d += n;
        } else {
            dst[d++] = *src;
        }
    }
    dst[d] = '\0';
}

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

static void url_decode(char *dst, size_t dstsz, const char *src)
{
    size_t d = 0;
    if (dstsz == 0) {
        return;
    }
    while (*src != '\0' && d + 1 < dstsz) {
        char c = *src++;
        if (c == '+') {
            c = ' ';
        } else if (c == '%') {
            const int hi = hex_val(src[0]);
            const int lo = hex_val(src[1]);
            if (hi >= 0 && lo >= 0) {
                c = (char)((hi << 4) | lo);
                src += 2;
            }
        }
        dst[d++] = c;
    }
    dst[d] = '\0';
}

/** 从 urlencoded body 里取一个字段（缺失返回 false）。 */
static bool form_field(const char *body, const char *name, char *out, size_t outsz)
{
    const size_t nlen = strlen(name);
    const char *p = body;
    while (p != NULL && *p != '\0') {
        const char *eq = strchr(p, '=');
        if (eq == NULL) {
            return false;
        }
        const char *amp = strchr(eq + 1, '&');
        const size_t klen = (size_t)(eq - p);
        if (klen == nlen && strncmp(p, name, nlen) == 0) {
            const size_t vlen = amp != NULL ? (size_t)(amp - (eq + 1)) : strlen(eq + 1);
            char raw[128];
            if (vlen >= sizeof(raw)) {
                return false;
            }
            memcpy(raw, eq + 1, vlen);
            raw[vlen] = '\0';
            url_decode(out, outsz, raw);
            return true;
        }
        p = (amp != NULL) ? amp + 1 : NULL;
    }
    return false;
}

/*────────────────────────────────────────────────────────────────────────────
 * 网页
 *──────────────────────────────────────────────────────────────────────────*/

static const char PAGE_HEAD[] =
    "<!doctype html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>DSH PET 配网</title><style>"
    "body{font-family:system-ui,-apple-system,'Segoe UI',sans-serif;background:#12141a;"
    "color:#e8eaf0;margin:0;padding:18px}h1{font-size:20px;margin:0 0 4px}"
    ".sub{color:#8b93a7;font-size:13px;margin-bottom:14px}"
    "label{display:block;font-size:13px;color:#aab2c5;margin:14px 0 6px}"
    "input{width:100%%;box-sizing:border-box;padding:11px 12px;border-radius:10px;"
    "border:1px solid #2b3040;background:#1b1f2a;color:#e8eaf0;font-size:16px}"
    "button{margin-top:22px;width:100%%;padding:13px;border:0;border-radius:10px;"
    "background:#5b8cff;color:#fff;font-size:16px;font-weight:600}"
    ".hint{font-size:12px;color:#8b93a7;margin-top:12px;line-height:1.7}"
    "</style></head><body><h1>DSH PET 配网</h1>"
    "<div class=\"sub\">填好后点保存，设备自动重启并连接</div>"
    "<form method=\"post\" action=\"/save\">"
    "<label>WiFi 名称（2.4G）</label>"
    "<input name=\"ssid\" list=\"ssids\" value=\"%s\" autocomplete=\"off\" required>"
    "<datalist id=\"ssids\"></datalist>"
    "<label>WiFi 密码（留空 = 不修改原密码）</label>"
    "<input name=\"pass\" type=\"password\" value=\"\" autocomplete=\"off\">"
    "<label>bridge 地址（运行 bridge 的 PC 局域网 IP）</label>"
    "<input name=\"host\" value=\"%s\" inputmode=\"decimal\" required>"
    "<label>bridge 端口</label>"
    "<input name=\"port\" type=\"number\" value=\"%u\" required>"
    "<label>配对 token（bridge 配置里的 32 位十六进制）</label>"
    "<input name=\"token\" value=\"%s\" autocomplete=\"off\" required>"
    "<button type=\"submit\">保存并重启</button></form>"
    "<div class=\"hint\">· 附近 WiFi：<span id=\"cnt\">扫描中…</span><br>"
    "· 保存后设备重启；之后可在设置页「WiFi 配网」重新进这里<br>"
    "· 本机 STA 入口：%s</div>"
    "<script>fetch('/scan').then(r=>r.json()).then(d=>{"
    "const dl=document.getElementById('ssids');"
    "(d.aps||[]).forEach(a=>{const o=document.createElement('option');o.value=a.ssid;dl.appendChild(o)});"
    "document.getElementById('cnt').textContent=(d.aps||[]).length+' 个';"
    "}).catch(()=>{document.getElementById('cnt').textContent='扫描不可用'});</script></body></html>";

static void send_html(httpd_req_t *req, const char *status, const char *body)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    (void)httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t root_get(httpd_req_t *req)
{
    const net_config_t *cfg = net_config_get();
    char ssid[96];
    char host[128];
    char token[128];
    html_escape(ssid, sizeof(ssid), cfg->ssid);
    html_escape(host, sizeof(host), cfg->host);
    html_escape(token, sizeof(token), cfg->token);
    const int n = snprintf(s_page, sizeof(s_page), PAGE_HEAD, ssid, host, (unsigned)cfg->port, token,
                           s_sta_ip[0] != '\0' ? s_sta_ip : "未连接（用 192.168.4.1）");
    if (n <= 0 || (size_t)n >= sizeof(s_page)) {
        send_html(req, "500 Internal Server Error", "<h2>页面生成失败</h2>");
        return ESP_FAIL;
    }
    send_html(req, "200 OK", s_page);
    return ESP_OK;
}

/** 扫描结果 JSON 缓存（扫描要 1~2 s，页面每次刷新都扫会很难受）。 */
static char s_scan_json[1024];
static int64_t s_scan_us;

static void json_escape(char *dst, size_t dstsz, const char *src)
{
    size_t d = 0;
    if (dstsz == 0) {
        return;
    }
    for (; src != NULL && *src != '\0' && d + 1 < dstsz; src++) {
        const unsigned char c = (unsigned char)*src;
        if (c == '"' || c == '\\') {
            if (d + 2 >= dstsz) {
                break;
            }
            dst[d++] = '\\';
            dst[d++] = (char)c;
        } else if (c < 0x20) {
            if (d + 6 >= dstsz) {
                break;
            }
            d += (size_t)snprintf(dst + d, dstsz - d, "\\u%04x", c);
        } else {
            dst[d++] = (char)c;
        }
    }
    dst[d] = '\0';
}

static void build_scan_json(void)
{
    wifi_scan_config_t scan = {0};
    scan.show_hidden = false;
    scan.scan_time.active.min = 60;
    scan.scan_time.active.max = 150;
    if (esp_wifi_scan_start(&scan, true) != ESP_OK) {
        snprintf(s_scan_json, sizeof(s_scan_json), "{\"aps\":[]}");
        s_scan_us = esp_timer_get_time();
        return;
    }

    uint16_t count = 0;
    esp_wifi_scan_get_ap_num(&count);
    if (count > 32) {
        count = 32;
    }
    wifi_ap_record_t *recs = calloc(count > 0 ? count : 1, sizeof(*recs));
    if (recs == NULL) {
        snprintf(s_scan_json, sizeof(s_scan_json), "{\"aps\":[]}");
        s_scan_us = esp_timer_get_time();
        return;
    }
    if (count > 0) {
        (void)esp_wifi_scan_get_ap_records(&count, recs);
    }

    size_t off = 0;
    off += (size_t)snprintf(s_scan_json + off, sizeof(s_scan_json) - off, "{\"aps\":[");
    char seen[16][33] = {0};
    int written = 0;
    for (int i = 0; i < (int)count && written < 16 && off + 96 < sizeof(s_scan_json); i++) {
        if (recs[i].ssid[0] == '\0') {
            continue; /* 隐藏 SSID 不列 */
        }
        bool dup = false;
        for (int k = 0; k < written; k++) {
            if (strncmp(seen[k], (const char *)recs[i].ssid, sizeof(seen[k])) == 0) {
                dup = true;
                break;
            }
        }
        if (dup) {
            continue;
        }
        char name[96];
        json_escape(name, sizeof(name), (const char *)recs[i].ssid);
        if (written > 0) {
            off += (size_t)snprintf(s_scan_json + off, sizeof(s_scan_json) - off, ",");
        }
        const int n = snprintf(s_scan_json + off, sizeof(s_scan_json) - off,
                               "{\"ssid\":\"%s\",\"rssi\":%d,\"auth\":%d}", name,
                               (int)recs[i].rssi, (int)recs[i].authmode);
        if (n <= 0 || (size_t)n >= sizeof(s_scan_json) - off) {
            break;
        }
        off += (size_t)n;
        copy_field(seen[written], sizeof(seen[written]), (const char *)recs[i].ssid);
        written++;
    }
    if (off + 3 < sizeof(s_scan_json)) {
        off += (size_t)snprintf(s_scan_json + off, sizeof(s_scan_json) - off, "]}");
    }
    free(recs);
    s_scan_us = esp_timer_get_time();
}

static esp_err_t scan_get(httpd_req_t *req)
{
    const int64_t now = esp_timer_get_time();
    if (s_scan_us == 0 || now - s_scan_us > 10 * 1000 * 1000) {
        build_scan_json();
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, s_scan_json, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t save_post(httpd_req_t *req)
{
    char body[1024];
    int total = 0;
    for (int retry = 0; retry < 6 && total < (int)sizeof(body) - 1;) {
        const int n = httpd_req_recv(req, body + total, sizeof(body) - 1 - (size_t)total);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            retry++;
            continue;
        }
        if (n <= 0) {
            break;
        }
        total += n;
    }
    body[total] = '\0';

    net_config_t cfg = *net_config_get(); /* 密码留空时沿用旧值 */
    char pass[NET_CFG_PASS_MAX];
    char port[8];
    if (!form_field(body, "ssid", cfg.ssid, sizeof(cfg.ssid))) {
        send_html(req, "400 Bad Request", "<h2>缺少 WiFi 名称</h2><p><a href=\"/\">返回</a></p>");
        return ESP_OK;
    }
    if (form_field(body, "pass", pass, sizeof(pass)) && pass[0] != '\0') {
        snprintf(cfg.pass, sizeof(cfg.pass), "%s", pass);
    }
    if (!form_field(body, "host", cfg.host, sizeof(cfg.host))) {
        send_html(req, "400 Bad Request", "<h2>缺少 bridge 地址</h2><p><a href=\"/\">返回</a></p>");
        return ESP_OK;
    }
    if (form_field(body, "port", port, sizeof(port))) {
        const long v = strtol(port, NULL, 10);
        if (v > 0 && v <= 65535) {
            cfg.port = (uint16_t)v;
        }
    }
    if (!form_field(body, "token", cfg.token, sizeof(cfg.token))) {
        send_html(req, "400 Bad Request", "<h2>缺少 token</h2><p><a href=\"/\">返回</a></p>");
        return ESP_OK;
    }
    /* 长度兜底：url_decode 已经按目标缓冲截断，这里只挡空值/明显非法。 */
    if (cfg.ssid[0] == '\0' || cfg.host[0] == '\0' || cfg.port == 0) {
        send_html(req, "400 Bad Request", "<h2>配置不完整</h2><p><a href=\"/\">返回</a></p>");
        return ESP_OK;
    }

    const esp_err_t err = net_config_save(&cfg);
    if (err != ESP_OK) {
        send_html(req, "500 Internal Server Error",
                  "<h2>保存失败（NVS 写入错误）</h2><p>看串口日志。</p>");
        return ESP_OK;
    }
    send_html(req, "200 OK",
              "<!doctype html><html><head><meta charset=\"utf-8\">"
              "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
              "<style>body{font-family:system-ui,sans-serif;background:#12141a;color:#e8eaf0;"
              "text-align:center;padding:60px 20px}</style></head><body>"
              "<h2>已保存 ✅</h2><p>设备正在重启并连接 WiFi / bridge…</p>"
              "<p>稍后可在设置页重新进入配网。</p></body></html>");
    s_restart = true;
    return ESP_OK;
}

static esp_err_t http_start(void)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = PROV_HTTP_STACK;
    cfg.max_uri_handlers = 6;
    cfg.lru_purge_enable = true;
    cfg.uri_match_fn = httpd_uri_match_wildcard;
    esp_err_t err = httpd_start(&s_server, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "HTTP 服务启动失败：%s", esp_err_to_name(err));
        return err;
    }
    static const httpd_uri_t uris[] = {
        {.uri = "/", .method = HTTP_GET, .handler = root_get},
        {.uri = "/scan", .method = HTTP_GET, .handler = scan_get},
        {.uri = "/save", .method = HTTP_POST, .handler = save_post},
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        err = httpd_register_uri_handler(s_server, &uris[i]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "注册 HTTP 路由 %s 失败：%s", uris[i].uri, esp_err_to_name(err));
            return err;
        }
    }
    ESP_LOGI(TAG, "配置页已就绪：http://192.168.4.1（或局域网入口 http://%s/）",
             s_sta_ip[0] != '\0' ? s_sta_ip : "192.168.4.1");
    return ESP_OK;
}

/*────────────────────────────────────────────────────────────────────────────
 * WiFi 事件 / APSTA
 *──────────────────────────────────────────────────────────────────────────*/

static void prov_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        /* 配网时也要稳定：关省电、压发射功率（原因见 net_link.c 里的长注释）。 */
        ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
        ESP_ERROR_CHECK(esp_wifi_set_max_tx_power(34));
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        if (s_sta_fails < 4) {
            s_sta_fails++;
            ESP_LOGW(TAG, "配网 STA 连接失败（第 %u 次）——AP/网页不受影响", (unsigned)s_sta_fails);
            esp_wifi_connect();
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *ev = (const ip_event_got_ip_t *)data;
        s_sta_fails = 0;
        esp_ip4addr_ntoa(&ev->ip_info.ip, s_sta_ip, sizeof(s_sta_ip));
        ESP_LOGI(TAG, "配网 STA 已连上局域网：http://%s/ 也可以打开配置页", s_sta_ip);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STACONNECTED) {
        ESP_LOGI(TAG, "有设备连上了配网 AP");
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STADISCONNECTED) {
        ESP_LOGI(TAG, "配网 AP 的客户端断开");
    }
}

static esp_err_t wifi_start_apsta(void)
{
    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "esp_netif_init");
    esp_err_t err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "event loop 创建失败：%s", esp_err_to_name(err));
        return err;
    }
    s_netif_ap = esp_netif_create_default_wifi_ap();
    if (s_netif_ap == NULL || esp_netif_create_default_wifi_sta() == NULL) {
        ESP_LOGE(TAG, "创建 AP/STA netif 失败");
        return ESP_FAIL;
    }

    const wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&init_cfg), TAG, "esp_wifi_init");
    ESP_RETURN_ON_ERROR(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                            prov_event_handler, NULL, NULL),
                        TAG, "注册 WIFI_EVENT");
    ESP_RETURN_ON_ERROR(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                            prov_event_handler, NULL, NULL),
                        TAG, "注册 IP_EVENT");

    wifi_config_t ap = {0};
    copy_field((char *)(void *)ap.ap.ssid, sizeof(ap.ap.ssid), s_ap_ssid);
    ap.ap.ssid_len = (uint8_t)strlen(s_ap_ssid);
    copy_field((char *)(void *)ap.ap.password, sizeof(ap.ap.password), s_ap_pass);
    ap.ap.channel = 6;
    ap.ap.max_connection = 4;
    ap.ap.authmode = WIFI_AUTH_WPA2_PSK;
    ap.ap.pmf_cfg.required = false;

    const net_config_t *nc = net_config_get();
    wifi_config_t sta = {0};
    copy_field((char *)(void *)sta.sta.ssid, sizeof(sta.sta.ssid), nc->ssid);
    copy_field((char *)(void *)sta.sta.password, sizeof(sta.sta.password), nc->pass);
    sta.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    sta.sta.pmf_cfg.capable = true;
    sta.sta.pmf_cfg.required = false;

    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_APSTA), TAG, "esp_wifi_set_mode");
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_AP, &ap), TAG, "esp_wifi_set_config(AP)");
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_STA, &sta), TAG, "esp_wifi_set_config(STA)");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "esp_wifi_start");
    return ESP_OK;
}

/*────────────────────────────────────────────────────────────────────────────
 * 对外接口
 *──────────────────────────────────────────────────────────────────────────*/

void provisioning_start(const char *reason)
{
    s_active = true;
    s_restart = false;

    uint8_t mac[6] = {0};
    (void)esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    snprintf(s_ap_ssid, sizeof(s_ap_ssid), "DSH-PET-%02X%02X", mac[4], mac[5]);
    snprintf(s_ap_pass, sizeof(s_ap_pass), PROV_AP_PASS_PREFIX "%02x%02x", mac[4], mac[5]);

    ESP_LOGW(TAG, "======== 配网模式（%s）========", reason != NULL ? reason : "未说明");
    ESP_LOGW(TAG, "  SoftAP：%s  密码：%s", s_ap_ssid, s_ap_pass);
    ESP_LOGW(TAG, "  手机/电脑连上后打开：http://192.168.4.1");
    ESP_LOGW(TAG, "  当前配置：SSID \"%s\" → bridge %s:%u（保存后重启生效）",
             net_config_get()->ssid, net_config_get()->host, (unsigned)net_config_get()->port);

    const esp_err_t err = wifi_start_apsta();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "配网 WiFi 启动失败：%s（5 s 后重启，尝试回正常模式）",
                 esp_err_to_name(err));
        vTaskDelay(pdMS_TO_TICKS(5000));
        esp_restart();
    }
    if (http_start() != ESP_OK) {
        ESP_LOGE(TAG, "配网网页启动失败（5 s 后重启）");
        vTaskDelay(pdMS_TO_TICKS(5000));
        esp_restart();
    }

    const int64_t t0 = esp_timer_get_time();
    int64_t last_log = t0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(500));
        const int64_t now = esp_timer_get_time();
        if (s_restart) {
            ESP_LOGI(TAG, "配置已保存，重启进入正常模式…");
            vTaskDelay(pdMS_TO_TICKS(300));
            esp_restart();
        }
        if ((uint64_t)(now - t0) > PROV_TIMEOUT_US) {
            ESP_LOGW(TAG, "配网超时（%u 分钟没人保存），重启", (unsigned)(PROV_TIMEOUT_US / 60000000u));
            vTaskDelay(pdMS_TO_TICKS(300));
            esp_restart();
        }
        if (now - last_log > 30 * 1000 * 1000) {
            last_log = now;
            ESP_LOGI(TAG, "配网等待中：AP 「%s」；STA %s", s_ap_ssid,
                     s_sta_ip[0] != '\0' ? s_sta_ip : "未连上（用 192.168.4.1）");
        }
    }
}

bool provisioning_active(void) { return s_active; }

const char *provisioning_hint(void)
{
    static char buf[128];
    static bool flip;
    flip = !flip;
    if (!s_active) {
        return "";
    }
    if (flip) {
        snprintf(buf, sizeof(buf), "配网中：WiFi 名称 %s，密码 %s", s_ap_ssid, s_ap_pass);
    } else {
        snprintf(buf, sizeof(buf), "浏览器打开 http://192.168.4.1 填 WiFi 和 bridge");
    }
    return buf;
}
