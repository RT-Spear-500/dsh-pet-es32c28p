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
#include "esp_random.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_mac.h"
#include "hal/hal.h"
#include "hal/hal_esp32.h" /* dsh_hal_esp32_set_unix_ms：bridge welcome 校时 */
#include "assets/local_assets.h"
#include "assets/local_play.h"
#include "audio/audio_out.h"
#include "frame/frame_decode.h"

/* 网络配置（WiFi 凭据 + bridge 地址/token）来自运行时配网模块：NVS 优先、
 * 出厂默认（net/wifi_credentials.h）兜底。见 settings/net_config.h。 */
#include "settings/net_config.h"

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

/* 发射功率退避梯：认证反复失败就往下退一档。
 * 实测链路吞吐与发射功率**无关**（21 dBm 与 8.5 dBm 的 ack 往返都是 ~90 ms），
 * 所以"功率低一点"不会牺牲帧率，但能显著提高关联成功率 —— 这台板子在 USB 供电下
 * 高功率发射会让 AP 收不到认证帧（reason=2）。 */
static int s_tx_dbm4 = DSH_WIFI_MAX_TX_DBM4;

/** 设置页请求的 WiFi 省电开关（默认关；WiFi 启动时应用）。 */
static bool s_want_wifi_ps;
/** esp_wifi_start() 是否已成功（运行期才能 set_ps）。 */
static bool s_wifi_started;

static void wifi_lower_tx_power(void)
{
    if (s_tx_dbm4 <= 34) {
        return;
    }
    s_tx_dbm4 = (s_tx_dbm4 > 52) ? 52 : 34;
    const esp_err_t err = esp_wifi_set_max_tx_power(s_tx_dbm4);
    ESP_LOGW(TAG, "认证反复失败 → 发射功率降到 %d dBm（%s）；链路吞吐与功率无关，稳定优先",
             s_tx_dbm4 / 4, esp_err_to_name(err));
}

/* 认证反复失败时的自我修复手段（定义在 wifi_start 之前，这里先声明：
 * 断开事件处理器在文件靠前的位置就要用它们）。 */
static void wifi_lower_tx_power(void);
static void wifi_maybe_rotate_mac(void);

static volatile bool s_started;
static volatile bool s_wifi_got_ip;
/** 时钟待机：请求 net_task 收尾、停 WiFi（退出待机走重启，不需要恢复网络）。 */
static volatile bool s_suspend_req;
static volatile bool s_net_parked;

/** 供 UI 取用的一条待显示台词（由 `say` / `state.pet.say` 写入，UI 取走后清空）。 */
static portMUX_TYPE s_say_lock = portMUX_INITIALIZER_UNLOCKED;
static char s_say_buf[NET_SAY_MAX];
static volatile bool s_say_pending;
static volatile uint32_t s_say_hold_ms; /**< 这条台词自带的展示时长（0 = bridge 没给） */
/** 邮箱里这条台词是否来自 state.pet.say（只有它该被"say 变 null"收起）。 */
static bool s_say_from_state;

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

void net_link_set_wifi_ps(bool enable)
{
    s_want_wifi_ps = enable;
    if (!s_wifi_started) {
        ESP_LOGI(TAG, "WiFi 省电请求：%s（WiFi 尚未启动，启动后生效）", enable ? "开" : "关");
        return;
    }
    const wifi_ps_type_t want = enable ? WIFI_PS_MIN_MODEM : WIFI_PS_NONE;
    const esp_err_t err = esp_wifi_set_ps(want);
    wifi_ps_type_t got = WIFI_PS_NONE;
    esp_wifi_get_ps(&got);
    s_status.ps_mode = (int8_t)got;
    ESP_LOGI(TAG, "WiFi 省电 → %s（set_ps=%s，回读 ps=%d；推流/心跳 RTT 会受影响）",
             enable ? "开" : "关", esp_err_to_name(err), (int)got);
}

bool net_link_wifi_ps_enabled(void) { return s_want_wifi_ps; }

void net_link_get_status(net_link_status_t *out) {
    if (out == NULL) {
        return;
    }
    *out = s_status; /* 结构体小且无指针，允许轻微撕裂；UI 只用它显示文字 */
}

bool net_link_take_say(char *buf, size_t len, uint32_t *hold_ms) {
    if (buf == NULL || len == 0 || !s_say_pending) {
        return false;
    }
    taskENTER_CRITICAL(&s_say_lock);
    const bool had = s_say_pending;
    if (had) {
        strncpy(buf, s_say_buf, len - 1);
        buf[len - 1] = '\0';
        if (hold_ms != NULL) {
            *hold_ms = s_say_hold_ms;
        }
        s_say_hold_ms = 0;
        s_say_pending = false;
    }
    taskEXIT_CRITICAL(&s_say_lock);
    return had;
}

static char s_last_say[NET_SAY_MAX]; /**< 上一次推给 UI 的台词（去重用；空 = 当前没有气泡） */

/**
 * 通知 UI「收起气泡」。
 *
 * bridge 侧的 `say` 叶子只是"最近说过什么"，它不会自己过期；bridge 会按台词的
 * `duration`（缺省 10 s）在投影里把 `say` 置空。设备要认这个空值，否则最后一句
 * 会永远挂在气泡里 —— 也就是"空闲时对话框一直被占用"。
 */
static void push_say_clear(void) {
    if (s_last_say[0] == '\0') {
        return; /* 本来就是空的：不用打扰 UI */
    }
    s_last_say[0] = '\0';
    s_say_from_state = false;
    taskENTER_CRITICAL(&s_say_lock);
    s_say_buf[0] = '\0';
    s_say_hold_ms = 0;
    s_say_pending = true;
    taskEXIT_CRITICAL(&s_say_lock);
    strncpy(s_status.last_msg, "say-clear", sizeof(s_status.last_msg) - 1);
}

/**
 * 把一条网络台词放进 UI 邮箱。
 *
 * @param hold_ms    这条台词的展示时长（毫秒，0 = bridge 没给，由 UI 兜底超时）。
 * @param from_state true = 来自 `state.pet.say`（受 bridge 到期收敛控制）；
 *                   false = toast / say 独立消息 / 调试注入（只由自己的时长收）。
 *
 * 【为什么区分来源】bridge 的 state 每拍都带 `say` 叶子。如果 toast 上屏后紧接着
 * 来了一个 `say=null` 的 state，把 toast 当成"bridge 说该收了"就会把用户还没读完的
 * 提示秒收掉。所以空 say 只收**state 自己上屏的**那一句。
 */
static void push_say_hold(const char *text, uint32_t hold_ms, bool from_state) {
    if (text == NULL || text[0] == '\0') {
        push_say_clear();
        return;
    }
    /* **去重**：bridge 的 /state 长轮询每次都会把 pet.say 一起带下来，
     * 不去重的话同一句话每 2 s 被"重新说一遍"—— 表现是气泡里的打字机
     * 动画反复从头播、界面像卡住一直在刷新。*/
    if (strcmp(s_last_say, text) == 0 && s_say_pending == false) {
        return;
    }
    snprintf(s_last_say, sizeof(s_last_say), "%s", text);
    taskENTER_CRITICAL(&s_say_lock);
    strncpy(s_say_buf, text, sizeof(s_say_buf) - 1);
    s_say_buf[sizeof(s_say_buf) - 1] = '\0';
    s_say_hold_ms = hold_ms;
    s_say_pending = true;
    taskEXIT_CRITICAL(&s_say_lock);
    s_say_from_state = from_state;
    strncpy(s_status.last_msg, "say", sizeof(s_status.last_msg) - 1);
}

/* state 每拍重发同一句 say 的去重：说出口的"刚刚那帧 state"才算上屏。 */
static char s_state_say[192];
/* say 叶子 counter 是毫秒级大数（~1.8e12），32 位 int 会饱和成 INT_MAX，
 * 导致"同一句"判断失效 —— 必须用 double 比。 */
static double s_state_say_counter = -1;

/**
 * @param hold_ms 这条 say 的展示时长（bridge 投影的 `sayDurMs`；0 = 没给）。
 *
 * 【第 28 批：为什么"空台词"必须放在 counter 去重之前】
 * bridge 的到期收敛（state-projector 的 `project()`）只把投影里的 `say` 置空，
 * **不会改 say 叶子的 counter** —— 所以下发的 `sayCounter` 仍等于上一句。旧实现
 * 先按 counter 相等 `return`，收起信号被整段吞掉，气泡就永远停在最后一句。
 * 现在空台词**先于去重**处理，且只认 state 自己上屏的那句（见 s_say_from_state），
 * 不会误收 toast/独立 say。
 */
static void apply_state_say(const cJSON *say, const cJSON *counter, uint32_t hold_ms) {
    const bool has_counter = (counter != NULL && cJSON_IsNumber(counter));
    const double c = has_counter ? counter->valuedouble : -1;
    const bool has_text = cJSON_IsString(say) && say->valuestring[0] != '\0';

    if (!has_text) {
        if (has_counter) {
            s_state_say_counter = c;
        }
        s_state_say[0] = '\0';
        /* 只收 state 自己上屏的那句：toast/独立 say 有自己的时长，不能被
         * "恰好这拍 state 里 say 是 null"误收掉。 */
        if (s_say_from_state) {
            push_say_clear();
        }
        return;
    }

    if (has_counter) {
        if (c == s_state_say_counter) {
            return; /* 同一句，state 只是被动画变化带着重推 */
        }
        s_state_say_counter = c;
    } else if (strcmp(s_state_say, say->valuestring) == 0) {
        return; /* 没有 counter 时的退路：文本相同就不重复上屏 */
    }
    strncpy(s_state_say, say->valuestring, sizeof(s_state_say) - 1);
    s_state_say[sizeof(s_state_say) - 1] = '\0';
    push_say_hold(say->valuestring, hold_ms, true);
}

void net_link_debug_inject_say(const char *text, uint32_t hold_ms) {
    push_say_hold(text, hold_ms, false);
    ESP_LOGI(TAG, "[debug] 注入网络台词：%s（hold=%u ms）", (text != NULL) ? text : "",
             (unsigned)hold_ms);
}

