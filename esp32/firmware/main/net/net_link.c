/**
 * @file net_link.c
 * @brief WiFi 站点 + WebSocket 会话（协议 v1 的设备侧）。
 *
 * 为什么 WebSocket 客户端是手搓的：IDF 6.1 的 `esp_websocket_client` 是**托管组件**，
 * 而本工程的离线镜像里没有它；但 `esp_transport_ws`（`esp_websocket_client` 内部
 * 用的就是它）在 IDF 的 `tcp_transport` 组件里完整可用。于是直接基于
 * `esp_transport_tcp_init()` → `esp_transport_ws_init()` 搭会话，少一层依赖，
 * 也能完全控制读循环与超时语义 —— 这正是我们需要的（心跳、半开连接检测、重连）。
 *
 * ⚠️ `esp_transport_read()` 返回 0 **不是**对端关闭：WebSocket 控制帧（PING 等）
 *    被 transport 内部消化后同样返回 0。所以判断断线不能只看 0，要配合
 *    `esp_transport_ws_poll_connection_closed()` 与"长时间无任何下行"。
 *
 * 线程模型：全部逻辑在 Core0 的 `net_task` 里串行执行；UI 只通过
 * `net_link_get_status()` 拷快照，**绝不**在本文件里碰 LVGL。
 */

#include "net/net_link.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_transport.h"
#include "esp_transport_tcp.h"
#include "esp_transport_ws.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "hal/hal.h"
#include "frame/frame_decode.h"

/* 凭据文件是本地私有的（.gitignore）。没配网也必须能编过、能开机，
 * 所以用 __has_include 做软依赖：缺失时只禁用网络，屏幕照常工作。 */
#if defined(__has_include)
#if __has_include("net/wifi_credentials.h")
#include "net/wifi_credentials.h"
#define DSH_NET_CREDS_PRESENT 1
#endif
#endif
#ifndef DSH_NET_CREDS_PRESENT
#define DSH_NET_CREDS_PRESENT 0
#endif

static const char *TAG = "net";

#define NET_TASK_STACK 6144
#define NET_TASK_PRIO 6
#define NET_TASK_CORE 0

#define WS_CONNECT_TIMEOUT_MS 6000
#define WS_READ_TIMEOUT_MS 250

/* 最大发射功率（0.25 dBm 为单位）。**可调宏**，在"上行 ACK 质量"与"USB 供电
 * 压降"之间找平衡点：
 *   84(21 dBm) → 下行 ACK 最响，但本机在 USB 分线器后面，满功率时 5V 轨压降导致
 *                PA 输出失真、AP 收不到认证帧 → 拿不到 IP（实测复现过）。
 *   34(8.5dBm) → 当前取值，也是本板实测的**可用上限**：13 dBm 与 21 dBm 都拿不到
 *                IP（AP 收不到认证帧），8.5 dBm 稳定可连。代价是 6 KB 一帧要
 *                ~100 ms 才到板子（bridge 侧 ack 往返 84~150 ms），推流约 7 fps。
 * 这条是**硬件/供电**限制，不是固件参数问题。换到独立供电的 USB 口后可以再往上调：
 * 改这个宏 → 看心跳 tx=XXdBm → 再看 bridge 日志的「帧 ack 往返」有没有降。
 * 想让动画流畅，正解是「热点动画走本地播放」（M3.5），而不是硬扛推流。 */
#ifndef DSH_WIFI_MAX_TX_DBM4
#define DSH_WIFI_MAX_TX_DBM4 34
#endif
#define WS_PING_INTERVAL_MS 5000   /* 契约：设备每 5s 发 ping */
#define WS_DEAD_TIMEOUT_MS 15000   /* 契约：15s 无下行即判半开，主动重连 */
#define WS_BUF_SIZE 2048
#define WIFI_RETRY_MS 3000

/** 状态快照。写入只发生在 net_task / WiFi 事件上下文，且字段尽量小。 */
static net_link_status_t s_status;
static volatile bool s_started;
static volatile bool s_wifi_got_ip;

/** 供 UI 取用的一条待显示台词（由 `say` 消息写入，UI 取走后清空）。 */
static portMUX_TYPE s_say_lock = portMUX_INITIALIZER_UNLOCKED;
static char s_say_buf[96];
static volatile bool s_say_pending;

const char *net_link_state_name(net_link_state_t state) {
    switch (state) {
        case NET_LINK_IDLE:
            return "idle";
        case NET_LINK_WIFI:
            return "wifi";
        case NET_LINK_WS:
            return "ws";
        case NET_LINK_READY:
            return "ready";
        default:
            return "?";
    }
}

