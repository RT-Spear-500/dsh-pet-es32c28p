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
    char bridge[72];          /**< "host:port"（host 最长 63 字节，运行时配网后可换 PC） */
    uint32_t rx_text;         /**< 收到的文本消息数 */
    uint32_t rx_frames;       /**< 收到的二进制帧数 */
    uint32_t frame_bytes;     /**< 累计帧字节数（用来验证带宽） */
    uint32_t rx_pcm_chunks;   /**< 收到的 TTS 播放分片数（二进制 kind=0x02） */
    uint32_t rx_pcm_bytes;    /**< 累计 TTS 播放 PCM 字节数 */
    uint32_t last_ack_ms;     /**< 最近一次 frame_ack 的发送阻塞耗时（毫秒） */
    int8_t tx_dbm;            /**< 当前最大发射功率（dBm，-1 未知） */
    int8_t ps_mode;           /**< WiFi 省电模式：0=关，1=最小调制，2=最大调制 */
    uint32_t ping_rtt_ms;     /**< 最近一次心跳 ping→pong 往返（毫秒） */
    uint32_t ping_rtt_max_ms; /**< 本次开机以来最大心跳往返（毫秒） */
    uint32_t reconnects;      /**< 重连次数 */
    char last_msg[96];        /**< 最近一条下行消息的类型与摘要（调试用） */

    /* ── 从 bridge 的 state 投影里解出来的宠物状态（M3 用来驱动动画/气泡）── */
    char pet_name[24];        /**< 当前宠物名，如 "Claude" */
    char pet_anim[24];        /**< 当前动画名，如 "待机呼吸休闲" */
    int8_t work;              /**< 工作状态档位（0=闲，越大越忙；-1 未知） */
    bool sleeping;            /**< 是否进入睡眠 */

    /* ── bridge 在 welcome.ui 里下发的气泡分页停留策略（0 = 没配，设备用默认值）── */
    uint32_t page_hold_ms;          /**< 每页固定停留 / 按字数时的上限（毫秒） */
    uint32_t page_hold_per_char_ms; /**< 每字毫秒；0 = 不按字数，用固定值 */
} net_link_status_t;

/**
 * @brief 启动网络链路（建 net_task 到 Core0）。
 *
 * 需要 NVS 已初始化、默认 event loop 已创建（app_main 里做）。
 * WiFi/bridge 配置来自运行时配网模块（settings/net_config.h）：NVS `pet_net` 优先、
 * 出厂头文件 `net/wifi_credentials.h` 兜底。两者都没有时返回 ESP_ERR_NOT_FOUND，
 * 固件其余部分照常运行（不能因为没配网就黑屏），并由 main 引导进配网模式。
 */
esp_err_t net_link_start(void);

/**
 * @brief 停止 net_task 与 WiFi 射频（时钟待机用）。
 *
 * 单向操作：退出时钟待机走整机重启重新初始化网络。未启动网络时为空操作。
 */
void net_link_suspend(void);

/** @brief 拷一份当前链路状态（可从任意任务调用）。 */
void net_link_get_status(net_link_status_t *out);

/**
 * @brief 运行期开关 WiFi 省电（`WIFI_PS_MIN_MODEM`）。
 *
 * 背景：省电打开后站点只在 beacon 周期醒来收缓存帧，推流/心跳的往返会变得很不稳定
 * （见 docs/bring-up.md §14 的实测数据）。默认关闭；这里提供运行期开关，
 * 供设置页做"省电优先"的取舍，也方便现场对比 RTT/帧率，不用重烧。
 *
 * 未启动/未连上时只记请求，WiFi 启动时自动应用。
 */
void net_link_set_wifi_ps(bool enable);