/*────────────────────────────────────────────────────────────────────────────
 * M5：语音事件队列 / 上行录音环 / 派活请求
 *
 * 三类东西都是"生产者 ≠ 消费者"的跨任务通信：
 *   语音事件：net_task → LVGL 任务（UI 只能由 LVGL 任务碰）
 *   上行录音：录音任务 → net_task（socket 只能由 net_task 碰）
 *   派活请求：LVGL 任务 → net_task
 * 全部用临界区保护的小队列/小缓冲，不引入额外任务和信号量。
 *──────────────────────────────────────────────────────────────────────────*/

/* 队列深度 4：UI 每拍就取一次，实际很少超过 2 条；而每条要能装下 100 码点的
 * 派活结果摘要（见 net_voice_event_t.text），槽位变大后深度降一档省 RAM。 */
#define VOICE_EVT_QUEUE 4
static portMUX_TYPE s_voice_lock = portMUX_INITIALIZER_UNLOCKED;
static net_voice_event_t s_voice_q[VOICE_EVT_QUEUE];
static int s_voice_head;
static int s_voice_count;

/** 语音事件入队（net_task 调用）。满了丢最旧的：UI 要的是"最新状态"。 */
static void push_voice_event(net_voice_event_type_t type, net_task_phase_t phase, const char *text) {
    taskENTER_CRITICAL(&s_voice_lock);
    if (s_voice_count == VOICE_EVT_QUEUE) {
        s_voice_head = (s_voice_head + 1) % VOICE_EVT_QUEUE;
        s_voice_count--;
    }
    const int slot = (s_voice_head + s_voice_count) % VOICE_EVT_QUEUE;
    s_voice_q[slot].type = type;
    s_voice_q[slot].phase = phase;
    const char *src = (text != NULL) ? text : "";
    const size_t src_len = strlen(src);
    strncpy(s_voice_q[slot].text, src, sizeof(s_voice_q[slot].text) - 1);
    s_voice_q[slot].text[sizeof(s_voice_q[slot].text) - 1] = '\0';
    s_voice_count++;
    taskEXIT_CRITICAL(&s_voice_lock);
    /* 截断必须留痕：这条链路原来悄悄把长回复砍短，"文字比语音短"只能靠肉眼发现。
     * 现在一旦真的超长（不该发生，见 net_voice_event_t.text 的容量说明）就报一条。 */
    if (src_len >= sizeof(s_voice_q[slot].text)) {
        ESP_LOGW(TAG, "语音事件文本被截断：%u B → %u B", (unsigned)src_len,
                 (unsigned)(sizeof(s_voice_q[slot].text) - 1));
    }
}

bool net_link_take_voice_event(net_voice_event_t *out) {
    if (out == NULL) {
        return false;
    }
    bool had = false;
    taskENTER_CRITICAL(&s_voice_lock);
    if (s_voice_count > 0) {
        *out = s_voice_q[s_voice_head];
        s_voice_head = (s_voice_head + 1) % VOICE_EVT_QUEUE;
        s_voice_count--;
        had = true;
    }
    taskEXIT_CRITICAL(&s_voice_lock);
    return had;
}

/* 调试注入：串口 `asr` 命令走这里，事件与 bridge 下行完全同一条队列，
 * 这样验收脚本能在"不说话"的前提下回归确认条的三个动作。 */
bool net_link_debug_asr_text(const char *text) {
    if (text == NULL || text[0] == '\0') {
        return false;
    }
    ESP_LOGW(TAG, "调试注入 ASR 文本：%s", text);
    push_voice_event(NET_VOICE_ASR_TEXT, NET_TASK_NEED_CONFIRM, text);
    return true;
}

/* 上行录音环：16 kHz / mono / int16 = 32 KB/s。
 *
 * 原来 8 KB（256 ms）放内部 RAM：一次 200 ms 预录补发加上 net 任务最长 250 ms 的
 * 读等待就超过容量；环满时丢最旧采样 = 把一句话的开头丢掉（实测真实唤醒 3~4 s
 * 的录音只有 ~1.1 s 到 bridge，ASR 只拿到句尾，或者看起来像"等几秒才开始录音"）。
 * 现在改放 PSRAM 的 128 KB（4.096 s），能吸收 WiFi/TCP 的秒级抖动；net_link_start()
 * 分配一次。读写仍走 s_tx_lock（和 wake_word 的 PSRAM 共享环用法一致）。 */
#define AUDIO_TX_RING_BYTES (128 * 1024)
#define AUDIO_TX_RING_SAMPLES (AUDIO_TX_RING_BYTES / sizeof(int16_t))
static int16_t *s_tx_ring; /**< PSRAM，net_link_start() 分配 */
static portMUX_TYPE s_tx_lock = portMUX_INITIALIZER_UNLOCKED;
static size_t s_tx_head;   /**< 读位置（采样） */
static size_t s_tx_count;  /**< 已有采样数 */
static bool s_tx_commit_pending;
static uint32_t s_tx_dur_ms;
static bool s_tx_active;          /**< 本句还在录/还没发出 commit：net 任务用短读超时及时排水 */
static uint32_t s_tx_drop_samples; /**< 本句环满丢弃的采样数（诊断用） */
/** 录音序号：每次开始录音 +1；asr_text/asr_failed 带着它回来，丢掉迟到的旧结果。 */
static uint32_t s_tx_utt_next;
/** 当前期待结果的序号（0 = 不期待任何结果；新一句开始或已收到结果后清 0）。 */
static uint32_t s_tx_utt;
/** 当前录音会话的序号（0 = 没有进行中的会话）；commit/cancel 都带它。 */
static uint32_t s_tx_session_utt;
/** 待发给 bridge 的会话控制消息：先 cancel 再 begin，保证顺序。 */
static bool s_tx_begin_pending;
static bool s_tx_cancel_pending;
static uint32_t s_tx_cancel_utt;

bool net_link_audio_push(const int16_t *samples, size_t count) {
    if (samples == NULL || count == 0) {
        return false;
    }
    bool ok = true;
    taskENTER_CRITICAL(&s_tx_lock);
    if (s_tx_ring == NULL) {
        taskEXIT_CRITICAL(&s_tx_lock);
        return false;
    }
    for (size_t i = 0; i < count; i++) {
        if (s_tx_count == AUDIO_TX_RING_SAMPLES) {
            /* 环满：丢最旧的采样（保证"最新的声音"能进去，ASR 更关心近处）。 */
            s_tx_head = (s_tx_head + 1) % AUDIO_TX_RING_SAMPLES;
            s_tx_count--;
            s_tx_drop_samples++;
            ok = false;
        }
        s_tx_ring[(s_tx_head + s_tx_count) % AUDIO_TX_RING_SAMPLES] = samples[i];
        s_tx_count++;
    }
    taskEXIT_CRITICAL(&s_tx_lock);
    return ok;
}

size_t net_link_audio_pending(void) {
    taskENTER_CRITICAL(&s_tx_lock);
    const size_t n = s_tx_count;
    taskEXIT_CRITICAL(&s_tx_lock);
    return n;
}

bool net_link_audio_commit(uint32_t dur_ms) {
    uint32_t utt;
    taskENTER_CRITICAL(&s_tx_lock);
    s_tx_commit_pending = true;
    s_tx_dur_ms = dur_ms;
    utt = s_tx_session_utt;
    if (utt == 0) {
        /* 兜底：正常路径 begin 已经分配过序号，这里兼容没调 begin 的旧调用。 */
        utt = ++s_tx_utt_next;
        s_tx_session_utt = utt;
    }
    s_tx_utt = utt;
    taskEXIT_CRITICAL(&s_tx_lock);
    ESP_LOGI(TAG, "提交录音：dur=%" PRIu32 " ms，utt=%" PRIu32, dur_ms, utt);
    return s_status.ws_connected;
}

void net_link_audio_begin(void) {
    bool dropped_commit;
    size_t dropped_samples;
    uint32_t utt;
    taskENTER_CRITICAL(&s_tx_lock);
    dropped_commit = s_tx_commit_pending;
    dropped_samples = s_tx_count;
    /* 新一句开始：本地没发完的旧采样/commit 一律清掉；不管旧句是没提交、提交了
     * 没发完还是被放弃，新序号都会让 bridge 重置它的录音器（asr_begin）。 */
    s_tx_commit_pending = false;
    s_tx_dur_ms = 0;
    s_tx_head = 0;
    s_tx_count = 0;
    s_tx_drop_samples = 0;
    s_tx_active = true;
    utt = ++s_tx_utt_next;
    s_tx_session_utt = utt;
    s_tx_utt = utt; /* 从这一拍起只接受新句子的结果，旧 utt 全部丢弃 */
    s_tx_begin_pending = true;
    taskEXIT_CRITICAL(&s_tx_lock);
    if (dropped_commit || dropped_samples > 0) {
        ESP_LOGW(TAG, "上一句录音未发完（%u 采样%s）已被新会话取代",
                 (unsigned)dropped_samples, dropped_commit ? "，commit 未发" : "");
    }
    ESP_LOGI(TAG, "开始录音会话：utt=%" PRIu32, utt);
}

void net_link_audio_abort(void) {
    uint32_t utt;
    size_t dropped_samples;
    taskENTER_CRITICAL(&s_tx_lock);
    utt = s_tx_session_utt;
    dropped_samples = s_tx_count;
    s_tx_commit_pending = false;
    s_tx_dur_ms = 0;
    s_tx_head = 0;
    s_tx_count = 0;
    s_tx_drop_samples = 0;
    s_tx_active = false;
    s_tx_session_utt = 0;
    s_tx_utt = 0;
    if (utt != 0) {
        /* begin 可能还在路上：直接换成 cancel 也行——bridge 收到它同样会清掉录音器。
         * 如果 begin 已经发出，cancel 负责作废 bridge 手里那一句和在途结果。 */
        s_tx_begin_pending = false;
        s_tx_cancel_pending = true;
        s_tx_cancel_utt = utt;
    }
    taskEXIT_CRITICAL(&s_tx_lock);
    if (utt != 0) {
        ESP_LOGI(TAG, "取消录音会话：utt=%" PRIu32 "（丢弃未发送 %u 采样）", utt,
                 (unsigned)dropped_samples);
    }
}

/* 派活请求：只留最新一条（连点两次派活没有意义）。 */
static portMUX_TYPE s_dispatch_lock = portMUX_INITIALIZER_UNLOCKED;
static char s_dispatch_task[128];
static bool s_dispatch_pending;
static bool s_dispatch_confirm;