void net_link_get_status(net_link_status_t *out) {
    if (out == NULL) {
        return;
    }
    *out = s_status; /* 结构体小且无指针，允许轻微撕裂；UI 只用它显示文字 */
}

bool net_link_take_say(char *buf, size_t len) {
    if (buf == NULL || len == 0 || !s_say_pending) {
        return false;
    }
    taskENTER_CRITICAL(&s_say_lock);
    const bool had = s_say_pending;
    if (had) {
        strncpy(buf, s_say_buf, len - 1);
        buf[len - 1] = '\0';
        s_say_pending = false;
    }
    taskEXIT_CRITICAL(&s_say_lock);
    return had;
}

static void push_say(const char *text) {
    if (text == NULL || text[0] == '\0') {
        return;
    }
    taskENTER_CRITICAL(&s_say_lock);
    strncpy(s_say_buf, text, sizeof(s_say_buf) - 1);
    s_say_buf[sizeof(s_say_buf) - 1] = '\0';
    s_say_pending = true;
    taskEXIT_CRITICAL(&s_say_lock);
    strncpy(s_status.last_msg, "say", sizeof(s_status.last_msg) - 1);
}

/*────────────────────────────────────────────────────────────────────────────
 * WiFi
 *──────────────────────────────────────────────────────────────────────────*/

/**
 * @brief 配网自诊断：扫描并打印目标 AP 的真实参数。
 *
 * 【为什么值得留一段代码】"WiFi 连不上"最常见的**不是**密码错，而是认证模式不匹配：
 * AP 从 WPA2/过渡模式切到 WPA3-SAE-only 时，板子只会在 auth 阶段静默失败
 * （`auth -> init`、reason=2），串口里没有任何线索指向"AP 换了模式"。
 * 连续失败几次后自动扫一遍，把 authmode / 信道 / RSSI 打出来，比抓空口报文快得多。
 *
 * @note 必须在 `esp_wifi_start()` 之后调用（扫描要求 WiFi 已启动）。
 */
static void wifi_diag_scan(void)
{
    wifi_scan_config_t scan = {0};
    scan.ssid = (uint8_t *)(uintptr_t)DSH_WIFI_SSID; /* 只扫目标 SSID，快（API 签名非 const） */
    scan.show_hidden = false;
    if (esp_wifi_scan_start(&scan, true) != ESP_OK) {
        ESP_LOGW(TAG, "诊断扫描启动失败");
        return;
    }

    uint16_t count = 0;
    esp_wifi_scan_get_ap_num(&count);
    if (count > 8) {
        count = 8;
    }
    wifi_ap_record_t recs[8];
    if (count == 0 || esp_wifi_scan_get_ap_records(&count, recs) != ESP_OK) {
        ESP_LOGW(TAG, "诊断扫描没找到 \"%s\" —— SSID 拼错？AP 没开？", DSH_WIFI_SSID);
        return;
    }
    for (int i = 0; i < (int)count; i++) {
        const char *mode = recs[i].authmode == WIFI_AUTH_OPEN        ? "开放"
                           : recs[i].authmode == WIFI_AUTH_WEP       ? "WEP"
                           : recs[i].authmode == WIFI_AUTH_WPA_PSK   ? "WPA-PSK"
                           : recs[i].authmode == WIFI_AUTH_WPA2_PSK  ? "WPA2-PSK"
                           : recs[i].authmode == WIFI_AUTH_WPA_WPA2_PSK ? "WPA/WPA2 过渡"
                           : recs[i].authmode == WIFI_AUTH_WPA3_PSK  ? "WPA3-SAE only"
                           : recs[i].authmode == WIFI_AUTH_WPA2_WPA3_PSK ? "WPA2/WPA3 过渡"
                                                                        : "其它";
        ESP_LOGW(TAG, "  扫到 \"%s\" 信道=%d RSSI=%d 认证=%s(%d)", recs[i].ssid, recs[i].primary,
                 recs[i].rssi, mode, (int)recs[i].authmode);
    }
    ESP_LOGW(TAG, "提示：若上面是 WPA3-SAE only，则固件必须放开 WPA2_WPA3_PSK 阈值才连得上");
}

