/**
 * @file ui_clock.h
 * @brief 时钟待机界面：全屏深色底 + 大字 HH:MM + 日期。
 *
 * 固件进入低功耗时钟待机（原「深度睡眠」档位）时调用 ui_clock_show()，
 * 之后每到一个整分调 ui_clock_update()。它是盖在现有界面之上的顶层遮罩，
 * 不销毁原控件，因此不需要恢复逻辑（退出待机 = 整机重启）。
 */

#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 创建并显示时钟遮罩（幂等；可在 ui_app_init() 之后任意时刻调用）。 */
void ui_clock_show(void);

/** 按 HAL 墙钟刷新时间/日期并立即把脏区刷到屏（未校准时显示 --:--）。 */
void ui_clock_update(void);

/** 当前是否已创建时钟遮罩。 */
bool ui_clock_visible(void);

#ifdef __cplusplus
}
#endif
