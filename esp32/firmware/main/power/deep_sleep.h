/**
 * @file deep_sleep.h
 * @brief 自动关机：ESP32-S3 真 deep sleep（最低功耗）+ BOOT 按键唤醒。
 *
 * 设计取舍（第 38 批起）：生产待机的「深度睡眠」档位改名「自动关机」，不再显示
 * 时钟界面/不维持屏幕。关机 = `esp_deep_sleep_start()`：CPU/WiFi/音频/TF/灯/屏
 * 全部掉电，只保留 RTC 域（墙钟基准在 `hal_esp32.c` 用 RTC_NOINIT 保存，RTC 慢
 * 时钟在关机期间继续走时，唤醒后未连 bridge 也能显示正确时间）。
 *
 * 唤醒：只留 BOOT 键（GPIO0 EXT1 低电平）——FT6336G 手册实测 active 4.32 mA /
 * monitor 220 µA / sleep 55 µA，而 ESP32 深睡仅 ~10 µA 级；触摸唤醒会让待机电流
 * 高出几十倍。因此关机时把 TP_RST 拉低并 hold（触摸进复位），不做触摸唤醒。
 * 串口 `{"cmd":"sleep","timer":N}` 可临时加 RTC 定时唤醒做验收（生产路径不设置）。
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 本次启动是否由关机（真 deep sleep）唤醒，以及唤醒源。 */
typedef enum {
    DEEP_SLEEP_WAKE_NONE = 0, /**< 普通上电/复位/软件重启 */
    DEEP_SLEEP_WAKE_BOOT,     /**< BOOT 按键（GPIO0 EXT1 低电平） */
    DEEP_SLEEP_WAKE_TIMER,    /**< RTC 定时器唤醒（仅串口验收用，生产路径不设置） */
    DEEP_SLEEP_WAKE_OTHER,    /**< 其它 EXT1 源 */
} deep_sleep_wake_t;

/**
 * @brief 进入关机（真 deep sleep，不返回）。
 *
 * 调用前由 main.c 完成：落盘/停播放/卸 TF/关背光与灯/关音频与唤醒词。
 * 本函数保持 TP_RST 低（触摸复位省电）、AUDIO_EN 高（关功放）、BOOT 上拉 +
 * EXT1 低唤醒，然后在需要时加验收 timer，最后 `esp_deep_sleep_start()`。
 *
 * @param reason       日志原因（"息屏超时" / "串口调试请求"）
 * @param test_timer_s >0 时 N 秒后定时唤醒（验收用）；0 = 只等 BOOT 按键
 */
void deep_sleep_enter(const char *reason, uint32_t test_timer_s) __attribute__((noreturn));

/** 读唤醒原因（可在 app_main 很早就调用；普通启动返回 NONE）。 */
deep_sleep_wake_t deep_sleep_wake_cause(void);

/** 唤醒原因的中文短名（日志用，永不为 NULL）。 */
const char *deep_sleep_wake_name(deep_sleep_wake_t why);

/** 累计深睡唤醒次数（RTC 内存，普通上电从 0 开始）。 */
uint32_t deep_sleep_wake_count(void);

/** RTC 启动序号（每上电/唤醒 +1；掉电归零）——验收确认"确实重启过"。 */
uint32_t deep_sleep_boot_seq(void);

#ifdef __cplusplus
}
#endif