/** WiFi 连续失败计数：用于指数退避 + 触发自诊断扫描。 */
static uint32_t s_wifi_fail_count;

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        /* 【必须在 esp_wifi_connect() 之前】把省电模式关掉。
         *
         * 默认是 WIFI_PS_MIN_MODEM：站点每个 beacon 周期（~100 ms）才醒一次看有没有
         * 缓存的下行帧。对"每帧等 ack"的推流是致命的 —— 实测 ping RTT 17~247 ms、
         * ack 往返 ~180 ms，bridge 的 ack 驱动泵只能跑到 **3~5 fps**，而板子侧
         * 组装只要 9 ms、ack 只要 2 ms、解码 27 ms（数据都在串口日志里）。
         * 这个坑最坏的地方是：**看起来像板子算力不够**，实际是省电模式。
         * 关掉后 RTT 应当回到个位数毫秒。 */
        ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
        /* 发射功率拉到最大（84 = 21 dBm）。桌面 1 m 场景当然不需要满功率，
         * 但**下行速率靠的是板子发回 802.11 ACK 的能力**：ACK 发得弱 → AP 重传 →
         * 6 KB 一帧要 100 ms 才到（实测 ack 往返 84~150 ms，而 ping 只要 5 ms，
         * 因为 ping 包小、对 ACK 质量不敏感）。这类"大包慢、小包快"的症状
         * 极容易被误判成"解码慢/服务端慢"。 */
        ESP_ERROR_CHECK(esp_wifi_set_max_tx_power(DSH_WIFI_MAX_TX_DBM4));
        /* 回读确认生效（API 返回 OK 不代表真生效，实测踩过一次静默失败）。 */
        wifi_ps_type_t ps = WIFI_PS_MIN_MODEM;
        int8_t tx_dbm4 = 0;
        esp_wifi_get_ps(&ps);
        esp_wifi_get_max_tx_power(&tx_dbm4);
        s_status.ps_mode = (int8_t)ps;
        s_status.tx_dbm = (int8_t)(tx_dbm4 / 4);
        ESP_LOGI(TAG, "WiFi 已启动（省电=%s，TX %d dBm），开始连接 \"%s\"",
                 ps == WIFI_PS_NONE ? "关" : (ps == WIFI_PS_MIN_MODEM ? "最小调制" : "最大调制"),
                 (int)tx_dbm4 / 4, DSH_WIFI_SSID);
        esp_wifi_connect();

    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *d = (const wifi_event_sta_disconnected_t *)data;
        s_wifi_got_ip = false;
        s_status.wifi_connected = false;
        s_status.ws_connected = false;
        s_status.state = NET_LINK_WIFI;
        s_status.rssi = 0;
        /* reason=15/204 等常见于密码错/找不到 AP，直接打出来，省得抓包 */
        s_wifi_fail_count++;
        /* 指数退避：3s → 6 → 12 → 24 → 48（封顶 60s）。
         * 固定 3s 重连会形成"重连风暴"：便宜的 AP 会直接限流，表现为
         * **auth 阶段超时（reason=2）**、scan 却一切正常 —— 很容易误判成
         * 密码错或认证模式不匹配。连上之后计数归零。 */
        uint32_t delay_ms = WIFI_RETRY_MS;
        for (uint32_t i = 1; i < s_wifi_fail_count && i < 5; i++) {
            delay_ms *= 2;
        }
        if (delay_ms > 60000) {
            delay_ms = 60000;
        }
        ESP_LOGW(TAG, "WiFi 断开（reason=%d，第 %u 次），%u ms 后重连", d ? d->reason : -1,
                 (unsigned)s_wifi_fail_count, (unsigned)delay_ms);
        /* 连续失败到第 3 次就扫一遍：认证模式/SSID/RSSI 一目了然 */
        if (s_wifi_fail_count == 3) {
            wifi_diag_scan();
        }
        vTaskDelay(pdMS_TO_TICKS(delay_ms));
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *e = (const ip_event_got_ip_t *)data;
        snprintf(s_status.ip, sizeof(s_status.ip), IPSTR, IP2STR(&e->ip_info.ip));
        s_wifi_got_ip = true;
        s_status.wifi_connected = true;
        s_status.state = NET_LINK_WS;
        s_wifi_fail_count = 0; /* 连上就归零，下次掉线重新从 3s 开始退避 */
        ESP_LOGI(TAG, "拿到 IP：%s", s_status.ip);
    }
}


