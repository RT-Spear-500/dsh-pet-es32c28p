/**
 * @file deep_sleep.c
 * @brief 深度睡眠实现：EXT1 触摸唤醒 + 关键引脚保持 + 唤醒原因解析。
 */

#include "power/deep_sleep.h"

#include <stdint.h>

#include "bsp/bsp_pins.h"
#include "driver/gpio.h"
#include "driver/rtc_io.h"
#include "esp_log.h"
#include "esp_sleep.h"

static const char *TAG = "sleep";

/* 深睡次数（RTC 内存，掉电丢失）：唤醒后能看出"这是睡过几次了"，也方便排查
 * "刚睡下就被唤醒"的抖动（次数会飞快增长）。 */
RTC_DATA_ATTR static uint32_t s_deep_wake_count;
/** RTC 启动序号：每次上电/唤醒都 +1，用来在串口查询里区分"真的重启过"和"没睡/没醒"。 */
RTC_DATA_ATTR static uint32_t s_boot_seq;
/** 验收用定时唤醒秒数：0 = 只认触摸；由串口 sleep 命令临时设置。 */
static uint32_t s_test_timer_s;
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

void deep_sleep_set_test_timer(uint32_t seconds)
{
    s_test_timer_s = seconds;
}

uint32_t deep_sleep_wake_count(void) { return s_deep_wake_count; }

uint32_t deep_sleep_boot_seq(void) { return s_boot_seq; }

void deep_sleep_enter(const char *reason)
{
    ESP_LOGW(TAG, "进入深度睡眠：%s（唤醒方式：触摸屏幕；本次为第 %u 次深睡）",
             (reason != NULL && reason[0] != '\0') ? reason : "未指明",
             (unsigned)(s_deep_wake_count + 1));

    /* 1) 关键输出保持：触摸 RST 必须高，否则 FT6336G 复位期间 INT 可能乱拉；
     *    功放 SHUTDOWN 必须高，否则睡下去功放还在耗电。两者都在 RTC IO 范围（0..21）。 */
    gpio_set_level(BSP_TP_RST, 1);
    gpio_hold_en(BSP_TP_RST);
    gpio_set_level(BSP_AUDIO_EN, 1); /* 高 = 功放关断（低有效） */
    gpio_hold_en(BSP_AUDIO_EN);
    /* 背光不是 RTC IO（GPIO45），deep sleep 时数字域掉电无法保持；这里尽量拉低并
     * 让外部电路自己维持（板上是 MOSFET，栅极有下拉时就是关）。 */
    gpio_set_level(BSP_LCD_BL, 0);
    gpio_deep_sleep_hold_en();

    /* 2) 触摸 INT 配成 RTC 输入 + 上拉，EXT1 任意低唤醒。
     *    FT6336G 空闲时 INT 为高（内部/外部上拉），按下拉低 → 正是我们要的边沿。 */
    ESP_ERROR_CHECK(rtc_gpio_init(BSP_TP_INT));
    ESP_ERROR_CHECK(rtc_gpio_set_direction(BSP_TP_INT, RTC_GPIO_MODE_INPUT_ONLY));
    ESP_ERROR_CHECK(rtc_gpio_pullup_en(BSP_TP_INT));
    ESP_ERROR_CHECK(rtc_gpio_pulldown_dis(BSP_TP_INT));
    ESP_ERROR_CHECK(esp_sleep_enable_ext1_wakeup(1ULL << BSP_TP_INT, ESP_EXT1_WAKEUP_ANY_LOW));
    if (s_test_timer_s > 0) {
        ESP_LOGW(TAG, "验收定时唤醒：%u s 后自动重启", (unsigned)s_test_timer_s);
        ESP_ERROR_CHECK(esp_sleep_enable_timer_wakeup((uint64_t)s_test_timer_s * 1000000ULL));
    }

    /* 3) 告诉电源管理"别再进 light sleep"（已经要 deep sleep），然后睡。 */
    esp_deep_sleep_start();
    /* 不会到这里；写一行让编译器知道 noreturn 语义被满足。 */
    __builtin_unreachable();
}