bool net_link_send_dispatch(const char *task, bool confirm) {
    if (task == NULL || task[0] == '\0' || !s_status.ws_connected) {
        return false;
    }
    taskENTER_CRITICAL(&s_dispatch_lock);
    strncpy(s_dispatch_task, task, sizeof(s_dispatch_task) - 1);
    s_dispatch_task[sizeof(s_dispatch_task) - 1] = '\0';
    s_dispatch_confirm = confirm;
    s_dispatch_pending = true;
    taskEXIT_CRITICAL(&s_dispatch_lock);
    return true;
}

/*────────────────────────────────────────────────────────────────────────────
 * WiFi
 *──────────────────────────────────────────────────────────────────────────*/

/** 有界字符串拷贝（目标按字节缓冲，类似 strlcpy；避免 -Werror=stringop-truncation）。 */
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
    const net_config_t *nc = net_config_get();
    wifi_scan_config_t scan = {0};
    scan.ssid = (uint8_t *)(uintptr_t)nc->ssid; /* 只扫目标 SSID，快（API 签名非 const） */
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
        ESP_LOGW(TAG, "诊断扫描没找到 \"%s\" —— SSID 拼错？AP 没开？", nc->ssid);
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
    if (s_suspend_req) {
        return; /* 时钟待机主动停 WiFi：不再重连/上报状态 */
    }
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        /* 【必须在 esp_wifi_connect() 之前】把省电模式关掉。
         *
         * 默认是 WIFI_PS_MIN_MODEM：站点每个 beacon 周期（~100 ms）才醒一次看有没有
         * 缓存的下行帧。对"每帧等 ack"的推流是致命的 —— 实测 ping RTT 17~247 ms、
         * ack 往返 ~180 ms，bridge 的 ack 驱动泵只能跑到 **3~5 fps**，而板子侧
         * 组装只要 9 ms、ack 只要 2 ms、解码 27 ms（数据都在串口日志里）。
         * 这个坑最坏的地方是：**看起来像板子算力不够**，实际是省电模式。
         * 关掉后 RTT 应当回到个位数毫秒。 */
        /* 默认关省电；设置页选了"WiFi 省电"才用 MIN_MODEM（设置值在 wifi_start 前已记下）。 */
        const wifi_ps_type_t want_ps = s_want_wifi_ps ? WIFI_PS_MIN_MODEM : WIFI_PS_NONE;
        ESP_ERROR_CHECK(esp_wifi_set_ps(want_ps));
        /* 发射功率：默认 8.5 dBm（34）。**实测功率与吞吐无关** —— 21 dBm 和
         * 8.5 dBm 的 ack 往返都是 ~90 ms（6 KB 一帧 ≈ 500 kbps），说明瓶颈在
         * AP 的调度/空口，不是本机 ACK 太弱。反过来高功率会让这块板子
         * 在 USB 供电下认证失败（AP 收不到 auth 帧，reason=2），所以稳定优先。
         * 换到独立供电的 USB 口后可以调大 DSH_WIFI_MAX_TX_DBM4 再看。 */
        ESP_ERROR_CHECK(esp_wifi_set_max_tx_power(s_tx_dbm4));
        /* 回读确认生效（API 返回 OK 不代表真生效，实测踩过一次静默失败）。 */
        wifi_ps_type_t ps = WIFI_PS_MIN_MODEM;
        int8_t tx_dbm4 = 0;
        esp_wifi_get_ps(&ps);
        esp_wifi_get_max_tx_power(&tx_dbm4);
        s_status.ps_mode = (int8_t)ps;
        s_status.tx_dbm = (int8_t)(tx_dbm4 / 4);
        s_wifi_started = true;
        ESP_LOGI(TAG, "WiFi 已启动（省电=%s，TX %d dBm），开始连接 \"%s\"",
                 ps == WIFI_PS_NONE ? "关" : (ps == WIFI_PS_MIN_MODEM ? "最小调制" : "最大调制"),
                 (int)tx_dbm4 / 4, net_config_get()->ssid);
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
        /* 认证类失败（2=AUTH_EXPIRE, 15=4WAY_HANDSHAKE_TIMEOUT, 205=CONNECTION_FAIL）
         * 说明"AP 根本不肯回应我们"，两类对策都用上：
         *   1) 降发射功率 —— 高功率在本板 USB 供电下会让认证帧发不出去；
         *   2) 换 STA MAC —— 手机热点会把反复失败过的 MAC 临时拉黑。
         * 注意顺序：换 MAC 会把失败计数清零，所以要在算退避之前做。 */
        if (d != NULL && (d->reason == 2 || d->reason == 15 || d->reason == 205)) {
            wifi_lower_tx_power();
            wifi_maybe_rotate_mac();
        }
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



/* ── STA MAC 管理 ────────────────────────────────────────────────────────────
 * 为什么要能换 MAC：**手机热点会把反复认证失败的 MAC 临时拉黑**。现象极具迷惑性 ——
 * 扫描一切正常（RSSI -23、authmode 正常），但每次都停在 `auth -> init (0x200)`
 * （reason=2 AUTH_EXPIRE），换一个 MAC 立刻就能连上。家用路由偶尔也这样
 * （失败的关联记录被短时间缓存）。
 *
 * 策略：
 *   - 默认用 eFuse 里的出厂 MAC（稳定、便于在路由器列表里识别）；
 *   - 认证连续失败到阈值就生成"本地管理地址"（LAA，第一字节置 0x02，后 3 字节随机），
 *     存进 NVS，以后一直用它；再失败再换。这样设备在热点侧永远是"新设备"。
 * 隐私角度这也是手机/笔记本的默认做法（私有 MAC）。
 * ─────────────────────────────────────────────────────────────────────────── */
#define MAC_NVS_NS "dshnet"
#define MAC_NVS_KEY "sta_mac"
#define MAC_ROTATE_AFTER_FAILS 4

static bool s_mac_rotated;

static void log_mac(const char *why, const uint8_t *mac)
{
    ESP_LOGW(TAG, "%s：%02X:%02X:%02X:%02X:%02X:%02X", why, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

/**
 * 应用 STA MAC。
 * @param rotate true = 生成新的本地管理 MAC 并写 NVS；false = 优先用 NVS 里存的，没有就用出厂 MAC
 */
static void wifi_apply_sta_mac(bool rotate)
{
    uint8_t mac[6] = {0};
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) != ESP_OK) {
        return;
    }
    uint8_t stored[6] = {0};
    size_t len = sizeof(stored);
    nvs_handle_t h;
    bool have_stored = false;
    if (nvs_open(MAC_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        have_stored = (nvs_get_blob(h, MAC_NVS_KEY, stored, &len) == ESP_OK && len == sizeof(stored));
        nvs_close(h);
    }

    if (rotate || have_stored) {
        if (rotate) {
            /* 保留高 3 字节 OUI、第一字节标"本地管理"、后 3 字节随机 */
            const uint32_t rnd = esp_random();
            mac[0] |= 0x02;
            mac[3] = (uint8_t)(rnd >> 16);
            mac[4] = (uint8_t)(rnd >> 8);
            mac[5] = (uint8_t)rnd;
            if (nvs_open(MAC_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
                nvs_set_blob(h, MAC_NVS_KEY, mac, sizeof(mac));
                nvs_commit(h);
                nvs_close(h);
            }
            log_mac("认证反复失败 → 换用新的 STA MAC（已存 NVS，重启沿用）", mac);
        } else {
            memcpy(mac, stored, sizeof(mac));
            log_mac("沿用 NVS 里保存的 STA MAC", mac);
        }
        s_mac_rotated = true;
    }

    const esp_err_t err = esp_wifi_set_mac(WIFI_IF_STA, mac);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "设置 STA MAC 失败：%s（继续用出厂 MAC）", esp_err_to_name(err));
        s_mac_rotated = false;
    }
}