static esp_err_t wifi_start(void) {
    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "esp_netif_init");
    esp_err_t err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "event loop 创建失败：%s", esp_err_to_name(err));
        return err;
    }
    if (esp_netif_create_default_wifi_sta() == NULL) {
        ESP_LOGE(TAG, "创建默认 STA netif 失败");
        return ESP_FAIL;
    }

    const wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&init_cfg), TAG, "esp_wifi_init");
    ESP_RETURN_ON_ERROR(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                            wifi_event_handler, NULL, NULL),
                        TAG, "注册 WIFI_EVENT");
    ESP_RETURN_ON_ERROR(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                            wifi_event_handler, NULL, NULL),
                        TAG, "注册 IP_EVENT");

    wifi_config_t cfg = {0};
    strncpy((char *)cfg.sta.ssid, DSH_WIFI_SSID, sizeof(cfg.sta.ssid) - 1);
    strncpy((char *)cfg.sta.password, DSH_WIFI_PASS, sizeof(cfg.sta.password) - 1);
    /* 认证阈值：**WPA2-PSK**。
     *
     * 【踩坑记录】排"Wi-Fi 连不上"时走过一条弯路：PC 上 `netsh` 显示这个 SSID 是
     * WPA3-Personal，于是把阈值改成 WPA2_WPA3_PSK 并打开 SAE，结果认证变成**间歇性**
     * 失败（auth -> init，reason=2）。板子自带的扫描诊断才是真相：AP 实际是
     * **WPA2/WPA3 过渡模式**（authmode=7），PC 只是协商到了 WPA3 而已。阈值收到
     * WPA2_PSK + PMF capable 才是这台 AP 上最稳的组合（此前连续跑了几小时）。
     * 教训：判断 AP 认证模式要用**设备自己的扫描结果**，不要用 PC 的协商结果。 */
    cfg.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    /* PMF（802.11w）对 WPA3 是强制的，capable 即可兼容过渡模式；
     * 不要设 required，否则连纯 WPA2 的 AP 会失败。 */
    cfg.sta.pmf_cfg.capable = true;
    cfg.sta.pmf_cfg.required = false;

    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "esp_wifi_set_mode");
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_STA, &cfg), TAG, "esp_wifi_set_config");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "esp_wifi_start");
    return ESP_OK;
}

/*────────────────────────────────────────────────────────────────────────────
 * WebSocket 会话
 *──────────────────────────────────────────────────────────────────────────*/

static esp_transport_handle_t s_ws;
static int64_t s_last_rx_us;

/* 二进制消息分片进度：一帧动画最大 ~157 KB，ws_read 一次只给 2 KB，
 * 所以必须跨多次 read 记住"这一帧还剩多少"。见读循环里的注释。 */
static uint32_t s_bin_left;   /**< 当前帧还没读的负载字节数，0 表示不在帧内 */
static uint32_t s_bin_total;  /**< 当前帧总负载字节数（首片时从 transport 取） */
static uint8_t s_bin_kind;    /**< 当前帧的 kind（首个字节） */
static int64_t s_bin_t0_us;   /**< 本帧首片到达时刻（测"组装耗时"） */

/* 二进制消息的完整负载累积缓冲（PSRAM）：帧解码需要整段 JPEG，不能边收边丢。
 * 一帧动画实测 14 KB 上下，按 160 KB 分配防极端片源（200×261 的 JPEG 上限）。 */
#define NET_BIN_BUF_SIZE (160 * 1024)
static uint8_t *s_bin_buf;      /**< PSRAM，net_link_start() 分配 */
static uint32_t s_bin_written;  /**< 已拷进 s_bin_buf 的字节数 */
static bool s_bin_overflow;     /**< 本帧超缓冲上限，只计数不解码 */

/** 一帧二进制消息收完：统计 + 整帧交给解码器（定义在文件后部）。 */
static void bin_frame_done(void);

/**
 * 发一帧**文本**（JSON）消息。
 *
 * ⚠️ 这里**不能**用 `esp_transport_write()`：WS 层的 ws_write() 把数据帧固定
 * 编码成 `WS_OPCODE_BINARY | WS_FIN`，不管内容是不是 JSON。bridge 侧只把
 * **文本帧**当协议消息解析，于是现象是"WS 握手成功、hello 已发、但 bridge 一直
 * 报 hello_timeout"—— 排了很久才发现是帧类型错了。
 * 正确做法：`esp_transport_ws_send_raw()` 显式指定 opcode，并自己带上 FIN
 * （send_raw 不会替你补 FIN 位）。
 */
static bool ws_send_json(cJSON *root) {
    if (s_ws == NULL || root == NULL) {
        return false;
    }
    char *txt = cJSON_PrintUnformatted(root);
    if (txt == NULL) {
        return false;
    }
    const int len = (int)strlen(txt);
    const int sent = esp_transport_ws_send_raw(s_ws,
                                               WS_TRANSPORT_OPCODES_TEXT | WS_TRANSPORT_OPCODES_FIN,
                                               txt, len, 1000);
    if (sent != len) {
        ESP_LOGW(TAG, "发送失败（%d/%d）：%s", sent, len, esp_err_to_name(esp_transport_get_errno(s_ws)));
    }
    cJSON_free(txt);
    return sent == len;
}

