/**
 * @file hal_sdl.c
 * @brief HAL 的 PC（SDL2）实现 —— 真机固件替换的就是这一个文件。
 *
 * 与 esp32/firmware/main/hal/ 的对应关系：
 *   hal_display_flush  → SPI2 + ILI9341 局部刷新（DMA 发送后等待完成）
 *   hal_pointer_read   → FT6336G I2C 0x38 单点触摸（交换 XY、按需翻转）
 *   hal_ticks_ms       → esp_timer_get_time()/1000
 *   hal_time_local     → SNTP/桥接下发的时间（未对时返回 false）
 *   hal_log            → ESP_LOGI/W/E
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

int hal_init(void)
{
    s_flush_calls = 0;
    s_backlight_on = true;
    hal_log(HAL_LOG_INFO, "hal", "init (platform=%s)", hal_platform_name());
    return 0;
}

void hal_shutdown(void)
{
    hal_log(HAL_LOG_INFO, "hal", "shutdown (flush calls: %u)", (unsigned)s_flush_calls);
}

const char *hal_platform_name(void)
{
    return "sdl-sim";
}

/*────────────────────────────────────────────────────────────────────────────
 * 显示
 *──────────────────────────────────────────────────────────────────────────*/

void hal_display_flush(const hal_rect_t *area, const uint16_t *pixels)
{
    if (area == NULL || pixels == NULL) {
        return;
    }
    if (s_flush_calls == 0) {
        hal_log(HAL_LOG_DEBUG, "hal.disp", "first flush: %dx%d at (%d,%d)", (int)area->w,
                (int)area->h, (int)area->x, (int)area->y);
    }
    s_flush_calls++;
    sim_display_blit(area->x, area->y, area->w, area->h, pixels);
}

void hal_display_backlight(bool on)
{
    if (s_backlight_on == on) {
        return;
    }
    s_backlight_on = on;
    hal_log(HAL_LOG_INFO, "hal.disp", "backlight %s", on ? "on" : "off");
}

/*────────────────────────────────────────────────────────────────────────────
 * 时间
 *──────────────────────────────────────────────────────────────────────────*/

uint32_t hal_ticks_ms(void)
{
    return (uint32_t)SDL_GetTicks64();
}

void hal_delay_ms(uint32_t ms)
{
    SDL_Delay(ms);
}

bool hal_time_local(hal_datetime_t *out)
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

int64_t hal_time_unix_ms(void)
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

bool hal_pointer_read(hal_pointer_t *out)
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

void hal_log(hal_log_level_t level, const char *tag, const char *fmt, ...)
{
    static const char level_chars[] = { 'D', 'I', 'W', 'E' };
    const char level_char = ((unsigned)level < sizeof(level_chars)) ? level_chars[level] : '?';
    const char *safe_tag = (tag != NULL) ? tag : "?";
    const char *safe_fmt = (fmt != NULL) ? fmt : "";

    fprintf(stderr, "[%6u ms][%c] %-10s | ", (unsigned)hal_ticks_ms(), level_char, safe_tag);

    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, safe_fmt, ap);
    va_end(ap);

    fputc('\n', stderr);
    fflush(stderr);
}
