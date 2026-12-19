/**
 * @file clock_sleep.c
 * @brief 低功耗时钟待机实现：清理外设 → 时钟界面 → light sleep 整分刷新。
 */

#include "power/clock_sleep.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>

#include "audio/audio_out.h"
#include "assets/local_assets.h"
#include "assets/local_play.h"
#include "bsp/bsp_display.h"
#include "bsp/bsp_pins.h"
#include "bsp/bsp_touch.h"
#include "driver/gpio.h"
#include "driver/usb_serial_jtag.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hal/hal.h"
#include "hal/hal_esp32.h"
#include "led_status.h"
#include "net/net_link.h"
#include "settings/app_settings.h"
#include "storage/sd_card.h"
#include "ui/ui_app.h"
#include "ui/ui_clock.h"
#include "voice/wake_word.h"

static const char *TAG = "clock";

#define CLOCK_RTC_MAGIC 0x434C4B5F57414B45ULL /* "CLK_WAKE" */
/* 同上：退出时钟待机是软重启，RTC_DATA_ATTR 会被启动代码清零，必须用 NOINIT。 */
static RTC_NOINIT_ATTR uint64_t s_clock_magic;
static RTC_NOINIT_ATTR uint32_t s_last_wake;
static RTC_NOINIT_ATTR uint32_t s_wake_count;

clock_sleep_wake_t clock_sleep_last_wake(void)
{
    if (s_clock_magic != CLOCK_RTC_MAGIC) {
        return CLOCK_SLEEP_WAKE_NONE;
    }
    if (s_last_wake > (uint32_t)CLOCK_SLEEP_WAKE_TIMER) {
        return CLOCK_SLEEP_WAKE_NONE;
    }
    return (clock_sleep_wake_t)s_last_wake;
}

const char *clock_sleep_wake_name(clock_sleep_wake_t why)
{
    switch (why) {
        case CLOCK_SLEEP_WAKE_TOUCH:
            return "触摸屏幕";
        case CLOCK_SLEEP_WAKE_BOOT:
            return "BOOT 按键";
        case CLOCK_SLEEP_WAKE_TIMER:
            return "验收定时器";
        case CLOCK_SLEEP_WAKE_NONE:
        default:
            return "无";
    }
}

uint32_t clock_sleep_wake_count(void)
{
    return s_clock_magic == CLOCK_RTC_MAGIC ? s_wake_count : 0;
}

/** 退出时钟待机：写 RTC 唤醒标记后重启（正常模式重新联网/同步时间）。 */
static void clock_exit(clock_sleep_wake_t why) __attribute__((noreturn));
static void clock_exit(clock_sleep_wake_t why)
{
    if (s_clock_magic != CLOCK_RTC_MAGIC) {
        s_wake_count = 0;
        s_clock_magic = CLOCK_RTC_MAGIC;
    }
    s_last_wake = (uint32_t)why;
    s_wake_count++;
    ESP_LOGW(TAG, "退出时钟待机：%s → 重启进入正常模式（RTC 时间保持）",
             clock_sleep_wake_name(why));
    esp_restart();
}

/** 从当前时刻到下一个整分的等待（微秒）。时间未校准时每 60 s 醒一次。 */
static uint64_t next_minute_delay_us(void)
{
    const int64_t unix_ms = dsh_hal_time_unix_ms();
    if (unix_ms <= 0) {
        return 60ULL * 1000000ULL;
    }
    int64_t rem_ms = 60000 - (unix_ms % 60000);
    if (rem_ms < 1000) {
        rem_ms = 1000; /* 太靠近边界时多睡 1 s，避免 too-short sleep 被拒 */
    }
    rem_ms += 30; /* 留一点余量确保醒来时分钟已经变化 */
    return (uint64_t)rem_ms * 1000ULL;
}

static int wait_boot_release(void)
{
    while (gpio_get_level(BSP_KEY_BOOT) == 0) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return 0;
}