static void send_hello(void) {
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return;
    }
    cJSON_AddStringToObject(root, "t", "hello");
    cJSON_AddStringToObject(root, "fw", "0.1.0");
    cJSON_AddNumberToObject(root, "w", HAL_DISPLAY_WIDTH);
    cJSON_AddNumberToObject(root, "h", HAL_DISPLAY_HEIGHT);
    cJSON *caps = cJSON_AddArrayToObject(root, "caps");
    if (caps != NULL) {
        cJSON_AddItemToArray(caps, cJSON_CreateString("frame"));
        cJSON_AddItemToArray(caps, cJSON_CreateString("pcm"));
        cJSON_AddItemToArray(caps, cJSON_CreateString("asr"));
    }
    if (ws_send_json(root)) {
        ESP_LOGI(TAG, "已发 hello");
    }
    cJSON_Delete(root);
}

static void send_ping(void) {
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return;
    }
    cJSON_AddStringToObject(root, "t", "ping");
    cJSON_AddNumberToObject(root, "ts", (double)dsh_hal_ticks_ms());
    ws_send_json(root);
    cJSON_Delete(root);
}

/** 处理一条下行文本消息。未知 `t` 必须忽略（协议 §3 前向兼容）。 */
static void handle_text(const char *json, int len) {
    cJSON *root = cJSON_ParseWithLength(json, (size_t)len);
    if (root == NULL) {
        ESP_LOGW(TAG, "JSON 解析失败（%d 字节）", len);
        return;
    }
    const cJSON *t = cJSON_GetObjectItemCaseSensitive(root, "t");
    if (!cJSON_IsString(t) || t->valuestring == NULL) {
        cJSON_Delete(root);
        return;
    }
    s_status.rx_text++;
    const char *type = t->valuestring;

    if (strcmp(type, "welcome") == 0) {
        const cJSON *srv = cJSON_GetObjectItemCaseSensitive(root, "srv");
        const cJSON *maxfps = cJSON_GetObjectItemCaseSensitive(root, "maxfps");
        s_status.state = NET_LINK_READY;
        s_status.ws_connected = true;
        ESP_LOGI(TAG, "welcome：srv=%s maxfps=%d —— 协议会话建立",
                 cJSON_IsString(srv) ? srv->valuestring : "?",
                 cJSON_IsNumber(maxfps) ? maxfps->valueint : -1);
        snprintf(s_status.last_msg, sizeof(s_status.last_msg), "welcome srv=%s",
                 cJSON_IsString(srv) ? srv->valuestring : "?");
        /* 新协议会话 = 新的推流：bridge 的 seq 从 1 重新计数，必须清掉旧会话的
         * seq 水位，否则解码器会把新帧全判成过期（见 frame_decode_reset 注释）。 */
        frame_decode_reset();
    } else if (strcmp(type, "state") == 0) {
        /* 投影结构（bridge/state-projector.mjs#projectState）：
         *   state.pet = { name, say, anim, sleep, work }
         *   state.net = { ok, rtt }；state.battery = null（板子没有电量计） */
        const cJSON *st = cJSON_GetObjectItemCaseSensitive(root, "state");
        const cJSON *pet = st ? cJSON_GetObjectItemCaseSensitive(st, "pet") : NULL;
        const cJSON *net = st ? cJSON_GetObjectItemCaseSensitive(st, "net") : NULL;

        if (pet != NULL) {
            const cJSON *name = cJSON_GetObjectItemCaseSensitive(pet, "name");
            const cJSON *say = cJSON_GetObjectItemCaseSensitive(pet, "say");
            const cJSON *anim = cJSON_GetObjectItemCaseSensitive(pet, "anim");
            const cJSON *work = cJSON_GetObjectItemCaseSensitive(pet, "work");
            const cJSON *sleep = cJSON_GetObjectItemCaseSensitive(pet, "sleep");

            if (cJSON_IsString(name)) {
                strncpy(s_status.pet_name, name->valuestring, sizeof(s_status.pet_name) - 1);
                s_status.pet_name[sizeof(s_status.pet_name) - 1] = '\0';
            }
            if (cJSON_IsString(anim)) {
                strncpy(s_status.pet_anim, anim->valuestring, sizeof(s_status.pet_anim) - 1);
                s_status.pet_anim[sizeof(s_status.pet_anim) - 1] = '\0';
            }
            s_status.sleeping = cJSON_IsTrue(sleep);
            if (cJSON_IsNumber(work)) {
                s_status.work = (int8_t)work->valueint;
            }
            /* 冷启动对齐：welcome 里的 state 带当前台词，直接上屏（协议 §2） */
            if (cJSON_IsString(say) && say->valuestring[0] != '\0') {
                push_say(say->valuestring);
            }
            ESP_LOGI(TAG, "state：pet=%s anim=%s work=%d sleep=%d net.ok=%d",
                     s_status.pet_name, s_status.pet_anim, (int)s_status.work, (int)s_status.sleeping,
                     (net && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(net, "ok"))) ? 1 : 0);
        } else {
            ESP_LOGW(TAG, "state 里没有 pet 段，结构可能变了");
        }
        snprintf(s_status.last_msg, sizeof(s_status.last_msg), "state %s/%s", s_status.pet_name,
                 s_status.pet_anim);
    } else if (strcmp(type, "say") == 0) {
        const cJSON *text = cJSON_GetObjectItemCaseSensitive(root, "text");
        if (cJSON_IsString(text)) {
            ESP_LOGI(TAG, "say：%s", text->valuestring);
            push_say(text->valuestring);
        }
    } else if (strcmp(type, "toast") == 0) {
        const cJSON *text = cJSON_GetObjectItemCaseSensitive(root, "text");
        if (cJSON_IsString(text)) {
            ESP_LOGI(TAG, "toast：%s", text->valuestring);
            push_say(text->valuestring);
        }
    } else if (strcmp(type, "anim") == 0) {
        const cJSON *name = cJSON_GetObjectItemCaseSensitive(root, "name");
        const cJSON *source = cJSON_GetObjectItemCaseSensitive(root, "source");
        ESP_LOGI(TAG, "anim：name=%s source=%s（M3 才会真正播）",
                 cJSON_IsString(name) ? name->valuestring : "?",
                 cJSON_IsString(source) ? source->valuestring : "?");
        snprintf(s_status.last_msg, sizeof(s_status.last_msg), "anim %s",
                 cJSON_IsString(name) ? name->valuestring : "?");
    } else if (strcmp(type, "pong") == 0) {
        /* 只用于刷新 s_last_rx_us，不用打印 */
    } else if (strcmp(type, "error") == 0) {
        const cJSON *code = cJSON_GetObjectItemCaseSensitive(root, "code");
        const cJSON *msg = cJSON_GetObjectItemCaseSensitive(root, "msg");
        ESP_LOGE(TAG, "bridge 报错：%s/%s",
                 cJSON_IsString(code) ? code->valuestring : "?",
                 cJSON_IsString(msg) ? msg->valuestring : "?");
    } else {
        ESP_LOGD(TAG, "忽略未知消息类型：%s", type);
    }

    cJSON_Delete(root);
}