/** 当前请求的省电开关（回读设置页用）。 */
bool net_link_wifi_ps_enabled(void);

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
 * @brief 取走一条待显示的台词（来自 bridge 的 `say` / `toast` / `state.pet.say`）。
 *
 * **空串表示"收起气泡"**：bridge 会在台词的展示时长（`duration`，缺省 10 s）到了之后
 * 把 `state.pet.say` 置空；设备据此清掉气泡，否则一句话会永远挂在屏幕上（"空闲时对话框被占用"）。
 *
 * @param hold_ms 可选输出：这条台词自带的展示时长（毫秒，0 = bridge 没给）。
 *                 `state.pet.say` 的时长来自 say 叶子的 `duration`（bridge 在投影里以
 *                `sayDurMs` 下发）；`toast` 消息可带 `duration` 字段。设备侧还有兜底
 *                超时，桥接端漏发/网络丢包也不会让气泡永久停留。
 *
 * 网络任务不能碰 LVGL，所以它只把文字放进单槽邮箱，由 lvgl_task 每拍调用本函数
 * 取走并 `ui_set_bubble_text()`。返回 false 表示没有新台词。
 */
#define NET_SAY_MAX 512 /**< 台词上限：bridge 侧 120 码点 ≈ 360 B，必须留足否则长文本永远分不了页 */

bool net_link_take_say(char *buf, size_t len, uint32_t *hold_ms);

/**
 * @brief 调试注入一条网络台词（走与 bridge 台词完全相同的邮箱/归属/到期路径）。
 *
 * 只给串口 `{"cmd":"saysim","text":"...","holdMs":N}` 用：没有 bridge 也能回归
 * "气泡收到 → 到点自己收起 → 空内容隐藏整框"这条链路，包括 holdMs=0 的兜底超时。
 */
void net_link_debug_inject_say(const char *text, uint32_t hold_ms);

/** @brief 状态枚举 → 短名（"idle"/"wifi"/"ws"/"ready"），给日志与 UI 用。 */
const char *net_link_state_name(net_link_state_t state);

/*────────────────────────────────────────────────────────────────────────────
 * M5：语音入口（按住说话 → 上行 PCM → ASR → 确认闸 → 派活）
 *
 * 线程约定和 `net_link_send_cmd` 一样：**所有 esp_transport 写入只在 net_task 里发生**。
 * LVGL 任务/录音任务只往队列里放东西，绝不直接写 socket（写会和心跳打架）。
 *──────────────────────────────────────────────────────────────────────────*/

/** 语音相关事件（net_task 产出，LVGL 任务消费后更新气泡/确认条）。 */
typedef enum net_voice_event_type {
    NET_VOICE_ASR_TEXT = 0, /**< 识别出文字：该弹确认条了 */
    NET_VOICE_ASR_FAIL,     /**< 识别失败（没听清/网络错误） */
    NET_VOICE_TASK,         /**< 派活进度：phase 见下 */
} net_voice_event_type_t;

/** 派活进度（对应 bridge 的 `task{phase}`）。 */
typedef enum net_task_phase {
    NET_TASK_NEED_CONFIRM = 0, /**< bridge 要求确认（我们打包时已带 confirm，正常不会出现） */
    NET_TASK_STARTED,
    NET_TASK_WORKING,
    NET_TASK_DONE,
    NET_TASK_ERROR,
} net_task_phase_t;

typedef struct net_voice_event {
    net_voice_event_type_t type;
    net_task_phase_t phase; /**< 仅 NET_VOICE_TASK 有意义 */
    /**
     * 识别文本 / 进度文案 / 派活结果摘要。
     *
     * 大小由**最长那一路**决定：派活结果走 bridge 的 summarizeTaskText()，上限
     * TASK_RESULT_SUMMARY_MAX_CP = 100 码点。100 个汉字 = 300 B，全用 4 字节
     * emoji 也只有 400 B。原来这里是 112 B，结果 93 个汉字的回复（279 B）在入队
     * 时就被悄悄砍成 37 个汉字 —— 而语音是拿**完整摘要**合成的，于是用户看到
     * "文字被截断、语音却念全了"。这里必须 ≥ 401 B，留到 416。
     */
    char text[416];
} net_voice_event_t;

/**
 * @brief 取一条语音事件（LVGL 任务调用）。
 * @return false 表示队列空。
 */
bool net_link_take_voice_event(net_voice_event_t *out);

/**
 * @brief 把一段录音 PCM（16 kHz / 单声道 / int16）塞进上行环。
 *
 * 录音任务每 20 ms 调一次（320 采样）。环满时**丢最旧的**并返回 false：
 * 宁可让用户看到"网络跟不上"，也不要让录音任务阻塞在网络上。
 */
