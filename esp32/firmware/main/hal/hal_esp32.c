/**
 * @file hal_esp32.c
 * @brief `esp32/shared/hal/hal.h` 的 ESP32-S3 实现 —— 共享 UI 与真硬件之间唯一的门。
 *
 * 这一层刻意保持薄：像素上屏交给 `bsp_display.c`（ILI9341 SPI），触摸交给
 * `bsp_touch.c`（FT6336G I2C），时间交给 `esp_timer`，日志转给 `ESP_LOGx`。
 * 它只负责**把 HAL 的语义翻译成平台语义**，不掺业务。
 *
 * 两个容易搞错的语义，这里必须做对：
 *   1. `dsh_hal_display_flush()` 是**同步**的：返回前像素必须已经交给面板
 *      （共享 UI 紧接着就 `lv_display_flush_ready()` 复用缓冲）。
 *   2. 指针坐标是**面板坐标**（320x240 横屏），raw→屏幕的旋转/镜像在这里做完，
 *      共享 UI 拿到的永远是已经映射好的坐标。
 */

#include "hal/hal.h"

#include "audio/audio_out.h"

#include <stdarg.h>
#include <string.h>

#include "bsp/bsp_display.h"
#include "bsp/bsp_pins.h"
#include "bsp/bsp_touch.h"
#include "power/power_mgr.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_rtc_time.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "esp_timer.h"
#include "led_strip.h"
#include "led_strip_rmt.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hal/hal_esp32.h"

static const char *TAG = "hal";

/**
 * 墙钟基准放 RTC 内存：深度睡眠（关机）/软重启后 RTC 慢时钟仍在走，
 * 所以醒来不用等 bridge 握手就能先显示正确时间；bridge 连接后用 welcome.time
 * 重新校准（每 5 分钟 bridge 还会推一条 time 兜住慢时钟漂移）。
 */
/* 用 RTC_NOINIT：RTC_DATA_ATTR 会在每次正常启动（含 esp_restart）被启动代码
 * 重新初始化为 0，只有 deep sleep 唤醒才保留；这里要跨关机（真 deep sleep）保持。 */
#define RTC_TIME_MAGIC 0x4453485F54494D45ULL /* "DSH_TIME" */
static RTC_NOINIT_ATTR uint64_t s_rtc_time_magic;
static RTC_NOINIT_ATTR int64_t s_rtc_unix_ms;
static RTC_NOINIT_ATTR uint64_t s_rtc_anchor_us;

/** 触摸轮询最小间隔：LVGL 的 indev 周期通常 30ms，限制到 8ms 足够且不打爆 I2C。 */
#define TOUCH_MIN_INTERVAL_US (8 * 1000)

static struct {
    bool inited;
    int64_t boot_us;          /**< 上电时刻（用于 uptime） */
    bool touch_ready;
    bool touch_debug;
    bool touch_swallow;       /**< 息屏唤醒的"那一下"触摸：吞掉，不传给 LVGL */
    bool last_pressed;
    int16_t last_x;
    int16_t last_y;
    int64_t last_touch_poll_us;
} s_hal;

/*────────────────────────────────────────────────────────────────────────────
 * 生命周期
 *──────────────────────────────────────────────────────────────────────────*/

const char *dsh_hal_platform_name(void) {
    return "esp32s3";
}

int dsh_hal_init(void) {
    if (s_hal.inited) {
        return 0;
    }
    /* 注意：调用方可能在 dsh_hal_init() 之前就设了调试开关（app_main 就是这么做的），
     * 这里的 memset 会把它清掉。所以先存后恢复 —— 别让初始化顺序吃掉配置。 */
    const bool keep_touch_debug = s_hal.touch_debug;
    memset(&s_hal, 0, sizeof(s_hal));
    s_hal.touch_debug = keep_touch_debug;
    s_hal.boot_us = esp_timer_get_time();
    s_hal.last_x = HAL_DISPLAY_WIDTH / 2;
    s_hal.last_y = HAL_DISPLAY_HEIGHT / 2;

    esp_err_t err = bsp_display_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "面板初始化失败：%s", esp_err_to_name(err));
        return -1;
    }

    /* 触摸失败不阻断启动：界面能显示、能看状态，只是点不动。
     * 上板 bring-up 时这个区分很重要 —— 否则会误以为是固件整个挂了。 */
    s_hal.touch_ready = (bsp_touch_init() == ESP_OK);
    if (!s_hal.touch_ready) {
        ESP_LOGW(TAG, "触摸不可用：界面仍会显示，但所有触摸交互失效");
    }

    s_hal.inited = true;
    ESP_LOGI(TAG, "HAL 就绪：%s %dx%d，触摸=%s，时间=%s",
             dsh_hal_platform_name(), HAL_DISPLAY_WIDTH, HAL_DISPLAY_HEIGHT,
             s_hal.touch_ready ? "OK" : "FAIL",
             dsh_hal_esp32_time_valid() ? "已校准" : "未校准");
    return 0;
}

