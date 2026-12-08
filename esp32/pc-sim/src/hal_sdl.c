/**
 * @file hal_sdl.c
 * @brief HAL 的 PC（SDL2）实现 —— 真机固件替换的就是这一个文件。
 *
 * 与 esp32/firmware/main/hal/ 的对应关系：
 *   dsh_hal_display_flush  → SPI2 + ILI9341 局部刷新（DMA 发送后等待完成）
 *   dsh_hal_pointer_read   → FT6336G I2C 0x38 单点触摸（交换 XY、按需翻转）
 *   dsh_hal_ticks_ms       → esp_timer_get_time()/1000
 *   dsh_hal_time_local     → SNTP/桥接下发的时间（未对时返回 false）
 *   dsh_hal_log            → ESP_LOGI/W/E
 *
 * 这里用 SDL 的鼠标/时钟/窗口模拟，除此之外**没有任何逻辑差异**：
 * shared/ui 下的代码一行都不用改就能在固件里编译。
 */

#include "hal/hal.h"

#include <SDL.h>

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "sim_display.h"

static bool s_backlight_on = true;
static uint32_t s_flush_calls;

int dsh_hal_init(void)
{
    s_flush_calls = 0;
    s_backlight_on = true;
    dsh_hal_log(DSH_HAL_LOG_INFO, "hal", "init (platform=%s)", dsh_hal_platform_name());
    return 0;
}

void dsh_hal_shutdown(void)
{
    dsh_hal_log(DSH_HAL_LOG_INFO, "hal", "shutdown (flush calls: %u)", (unsigned)s_flush_calls);
}

const char *dsh_hal_platform_name(void)
{
    return "sdl-sim";
}

/*────────────────────────────────────────────────────────────────────────────
 * 显示
 *──────────────────────────────────────────────────────────────────────────*/

void dsh_hal_display_flush(const dsh_hal_rect_t *area, const uint16_t *pixels)
{
    if (area == NULL || pixels == NULL) {
        return;
    }
    if (s_flush_calls == 0) {
        dsh_hal_log(DSH_HAL_LOG_DEBUG, "hal.disp", "first flush: %dx%d at (%d,%d)", (int)area->w,
                (int)area->h, (int)area->x, (int)area->y);
    }
    s_flush_calls++;
    sim_display_blit(area->x, area->y, area->w, area->h, pixels);
}

void dsh_hal_display_backlight(bool on)
{
    if (s_backlight_on == on) {
        return;
    }
    s_backlight_on = on;
    dsh_hal_log(DSH_HAL_LOG_INFO, "hal.disp", "backlight %s", on ? "on" : "off");
}

/*────────────────────────────────────────────────────────────────────────────
 * 时间
 *──────────────────────────────────────────────────────────────────────────*/

uint32_t dsh_hal_ticks_ms(void)
{
    return (uint32_t)SDL_GetTicks64();
}

void dsh_hal_delay_ms(uint32_t ms)
{
    SDL_Delay(ms);
}

bool dsh_hal_time_local(dsh_hal_datetime_t *out)
{
    if (out == NULL) {
        return false;
    }
    const time_t now = time(NULL);
    struct tm local;
#if defined(_WIN32)
    if (localtime_s(&local, &now) != 0) {
        return false;
    }
#else
    if (localtime_r(&now, &local) == NULL) {
        return false;
    }
#endif
    out->year = (uint16_t)(local.tm_year + 1900);
    out->month = (uint8_t)(local.tm_mon + 1);
    out->day = (uint8_t)local.tm_mday;
    out->hour = (uint8_t)local.tm_hour;
    out->minute = (uint8_t)local.tm_min;
    out->second = (uint8_t)local.tm_sec;
    out->weekday = (uint8_t)local.tm_wday;
    return true;
}

int64_t dsh_hal_time_unix_ms(void)
{
#if defined(TIME_UTC)
    struct timespec ts;
    if (timespec_get(&ts, TIME_UTC) != TIME_UTC) {
        return 0;
    }
    return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000);
#else
    return (int64_t)time(NULL) * 1000;
#endif
}

/*────────────────────────────────────────────────────────────────────────────
 * 指针 / 触摸
 *──────────────────────────────────────────────────────────────────────────*/

bool dsh_hal_pointer_read(dsh_hal_pointer_t *out)
{
    if (out == NULL) {
        return false;
    }
    sim_display_pointer(&out->pressed, &out->x, &out->y);
    return true;
}

/*────────────────────────────────────────────────────────────────────────────
 * 日志
 *──────────────────────────────────────────────────────────────────────────*/

void dsh_hal_log(dsh_hal_log_level_t level, const char *tag, const char *fmt, ...)
{
    static const char level_chars[] = { 'D', 'I', 'W', 'E' };
    const char level_char = ((unsigned)level < sizeof(level_chars)) ? level_chars[level] : '?';
    const char *safe_tag = (tag != NULL) ? tag : "?";
    const char *safe_fmt = (fmt != NULL) ? fmt : "";

    fprintf(stderr, "[%6u ms][%c] %-10s | ", (unsigned)dsh_hal_ticks_ms(), level_char, safe_tag);

    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, safe_fmt, ap);
    va_end(ap);

    fputc('\n', stderr);
    fflush(stderr);
}

/* 模拟器不出声（M4 音效只在真机上验证）。保留空实现让共享 UI 代码能照常链接。
 * 静音/音量状态仍然记账：模拟器上也要能点喇叭图标看到 UI 反应。 */
static bool s_audio_muted = false;
static int s_audio_volume = 80;

void dsh_hal_audio_play(dsh_hal_sound_t which)
{
    (void)which;
}

void dsh_hal_audio_get_state(dsh_hal_audio_state_t *out)
{
    if (out == NULL) {
        return;
    }
    out->muted = s_audio_muted;
    out->volume = s_audio_volume;
}

void dsh_hal_audio_set_muted(bool muted)
{
    s_audio_muted = muted;
}

void dsh_hal_audio_set_volume(int volume)
{
    if (volume < 0) {
        volume = 0;
    }
    if (volume > 100) {
        volume = 100;
    }
    s_audio_volume = volume;
}

/* 板载 RGB 灯：模拟器没有灯，只记下最后一次颜色（调试/截图时能看出来状态机跑没跑）。 */
void dsh_hal_led_set(uint8_t r, uint8_t g, uint8_t b)
{
    static uint8_t last_r = 0xFF, last_g = 0xFF, last_b = 0xFF;
    static uint32_t changes;
    if (r == last_r && g == last_g && b == last_b) {
        return;
    }
    last_r = r;
    last_g = g;
    last_b = b;
    changes++;
    /* 呼吸动画 25 Hz，不能每帧都打：只在 RGB 有明显跳变时记一行 */
    if (changes <= 8 || (r > 60 && g == 0 && b == 0)) {
        fprintf(stderr, "[sim] led (%3u,%3u,%3u)\n", (unsigned)r, (unsigned)g, (unsigned)b);
    }
}