/** 连接一次 WS 并跑会话循环，直到断开。返回时 s_ws 已释放。 */
static void ws_session_once(void) {
    esp_transport_handle_t tcp = esp_transport_tcp_init();
    if (tcp == NULL) {
        return;
    }
    s_ws = esp_transport_ws_init(tcp);
    if (s_ws == NULL) {
        esp_transport_destroy(tcp);
        return;
    }

    /* token 走 query（协议 §1）。路径必须在 connect 之前设好，握手时一起发。 */
    char path[80];
    snprintf(path, sizeof(path), "/?t=%s", DSH_BRIDGE_TOKEN);
    esp_transport_ws_set_path(s_ws, path);
    esp_transport_ws_set_user_agent(s_ws, "dsh-pet-esp32/0.1.0");

    s_status.state = NET_LINK_WS;
    snprintf(s_status.bridge, sizeof(s_status.bridge), "%s:%d", DSH_BRIDGE_HOST, DSH_BRIDGE_PORT);
    ESP_LOGI(TAG, "连接 bridge：ws://%s:%d", DSH_BRIDGE_HOST, DSH_BRIDGE_PORT);

    if (esp_transport_connect(s_ws, DSH_BRIDGE_HOST, DSH_BRIDGE_PORT, WS_CONNECT_TIMEOUT_MS) != 0) {
        const int err = esp_transport_get_errno(s_ws);
        ESP_LOGW(TAG, "WS 连接失败：%s", esp_err_to_name(err));
        s_status.reconnects++;
        esp_transport_destroy(s_ws);
        s_ws = NULL;
        return;
    }

    send_hello();
    s_last_rx_us = esp_timer_get_time();
    int64_t last_ping_us = 0;

    char buf[WS_BUF_SIZE];
    for (;;) {
        const int64_t now_us = esp_timer_get_time();

        /* 心跳 */
        if (now_us - last_ping_us > WS_PING_INTERVAL_MS * 1000) {
            send_ping();
            last_ping_us = now_us;
        }

        /* 半开连接：15s 没有任何下行就主动断（契约 §2） */
        if (now_us - s_last_rx_us > WS_DEAD_TIMEOUT_MS * 1000) {
            ESP_LOGW(TAG, "15s 无下行，判定半开连接，重连");
            break;
        }

        const int n = esp_transport_read(s_ws, buf, sizeof(buf), WS_READ_TIMEOUT_MS);
        if (n < 0) {
            ESP_LOGW(TAG, "读取失败：%s", esp_err_to_name(esp_transport_get_errno(s_ws)));
            break;
        }
        if (n == 0) {
            /* 可能是超时，也可能是 transport 内部消化掉的 PING/PONG 控制帧。
             * 所以这里**不能**当成断线；再看一下对端是否发了 close。 */
            if (esp_transport_ws_poll_connection_closed(s_ws, 0) == 1) {
                ESP_LOGW(TAG, "对端 close 握手，重连");
                break;
            }
            continue;
        }

        s_last_rx_us = esp_timer_get_time();
        const ws_transport_opcodes_t op = esp_transport_ws_get_read_opcode(s_ws);
        if (op == WS_TRANSPORT_OPCODES_TEXT || op == WS_TRANSPORT_OPCODES_CONT) {
            handle_text(buf, n);
        } else if (s_bin_left > 0) {
            /* 同一帧的后续分片。注意：一帧 157 KB 的动画帧会被 ws_read 拆成几十次
             * 返回，**只有第一个分片的 buf[0] 是 kind**。早期版本每次都当新帧处理，
             * 于是日志里出现 kind=0x9F/0xDC 这种"鬼帧"，帧率统计也全错。 */
            if (s_bin_buf != NULL && !s_bin_overflow &&
                s_bin_written + (uint32_t)n <= NET_BIN_BUF_SIZE) {
                memcpy(s_bin_buf + s_bin_written, buf, (size_t)n);
                s_bin_written += (uint32_t)n;
            } else {
                s_bin_overflow = true;
            }
            if ((uint32_t)n >= s_bin_left) {
                s_bin_left = 0;
                bin_frame_done();
            } else {
                s_bin_left -= (uint32_t)n;
            }
        } else if (op == WS_TRANSPORT_OPCODES_BINARY) {
            /* 二进制消息的第一片：读 kind，记下整帧长度并开始累积负载 */
            s_bin_kind = (uint8_t)buf[0];
            s_bin_t0_us = esp_timer_get_time();
            s_bin_total = (uint32_t)esp_transport_ws_get_read_payload_len(s_ws);
            s_bin_written = 0;
            s_bin_overflow = false;
            if (s_bin_buf != NULL && s_bin_total <= NET_BIN_BUF_SIZE) {
                const uint32_t copy = ((uint32_t)n < s_bin_total) ? (uint32_t)n : s_bin_total;
                memcpy(s_bin_buf, buf, copy);
                s_bin_written = copy;
            } else {
                s_bin_overflow = true;
                if (s_bin_buf != NULL) {
                    ESP_LOGW(TAG, "二进制帧 %" PRIu32 " B 超出缓冲（%d KB），本帧丢弃", s_bin_total,
                             NET_BIN_BUF_SIZE / 1024);
                }
            }
            s_bin_left = s_bin_total > (uint32_t)n ? s_bin_total - (uint32_t)n : 0;
            if (s_bin_left == 0) {
                bin_frame_done();
            }
        }
    }

    s_status.ws_connected = false;
    s_status.state = NET_LINK_WS;
    s_status.reconnects++;
    esp_transport_close(s_ws);
    esp_transport_destroy(s_ws);
    s_ws = NULL;
}