void dsh_hal_shutdown(void) {
    if (!s_hal.inited) {
        return;
    }
    bsp_display_backlight(false);
    s_hal.inited = false;
}

/*────────────────────────────────────────────────────────────────────────────
 * 显示
 *──────────────────────────────────────────────────────────────────────────*/

void dsh_hal_display_flush(const dsh_hal_rect_t *area, const uint16_t *pixels) {
    if (area == NULL || pixels == NULL || area->w <= 0 || area->h <= 0) {
        return;
    }

    /*
     * ⚠️ 必须做 RGB565 字节交换，否则颜色全错。
     *
     * LVGL 的 RGB565 像素是**主机字节序**（ESP32 小端：内存里低字节在前，
     * 即 [G2:G0|B4:B0] 先出），而 ILI9341 的 SPI 接口按**高字节在前**逐像素收。
     * 不交换的话每个像素的高低字节都是反的：
     *   纯黑 0x0000 / 纯白 0xFFFF 反了还是自己（所以"看起来像有画面"）；
     *   灰 0x8410 → 0x1084 变偏蓝；主题里的蓝/青全乱；
     *   抗锯齿边缘都是混合出来的中间色，所以**最先看出脏的是边缘**。
     *
     * 就地交换：像素缓冲是 LVGL 的绘制缓冲，flush 返回后 LVGL 会重画这块区域，
     * 所以原地改它没有副作用（LVGL 官方 ESP-IDF 示例用的是同一个做法
     * lv_draw_sw_rgb565_swap）。320x24 = 7680 像素，开销可忽略。
     */
    const size_t px_count = (size_t)area->w * (size_t)area->h;
    uint16_t *p = (uint16_t *)pixels; /* 故意去掉 const：见上面说明 */
    for (size_t i = 0; i < px_count; i++) {
        p[i] = (uint16_t)((p[i] >> 8) | (p[i] << 8));
    }

    /* bsp_display_flush 用的是**闭区间**（含两端），HAL 契约是半开区间，这里换算。 */
    bsp_display_flush(area->x, area->y,
                      area->x + area->w - 1, area->y + area->h - 1,
                      pixels);
}

void dsh_hal_display_backlight(bool on) {
    bsp_display_backlight(on);
}

/*────────────────────────────────────────────────────────────────────────────
 * 时间
 *──────────────────────────────────────────────────────────────────────────*/

uint32_t dsh_hal_ticks_ms(void) {
    return (uint32_t)((esp_timer_get_time() - s_hal.boot_us) / 1000);
}

void dsh_hal_delay_ms(uint32_t ms) {
    if (ms == 0) {
        taskYIELD();
        return;
    }
    vTaskDelay(pdMS_TO_TICKS(ms));
}

void dsh_hal_esp32_set_unix_ms(int64_t unix_ms) {
    if (unix_ms <= 0) {
        return;
    }
    s_rtc_unix_ms = unix_ms;
    s_rtc_anchor_us = esp_rtc_get_time_us();
    s_rtc_time_magic = RTC_TIME_MAGIC;
    ESP_LOGI(TAG, "时间已校准（RTC 保持）：unix_ms=%lld", (long long)unix_ms);
}

bool dsh_hal_esp32_time_valid(void) {
    return s_rtc_time_magic == RTC_TIME_MAGIC && s_rtc_unix_ms > 1600000000000LL &&
           s_rtc_unix_ms < 4000000000000LL;
}

