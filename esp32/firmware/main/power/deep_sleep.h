/**
 * @file deep_sleep.h
 * @brief 真 deep sleep 的唤醒原因诊断（旧入口已由 power/clock_sleep 时钟待机取代）。
 *
 * 现在只有低电安全关机还会直接 esp_deep_sleep_start()（无唤醒源）；这里保留
 * 上电/唤醒原因解析，供启动日志与串口 sleepinfo 诊断用。
 */

#pragma once

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 本次启动是否由深睡唤醒，以及唤醒源。 */
typedef enum {
    DEEP_SLEEP_WAKE_NONE = 0, /**< 普通上电/复位/低电关机后手动重启 */
    DEEP_SLEEP_WAKE_TOUCH,    /**< 触摸屏 INT(GPIO17) 拉低唤醒 */
    DEEP_SLEEP_WAKE_TIMER,    /**< RTC 定时器唤醒（仅串口验收用，生产路径不设置） */
    DEEP_SLEEP_WAKE_OTHER,    /**< 其它 EXT1 源（预留给以后加按键） */
} deep_sleep_wake_t;

/** 读唤醒原因（可在 app_main 很早就调用；普通启动返回 NONE）。 */
deep_sleep_wake_t deep_sleep_wake_cause(void);

/** 唤醒原因的中文短名（日志用，永不为 NULL）。 */
const char *deep_sleep_wake_name(deep_sleep_wake_t why);

/** 本次启动是否由深睡唤醒的累计次数（RTC 内存，普通上电从 0 开始）。 */
uint32_t deep_sleep_wake_count(void);

/** RTC 启动序号（每上电/唤醒 +1；掉电归零）——验收时用来确认"确实重启过"。 */
uint32_t deep_sleep_boot_seq(void);

#ifdef __cplusplus
}
#endif
