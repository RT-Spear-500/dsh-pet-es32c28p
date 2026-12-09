/**
 * @file power_mgr.h
 * @brief 屏幕省电：无操作 → 降亮度 → 关背光，触摸/语音唤醒。
 *
 * 为什么需要：2.8" 屏常亮一天是瓦级功耗，桌上宠物大多数时间是"看着你"而不是
 * "被你看"。分级策略比"屏保动画"省电得多，也比直接熄屏温和：
 *
 *   AWAKE(100%) --无触摸 45 s--> DIM(12%) --再 45 s--> OFF(0%，全灭)
 *   任意触摸 / 语音事件 / TTS 朗读 → 立刻回到 AWAKE
 *
 * 触摸唤醒的细节：**全灭时的那一下触摸只用来点亮屏幕，不传给 LVGL**（否则用户
 * 盲点一下会顺手把宠物戳一下，像误触）。暗屏（DIM）时不吞 —— 他能看见画面，
 * 这一下就该正常响应，同时亮度恢复。
 *
 * 指示灯（led_status）跟随**全灭档**：DIM 时照常呼吸（还看得见画面），
 * 到了 OFF 就一起熄灭 —— 夜里桌上留一颗呼吸灯既打扰又费电；亮屏后自动恢复。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

/** 初始化：记录活动时刻 + 背光 100%。 */
void power_mgr_init(void);

/**
 * @brief 配置省电档位（启动时/设置页改动时调用）。
 *
 * @param awake_pct   常亮亮度百分比 20..100
 * @param dim_after_ms 无操作多久降到暗屏；0 = 不降（仅当 off_after_ms 也 > 0 时用于直接熄屏）
 * @param off_after_ms 无操作多久全灭；0 = 不熄屏（常亮）
 *
 * 两个 0 的组合：dim=0 & off=0 → 常亮；dim=0 & off>0 → 到点直接全灭。
 * 档位生效后立刻按当前 idle 时长重算一次（改设置能马上看到效果）。
 */
void power_mgr_set_profile(uint8_t awake_pct, uint32_t dim_after_ms, uint32_t off_after_ms);

/** 当前档位（给设置页/日志回读）：任一 out 可为 NULL。 */
void power_mgr_get_profile(uint8_t *awake_pct, uint32_t *dim_after_ms, uint32_t *off_after_ms);

/**
 * @brief LVGL 循环每拍调用：更新亮度分级。
 *
 * 内部自己处理"什么时候降/什么时候灭"，调用方不需要计时。
 */
void power_mgr_tick(void);

/** 记录一次用户活动（触摸、按键、语音、派活事件…）：任何分级立刻回到 AWAKE。 */
void power_mgr_note_activity(void);

/**
 * @brief HAL 在检测到"手指刚按下"时调用。
 *
 * @return true 表示这次触摸只用于**唤醒息屏**，调用方应当把它吞掉（不传给 LVGL）；
 *         false 表示正常触摸，照常上报。
 */
bool power_mgr_touch_wake(void);

/** 屏幕当前是否全灭（息屏）。 */
bool power_mgr_screen_off(void);

/** 屏幕当前是否处于常亮档（AWAKE，既没暗屏也没熄屏）。给"待机小动作"判断用户是否在看。 */
bool power_mgr_awake(void);

/** 当前亮度百分比（0~100），给日志/诊断用。 */
uint8_t power_mgr_brightness(void);
