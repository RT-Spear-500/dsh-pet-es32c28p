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
