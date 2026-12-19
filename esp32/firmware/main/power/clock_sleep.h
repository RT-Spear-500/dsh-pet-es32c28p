/**
 * @file clock_sleep.h
 * @brief 低功耗时钟待机（原「深度睡眠」档位的时钟化实现）。
 *
 * 进入后：屏幕只显示大字时钟（低背光），WiFi/状态灯/TF 卡/音频/唤醒词全部关闭，
 * CPU 在两次整分刷新之间走 ESP32-S3 light sleep（GPIO 唤醒：BOOT 键或触摸 INT）。
 * 触摸屏幕 / 按 BOOT / 验收定时器任一触发 → 记录唤醒来源并整机重启回正常模式。
 *
 * 为什么不是 μA 级 deep sleep：要保留可见时钟，LCD 与背光必须继续供电，CPU 不能
 * 掉电；这里用 light sleep 把射频与 CPU 大头砍掉，同时让屏幕继续显示时间。
 */

#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 退出时钟待机的原因（RTC 内存跨重启保留，给启动日志与 sleepinfo 用）。 */
typedef enum {
    CLOCK_SLEEP_WAKE_NONE = 0,
    CLOCK_SLEEP_WAKE_TOUCH,
    CLOCK_SLEEP_WAKE_BOOT,
    CLOCK_SLEEP_WAKE_TIMER,
} clock_sleep_wake_t;

/**
 * 进入时钟待机（不返回；退出时整机重启）。
 *
 * @param reason       日志原因（"息屏超时" / "串口调试请求"）
 * @param test_timer_s >0 时 N 秒后自动退出（串口验收用）；0 = 只等触摸/BOOT
 */
void clock_sleep_enter(const char *reason, uint32_t test_timer_s) __attribute__((noreturn));

/** 上次退出时钟待机的原因（冷启动/普通复位为 NONE）。 */
clock_sleep_wake_t clock_sleep_last_wake(void);

/** 退出原因的短中文名（永不为 NULL）。 */
const char *clock_sleep_wake_name(clock_sleep_wake_t why);

/** 累计退出时钟待机次数（RTC 内存，掉电归零）。 */
uint32_t clock_sleep_wake_count(void);

/** 时钟待机期间背光百分比（低亮，便于夜间当钟看）。 */
#define CLOCK_SLEEP_BRIGHT_PERCENT 12

#ifdef __cplusplus
}
#endif