int64_t dsh_hal_time_unix_ms(void) {
    if (!dsh_hal_esp32_time_valid()) {
        return 0;
    }
    const uint64_t now_us = esp_rtc_get_time_us();
    const int64_t elapsed_ms =
        (now_us >= s_rtc_anchor_us) ? (int64_t)((now_us - s_rtc_anchor_us) / 1000ULL) : 0;
    return s_rtc_unix_ms + elapsed_ms;
}

bool dsh_hal_time_local(dsh_hal_datetime_t *out) {
    if (out == NULL) {
        return false;
    }
    const int64_t unix_ms = dsh_hal_time_unix_ms();
    if (unix_ms <= 0) {
        return false;
    }

    /*
     * 不引入 newlib 的 time/localtime：它要拖进时区数据库，且我们只需要
     * 「本地墙上时间」这一点点东西。M2 会把时区偏移做成可配置项（默认 +8）。
     * 目前按固定东八区换算，够 UI 显示时钟用。
     */
    const int64_t tz_offset_s = 8 * 3600;
    int64_t secs = unix_ms / 1000 + tz_offset_s;
    if (secs < 0) {
        secs = 0;
    }

    const int64_t days = secs / 86400;
    int64_t rem = secs % 86400;
    out->hour = (uint8_t)(rem / 3600);
    rem %= 3600;
    out->minute = (uint8_t)(rem / 60);
    out->second = (uint8_t)(rem % 60);

    /* 1970-01-01 是周四(4)。用"民用历法"的逐年/逐月扣减换算，避免时区库依赖。 */
    int32_t year = 1970;
    int64_t days_left = days;
    for (;;) {
        const bool leap = ((year % 4 == 0) && (year % 100 != 0)) || (year % 400 == 0);
        const int32_t year_days = leap ? 366 : 365;
        if (days_left < year_days) {
            break;
        }
        days_left -= year_days;
        year++;
    }
    const bool leap = ((year % 4 == 0) && (year % 100 != 0)) || (year % 400 == 0);
    static const uint8_t month_days[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int32_t month = 0;
    for (;;) {
        int32_t d = month_days[month];
        if (month == 1 && leap) {
            d = 29;
        }
        if (days_left < d) {
            break;
        }
        days_left -= d;
        month++;
    }

    out->year = (uint16_t)year;
    out->month = (uint8_t)(month + 1);
    out->day = (uint8_t)(days_left + 1);
    /* 1970-01-01 周四；weekday 约定 0=周日 */
    out->weekday = (uint8_t)((days + 4) % 7);
    return true;
}

/*────────────────────────────────────────────────────────────────────────────
 * 指针 / 触摸
 *──────────────────────────────────────────────────────────────────────────*/

void dsh_hal_esp32_set_touch_debug(bool on) {
    s_hal.touch_debug = on;
    ESP_LOGI(TAG, "触摸调试输出：%s", on ? "开" : "关");
}

bool dsh_hal_esp32_touch_debug(void) {
    return s_hal.touch_debug;
}

bool dsh_hal_pointer_read(dsh_hal_pointer_t *out) {
    if (out == NULL) {
        return false;
    }
    out->pressed = false;
    out->x = s_hal.last_x;
    out->y = s_hal.last_y;

    if (!s_hal.touch_ready) {
        return false; /* 明确告诉共享层"没有输入设备" */
    }

    /* 限速：共享层可能被高频调用，别把 I2C 打满 */
    const int64_t now_us = esp_timer_get_time();
    if (now_us - s_hal.last_touch_poll_us < TOUCH_MIN_INTERVAL_US) {
        out->pressed = s_hal.last_pressed;
        return true;
    }
    s_hal.last_touch_poll_us = now_us;

    bsp_touch_raw_t raw = {0};
    if (bsp_touch_read_raw(&raw) != ESP_OK) {
        /* I2C 瞬时失败按"没触碰"处理，不清空最后坐标 */
        s_hal.last_pressed = false;
        return true;
    }

    /* 只在「按下」那一下打印，不要在抬手时也打：一次点击会触发
     * pressed->true 和 true->false 两次跳变，都打就是一次点击刷 18 行。 */
    if (s_hal.touch_debug && raw.pressed && !s_hal.last_pressed) {
        bsp_touch_debug_dump(&raw);
    }

    if (raw.pressed) {
        power_mgr_note_activity(); /* 手指在屏上（含滑动/长按）都算活动 */
        int16_t x = 0;
        int16_t y = 0;
        bsp_touch_apply_transform(raw.raw_x, raw.raw_y, bsp_touch_get_transform(), &x, &y);
        s_hal.last_x = x;
        s_hal.last_y = y;
    }

    /* 息屏时"第一下触摸"只用来点亮屏幕：吞掉它，别让用户盲点一下顺手戳到宠物。
     * 暗屏（还看得见画面）不吞 —— 这一下应该正常响应，同时亮度恢复。 */
    if (raw.pressed && !s_hal.last_pressed) {
        s_hal.touch_swallow = power_mgr_touch_wake();
    }
    if (!raw.pressed) {
        s_hal.touch_swallow = false;
    }
    s_hal.last_pressed = raw.pressed;

    out->pressed = s_hal.last_pressed && !s_hal.touch_swallow;
    out->x = s_hal.last_x;
    out->y = s_hal.last_y;
    return true;
}

/*────────────────────────────────────────────────────────────────────────────
 * 日志
 *──────────────────────────────────────────────────────────────────────────*/

void dsh_hal_log(dsh_hal_log_level_t level, const char *tag, const char *fmt, ...) {
    esp_log_level_t esp_level = ESP_LOG_INFO;
    switch (level) {
        case DSH_HAL_LOG_DEBUG:
            esp_level = ESP_LOG_DEBUG;
            break;
        case DSH_HAL_LOG_INFO:
            esp_level = ESP_LOG_INFO;
            break;
        case DSH_HAL_LOG_WARN:
            esp_level = ESP_LOG_WARN;
            break;
        case DSH_HAL_LOG_ERROR:
            esp_level = ESP_LOG_ERROR;
            break;
        default:
            esp_level = ESP_LOG_INFO;
            break;
    }

    va_list args;
    va_start(args, fmt);
    esp_log_writev(esp_level, tag != NULL ? tag : "ui", fmt, args);
    va_end(args);
}

/* ── 音频反馈 ─────────────────────────────────────────────────────────────
 * UI 的按下/松手反馈音：转给 audio_out（ES8311 + I2S）。**异步**，不阻塞 LVGL。 */
void dsh_hal_audio_play(dsh_hal_sound_t which)
{
    audio_out_play(which == DSH_HAL_SOUND_RELEASE ? AUDIO_SND_RELEASE : AUDIO_SND_PRESS);
}

/* ── 音频状态（静音 / 音量）：audio_out 是运行时真源，NVS 是掉电真源 ──────
 * 为什么要存 NVS：静音是个"我现在的环境不能出声"的偏好，重启后自动恢复有声
 * 会直接吓到人（深夜/会议室）。音量同理，默认 80 只是出厂值。 */
#define NVS_NS_AUDIO "pet_audio"
#define NVS_KEY_MUTED "muted"
#define NVS_KEY_VOLUME "volume"

void dsh_hal_audio_get_state(dsh_hal_audio_state_t *out)
{
    if (out == NULL) {
        return;
    }
    out->muted = audio_out_is_muted();
    out->volume = audio_out_get_volume();
}

void dsh_hal_audio_set_muted(bool muted)
{
    audio_out_set_muted(muted);
    nvs_handle_t h;
    if (nvs_open(NVS_NS_AUDIO, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, NVS_KEY_MUTED, muted ? 1 : 0);
        nvs_commit(h);
        nvs_close(h);
    }
}

void dsh_hal_audio_set_volume(int volume)
{
    if (volume < 0) {
        volume = 0;
    }
    if (volume > 100) {
        volume = 100;
    }
    audio_out_set_volume(volume);
    nvs_handle_t h;
    if (nvs_open(NVS_NS_AUDIO, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, NVS_KEY_VOLUME, (uint8_t)volume);
        nvs_commit(h);
        nvs_close(h);
    }
}

/**
 * 从 NVS 恢复静音/音量并应用到 audio_out。
 *
 * 顺序很关键：必须在 `audio_out_init()` **之后**调用（此时 codec 已打开，
 * 音量/mute 才能真正写进 ES8311）。main.c 里就是按这个顺序调的。
 */
void dsh_hal_audio_restore(void)
{
    nvs_handle_t h;
    uint8_t muted = 0;
    uint8_t volume = 0;
    if (nvs_open(NVS_NS_AUDIO, NVS_READONLY, &h) != ESP_OK) {
        ESP_LOGI(TAG, "音频偏好：NVS 里还没有记录，用默认值（音量 %d）", audio_out_get_volume());
        return; /* 没存过 → 用 audio_out 的出厂默认值 */
    }
    const esp_err_t vol_err = nvs_get_u8(h, NVS_KEY_VOLUME, &volume);
    const esp_err_t mute_err = nvs_get_u8(h, NVS_KEY_MUTED, &muted);
    nvs_close(h);
    if (vol_err == ESP_OK && volume <= 100) {
        audio_out_set_volume(volume);
    }
    if (mute_err == ESP_OK) {
        audio_out_set_muted(muted != 0);
    }
    ESP_LOGI(TAG, "音频偏好已恢复：音量=%d(%s) 静音=%d(%s)", (int)volume,
             vol_err == ESP_OK ? "从 NVS 读到" : "未存过", (int)muted,
             mute_err == ESP_OK ? "从 NVS 读到" : "未存过");
}

/*────────────────────────────────────────────────────────────────────────────
 * 板载 RGB 指示灯（单颗 WS2812B，GRB，GPIO42）
 *
 * 为什么挂在 HAL：共享 UI 不该知道板上有几颗灯，但应用层（led_status.c）需要
 * 一个"设置颜色"的原语。RMT 发送本身是异步的，`led_strip_refresh()` 只把数据
 * 塞给驱动（1 颗灯 = 24 bit ≈ 30 µs），25 Hz 刷新对 CPU 没有可感知开销。
 *
 * 失败策略：初始化失败（RMT 被占/无灯）只打一行日志，之后所有调用静默返回 ——
 * 一颗装饰灯绝不能影响桌宠本体。
 *──────────────────────────────────────────────────────────────────────────*/
static struct {
    led_strip_handle_t strip;
    bool init_tried;
    bool failed;
    uint8_t last_r;
    uint8_t last_g;
    uint8_t last_b;
} s_led;

static void led_init_once(void)
{
    if (s_led.init_tried) {
        return;
    }
    s_led.init_tried = true;
    const led_strip_config_t cfg = {
        .strip_gpio_num = BSP_LED_WS2812,
        .max_leds = BSP_LED_COUNT,
        .led_model = LED_MODEL_WS2812,
        .color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB, /* 板载 XL-5050RGBC 是 GRB */
    };
    const led_strip_rmt_config_t rmt = {
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 10 * 1000 * 1000, /* 10 MHz：WS2812 的 0.4/0.8 µs 正好是 4/8 个 tick */
        .mem_block_symbols = 0,
    };
    const esp_err_t err = led_strip_new_rmt_device(&cfg, &rmt, &s_led.strip);
    if (err != ESP_OK) {
        s_led.failed = true;
        ESP_LOGW(TAG, "板载 RGB 灯初始化失败（GPIO%d，%s）：指示灯关闭，其它功能不受影响", BSP_LED_WS2812,
                 esp_err_to_name(err));
        return;
    }
    led_strip_clear(s_led.strip);
    ESP_LOGI(TAG, "板载 RGB 灯就绪：1 颗 WS2812B @GPIO%d（GRB）", BSP_LED_WS2812);
}

void dsh_hal_led_set(uint8_t r, uint8_t g, uint8_t b)
{
    led_init_once();
    if (s_led.failed || s_led.strip == NULL) {
        return;
    }
    if (r == s_led.last_r && g == s_led.last_g && b == s_led.last_b) {
        return;
    }
    s_led.last_r = r;
    s_led.last_g = g;
    s_led.last_b = b;
    if (led_strip_set_pixel(s_led.strip, 0, r, g, b) == ESP_OK) {
        led_strip_refresh(s_led.strip); /* 失败通常只是 RMT 忙，下一帧还会刷 */
    }
}
