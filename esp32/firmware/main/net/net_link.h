/**
 * @file net_link.h
 * @brief 设备网络链路：WiFi ⇒ WebSocket ⇒ 与 bridge 的协议会话。
 *
 * 对上层（app_main / 状态机）只暴露三件事：启动、读状态、读"最近一条下行消息"。
 * 全部网络行为跑在 **Core0 的 net_task** 里，绝不碰 LVGL —— 跨核只通过
 * `net_link_get_status()` 拷一份快照（结构体小、无锁、允许短暂撕裂）。
 *
 * 分层（见 docs/architecture.md、docs/protocol.md）：
 *   wifi_sta.c  —— 连 WLAN、拿 IP、断线重连、RSSI
 *   ws_link.c   —— 在 esp_transport_ws 上跑协议：hello / ping / state / 帧计数
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 链路状态机。数值单调递增，便于日志与 UI 用"到达过某级"判断。 */
typedef enum net_link_state {
    NET_LINK_IDLE = 0,   /**< 未启动 */
    NET_LINK_WIFI,       /**< 正在连 WiFi / 等 IP */
    NET_LINK_WS,         /**< 已拿到 IP，正在建 WebSocket */
    NET_LINK_READY,      /**< 已收到 welcome，协议会话建立 */
    NET_LINK_STATE_COUNT
} net_link_state_t;

/** 链路状态快照（给 UI 用；每个字段尽量是单字/小整数，减少撕裂窗口）。 */
typedef struct net_link_status {
    net_link_state_t state;
    bool wifi_connected;
    bool ws_connected;
    int8_t rssi;              /**< dBm，0 表示未知 */
    char ip[16];              /**< 本机 IP 字符串 */
    char bridge[24];          /**< "host:port" */
    uint32_t rx_text;         /**< 收到的文本消息数 */
    uint32_t rx_frames;       /**< 收到的二进制帧数 */
    uint32_t frame_bytes;     /**< 累计帧字节数（用来验证带宽） */
    uint32_t last_ack_ms;     /**< 最近一次 frame_ack 的发送阻塞耗时（毫秒） */
    int8_t tx_dbm;            /**< 当前最大发射功率（dBm，-1 未知） */
    int8_t ps_mode;           /**< WiFi 省电模式：0=关，1=最小调制，2=最大调制 */
    uint32_t reconnects;      /**< 重连次数 */
    char last_msg[96];        /**< 最近一条下行消息的类型与摘要（调试用） */

    /* ── 从 bridge 的 state 投影里解出来的宠物状态（M3 用来驱动动画/气泡）── */
    char pet_name[24];        /**< 当前宠物名，如 "Claude" */
    char pet_anim[24];        /**< 当前动画名，如 "待机呼吸休闲" */
    int8_t work;              /**< 工作状态档位（0=闲，越大越忙；-1 未知） */
    bool sleeping;            /**< 是否进入睡眠 */
} net_link_status_t;

/**
 * @brief 启动网络链路（建 net_task 到 Core0）。
 *
 * 需要 NVS 已初始化、默认 event loop 已创建（app_main 里做）。
 * 若凭据文件缺失（wifi_credentials.h 不存在），只打一条警告并返回 ESP_ERR_NOT_FOUND，
 * 固件其余部分照常运行 —— 不能因为没配网就黑屏。
 */
esp_err_t net_link_start(void);

/** @brief 拷一份当前链路状态（可从任意任务调用）。 */
void net_link_get_status(net_link_status_t *out);

/**
 * 请求向上游发送一条 `{"t":"cmd","op":...}`（菜单/摸摸头等设备发起的动作）。
 *
 * **线程安全**：只置一个待发标志，真正的写入由 net_task 在 WS 循环里完成 ——
 * esp_transport 的写不是线程安全的，从 LVGL 任务直接写会和心跳打架。
 *
 * @param op 协议规定的操作名，如 "pet"（摸摸头）
 * @return false 表示当前没连上（命令丢弃，调用方应给本地反馈）
 */
bool net_link_send_cmd(const char *op);

/**
 * @brief 取走一条待显示的台词（来自 bridge 的 `say` / `toast` 消息）。
 *
 * 网络任务不能碰 LVGL，所以它只把文字放进单槽邮箱，由 lvgl_task 每拍调用本函数
 * 取走并 `ui_set_bubble_text()`。返回 false 表示没有新台词。
 */
bool net_link_take_say(char *buf, size_t len);

/** @brief 状态枚举 → 短名（"idle"/"wifi"/"ws"/"ready"），给日志与 UI 用。 */
const char *net_link_state_name(net_link_state_t state);

#ifdef __cplusplus
}
#endif
