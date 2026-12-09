/**
 * @file idle_anim.h
 * @brief 待机小动作：没人操作、宠物空闲时，随机播一个资源包里的彩蛋动画。
 *
 * 为什么要它：板子平时只在"待机呼吸休闲"一个循环里呼吸，和 PC 桌宠相比少了
 * **自主行为**（PC 渲染器会时不时自己做个动作）。资源包里已经烘焙了 115 个动画，
 * 其中大部分（吃包子/写代码/放风筝/打瞌睡…）平时根本不会被 /state 选中 ——
 * 这个模块就是让它们在"闲得发慌"的时候自己冒出来，把板子从"会呼吸的相框"变成
 * "有自己小动作的宠物"。
 *
 * 优先级与边界（重要）：
 *   - 只在**完全空闲**时触发：没有在听/说/干活/睡觉、没开设置页、屏幕没全灭
 *     （暗屏 12% 时也播，起来倒杯水回来能看到它在玩；全灭才停）、当前没有别的
 *     一次性动作（bridge 点击回应/用户戳的回应）、说话表情没占着舞台。
 *
 *   - **节奏对齐 PC 桌宠**（第 21 批）：桌宠是"随机动作链"——播完一段立刻掷骰下一段，
 *     只有 10% 概率回到待机呼吸；板子这边做不到 0 间隔（要留呼吸感），改成
 *     首段 3~8 s、段间 1.5~6 s。看起来应是"一直在自己玩"，而不是每分钟动一下。
 *   - 走 `local_play_start_ambient()`（环境动画语义）：bridge 的语义状态动画
 *     （工作/睡觉/待机）一到会立刻把它顶掉；用户戳宠物走 override，优先级更高。
 *   - 小动作播完由本地播放器自动回落到待机循环，本模块只负责计时和挑选。
 *
 * 调用方式：`idle_anim_init()` 一次；LVGL 任务每拍调 `idle_anim_tick()`（内部
 * 只在到点时才遍历资源包，稳定期只是几次比较，开销可忽略）。
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 每拍由应用层填的"现在能不能自己玩"上下文。除 screen_on 外都是"true 表示别播"。 */
typedef struct idle_anim_ctx {
    bool sleeping;          /**< bridge 说宠物在睡觉 */
    bool working;           /**< bridge 说在干活（work > 0） */
    bool speaking;          /**< TTS 朗读中 / 气泡打字中 */
    bool speech_face_active;/**< 说话表情正占着舞台（含 2600 ms 宽限） */
    bool recording;         /**< 正在录音 */
    bool settings_visible;  /**< 设置页打开着 */
    bool screen_on;         /**< 屏幕未全灭（暗屏也播；熄屏不播，省电） */
    bool one_shot_busy;     /**< 本地正播一次性动作（bridge 环境动画 / 用户点击回应） */
    bool hold;              /**< 播放器舞台被 hold（别的模块接管中） */
} idle_anim_ctx_t;

/** 初始化（资源包挂载之后调）：统计候选动画；候选不足时本模块自动休眠。 */
void idle_anim_init(void);

/** 设置页开关（默认开）。关闭后不再触发新的小动作，正在播的让它自然播完。 */
void idle_anim_set_enabled(bool on);

/** 是否开启。 */
bool idle_anim_enabled(void);

/** 当前正在播的"待机小动作"是不是本模块发起的（说话表情接管判断用）。 */
bool idle_anim_is_active(void);

/** LVGL 每拍调用。now_ms 用与 main 相同的毫秒时钟（esp_timer）。 */
void idle_anim_tick(uint32_t now_ms, const idle_anim_ctx_t *ctx);

#ifdef __cplusplus
}
#endif