/*────────────────────────────────────────────────────────────────────────────
 * 任务
 *──────────────────────────────────────────────────────────────────────────*/

static void net_task(void *arg) {
    (void)arg;
    for (;;) {
        if (!s_wifi_got_ip) {
            s_status.state = NET_LINK_WIFI;
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }

        /* RSSI 每次重连前刷一次即可，不必高频查询 */
        wifi_ap_record_t ap = {0};
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            s_status.rssi = ap.rssi;
        }

        ws_session_once();
        vTaskDelay(pdMS_TO_TICKS(2000)); /* 退避，别把 bridge 打爆 */
    }
}

/**
 * 回 `frame_ack`：bridge 的推流泵是 **ack 驱动**的 —— 不回 ack 它只推第一帧，
 * 之后一直等，实测 10 秒只来 5 帧（全是超时兜底）。
 *
 * `decode_ms` 取上一帧的实测解码耗时：本帧刚提交、还没解完，用上一帧的值对
 * bridge 的自适应 fps 已经足够准。**不能**等解码完成再 ack，否则解码耗时
 * 会直接叠加到推流节奏上。
 */
static void send_frame_ack(uint32_t seq)
{
    frame_decode_stats_t fs = {0};
    frame_decode_get_stats(&fs);
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return;
    }
    cJSON_AddStringToObject(root, "t", "frame_ack");
    cJSON_AddNumberToObject(root, "seq", (double)seq);
    cJSON_AddNumberToObject(root, "decode_ms", (double)fs.last_ms);
    ws_send_json(root);
    cJSON_Delete(root);
}

