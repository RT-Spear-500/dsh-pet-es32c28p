/**
 * @file deep_sleep.c
 * @brief 真 deep sleep 的唤醒原因诊断（生产待机已改为 clock_sleep 时钟待机）。
 *
 * 现在只有低电安全关机 `power_off_graceful()` 还会走真 deep sleep（无唤醒源，
 * 按复位键恢复）；本文件仅保留启动时的唤醒原因解析供 sleepinfo 诊断，
 * 旧的「EXT1 触摸唤醒 + 定时验收」入口已随第 37 批时钟待机移除。
 */

#include "power/deep_sleep.h"

#include <stdint.h>

#include "bsp/bsp_pins.h"
#include "esp_attr.h"
#include "esp_sleep.h"

/* 深睡次数（RTC 内存，掉电丢失）：唤醒后能看出"这是睡过几次了"，也方便排查
 * "刚睡下就被唤醒"的抖动（次数会飞快增长）。 */
RTC_DATA_ATTR static uint32_t s_deep_wake_count;
/** RTC 启动序号：每次上电/唤醒都 +1，用来在串口查询里区分"真的重启过"和"没睡/没醒"。 */
RTC_DATA_ATTR static uint32_t s_boot_seq;
/** 唤醒原因只在启动时可靠（IDF 的 causes 寄存器读一次后会被清），这里缓存首次结果。 */
static bool s_wake_cached;
static deep_sleep_wake_t s_wake_why;

deep_sleep_wake_t deep_sleep_wake_cause(void)
{
    if (s_wake_cached) {
        return s_wake_why;
    }
    s_wake_cached = true;
    s_wake_why = DEEP_SLEEP_WAKE_NONE;
    s_boot_seq++;
    /* IDF 6.1 起 esp_sleep_get_wakeup_cause() 已废弃，改用位图（一次可能多个源）。 */
    const uint32_t causes = esp_sleep_get_wakeup_causes();
    if ((causes & BIT(ESP_SLEEP_WAKEUP_EXT1)) != 0) {
        /* EXT1 状态位按 RTC GPIO 编号；GPIO17 = 触摸 INT。 */
        const uint64_t status = esp_sleep_get_ext1_wakeup_status();
        if ((status & (1ULL << BSP_TP_INT)) != 0) {
            s_wake_why = DEEP_SLEEP_WAKE_TOUCH;
        } else {
            s_wake_why = DEEP_SLEEP_WAKE_OTHER;
        }
    } else if ((causes & BIT(ESP_SLEEP_WAKEUP_TIMER)) != 0) {
        s_wake_why = DEEP_SLEEP_WAKE_TIMER;
    }
    if (s_wake_why != DEEP_SLEEP_WAKE_NONE) {
        s_deep_wake_count++;
    }
    return s_wake_why;
}

const char *deep_sleep_wake_name(deep_sleep_wake_t why)
{
    switch (why) {
        case DEEP_SLEEP_WAKE_TOUCH:
            return "触摸屏幕";
        case DEEP_SLEEP_WAKE_OTHER:
            return "其它 EXT1 源";
        case DEEP_SLEEP_WAKE_TIMER:
            return "定时器（验收）";
        case DEEP_SLEEP_WAKE_NONE:
        default:
            return "普通上电/复位";
    }
}

uint32_t deep_sleep_wake_count(void) { return s_deep_wake_count; }

uint32_t deep_sleep_boot_seq(void) { return s_boot_seq; }