/** 认证类失败多到一定程度就换 MAC。 */
static void wifi_maybe_rotate_mac(void)
{
    if (s_mac_rotated || s_wifi_fail_count < MAC_ROTATE_AFTER_FAILS) {
        return;
    }
    wifi_apply_sta_mac(true);
    s_wifi_fail_count = 0; /* 换了身份，退避重来 */
}
/** 初始化 netif / WiFi 驱动、注册事件、配置 STA。 */
static esp_err_t wifi_start(void)
{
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

    wifi_apply_sta_mac(false);


    wifi_config_t cfg = {0};
    const net_config_t *nc = net_config_get();
    /* 配置按字段长度校验过，这里仍有界拷贝：wifi_config_t 的 SSID 字段只有 32 字节，
     * 而 net_config 的 ssid 数组是 33（含 '\0'）。 */
    copy_field((char *)(void *)cfg.sta.ssid, sizeof(cfg.sta.ssid), nc->ssid);
    copy_field((char *)(void *)cfg.sta.password, sizeof(cfg.sta.password), nc->pass);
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

/* ── 静帧图片（聊天/碎碎念配图，二进制 kind=0x04）────────────────────────────
 * 布局见 docs/protocol.md §5：
 *   [0] kind=0x04  [1..4] len(u32 LE)  [5..8] show_ms(u32 LE)  [9..] color JPEG
 * 与动画帧分开走：图片是**一次性展示**，不该进动画解码槽（那里会被下一帧覆盖），
 * 也不占 frame_decode 的双缓冲。net_task 收满一帧就拷进 s_img_buf，LVGL 任务取走后
 * 解码 + 全屏浮层展示；解码期间再来新图直接丢（图片不是流，丢一张无感）。 */
#define NET_IMAGE_KIND 0x04
#define NET_IMAGE_HEADER_LEN 9
#define NET_IMAGE_BUF_SIZE (140 * 1024)
static uint8_t *s_img_buf;          /**< PSRAM，net_link_start() 分配 */
static SemaphoreHandle_t s_img_lock;
static size_t s_img_len;            /**< 最近一张图的字节数（JPEG） */
static uint32_t s_img_show_ms;      /**< 请求的展示时长（0 = 设备默认） */
static bool s_img_ready;            /**< 有新图待 LVGL 任务取 */
static bool s_img_busy;             /**< LVGL 任务正在解码/展示，此时新图丢弃 */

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
static bool ws_send_json(cJSON *root); /* 定义在下面，先声明 */

/* 待发的上行命令：LVGL 任务只置标志，net_task 在循环里真正写出。
 * 只留"最新一条"就够了 —— 连点两下摸头，合并成一次也合理。 */
static volatile bool s_cmd_pending;
static uint32_t s_pong_logged; /**< pong 日志节流计数（诊断用） */
static int64_t s_ping_sent_us; /**< 最近一次 ping 发出时刻；0 = 没有在等 pong */
static char s_cmd_op[16];
static char s_cmd_name[64];      /**< cmd 的可选 args.name（目前只有 image 用） */
static volatile bool s_chat_pending;
static char s_chat_text[320];   /**< 聊天文本：ASR 一句最多 100 码点，320 B 够 */

bool net_link_send_cmd(const char *op)
{
    if (op == NULL || op[0] == '\0' || !s_status.ws_connected) {
        return false;
    }
    strncpy(s_cmd_op, op, sizeof(s_cmd_op) - 1);
    s_cmd_op[sizeof(s_cmd_op) - 1] = '\0';
    s_cmd_name[0] = '\0';
    s_cmd_pending = true;
    return true;
}

bool net_link_send_cmd_image(const char *name)
{
    if (!s_status.ws_connected) {
        return false;
    }
    strncpy(s_cmd_op, "image", sizeof(s_cmd_op) - 1);
    s_cmd_op[sizeof(s_cmd_op) - 1] = '\0';
    s_cmd_name[0] = '\0';
    if (name != NULL && name[0] != '\0') {
        strncpy(s_cmd_name, name, sizeof(s_cmd_name) - 1);
        s_cmd_name[sizeof(s_cmd_name) - 1] = '\0';
    }
    s_cmd_pending = true;
    return true;
}

bool net_link_send_chat(const char *text)
{
    if (text == NULL || text[0] == '\0' || !s_status.ws_connected) {
        return false;
    }
    strncpy(s_chat_text, text, sizeof(s_chat_text) - 1);
    s_chat_text[sizeof(s_chat_text) - 1] = '\0';
    s_chat_pending = true;
    return true;
}

/** 把待发命令写出去（只能在 net_task 里调用）。 */
static void flush_pending_cmd(void)
{
    if (!s_cmd_pending) {
        return;
    }
    s_cmd_pending = false;
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return;
    }
    cJSON_AddStringToObject(root, "t", "cmd");
    cJSON_AddStringToObject(root, "op", s_cmd_op);
    if (s_cmd_name[0] != '\0') {
        cJSON *args = cJSON_AddObjectToObject(root, "args");
        if (args != NULL) {
            cJSON_AddStringToObject(args, "name", s_cmd_name);
        }
    }
    if (ws_send_json(root)) {
        ESP_LOGI(TAG, "上行命令：cmd op=%s%s%s", s_cmd_op, s_cmd_name[0] ? " name=" : "",
                 s_cmd_name[0] ? s_cmd_name : "");
    }
    cJSON_Delete(root);
}

/** 把待发的聊天文本写出去（只能在 net_task 里调用；协议 §4 chat）。 */
static void flush_pending_chat(void)
{
    if (!s_chat_pending) {
        return;
    }
    s_chat_pending = false;
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return;
    }
    cJSON_AddStringToObject(root, "t", "chat");
    cJSON_AddStringToObject(root, "text", s_chat_text);
    if (ws_send_json(root)) {
        ESP_LOGI(TAG, "上行聊天：chat「%s」", s_chat_text);
    }
    cJSON_Delete(root);
}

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

/** 发一条**二进制**消息（WS 层 send_raw 同样不补 FIN，必须自己带上）。 */
static bool ws_send_binary(const uint8_t *data, int len) {
    if (s_ws == NULL || data == NULL || len <= 0) {
        return false;
    }
    const int sent = esp_transport_ws_send_raw(s_ws,
                                               WS_TRANSPORT_OPCODES_BINARY | WS_TRANSPORT_OPCODES_FIN,
                                               (const char *)data, len, 1000);
    if (sent != len) {
        ESP_LOGW(TAG, "二进制发送失败（%d/%d）：%s", sent, len,
                 esp_err_to_name(esp_transport_get_errno(s_ws)));
    }
    return sent == len;
}

/*────────────────────────────────────────────────────────────────────────────
 * 下行 PCM 播放（TTS，二进制 kind=0x02）
 *
 * 线上布局以 **bridge/audio.mjs#buildPcmChunk 为准**（protocol.md §5 只画了字段顺序，
 * 没写字节序；bridge 用 writeUInt32LE / writeUInt16LE，所以全部**小端**）：
 *   [0]      kind   u8    = 0x02
 *   [1..4]   seq    u32   本段内单调递增，ack 时原样回报
 *   [5..6]   rate   u16   采样率（bridge 固定 16000）
 *   [7]      ch     u8    声道数（bridge 固定 1；协议允许 1/2，设备两种都收）
 *   [8]      bits   u8    位深（固定 16）
 *   [9..12]  len    u32   PCM 字节数（**不含**这 13 字节头）
 *   [13..]   PCM    int16 LE，共 len 字节
 * 一片默认 3200 B = 100 ms（16 kHz mono PCM16），正好是播放环的一拍。
 *
 * 内存复用：整条消息仍然走 s_bin_buf（与动画帧同一条接收路径），PCM 片只有 ~3 KB，
 * 连 160 KB 缓冲的零头都不到，所以读循环一行都不用改（RX/录音路径也不受影响）。
 *──────────────────────────────────────────────────────────────────────────*/

#define PCM_CHUNK_KIND 0x02
#define PCM_CHUNK_HEADER_LEN 13 /* kind(1)+seq(4)+rate(2)+ch(1)+bits(1)+len(4) */
#define PCM_REQUIRED_RATE 16000

/* 统计与日志节流（只在 net_task 里读写，不需要锁） */
static uint32_t s_pcm_chunks;
static uint32_t s_pcm_bytes;
static uint32_t s_pcm_rejected;
static uint32_t s_pcm_ack_fail;
/** 已投进音频环、还没回报 ack 的分片数。>0 时 WS 循环用 20 ms 短超时：
 * bridge 的窗口只有 3 片，ack 晚 250 ms（默认读超时）就会让环在句末见底、
 * 听起来是一下"咔"的断音。用短超时把 ack 延迟压到 20 ms 级，稳态水位更稳。 */
static int s_pcm_inflight;

/** 小端 u32/u16 读取：WS 收包缓冲不保证对齐，按字节拼最安全（也避开了对齐陷阱）。 */
static inline uint32_t pcm_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint16_t pcm_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

/** 发 `{"t":"audio_ack","seq":N}`（只能在 net_task 里调：socket 写入不可并发）。 */
static void send_audio_ack(uint32_t seq)
{
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return;
    }
    cJSON_AddStringToObject(root, "t", "audio_ack");
    cJSON_AddNumberToObject(root, "seq", (double)seq);
    if (!ws_send_json(root)) {
        s_pcm_ack_fail++;
        if (s_pcm_ack_fail == 1 || (s_pcm_ack_fail % 20) == 0) {
            ESP_LOGW(TAG, "audio_ack seq=%u 发送失败（累计 %u 次）—— bridge 5 秒后会中止本段 TTS",
                     (unsigned)seq, (unsigned)s_pcm_ack_fail);
        }
    }
    cJSON_Delete(root);
}

/**
 * @brief 处理一片 kind=0x02：解析头 → 投给音频环 → 决定"什么时候 ack"。
 *
 * **ack 策略（关键）**：
 * - 数据进了环 → **等播完**再 ack。bridge 的 `streamPcm()` 是滑动窗口流控
 *   （AUDIO_WINDOW=3 片未 ack 就停），按播放进度 ack 才是真背压；收下就 ack
 *   会让网速把几秒的句子瞬间灌进来，环装不下只能丢。
 * - 没进环（静音/环满/格式不支持/音频不可用）→ **立刻** ack。这一片明确不播了，
 *   不 ack 只会让 bridge 卡到 5 s 超时把整段 TTS 作废（"说到一半没了"）。
 * - 播放侧（audio_out.c）播到片尾时把 seq 放进队列，由 `flush_pcm_acks()` 统一发送。
 */
static void handle_pcm_chunk(void)
{
    if (s_bin_written < PCM_CHUNK_HEADER_LEN) {
        ESP_LOGW(TAG, "PCM 分片太短（%u B），丢弃", (unsigned)s_bin_written);
        return;
    }
    const uint8_t *b = s_bin_buf;
    const uint32_t seq = pcm_le32(b + 1);
    if (s_bin_overflow) {
        ESP_LOGW(TAG, "PCM 分片 seq=%u 超出接收缓冲（%u B），丢弃", (unsigned)seq, (unsigned)s_bin_total);
        send_audio_ack(seq);
        return;
    }

    const uint16_t rate = pcm_le16(b + 5);
    const uint8_t ch = b[7];
    const uint8_t bits = b[8];
    uint32_t len = pcm_le32(b + 9);
    const uint32_t avail = s_bin_written - PCM_CHUNK_HEADER_LEN;
    if (len > avail) {
        /* len 和实收不一致：以实收为准（len 只是 bridge 自己算的 pcm.length，
         * 不一致说明这条消息中途出了问题，但已收到的部分还能播） */
        static bool warned;
        if (!warned) {
            warned = true;
            ESP_LOGW(TAG, "PCM 分片 len=%u 超过实收 %u B，按实收处理", (unsigned)len, (unsigned)avail);
        }
        len = avail;
    }
    len &= ~1u; /* 截到 int16 样本边界：半个样本没法播 */

    /* 设备正在录音：TTS 分片一律不播、立刻放行。bridge 收到 asr_begin 会打断朗读并
     * 停止发片，这里兜住已经上路的分片（以及旧 bridge 仍在发的分片），避免喇叭声
     * 盖住用户说话 / 提示音。录音开始那一刻本地已 audio_out_stream_reset()。 */
    bool recording = false;
    taskENTER_CRITICAL(&s_tx_lock);
    recording = s_tx_active;
    taskEXIT_CRITICAL(&s_tx_lock);
    if (recording) {
        send_audio_ack(seq);
        return;
    }

    if (rate != PCM_REQUIRED_RATE || bits != 16 || (ch != 1 && ch != 2) || len < 2) {
        /* 格式不符宁可不出声，也不快放/慢放（协议固定 16 kHz/16 bit）；但仍然 ack，
         * 让 bridge 把这段走完而不是卡 5 s 后整段作废。 */
        if (s_pcm_rejected++ < 3) {
            ESP_LOGW(TAG, "PCM 分片格式不支持：seq=%u %u Hz/%u ch/%u bit（要求 %d Hz/16 bit/1~2 ch），丢弃",
                     (unsigned)seq, (unsigned)rate, (unsigned)ch, (unsigned)bits, PCM_REQUIRED_RATE);
        }
        send_audio_ack(seq);
        return;
    }

    const size_t frames = (size_t)len / (size_t)(2 * ch);
    const audio_stream_result_t r = audio_out_stream_pcm(b + PCM_CHUNK_HEADER_LEN, frames, ch, seq);
    if (r != AUDIO_STREAM_QUEUED) {
        send_audio_ack(seq); /* 见函数头注释：不播的分片必须立刻放行 */
    } else {
        s_pcm_inflight++;
    }

    s_pcm_chunks++;
    s_pcm_bytes += len;
    s_status.rx_pcm_chunks = s_pcm_chunks;
    s_status.rx_pcm_bytes = s_pcm_bytes;
    /* 日志节流：前 3 片必打，之后每 25 片（约 2.5 s 播放）一行。
     * UART 115200 下一行日志要几毫秒，每片都打会抢音频/网络任务的 CPU。 */
    if (s_pcm_chunks <= 3 || (s_pcm_chunks % 25) == 0) {
        ESP_LOGI(TAG, "PCM 分片 #%u seq=%u %u B/%u 帧 %u Hz/%u ch/%u bit（累计 %u B）",
                 (unsigned)s_pcm_chunks, (unsigned)seq, (unsigned)len, (unsigned)frames, (unsigned)rate,
                 (unsigned)ch, (unsigned)bits, (unsigned)s_pcm_bytes);
    }
}

