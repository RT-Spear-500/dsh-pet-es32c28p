/**
 * @file local_play.h
 * @brief 本地播放引擎：从 flash 资源包逐帧解码热点动画，**不经过网络**。
 *
 * 为什么需要它：推流受 WiFi 链路吞吐限制（实测 ack 往返 84~150 ms / 6 KB 一帧，
 * 约 7 fps），而热点动画（待机呼吸、点击回应、工作状态）占了全部观看时间的 95%。
 * 把热点动画放进 flash 直读直解，帧率完全取决于解码速度（实测 21~26 ms/帧 → 24 fps
 * 够用），且断网、待机、开机瞬间都能播。长尾动画仍走推流。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#include "assets/local_assets.h"

#define LOCAL_PLAY_TASK_STACK 6144
#define LOCAL_PLAY_TASK_PRIO 5
#define LOCAL_PLAY_TASK_CORE 0 /**< 与网络/解码同核，LVGL 独占另一核 */

/** 单帧 JPEG 缓冲上限（彩色 ~4 KB，遮罩 ~1 KB，留足余量） */
#define LOCAL_PLAY_FRAME_BYTES (12 * 1024)

esp_err_t local_play_init(void);

/**
 * 开始播放本地动画（按名字查资源包）。
 *
 * 若同名动画不存在返回 false，调用方应回退到推流路径。
 *
 * @param name  动画名（与 bridge 的 anim.name 一致）
 * @param fps   目标帧率（0 = 用资源包里的原始 fps）
 * @param loop  是否无限循环（待机类为 true；点击回应类播完停在最后一帧）
 */
bool local_play_start(const char *name, uint8_t fps, bool loop);

/**
 * 临时"持有舞台"：置位后 `local_play_start()` 一律**不换动画**（假装成功返回 true）。
 *
 * 用途：说话表情期间（P0）不让 bridge 的 anim 轮换把表情顶掉；结束后解除再恢复。
 * 置位期间新的动画请求会被丢弃（不是排队），恢复由调用方负责。
 */
void local_play_set_hold(bool hold);

/** 暂停/恢复本地动画；暂停时保留当前画面，恢复后从当前帧继续。 */
void local_play_set_paused(bool paused);

/**
 * 环境动画（PC 桌宠的点击回应等）：当前若有一次**一次性动作**在播，只排队不打断，
 * 等它播完再接上（只留最新一条）。语义状态动画用 `local_play_start()`（可立刻切）。
 */
bool local_play_start_ambient(const char *name, uint8_t fps, bool loop);

/**
 * 给**下一段**排队（链式播放）：当前这一段（通常是一次性动作）正常播完后，
 * 不回落待机，而是直接接上 
ame。
 *
 * 为什么需要它：互动菜单的「睡觉」是 睡觉-开始 → 睡觉-循环 两段 —— 中间如果
 * 插一帧待机呼吸（默认回落路径），角色会先站起来再躺下，看起来像穿帮。
 *
 * 语义：
 *   - 只排一段（再调一次覆盖）；新命令（local_play_start / stop / override）会作废它；
 *   - 若 
ame 在资源包里不存在，等价于没排（照常回落待机）；
 *   - 必须在当前动画已在播时调用才有意义（菜单是先 start 再 queue_next）。
 *
 * @param fps 0 = 用资源包原始帧率
 * @param loop 接上的那一段是否循环（睡觉-循环 = true）
 * @return true 表示已记下（不代表该动画一定存在）
 */
bool local_play_queue_next(const char *name, uint8_t fps, bool loop);

/** 同 `local_play_start`，但**绕过 hold**（用户在说话表情期间戳宠物用）。 */
bool local_play_start_override(const char *name, uint8_t fps, bool loop);

/**
 * 停止播放并**等到播放任务真的停下**（最多 timeout_ms）。
 *
 * 为什么需要同步版：重扫资源包/关文件句柄前必须保证没有帧还在读卡。
 * 返回 true 表示已停（或本来就没在播）；false = 超时（调用方应放弃本次重扫）。
 */
bool local_play_stop_wait(uint32_t timeout_ms);

/** 停止播放（保留画面在最后一帧）。 */
void local_play_stop(void);

/** 当前正在播放的本地动画（没在播/已结束返回 NULL）。UI 用它取锚点。 */
const local_anim_t *local_play_current_anim(void);

/** 是否正在本地播放。 */
bool local_play_active(void);

/**
 * 当前播放的是不是"循环动画"（待机/呼吸这类常驻状态）。
 *
 * 用途：本地一次性动作（摸头回应、派活回应等）播放期间，屏幕应该归它 —— 网络推流
 * 此时若继续画另一套动画，两者会以帧粒度互相盖掉，表现就是"点一下闪一下/撕裂"。
 * 所以 `local_play_active() && !local_play_is_looping()` 时，推流帧直接丢。
 */
bool local_play_is_looping(void);

/** 当前播放的动画名（未播放时返回空串）。 */
const char *local_play_current(void);

/** 已播放帧数 / 解码失败帧数（诊断用）。 */
void local_play_get_stats(uint32_t *played, uint32_t *errors, uint32_t *avg_ms);

/**
 * @brief 取走"读盘熔断"事件（第 27 批）。
 *
 * 播放任务连续 `LOCAL_PLAY_READ_FAIL_LIMIT` 帧读不到数据时会停播并置位这个标志；
 * 主循环（LVGL 任务）下一拍取走，做两件事：请求 SD 立即重探 + 重启待机动画，
 * 把"永久卡在同一帧"降级成"一次短暂停顿"。
 *
 * @param name     输出：熔断时正在播的动画名（可为 NULL）
 * @param name_cap 输出缓冲大小
 * @return true 表示本次取到了一次熔断事件（取走后自动清零）
 */
bool local_play_take_stall(char *name, size_t name_cap);