bool net_link_audio_push(const int16_t *samples, size_t count);

/**
 * @brief 结束录音：net_task 把环里剩余数据发完后，再发一条 `asr_commit`。
 * @param dur_ms 录音时长（bridge 用它做日志/对齐，可给 0）
 */
bool net_link_audio_commit(uint32_t dur_ms);

/**
 * @brief 放弃当前录音：丢掉本地没发完的采样，并通知 bridge 丢弃这一句的录音。
 *
 * 唤醒自动录音在"没听到人声 / 太短"时会整句作废。如果什么都不告诉 bridge，
 * 它那边的录音器会一直留着这半句，下一句的采样接在后面，最终把两次（甚至
 * 三次）说的内容拼进同一个 WAV。所以作废必须显式发 `asr_cancel`。
 */
void net_link_audio_abort(void);

/**
 * @brief 开始一次新录音：分配新序号并通知 bridge 重置录音器。
 *
 * 识别是异步的，上一句的 asr_text 可能在用户已经开始说下一句时才回来。
 * 录音开始时调一次：设备立即只期待新序号的结果、清掉上一句没发完的本地采样；
 * net_task 会先发 `asr_begin{utt}`，bridge 据此重置录音器并作废旧结果。这样
 * 即使上一句的 commit 还没发出去 / 被作废，两句话的音频也不会拼进同一个 WAV。
 */
void net_link_audio_begin(void);

/** @brief 环里还没发出去的采样数（诊断/背压用）。 */
size_t net_link_audio_pending(void);

/**
 * @brief 派活给 DSH。
 * @param confirm false 时 bridge 只回 `task{phase:"need_confirm"}`（协议 §4 的确认闸）
 */
bool net_link_send_dispatch(const char *task, bool confirm);

/*────────────────────────────────────────────────────────────────────────────
 * M7.15：对话（不派活）/ 碎碎念 / 配图
 *──────────────────────────────────────────────────────────────────────────*/

/**
 * @brief 发一条 `{"t":"chat","text":...}`：只聊天，不派活（协议 §4）。
 *
 * 桌面版「对话」菜单走的是 DSH `/chat`：回复写回宠物气泡，聊天记录与派活会话是
 * 分开的。设备端的「对话（不干活）」菜单先用一句话把模式打开，下一次按住说话
 * 识别出来的文本就**只**走本函数，不弹确认条、不进派活流程。
 *
 * @return false 表示当前没连上（调用方应给本地反馈）
 */
bool net_link_send_chat(const char *text);

/**
 * @brief 发 `{"t":"cmd","op":"image","args":{"name":"..."}}`：让 bridge 下发一张配图。
 *
 * @param name 表情包名（桌面版 meme key，空/NULL = 让 bridge 随机挑）
 */
bool net_link_send_cmd_image(const char *name);

/**
 * @brief 取走一张待展示的静帧图片（kind=0x04，LVGL 任务调用）。
 *
 * 成功返回后 `*jpeg` 指向 PSRAM 图片缓冲，**有效期到 {@link net_link_image_release}**；
 * 取走期间新图会被丢弃（图片是一次性展示，不需要排队）。
 *
 * @param jpeg     [out] JPEG 起址
 * @param len      [out] JPEG 字节数
 * @param show_ms  [out] bridge 建议的展示时长（0 = 设备默认 6000 ms）
 * @return true 有图可取
 */
bool net_link_take_image(const uint8_t **jpeg, size_t *len, uint32_t *show_ms);

/** @brief 释放静帧图片邮箱（解码/展示完成后调用；清掉 busy 让下一张能进来）。 */
void net_link_image_release(void);

/**
 * @brief 调试注入：模拟一次「ASR 识别成功」事件（串口 `asr` 命令用）。
 *
 * 走的是 bridge 下行完全相同的语音事件队列，所以能验证"识别文本 → 确认条
 * （派活/对话/算了）"整条链路，而不需要真的对着麦克风说话。
 *
 * @param text 识别文本（非空）
 * @return false 参数为空
 */
bool net_link_debug_asr_text(const char *text);

#ifdef __cplusplus
}
#endif