/** 把音频任务已经播完的分片 seq ack 出去（只能在 net_task 里调）。 */
static void flush_pcm_acks(void)
{
    uint32_t seq;
    int sent = 0;
    /* 一轮最多 8 条：正常播放 100 ms 才 1 条，8 条足够吸收抖动，又不会把心跳挤太久 */
    while (sent < 8 && audio_out_take_played_ack(&seq)) {
        send_audio_ack(seq);
        if (s_pcm_inflight > 0) {
            s_pcm_inflight--;
        }
        sent++;
    }
}

/** 作废 TTS 播放状态（断线/换会话时调）：环清空后这些分片不会再 ack。 */
static void reset_pcm_playback(void)
{
    s_pcm_inflight = 0;
    audio_out_stream_reset();
}

/*────────────────────────────────────────────────────────────────────────────
 * M5 上行：录音分片 / asr_commit / dispatch
 *
 * 三个 flush 都只能在 net_task 里调（socket 写入不可并发）。
 * 顺序很关键：**必须先把环里的录音全部发完，才发 asr_commit** ——
 * 否则 bridge 会在收到最后几片之前就 commit，ASR 拿到的是截断的音频，
 * 现象是"最后半句话总是识别不出来"。
 *──────────────────────────────────────────────────────────────────────────*/

/** 每次最多发 1024 B（512 采样 = 32 ms 音频）：单帧小，心跳和下行帧不会被排在后面。 */
#define AUDIO_TX_CHUNK_SAMPLES 512

/** 每次 flush 最多发几片：实现要跟上 32 KB/s，同时别把一次循环卡太久（心跳会等）。 */
#define AUDIO_TX_CHUNKS_PER_FLUSH 8

/** 把环里的录音发出去（含 kind=0x03 首字节），返回本次发了几片。 */
static int flush_pending_audio(void) {
    if (s_ws == NULL) {
        return 0;
    }
    int sent_chunks = 0;
    static uint8_t frame[1 + AUDIO_TX_CHUNK_SAMPLES * 2];
    while (sent_chunks < AUDIO_TX_CHUNKS_PER_FLUSH) {
        size_t take;
        taskENTER_CRITICAL(&s_tx_lock);
        if (s_tx_ring == NULL) {
            taskEXIT_CRITICAL(&s_tx_lock);
            break;
        }
        take = s_tx_count < AUDIO_TX_CHUNK_SAMPLES ? s_tx_count : AUDIO_TX_CHUNK_SAMPLES;
        if (take > 0) {
            for (size_t i = 0; i < take; i++) {
                const int16_t s = s_tx_ring[(s_tx_head + i) % AUDIO_TX_RING_SAMPLES];
                frame[1 + i * 2] = (uint8_t)(s & 0xFF);
                frame[2 + i * 2] = (uint8_t)((s >> 8) & 0xFF);
            }
            s_tx_head = (s_tx_head + take) % AUDIO_TX_RING_SAMPLES;
            s_tx_count -= take;
        }
        taskEXIT_CRITICAL(&s_tx_lock);
        if (take == 0) {
            break;
        }
        frame[0] = 0x03; /* 上行录音分片（协议 §3） */
        if (!ws_send_binary(frame, (int)(1 + take * 2))) {
            /* 发失败：把这段塞回环头（不丢数据），下轮再试。 */
            taskENTER_CRITICAL(&s_tx_lock);
            const size_t free_cnt = AUDIO_TX_RING_SAMPLES - s_tx_count;
            const size_t back = take < free_cnt ? take : free_cnt;
            if (back > 0) {
                s_tx_head = (s_tx_head + AUDIO_TX_RING_SAMPLES - back) % AUDIO_TX_RING_SAMPLES;
                for (size_t i = 0; i < back; i++) {
                    const size_t idx = (s_tx_head + i) % AUDIO_TX_RING_SAMPLES;
                    s_tx_ring[idx] = (int16_t)((uint16_t)frame[1 + i * 2] | ((uint16_t)frame[2 + i * 2] << 8));
                }
                s_tx_count += back;
            }
            taskEXIT_CRITICAL(&s_tx_lock);
            break;
        }
        sent_chunks++;
    }
    return sent_chunks;
}

/**
 * 发录音会话控制消息：先 `asr_cancel`（作废旧会话）再 `asr_begin`（新会话）。
 * 必须在 `flush_pending_audio()` 之前调用：保证新一句的 PCM 分片到 bridge 时，
 * 它已经按新 `utt` 重置过录音器，不会把上一句残留的采样拼进来。
 */
static void flush_pending_asr_control(void) {
    bool cancel;
    bool begin;
    uint32_t cancel_utt;
    uint32_t begin_utt;
    taskENTER_CRITICAL(&s_tx_lock);
    cancel = s_tx_cancel_pending;
    cancel_utt = s_tx_cancel_utt;
    s_tx_cancel_pending = false;
    s_tx_cancel_utt = 0;
    begin = s_tx_begin_pending;
    begin_utt = s_tx_session_utt;
    s_tx_begin_pending = false;
    taskEXIT_CRITICAL(&s_tx_lock);
    if (cancel) {
        cJSON *root = cJSON_CreateObject();
        if (root != NULL) {
            cJSON_AddStringToObject(root, "t", "asr_cancel");
            if (cancel_utt != 0) {
                cJSON_AddNumberToObject(root, "utt", (double)cancel_utt);
            }
            ESP_LOGI(TAG, "上行 asr_cancel：utt=%" PRIu32, cancel_utt);
            ws_send_json(root);
            cJSON_Delete(root);
        }
    }
    if (begin) {
        cJSON *root = cJSON_CreateObject();
        if (root != NULL) {
            cJSON_AddStringToObject(root, "t", "asr_begin");
            if (begin_utt != 0) {
                cJSON_AddNumberToObject(root, "utt", (double)begin_utt);
            }
            ESP_LOGI(TAG, "上行 asr_begin：utt=%" PRIu32, begin_utt);
            ws_send_json(root);
            cJSON_Delete(root);
        }
    }
}

/** 录音发完后发 asr_commit（bridge 拼 WAV → /voice/hear → asr_text）。 */
static void flush_pending_commit(void) {
    bool pending;
    uint32_t dur_ms;
    uint32_t utt;
    uint32_t dropped_samples;
    taskENTER_CRITICAL(&s_tx_lock);
    pending = s_tx_commit_pending && s_tx_count == 0;
    dur_ms = s_tx_dur_ms;
    utt = s_tx_session_utt;
    if (pending) {
        s_tx_commit_pending = false;
        dropped_samples = s_tx_drop_samples;
        s_tx_drop_samples = 0;
        s_tx_active = false;
    } else {
        dropped_samples = 0;
    }
    taskEXIT_CRITICAL(&s_tx_lock);
    if (!pending) {
        return;
    }
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return;
    }
    cJSON_AddStringToObject(root, "t", "asr_commit");
    cJSON_AddNumberToObject(root, "dur_ms", (double)dur_ms);
    if (utt != 0) {
        cJSON_AddNumberToObject(root, "utt", (double)utt);
    }
    ESP_LOGI(TAG, "上行 asr_commit：dur=%" PRIu32 " ms，utt=%" PRIu32, dur_ms, utt);
    ws_send_json(root);
    cJSON_Delete(root);
    if (dropped_samples > 0) {
        ESP_LOGW(TAG, "注意：本次录音有 %u 采样被丢弃（上行跟不上，识别质量会下降）",
                 (unsigned)dropped_samples);
    }
}