/** 一帧二进制消息收完：统计 + 整帧交给解码器（单槽，最新覆盖）。 */
static void bin_frame_done(void){
    s_status.rx_frames++;
    s_status.frame_bytes += s_bin_total;

    if (s_bin_kind != FRAME_KIND_ANIM) {
        ESP_LOGW(TAG, "帧 kind=0x%02X（期望 0x01），协议解析可能错位", s_bin_kind);
        return;
    }
    if (!s_bin_overflow && s_bin_written == s_bin_total) {
        /* seq 在负载头偏移 1（小端，见 docs/frame-format.md §4） */
        uint32_t seq = 0;
        if (s_bin_written >= FRAME_HEADER_LEN) {
            memcpy(&seq, s_bin_buf + 1, sizeof(seq));
        }
        frame_decode_submit(s_bin_buf, s_bin_written);
        /* 必须 ack：推流泵靠它发下一帧 */
        const int64_t ack_t0 = esp_timer_get_time();
        send_frame_ack(seq);
        const uint32_t ack_ms = (uint32_t)((esp_timer_get_time() - ack_t0) / 1000);
        s_status.last_ack_ms = ack_ms;
    }

    /* 两个耗时分开测，才能分清"网络慢"还是"解码慢"：
     *   组装 = 首片到整帧收齐（受 WiFi 下行速率/重传影响）
     *   ack  = 发 ack 本身阻塞多久（写 socket 到 transport 返回） */
    const uint32_t asm_ms = s_bin_t0_us != 0 ? (uint32_t)((esp_timer_get_time() - s_bin_t0_us) / 1000) : 0;
    if (s_status.rx_frames <= 3 || (s_status.rx_frames % 100) == 0) {
        ESP_LOGI(TAG, "动画帧 #%" PRIu32 " %" PRIu32 " 字节 组装=%" PRIu32 "ms（累计 %" PRIu32 " B）",
                 s_status.rx_frames, s_bin_total, asm_ms, s_status.frame_bytes);
        snprintf(s_status.last_msg, sizeof(s_status.last_msg), "frame %" PRIu32 " B", s_bin_total);
    }
}

esp_err_t net_link_start(void) {
    if (s_started) {
        return ESP_OK;
    }
#if !DSH_NET_CREDS_PRESENT
    ESP_LOGW(TAG, "没有 wifi_credentials.h —— 网络功能关闭。");
    ESP_LOGW(TAG, "  复制 net/wifi_credentials.h.example 为 net/wifi_credentials.h 并填好，");
    ESP_LOGW(TAG, "  内容见 README「配网」一节。屏幕其余功能不受影响。");
    return ESP_ERR_NOT_FOUND;
#else
    memset(&s_status, 0, sizeof(s_status));
    s_status.state = NET_LINK_WIFI;
    snprintf(s_status.bridge, sizeof(s_status.bridge), "%s:%d", DSH_BRIDGE_HOST, DSH_BRIDGE_PORT);

    /* 帧负载缓冲：断了可以重连，但缓冲只分配一次 */
    if (s_bin_buf == NULL) {
        s_bin_buf = heap_caps_malloc(NET_BIN_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_bin_buf == NULL) {
            ESP_LOGE(TAG, "帧负载缓冲分配失败（%d KB PSRAM）", NET_BIN_BUF_SIZE / 1024);
            return ESP_ERR_NO_MEM;
        }
    }

    const esp_err_t err = wifi_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "WiFi 启动失败：%s", esp_err_to_name(err));
        return err;
    }

    if (xTaskCreatePinnedToCore(net_task, "net", NET_TASK_STACK, NULL, NET_TASK_PRIO, NULL,
                                NET_TASK_CORE) != pdPASS) {
        ESP_LOGE(TAG, "net_task 创建失败");
        return ESP_ERR_NO_MEM;
    }
    s_started = true;
    ESP_LOGI(TAG, "网络任务已启动（Core%d, prio %d, 栈 %d）", NET_TASK_CORE, NET_TASK_PRIO,
             NET_TASK_STACK);
    return ESP_OK;
#endif
}