static void wait_touch_release(void)
{
    /* 用 I2C 实际触点判断松开（INT 在轮询模式下要读寄存器才清），
     * 避免复位后的第一帧被误当成点击。 */
    const TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(1500);
    for (;;) {
        bsp_touch_raw_t raw = {0};
        const bool down = (bsp_touch_read_raw(&raw) == ESP_OK) && raw.pressed;
        if (!down || xTaskGetTickCount() >= deadline) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    vTaskDelay(pdMS_TO_TICKS(30));
}

/** 当前是否真的有手指按在屏上（I2C 读，不依赖 INT 脉冲是否被轮询到）。 */
static bool touch_down(void)
{
    bsp_touch_raw_t raw = {0};
    return bsp_touch_read_raw(&raw) == ESP_OK && raw.pressed;
}

void clock_sleep_enter(const char *reason, uint32_t test_timer_s)
{
    const char *why = (reason != NULL && reason[0] != '\0') ? reason : "未指明";
    ESP_LOGW(TAG, "进入时钟待机（%s）：仅保留时钟；关闭 WiFi/状态灯/TF卡/音频/唤醒词", why);
    ESP_LOGW(TAG, "  唤醒：触摸屏幕或按 BOOT（验收定时器：%s）；背光 %u%%",
             test_timer_s > 0 ? "有" : "无", (unsigned)CLOCK_SLEEP_BRIGHT_PERCENT);

    /* 1) 落盘 + 停掉所有业务任务（退出走重启，无需保留运行状态）。 */
    app_settings_save();
    audio_out_stream_reset();
    local_play_stop_wait(400);
    (void)local_assets_reload(); /* 释放 TF 上可能开着的 FILE* */
    sd_card_unmount();           /* 卸载 FATFS：时钟待机期间不再碰卡 */
    wake_word_shutdown();        /* 停唤醒任务并关闭麦克风 RX */
    audio_out_suspend();         /* 关功放 / I2S / codec */
    net_link_suspend();          /* 停 net_task 并关闭 WiFi 射频 */

    /* 2) 只留时钟界面：低背光 + 关状态灯。 */
    led_status_set_level(LED_LEVEL_OFF);
    dsh_hal_led_set(0, 0, 0);
    ui_clock_show();
    bsp_display_set_brightness(CLOCK_SLEEP_BRIGHT_PERCENT);
    ui_app_render_now();

    /* 3) 配置 light sleep 的 GPIO 唤醒源：触摸 INT(GPIO17) 与 BOOT(GPIO0)，均低有效。 */
    const gpio_config_t input_cfg = {
        .pin_bit_mask = (1ULL << BSP_KEY_BOOT) | (1ULL << BSP_TP_INT),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    (void)gpio_config(&input_cfg);
    esp_err_t err = gpio_wakeup_enable(BSP_KEY_BOOT, GPIO_INTR_LOW_LEVEL);
    if (err == ESP_OK) {
        err = gpio_wakeup_enable(BSP_TP_INT, GPIO_INTR_LOW_LEVEL);
    }
    if (err == ESP_OK) {
        err = esp_sleep_enable_gpio_wakeup();
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "GPIO 唤醒配置失败（%s），仍继续待机（当前仅整分刷新可醒）",
                 esp_err_to_name(err));
    }
    /* 触摸芯片默认 G_MODE=0x01（触发模式）：INT 只有按下瞬间的短脉冲，CPU 轮询
     * 或 light sleep 都可能错过。切到轮询模式让触摸期间 INT 保持低；同时循环里
     * 也直接读 I2C 触点，双保险。退出待机重启后 bsp_touch_init 会硬件复位回默认。 */
    (void)bsp_touch_set_irq_polling(true);

    const int64_t deadline_us =
        (test_timer_s > 0) ? esp_timer_get_time() + (int64_t)test_timer_s * 1000000LL : 0;
    if (deadline_us != 0) {
        ESP_LOGW(TAG, "验收定时退出：%u s 后自动重启", (unsigned)test_timer_s);
    }

    /* USB 连着电脑调试时不做 light sleep：USJ 的外设在 light sleep 会被关掉，
     * 串口/烧录会失联。插 USB 供电本身不需要省电；拔掉 USB（纯电池）才启用
     * light sleep 与 GPIO 唤醒。 */
    bool logged_usb_awake = false;
    uint32_t light_logs = 0;
    int64_t shown_minute = -2;
    const uint64_t touch_poll_us = 200ULL * 1000ULL; /* 电池 light sleep 下每 200 ms 读一次触点 */
    for (;;) {
        /* 进睡前先看按键/触摸是否已经按着（避免配完唤醒源后空睡一整分）。 */
        if (touch_down() || gpio_get_level(BSP_TP_INT) == 0) {
            wait_touch_release();
            clock_exit(CLOCK_SLEEP_WAKE_TOUCH);
        }
        if (gpio_get_level(BSP_KEY_BOOT) == 0) {
            wait_boot_release();
            clock_exit(CLOCK_SLEEP_WAKE_BOOT);
        }
        {
            const int64_t now_ms = dsh_hal_time_unix_ms();
            const int64_t minute = now_ms > 0 ? now_ms / 60000 : -1;
            if (minute != shown_minute) {
                ui_clock_update();
                shown_minute = minute;
            }
        }
        uint64_t sleep_us = next_minute_delay_us();
        if (deadline_us != 0) {
            const int64_t now_us = esp_timer_get_time();
            if (now_us >= deadline_us) {
                clock_exit(CLOCK_SLEEP_WAKE_TIMER);
            }
            const uint64_t left_us = (uint64_t)(deadline_us - now_us);
            if (left_us < sleep_us) {
                sleep_us = left_us;
            }
        }
        if (sleep_us < 5000ULL) {
            sleep_us = 5000ULL;
        }
        const bool usb_connected = usb_serial_jtag_is_connected();
        if (usb_connected) {
            if (!logged_usb_awake) {
                logged_usb_awake = true;
                ESP_LOGI(TAG, "USB 已连接：时钟待机保持 CPU 运行（串口可调试），拔掉 USB 改用 light sleep");
            }
            /* 分片等待：边等边看触摸/BOOT，避免最长 60 s 才响应唤醒。 */
            const int64_t until_us = esp_timer_get_time() + (int64_t)sleep_us;
            while (esp_timer_get_time() < until_us) {
                if (!usb_serial_jtag_is_connected()) {
                    break; /* USB 被拔掉：马上转 light sleep 省电（触摸/BOOT 仍可唤醒） */
                }
                if (touch_down() || gpio_get_level(BSP_TP_INT) == 0) {
                    wait_touch_release();
                    clock_exit(CLOCK_SLEEP_WAKE_TOUCH);
                }
                if (gpio_get_level(BSP_KEY_BOOT) == 0) {
                    wait_boot_release();
                    clock_exit(CLOCK_SLEEP_WAKE_BOOT);
                }
                if (deadline_us != 0 && esp_timer_get_time() >= deadline_us) {
                    clock_exit(CLOCK_SLEEP_WAKE_TIMER);
                }
                vTaskDelay(pdMS_TO_TICKS(20));
            }
        } else {
            if (sleep_us > touch_poll_us) {
                sleep_us = touch_poll_us;
            }
            err = esp_sleep_enable_timer_wakeup(sleep_us);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "定时唤醒配置失败：%s", esp_err_to_name(err));
                vTaskDelay(pdMS_TO_TICKS(1000));
                continue;
            }
            if (light_logs < 3) {
                light_logs++;
                ESP_LOGI(TAG, "light sleep：%llu ms（仅整分刷新与触摸/BOOT 唤醒）",
                         (unsigned long long)(sleep_us / 1000ULL));
            }
            err = esp_light_sleep_start();
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "light sleep 失败（%s）→ 退化为 1 s 延时轮询", esp_err_to_name(err));
                vTaskDelay(pdMS_TO_TICKS(1000));
            }
        }

        if (touch_down() || gpio_get_level(BSP_TP_INT) == 0) {
            wait_touch_release();
            clock_exit(CLOCK_SLEEP_WAKE_TOUCH);
        }
        if (gpio_get_level(BSP_KEY_BOOT) == 0) {
            wait_boot_release();
            clock_exit(CLOCK_SLEEP_WAKE_BOOT);
        }
        if (deadline_us != 0 && esp_timer_get_time() >= deadline_us) {
            clock_exit(CLOCK_SLEEP_WAKE_TIMER);
        }
        /* 回到循环顶部：整分到了才刷新屏幕，200 ms 轮询心跳不重绘。 */
    }
}