/** 把派活请求发出去。 */
static void flush_pending_dispatch(void) {
    char task[sizeof(s_dispatch_task)];
    bool confirm;
    taskENTER_CRITICAL(&s_dispatch_lock);
    const bool pending = s_dispatch_pending;
    if (pending) {
        strncpy(task, s_dispatch_task, sizeof(task) - 1);
        task[sizeof(task) - 1] = '\0';
        confirm = s_dispatch_confirm;
        s_dispatch_pending = false;
    }
    taskEXIT_CRITICAL(&s_dispatch_lock);
    if (!pending) {
        return;
    }
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return;
    }
    cJSON_AddStringToObject(root, "t", "dispatch");
    cJSON_AddStringToObject(root, "task", task);
    cJSON_AddBoolToObject(root, "confirm", confirm);
    ESP_LOGI(TAG, "上行 dispatch：confirm=%d task=%s", (int)confirm, task);
    ws_send_json(root);
    cJSON_Delete(root);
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
        /* **本地优先**（协议 §4）：把 flash 资源包里已有的动画名逐个声明成
         * `anim:<名字>`，bridge 命中就不再推流，只发一条 anim 指令。
         * 这是本项目省带宽的主要手段：热点动画一个像素都不上网。 */
        const int anims = local_assets_count();
        for (int i = 0; i < anims; i++) {
            const local_anim_t *a = local_assets_get(i);
            if (a == NULL) {
                continue;
            }
            /* 名字最长 47 字节（v2 格式），加上 "anim:" 前缀留够余量 */
            char cap[64];
            snprintf(cap, sizeof(cap), "anim:%s", a->name);
            cJSON_AddItemToArray(caps, cJSON_CreateString(cap));
        }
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
    const bool ok = ws_send_json(root);
    cJSON_Delete(root);
    if (ok) {
        s_ping_sent_us = esp_timer_get_time();
    }
    /* 心跳是"链路还活着"的唯一证据：把**发出去了没有**和**多久没收到下行**都打出来。
     * bridge 记录"设备心跳超时"时，必须能在这条日志里找到同一时刻的对应记录。 */
    /* 只在**每 12 次**（约 1 分钟）记一行：UART 115200 下一行日志要阻塞几毫秒，
     * 每秒都打会把 Core0 上的 local_play 帧率从 24.0 拉到 23.5（实测）。 */
    static uint32_t ping_logged;
    if (!ok || (++ping_logged % 12) == 0) {
        ESP_LOGI(TAG, "ping：%s，RTT 上次 %u ms（最大 %u），距上次下行 %" PRId64 " ms，ps=%d",
                 ok ? "已发" : "**发送失败**", (unsigned)s_status.ping_rtt_ms,
                 (unsigned)s_status.ping_rtt_max_ms, (esp_timer_get_time() - s_last_rx_us) / 1000,
                 (int)s_status.ps_mode);
    }
}

/**
 * 判断一条识别结果是不是"当前这一句"的，并消费掉期待序号。
 *
 * 背景：识别是异步的。上一句的 asr_text 可能在用户已经开始说下一句时才回来，
 * 直接上屏就是用户反馈的"显示上一次的识别内容"。设备每次录音提交都带一个递增
 * `utt`，bridge 原样回传：不等于当前期待值的结果丢弃。
 * 老 bridge 不回 `utt` 时放行（前向兼容），行为退回 M7.19 之前。
 */
static bool asr_utt_accept(const cJSON *utt_item) {
    if (!cJSON_IsNumber(utt_item)) {
        return true;
    }
    const uint32_t got = (uint32_t)utt_item->valuedouble;
    bool ok = false;
    uint32_t expect;
    taskENTER_CRITICAL(&s_tx_lock);
    expect = s_tx_utt;
    ok = (expect != 0 && got == expect);
    if (ok) {
        s_tx_utt = 0; /* 只认一次：重复投递的同一结果不再上屏 */
    }
    taskEXIT_CRITICAL(&s_tx_lock);
    if (!ok) {
        ESP_LOGW(TAG, "迟到的识别结果（utt=%" PRIu32 "，当前=%" PRIu32 "），丢弃",
                 got, expect);
    }
    return ok;
}

/** 处理一条下行文本消息。未知 `t` 必须忽略（协议 §3 前向兼容）。 */
static void handle_text(const char *json, int len) {
    /* 诊断：把收到的下行消息类型打出来，用于对齐 bridge 的"设备心跳超时"
     * （设备说一直在收 pong，桥说 15s 没消息 —— 必须有一方看错）。 */
    {
        cJSON *probe = cJSON_ParseWithLength(json, (size_t)len);
        if (probe != NULL) {
            const cJSON *tv = cJSON_GetObjectItemCaseSensitive(probe, "t");
            if (cJSON_IsString(tv) && (strcmp(tv->valuestring, "pong") != 0 || (++s_pong_logged % 12) == 0)) {
                ESP_LOGI(TAG, "下行 %s（%d 字节）", tv->valuestring, len);
            }
            cJSON_Delete(probe);
        }
    }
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
        /* welcome.ui：气泡分页停留策略（bridge 契约：pageHoldMs / pageHoldPerCharMs）。
         * 只解析、不钳制 —— 钳制/兜底在 ui_bubble_set_page_timing() 里做，
         * 设备侧 0 表示"bridge 没配这个字段"，由 main 决定是否覆盖默认值。 */
        /* welcome.time：PC 侧 Unix 毫秒。设备没有 RTC/NTP，用它把墙钟校准一次；
         * 之后靠 esp_timer 走时。没有这个字段的老 bridge 直接跳过（UI 继续 "--:--"）。 */
        const cJSON *time_ms = cJSON_GetObjectItemCaseSensitive(root, "time");
        if (cJSON_IsNumber(time_ms) && time_ms->valuedouble > 1.6e12) {
            dsh_hal_esp32_set_unix_ms((int64_t)time_ms->valuedouble);
        }
        const cJSON *ui = cJSON_GetObjectItemCaseSensitive(root, "ui");
        const cJSON *hold = (ui != NULL) ? cJSON_GetObjectItemCaseSensitive(ui, "pageHoldMs") : NULL;
        const cJSON *per_char =
            (ui != NULL) ? cJSON_GetObjectItemCaseSensitive(ui, "pageHoldPerCharMs") : NULL;
        s_status.state = NET_LINK_READY;
        s_status.ws_connected = true;
        ESP_LOGI(TAG, "welcome：srv=%s maxfps=%d —— 协议会话建立",
                 cJSON_IsString(srv) ? srv->valuestring : "?",
                 cJSON_IsNumber(maxfps) ? maxfps->valueint : -1);
        if (ui != NULL) {
            /* 负数/非数字一律当"没配"：0 = 不按字数（固定时长），是有效配置。 */
            if (cJSON_IsNumber(hold) && hold->valuedouble > 0) {
                s_status.page_hold_ms = (uint32_t)hold->valuedouble;
            }
            if (cJSON_IsNumber(per_char) && per_char->valuedouble >= 0) {
                s_status.page_hold_per_char_ms = (uint32_t)per_char->valuedouble;
            }
            ESP_LOGI(TAG, "welcome.ui：分页停留 pageHoldMs=%" PRIu32 " pageHoldPerCharMs=%" PRIu32,
                     s_status.page_hold_ms, s_status.page_hold_per_char_ms);
        }
        snprintf(s_status.last_msg, sizeof(s_status.last_msg), "welcome srv=%s",
                 cJSON_IsString(srv) ? srv->valuestring : "?");
        /* 新协议会话 = 新的推流：bridge 的 seq 从 1 重新计数，必须清掉旧会话的
         * seq 水位，否则解码器会把新帧全判成过期（见 frame_decode_reset 注释）。 */
        frame_decode_reset();
        /* 同理：上一会话没播完的 TTS 分片作废（bridge 的 audio seq 也会重排） */
        reset_pcm_playback();
    } else if (strcmp(type, "time") == 0) {
        /* bridge 周期校时（连接时 welcome.time 已校过一次；这里兜住慢时钟漂移）。 */
        const cJSON *time_ms = cJSON_GetObjectItemCaseSensitive(root, "time");
        if (cJSON_IsNumber(time_ms) && time_ms->valuedouble > 1.6e12) {
            dsh_hal_esp32_set_unix_ms((int64_t)time_ms->valuedouble);
        }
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
            const cJSON *say_counter = cJSON_GetObjectItemCaseSensitive(pet, "sayCounter");
            /* 第 28 批：展示时长（毫秒）。bridge 从 say 叶子的 `duration` 读出来下发；
             * 老 bridge 没有这个字段 → 0，设备用兜底超时。 */
            const cJSON *say_dur = cJSON_GetObjectItemCaseSensitive(pet, "sayDurMs");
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
            /* 冷启动对齐 + 后续变化：welcome/state 里的 say 直接上屏。
             * say 为 null 是**有效信息**（bridge 说"这句的展示时长到了"）→ 收起气泡。
             *
             * **只在新的一句时上屏**：state 是整段投影，动画一变就会重推整段，
             * 同一句 say 若每次重推送，气泡会重新打字、说话表情反复重启（用户实测的
             * "动作被重置"）。优先用 sayCounter 判新旧，老 bridge 没有这个字段时退回文本比较。 */
            apply_state_say(say, say_counter,
                            cJSON_IsNumber(say_dur) ? (uint32_t)say_dur->valuedouble : 0);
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
        const cJSON *dur = cJSON_GetObjectItemCaseSensitive(root, "duration");
        if (cJSON_IsString(text)) {
            ESP_LOGI(TAG, "say：%s（%u ms）", text->valuestring,
                     cJSON_IsNumber(dur) ? (unsigned)dur->valueint : 0u);
            push_say_hold(text->valuestring, cJSON_IsNumber(dur) ? (uint32_t)dur->valueint : 0, false);
        }
    } else if (strcmp(type, "toast") == 0) {
        const cJSON *text = cJSON_GetObjectItemCaseSensitive(root, "text");
        const cJSON *dur = cJSON_GetObjectItemCaseSensitive(root, "duration");
        if (cJSON_IsString(text)) {
            ESP_LOGI(TAG, "toast：%s（%u ms）", text->valuestring,
                     cJSON_IsNumber(dur) ? (unsigned)dur->valueint : 0u);
            push_say_hold(text->valuestring, cJSON_IsNumber(dur) ? (uint32_t)dur->valueint : 0, false);
        }
    } else if (strcmp(type, "anim") == 0) {
        const cJSON *name = cJSON_GetObjectItemCaseSensitive(root, "name");
        const cJSON *source = cJSON_GetObjectItemCaseSensitive(root, "source");
        const cJSON *fps_j = cJSON_GetObjectItemCaseSensitive(root, "fps");
        const cJSON *loop_j = cJSON_GetObjectItemCaseSensitive(root, "loop");
        /* 环境动画（ambient）：PC 桌宠的点击回应常成串下发，设备侧要排队播、不打断
         * 正在进行的一次性动作；语义状态（working/sleeping…）则允许立刻切。 */
        const cJSON *prio_j = cJSON_GetObjectItemCaseSensitive(root, "priority");
        const bool ambient = cJSON_IsString(prio_j) && strcmp(prio_j->valuestring, "ambient") == 0;
        const char *anim_name = cJSON_IsString(name) ? name->valuestring : "";
        const bool want_local = cJSON_IsString(source) && strcmp(source->valuestring, "local") == 0;
        const uint8_t fps = cJSON_IsNumber(fps_j) ? (uint8_t)fps_j->valueint : 0;
        /* loop 未给时按动画名推断（待机/呼吸类循环），与 bridge 的判定规则一致 */
        bool loop = false;
        if (cJSON_IsBool(loop_j)) {
            loop = cJSON_IsTrue(loop_j);
        } else {
            loop = (strstr(anim_name, "待机") != NULL || strstr(anim_name, "呼吸") != NULL ||
                    strstr(anim_name, "循环") != NULL);
        }

        /* 本地优先：即使 bridge 说要推流，只要资源包里有，也从 flash 播 ——
         * 网络链路是瓶颈（实测 ~7 fps），能用本地就别用网络。 */
        const bool have_local = (local_assets_find(anim_name) != NULL);
        if (have_local) {
            const local_anim_t *la = local_assets_find(anim_name);
            const uint8_t use_fps = fps ? fps : (la ? la->fps : 24);
            const bool started = ambient ? local_play_start_ambient(anim_name, use_fps, loop)
                                         : local_play_start(anim_name, use_fps, loop);
            if (started) {
                ESP_LOGI(TAG, "anim：%s → 本地播放（%u fps%s，%s，bridge 说 source=%s）", anim_name, (unsigned)use_fps,
                         loop ? " 循环" : "", ambient ? "环境/可排队" : "状态/可立刻切",
                         want_local ? "local" : "stream");
            } else {
                ESP_LOGW(TAG, "anim：%s 本地播放启动失败", anim_name);
            }
        } else {
            /* 不在本地：由 bridge 随后推帧（长尾动画） */
            if (local_play_active()) {
                local_play_stop();
            }
            ESP_LOGI(TAG, "anim：%s 走推流（source=%s）", anim_name,
                     cJSON_IsString(source) ? source->valuestring : "?");
        }
        snprintf(s_status.last_msg, sizeof(s_status.last_msg), "anim %s", anim_name[0] ? anim_name : "?");
    } else if (strcmp(type, "asr_text") == 0) {
        /* 识别结果：本机**不自动派活**，先上屏让用户确认（协议 §4 的确认闸）。
         * 语音识别错一个字的代价可能是"把杯子洗了"变成"把杯子扔了"，
         * 所以"识别 → 确认 → 派活"三拍不能省。 */
        const cJSON *text = cJSON_GetObjectItemCaseSensitive(root, "text");
        const char *t = cJSON_IsString(text) ? text->valuestring : "";
        if (!asr_utt_accept(cJSON_GetObjectItemCaseSensitive(root, "utt"))) {
            cJSON_Delete(root);
            return;
        }
        ESP_LOGI(TAG, "asr_text：%s", t);
        push_voice_event(NET_VOICE_ASR_TEXT, NET_TASK_NEED_CONFIRM, t);
        snprintf(s_status.last_msg, sizeof(s_status.last_msg), "asr_text(%d 字)", (int)strlen(t));
    } else if (strcmp(type, "task") == 0) {
        const cJSON *phase = cJSON_GetObjectItemCaseSensitive(root, "phase");
        const cJSON *text = cJSON_GetObjectItemCaseSensitive(root, "text");
        const char *ph = cJSON_IsString(phase) ? phase->valuestring : "";
        const char *tx = cJSON_IsString(text) ? text->valuestring : "";
        net_task_phase_t p = NET_TASK_ERROR;
        if (strcmp(ph, "need_confirm") == 0) {
            p = NET_TASK_NEED_CONFIRM;
        } else if (strcmp(ph, "started") == 0) {
            p = NET_TASK_STARTED;
        } else if (strcmp(ph, "working") == 0) {
            p = NET_TASK_WORKING;
        } else if (strcmp(ph, "done") == 0) {
            p = NET_TASK_DONE;
        }
        ESP_LOGI(TAG, "task：%s（%s）", ph, tx);
        push_voice_event(NET_VOICE_TASK, p, tx);
        snprintf(s_status.last_msg, sizeof(s_status.last_msg), "task %s", ph);
    } else if (strcmp(type, "pong") == 0) {
        /* 心跳往返：省电模式开/关的差别就看这个数（设置页也拿它做依据）。 */
        if (s_ping_sent_us != 0) {
            const int64_t rtt_us = esp_timer_get_time() - s_ping_sent_us;
            s_ping_sent_us = 0;
            const uint32_t rtt_ms = (uint32_t)((rtt_us > 0 ? rtt_us : 0) / 1000);
            s_status.ping_rtt_ms = rtt_ms;
            if (rtt_ms > s_status.ping_rtt_max_ms) {
                s_status.ping_rtt_max_ms = rtt_ms;
            }
        }
    } else if (strcmp(type, "error") == 0) {
        const cJSON *code = cJSON_GetObjectItemCaseSensitive(root, "code");
        const cJSON *msg = cJSON_GetObjectItemCaseSensitive(root, "msg");
        const char *cd = cJSON_IsString(code) ? code->valuestring : "?";
        const char *mg = cJSON_IsString(msg) ? msg->valuestring : "?";
        if (strncmp(cd, "asr_", 4) == 0 &&
            !asr_utt_accept(cJSON_GetObjectItemCaseSensitive(root, "utt"))) {
            cJSON_Delete(root);
            return;
        }
        ESP_LOGE(TAG, "bridge 报错：%s/%s", cd, mg);
        /* 语音链路的失败要立刻反映到 UI（用户刚松手，正等着看识别结果）。 */
        if (strncmp(cd, "asr_", 4) == 0 || strcmp(cd, "recording_full") == 0) {
            push_voice_event(NET_VOICE_ASR_FAIL, NET_TASK_ERROR, mg);
        } else if (strcmp(cd, "dsh_busy") == 0 || strcmp(cd, "dispatch_failed") == 0 ||
                   strcmp(cd, "dry_run") == 0) {
            push_voice_event(NET_VOICE_TASK, NET_TASK_ERROR, mg);
        }
    } else {
        ESP_LOGD(TAG, "忽略未知消息类型：%s", type);
    }

    cJSON_Delete(root);
}

