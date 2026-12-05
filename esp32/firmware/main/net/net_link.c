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
#include "hal/hal.h"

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

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        ESP_LOGI(TAG, "WiFi 已启动，开始连接 \"%s\"", DSH_WIFI_SSID);
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *d = (const wifi_event_sta_disconnected_t *)data;
        s_wifi_got_ip = false;
        s_status.wifi_connected = false;
        s_status.ws_connected = false;
        s_status.state = NET_LINK_WIFI;
        s_status.rssi = 0;
        /* reason=15/204 等常见于密码错/找不到 AP，直接打出来，省得抓包 */
        ESP_LOGW(TAG, "WiFi 断开（reason=%d），%d ms 后重连", d ? d->reason : -1, WIFI_RETRY_MS);
        vTaskDelay(pdMS_TO_TICKS(WIFI_RETRY_MS));
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *e = (const ip_event_got_ip_t *)data;
        snprintf(s_status.ip, sizeof(s_status.ip), IPSTR, IP2STR(&e->ip_info.ip));
        s_wifi_got_ip = true;
        s_status.wifi_connected = true;
        s_status.state = NET_LINK_WS;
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
    /* 阈值设 WPA2：既能连 WPA2 也能连 WPA3，但拒绝开放/WEP 网络 */
    cfg.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    cfg.sta.pmf_cfg.capable = true;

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
            if ((uint32_t)n >= s_bin_left) {
                s_bin_left = 0;
                s_status.rx_frames++;
                s_status.frame_bytes += s_bin_total;
                if (s_bin_kind != 0x01) {
                    ESP_LOGW(TAG, "帧 kind=0x%02X（期望 0x01），协议解析可能错位", s_bin_kind);
                }
                if (s_status.rx_frames <= 3 || (s_status.rx_frames % 100) == 0) {
                    ESP_LOGI(TAG, "动画帧 #%" PRIu32 " %" PRIu32 " 字节（累计 %" PRIu32 " B）",
                             s_status.rx_frames, s_bin_total, s_status.frame_bytes);
                    snprintf(s_status.last_msg, sizeof(s_status.last_msg), "frame %" PRIu32 " B",
                             s_bin_total);
                }
            } else {
                s_bin_left -= (uint32_t)n;
            }
        } else if (op == WS_TRANSPORT_OPCODES_BINARY) {
            /* 二进制消息的第一片：读 kind，记下整帧长度，之后只做扣减 */
            s_bin_kind = (uint8_t)buf[0];
            s_bin_total = (uint32_t)esp_transport_ws_get_read_payload_len(s_ws);
            s_bin_left = s_bin_total > (uint32_t)n ? s_bin_total - (uint32_t)n : 0;
            if (s_bin_left == 0) {
                s_status.rx_frames++;
                s_status.frame_bytes += s_bin_total;
                if (s_status.rx_frames <= 3 || (s_status.rx_frames % 100) == 0) {
                    ESP_LOGI(TAG, "动画帧 #%" PRIu32 " %" PRIu32 " 字节 kind=0x%02X（累计 %" PRIu32 " B）",
                             s_status.rx_frames, s_bin_total, s_bin_kind, s_status.frame_bytes);
                }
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
