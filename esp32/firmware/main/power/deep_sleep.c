/**
 * @file deep_sleep.c
 * @brief 关机（真 deep sleep）：EXT1 BOOT 唤醒 + 关键引脚保持 + 唤醒原因解析。
 */

#include "power/deep_sleep.h"

#include <stdint.h>

#include "bsp/bsp_pins.h"
#include "driver/gpio.h"
#include "driver/rtc_io.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_sleep.h"

static const char *TAG = "sleep";

/* 深睡次数（RTC 内存，深睡唤醒保留、掉电丢失）：唤醒后能看出睡过几次，
 * 也方便排查"刚睡下就被唤醒"的抖动。 */
RTC_DATA_ATTR static uint32_t s_deep_wake_count;
/** RTC 启动序号：每次上电/唤醒都 +1，用来区分"真的睡醒重启过"和"没睡"。 */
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
        /* EXT1 状态位按 RTC GPIO 编号；GPIO0 = BOOT 键。 */
        const uint64_t status = esp_sleep_get_ext1_wakeup_status();
        if ((status & (1ULL << BSP_KEY_BOOT)) != 0) {
            s_wake_why = DEEP_SLEEP_WAKE_BOOT;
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
        case DEEP_SLEEP_WAKE_BOOT:
            return "BOOT 按键";
        case DEEP_SLEEP_WAKE_TIMER:
            return "验收定时器";
        case DEEP_SLEEP_WAKE_OTHER:
            return "其它 EXT1 源";
        case DEEP_SLEEP_WAKE_NONE:
        default:
            return "普通上电/复位";
    }
}

uint32_t deep_sleep_wake_count(void) { return s_deep_wake_count; }

uint32_t deep_sleep_boot_seq(void) { return s_boot_seq; }

void deep_sleep_enter(const char *reason, uint32_t test_timer_s)
{
    ESP_LOGW(TAG, "进入关机（真 deep sleep）：%s；唤醒：BOOT 按键%s",
             (reason != NULL && reason[0] != '\0') ? reason : "未指明",
             test_timer_s > 0 ? "（+ 验收定时器）" : "");

    /* 1) 关键输出保持（都在 RTC IO 0..21 范围，hold 跨深睡有效）：
     *    - 触摸 RST 拉低并 hold：FT6336G 进复位，避免其 monitor/active 模式的
     *      220 µA~4.3 mA 吃掉深睡（BOOT-only 唤醒，不靠触摸）；
     *    - 功放使能拉高并 hold：高 = 功放关断（低有效），防止睡下去功放耗电；
     *    - 背光不是 RTC IO（GPIO45），进睡前已拉低，深睡时数字域掉电自然关。 */
    gpio_set_level(BSP_TP_RST, 0);
    gpio_hold_en(BSP_TP_RST);
    gpio_set_level(BSP_AUDIO_EN, 1);
    gpio_hold_en(BSP_AUDIO_EN);
    gpio_set_level(BSP_LCD_BL, 0);
    gpio_deep_sleep_hold_en();

    /* 2) 触摸 INT 不放唤醒源：等触摸芯片复位后引脚无动作，隔离掉避免浮空漏电。 */
    (void)rtc_gpio_init(BSP_TP_INT);
    (void)rtc_gpio_set_direction(BSP_TP_INT, RTC_GPIO_MODE_INPUT_ONLY);
    (void)rtc_gpio_pullup_dis(BSP_TP_INT);
    (void)rtc_gpio_pulldown_dis(BSP_TP_INT);
    (void)rtc_gpio_isolate(BSP_TP_INT);

    /* 3) BOOT(GPIO0) 作 EXT1 低电平唤醒：按住 BOOT 将 GPIO0 拉低。
     *    深睡唤醒不会重采 Boot 模式 strapping（锁存值保持上电时的 SPI Boot），
     *    所以不会像上电时按住 BOOT 那样进下载模式。 */
    ESP_ERROR_CHECK(rtc_gpio_init(BSP_KEY_BOOT));
    ESP_ERROR_CHECK(rtc_gpio_set_direction(BSP_KEY_BOOT, RTC_GPIO_MODE_INPUT_ONLY));
    ESP_ERROR_CHECK(rtc_gpio_pullup_en(BSP_KEY_BOOT));
    ESP_ERROR_CHECK(rtc_gpio_pulldown_dis(BSP_KEY_BOOT));
    ESP_ERROR_CHECK(esp_sleep_enable_ext1_wakeup_io(1ULL << BSP_KEY_BOOT, ESP_EXT1_WAKEUP_ANY_LOW));

    if (test_timer_s > 0) {
        ESP_LOGW(TAG, "验收定时唤醒：%u s 后自动重启", (unsigned)test_timer_s);
        ESP_ERROR_CHECK(esp_sleep_enable_timer_wakeup((uint64_t)test_timer_s * 1000000ULL));
    }

    esp_deep_sleep_start();
    __builtin_unreachable();
}