/** 连接一次 WS 并跑会话循环，直到断开。返回时 s_ws 已释放。 */
static void ws_session_once(void) {
    if (s_suspend_req) {
        return;
    }
    esp_transport_handle_t tcp = esp_transport_tcp_init();
    if (tcp == NULL) {
        return;
    }
    s_ws = esp_transport_ws_init(tcp);
    if (s_ws == NULL) {
        esp_transport_destroy(tcp);
        return;
    }

    const net_config_t *nc = net_config_get();
    /* token 走 query（协议 §1）。路径必须在 connect 之前设好，握手时一起发。 */
    char path[80];
    snprintf(path, sizeof(path), "/?t=%s", nc->token);
    esp_transport_ws_set_path(s_ws, path);
    esp_transport_ws_set_user_agent(s_ws, "dsh-pet-esp32/0.1.0");

    s_status.state = NET_LINK_WS;
    snprintf(s_status.bridge, sizeof(s_status.bridge), "%s:%u", nc->host, (unsigned)nc->port);
    ESP_LOGI(TAG, "连接 bridge：ws://%s:%u", nc->host, (unsigned)nc->port);

    if (esp_transport_connect(s_ws, nc->host, (int)nc->port, WS_CONNECT_TIMEOUT_MS) != 0) {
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
        if (s_suspend_req) {
            break;
        }
        const int64_t now_us = esp_timer_get_time();

        /* 录音上行期间临时关闭 WiFi 省电：MIN_MODEM 下 TCP RTT 实测可到 180~250 ms，
         * 32 KB/s 的 PCM 上行会把发送缓冲塞满（环满丢最旧 = 丢掉一句话的开头）。
         * 会话还在录/还没发完 commit 时用 WIFI_PS_NONE；发完/取消后恢复用户设置。
         * 放在最前面，保证本轮的 flush 已经用上低延迟模式。 */
        {
            bool tx_busy;
            taskENTER_CRITICAL(&s_tx_lock);
            tx_busy = s_tx_active || s_tx_commit_pending || s_tx_count > 0;
            taskEXIT_CRITICAL(&s_tx_lock);
            const wifi_ps_type_t want_ps =
                tx_busy ? WIFI_PS_NONE : (s_want_wifi_ps ? WIFI_PS_MIN_MODEM : WIFI_PS_NONE);
            if ((int8_t)want_ps != s_status.ps_mode) {
                const esp_err_t ps_err = esp_wifi_set_ps(want_ps);
                wifi_ps_type_t got_ps = WIFI_PS_NONE;
                esp_wifi_get_ps(&got_ps);
                s_status.ps_mode = (int8_t)got_ps;
                ESP_LOGI(TAG, "WiFi 省电 → %s（set_ps=%s，回读 ps=%d）%s",
                         want_ps == WIFI_PS_NONE ? "关" : "最小调制", esp_err_to_name(ps_err),
                         (int)got_ps, tx_busy ? "（录音上行期间临时关闭）" : "（恢复用户设置）");
            }
        }

        /* 心跳 */
        if (now_us - last_ping_us > WS_PING_INTERVAL_MS * 1000) {
            send_ping();
            last_ping_us = now_us;
        }

        /* 把 LVGL 任务排队的上行命令发出去（必须在 net_task 上下文里写） */
        flush_pending_cmd();
        flush_pending_chat();
        /* M5 上行：录音分片 → （环空后）asr_commit → dispatch。
         * 每轮最多发几片，保证下行（帧/心跳）始终有机会被读到。 */
        flush_pending_asr_control();
        flush_pending_audio();
        flush_pending_commit();
        flush_pending_dispatch();
        /* 播完的 TTS 分片立刻 ack：bridge 的滑动窗口只有 3 片，不推进它就不发下一片 */
        flush_pcm_acks();

        /* 半开连接：15s 没有任何下行就主动断（契约 §2） */
        if (now_us - s_last_rx_us > WS_DEAD_TIMEOUT_MS * 1000) {
            ESP_LOGW(TAG, "15s 无下行，判定半开连接，重连");
            break;
        }

        /* 录音会话期间用短超时：上行是 32 KB/s 的连续流，空闲的 250 ms 读等待会让
         * 预录补发 + 后续采样很快填满缓冲（旧 8 KB 环实测 3~4 s 的话只剩 1.1 s 到
         * bridge；现在环已放大到 PSRAM 128 KB，但短超时仍让排水更及时）。短超时从
         * begin 持续到 commit 发完，空闲时仍是 250 ms，不额外费 CPU。TTS 播放同理：
         * 有未 ack 的分片就短超时，让"播完立刻 ack"的延迟压到 20 ms 级。 */
        size_t tx_pending;
        bool tx_commit;
        bool tx_active;
        taskENTER_CRITICAL(&s_tx_lock);
        tx_pending = s_tx_count;
        tx_commit = s_tx_commit_pending;
        tx_active = s_tx_active;
        taskEXIT_CRITICAL(&s_tx_lock);
        const int read_timeout_ms =
            (tx_active || tx_pending > 0 || tx_commit || s_pcm_inflight > 0) ? 20 : WS_READ_TIMEOUT_MS;
        const int n = esp_transport_read(s_ws, buf, sizeof(buf), read_timeout_ms);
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
    /* 断线：本句的录音上行数据/会话状态作废，重连后不能把旧句发给 bridge。 */
    {
        size_t dropped;
        bool had_session;
        taskENTER_CRITICAL(&s_tx_lock);
        dropped = s_tx_count;
        had_session = s_tx_active || s_tx_commit_pending || s_tx_begin_pending || s_tx_cancel_pending;
        s_tx_active = false;
        s_tx_commit_pending = false;
        s_tx_dur_ms = 0;
        s_tx_head = 0;
        s_tx_count = 0;
        s_tx_drop_samples = 0;
        s_tx_begin_pending = false;
        s_tx_cancel_pending = false;
        s_tx_session_utt = 0;
        s_tx_utt = 0;
        taskEXIT_CRITICAL(&s_tx_lock);
        if (had_session) {
            ESP_LOGW(TAG, "ws 断开：丢弃未发完的录音会话（%u 采样未发）", (unsigned)dropped);
        }
    }
    /* 断线：环里没播完的 TTS 音频作废。下次 welcome 会再清一次，双保险 ——
     * 用户听到的最多是断开前那 100 ms，而不是重连后补放一截旧话。 */
    reset_pcm_playback();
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
        if (s_suspend_req) {
            s_net_parked = true;
            vTaskDelete(NULL);
            return;
        }
        if (!s_wifi_got_ip) {
            s_status.state = NET_LINK_WIFI;
            for (int i = 0; i < 5 && !s_suspend_req; i++) {
                vTaskDelay(pdMS_TO_TICKS(100));
            }
            continue;
        }

        /* RSSI 每次重连前刷一次即可，不必高频查询 */
        wifi_ap_record_t ap = {0};
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            s_status.rssi = ap.rssi;
        }

        ws_session_once();
        /* 退避，别把 bridge 打爆；拆成 100 ms 片以便时钟待机请求能及时收尾。 */
        for (int i = 0; i < 20 && !s_suspend_req; i++) {
            vTaskDelay(pdMS_TO_TICKS(100));
        }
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

/** 处理一帧 kind=0x04 静帧图片：校验头 → 拷进 s_img_buf → 等 LVGL 任务取走。 */
static void handle_image_message(void)
{
    if (s_bin_overflow || s_bin_written != s_bin_total || s_bin_total < NET_IMAGE_HEADER_LEN) {
        ESP_LOGW(TAG, "静帧图片帧不完整（%u/%u B），丢弃", (unsigned)s_bin_written, (unsigned)s_bin_total);
        return;
    }
    uint32_t len = 0;
    uint32_t show_ms = 0;
    memcpy(&len, s_bin_buf + 1, sizeof(len));
    memcpy(&show_ms, s_bin_buf + 5, sizeof(show_ms));
    if (len == 0 || (size_t)NET_IMAGE_HEADER_LEN + len != s_bin_total || len > NET_IMAGE_BUF_SIZE) {
        ESP_LOGW(TAG, "静帧图片长度异常（declared=%u total=%u），丢弃", (unsigned)len, (unsigned)s_bin_total);
        return;
    }
    if (s_img_lock == NULL) {
        return;
    }
    xSemaphoreTake(s_img_lock, portMAX_DELAY);
    const bool busy = s_img_busy;
    if (!busy) {
        memcpy(s_img_buf, s_bin_buf + NET_IMAGE_HEADER_LEN, len);
        s_img_len = len;
        s_img_show_ms = show_ms;
        s_img_ready = true;
    }
    xSemaphoreGive(s_img_lock);
    if (busy) {
        /* 图片不是流：解码/展示期间再来一张，丢新的比排队更合理（用户不会连点两次看两张图）。 */
        ESP_LOGW(TAG, "上一张图还在展示，静帧图片 %u B 丢弃", (unsigned)len);
    } else {
        ESP_LOGI(TAG, "静帧图片：收到 %u B JPEG，展示 %u ms（kind=0x%02X）", (unsigned)len,
                 (unsigned)(show_ms == 0 ? 6000 : show_ms), NET_IMAGE_KIND);
    }
}

/** 一帧二进制消息收完：按 kind 分发（动画帧交解码器 / PCM 分片交音频环）。 */
static void bin_frame_done(void)
{
    /* kind=0x02：TTS 播放分片（protocol.md §5）—— 和动画帧共用同一条接收路径，
     * 单独出分支是因为后面的统计/解码/ack 全是动画帧专用的。 */
    if (s_bin_kind == PCM_CHUNK_KIND) {
        handle_pcm_chunk();
        return;
    }
    /* kind=0x04：静帧图片 —— 一次性展示，不进 frame_decode 的动画双缓冲。 */
    if (s_bin_kind == NET_IMAGE_KIND) {
        handle_image_message();
        return;
    }

    s_status.rx_frames++;
    s_status.frame_bytes += s_bin_total;

    if (s_bin_kind != FRAME_KIND_ANIM) {
        ESP_LOGW(TAG, "帧 kind=0x%02X（期望 0x01 或 0x02），协议解析可能错位", s_bin_kind);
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

bool net_link_take_image(const uint8_t **jpeg, size_t *len, uint32_t *show_ms)
{
    if (s_img_lock == NULL || jpeg == NULL || len == NULL) {
        return false;
    }
    xSemaphoreTake(s_img_lock, portMAX_DELAY);
    bool got = s_img_ready && !s_img_busy;
    if (got) {
        s_img_ready = false;
        s_img_busy = true;
        *jpeg = s_img_buf;
        *len = s_img_len;
        if (show_ms != NULL) {
            *show_ms = s_img_show_ms;
        }
    }
    xSemaphoreGive(s_img_lock);
    return got;
}

void net_link_image_release(void)
{
    if (s_img_lock == NULL) {
        return;
    }
    xSemaphoreTake(s_img_lock, portMAX_DELAY);
    /* 释放时清 pending：解码失败/展示结束都不该把旧图再放一遍 */
    s_img_busy = false;
    s_img_ready = false;
    xSemaphoreGive(s_img_lock);
}

esp_err_t net_link_start(void) {
    if (s_started) {
        return ESP_OK;
    }
    const net_config_t *nc = net_config_get();
    if (!net_config_has_any()) {
        ESP_LOGW(TAG, "没有任何网络配置 —— 网络功能关闭（设置页可进配网模式）。");
        ESP_LOGW(TAG, "  屏幕其余功能不受影响；配网流程见 README「配网」一节。");
        return ESP_ERR_NOT_FOUND;
    }
    memset(&s_status, 0, sizeof(s_status));
    s_status.state = NET_LINK_WIFI;
    snprintf(s_status.bridge, sizeof(s_status.bridge), "%s:%u", nc->host, (unsigned)nc->port);

    /* 录音上行环放 PSRAM（128 KB ≈ 4 s）：够吸收 WiFi/TCP 的秒级抖动，避免句首被丢。 */
    if (s_tx_ring == NULL) {
        s_tx_ring = heap_caps_malloc(AUDIO_TX_RING_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_tx_ring == NULL) {
            ESP_LOGE(TAG, "录音上行环分配失败（%d KB PSRAM）", AUDIO_TX_RING_BYTES / 1024);
            return ESP_ERR_NO_MEM;
        }
    }

    /* 帧负载缓冲：断了可以重连，但缓冲只分配一次 */
    if (s_bin_buf == NULL) {
        s_bin_buf = heap_caps_malloc(NET_BIN_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_bin_buf == NULL) {
            ESP_LOGE(TAG, "帧负载缓冲分配失败（%d KB PSRAM）", NET_BIN_BUF_SIZE / 1024);
            return ESP_ERR_NO_MEM;
        }
    }
    /* 静帧图片缓冲 + 邮箱锁（只分配一次） */
    if (s_img_lock == NULL) {
        s_img_lock = xSemaphoreCreateMutex();
        if (s_img_lock == NULL) {
            ESP_LOGE(TAG, "静帧图片互斥量创建失败");
            return ESP_ERR_NO_MEM;
        }
    }
    if (s_img_buf == NULL) {
        s_img_buf = heap_caps_malloc(NET_IMAGE_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_img_buf == NULL) {
            ESP_LOGE(TAG, "静帧图片缓冲分配失败（%d KB PSRAM）", NET_IMAGE_BUF_SIZE / 1024);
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
}

/**
 * 停止网络任务与 WiFi 射频（时钟待机用；退出待机走整机重启，不在这里恢复）。
 *
 * 先让 net_task 自己退出（最多等 7.5 s：覆盖它正在 ws connect 的 6 s 超时），
 * 再从 LVGL 任务停 WiFi。之后 AP 断连、软件定时器与射频都关掉，只剩时钟。
 */
void net_link_suspend(void) {
    if (!s_started || s_suspend_req) {
        return;
    }
    s_suspend_req = true;
    const TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(7500);
    while (!s_net_parked && xTaskGetTickCount() < deadline) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (!s_net_parked) {
        ESP_LOGW(TAG, "net_task 未在超时内停下，仍继续关闭 WiFi");
    }
    const esp_err_t stop_err = esp_wifi_stop();
    const esp_err_t deinit_err = (stop_err == ESP_OK) ? esp_wifi_deinit() : ESP_FAIL;
    s_wifi_started = false;
    s_wifi_got_ip = false;
    s_status.state = NET_LINK_IDLE;
    s_status.wifi_connected = false;
    s_status.ws_connected = false;
    s_status.ip[0] = '\0';
    ESP_LOGW(TAG, "网络已关闭（时钟待机）：wifi_stop=%s wifi_deinit=%s%s",
             esp_err_to_name(stop_err), esp_err_to_name(deinit_err),
             s_net_parked ? "" : "（net_task 未确认退出）");
}
