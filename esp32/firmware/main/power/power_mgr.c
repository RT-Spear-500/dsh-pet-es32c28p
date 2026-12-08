/**
 * @file power_mgr.c
 * @brief 屏幕省电分级实现：AWAKE → DIM → OFF，触摸/语音唤醒。
 *
 * 设计取舍：
 *   - **不用定时器/任务**：亮度只跟"最后一次活动到现在多久"有关，LVGL 循环每拍
 *     算一下就够（10 ms 精度，降/灭各一次，开销可忽略）。
 *   - **时间源用 esp_timer**（不依赖系统时钟，NTP 未校时也对）。
 *   - 亮度变更才写 LEDC：`bsp_display_set_brightness` 内部每次都写寄存器，
 *     所以这里只在分级跳变时调一次，避免每拍刷 PWM。
 */
#include "power_mgr.h"

#include "bsp/bsp_display.h"
#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "power";

/* 默认档位与第 14 批一致；运行期由 power_mgr_set_profile() 覆盖（设置页可改）。 */
#define POWER_DIM_AFTER_MS (45 * 1000)
#define POWER_OFF_AFTER_MS (90 * 1000)
/** 暗屏亮度百分比：能看清画面轮廓/角色，但功耗降到 ~1/8。 */
#define POWER_DIM_PERCENT 12

typedef enum {
    POWER_AWAKE = 0,
    POWER_DIM,
    POWER_OFF,
} power_state_t;

static struct {
    int64_t last_activity_us;
    power_state_t state;
    uint8_t brightness;
    /* 运行期档位（设置页可改；默认值 = 第 14 批硬编码行为） */
    uint8_t awake_pct;
    uint32_t dim_after_ms;
    uint32_t off_after_ms;
} s_pwr;

static int64_t now_us(void) { return esp_timer_get_time(); }

static void apply_state(power_state_t state)
{
    static const char *const names[] = { "awake", "dim", "off" };
    const uint8_t percents[] = { 100, POWER_DIM_PERCENT, 0 };
    s_pwr.state = state;
    s_pwr.brightness = (state == POWER_AWAKE) ? s_pwr.awake_pct : percents[state];
    bsp_display_set_brightness(s_pwr.brightness);
    ESP_LOGI(TAG, "背光 → %s（%u%%）", names[state], (unsigned)s_pwr.brightness);
}

void power_mgr_init(void)
{
    s_pwr.last_activity_us = now_us();
    s_pwr.state = POWER_AWAKE;
    s_pwr.awake_pct = 100;
    s_pwr.dim_after_ms = POWER_DIM_AFTER_MS;
    s_pwr.off_after_ms = POWER_OFF_AFTER_MS;
    s_pwr.brightness = 100;
    bsp_display_set_brightness(100);
}

void power_mgr_set_profile(uint8_t awake_pct, uint32_t dim_after_ms, uint32_t off_after_ms)
{
    if (awake_pct < 20) {
        awake_pct = 20;
    } else if (awake_pct > 100) {
        awake_pct = 100;
    }
    s_pwr.awake_pct = awake_pct;
    s_pwr.dim_after_ms = dim_after_ms;
    s_pwr.off_after_ms = off_after_ms;
    ESP_LOGI(TAG, "省电档位：常亮 %u%%，%s / %s", (unsigned)awake_pct,
             dim_after_ms ? "到点降亮度" : "不降亮度",
             off_after_ms ? "到点熄屏" : "不熄屏");
    /* 立刻按当前 idle 重算：改设置要马上见效（不用等下一次活动）。 */
    if (s_pwr.state == POWER_AWAKE) {
        bsp_display_set_brightness(s_pwr.awake_pct);
        s_pwr.brightness = s_pwr.awake_pct;
    }
}

void power_mgr_get_profile(uint8_t *awake_pct, uint32_t *dim_after_ms, uint32_t *off_after_ms)
{
    if (awake_pct != NULL) {
        *awake_pct = s_pwr.awake_pct;
    }
    if (dim_after_ms != NULL) {
        *dim_after_ms = s_pwr.dim_after_ms;
    }
    if (off_after_ms != NULL) {
        *off_after_ms = s_pwr.off_after_ms;
    }
}

void power_mgr_note_activity(void)
{
    s_pwr.last_activity_us = now_us();
    if (s_pwr.state != POWER_AWAKE) {
        apply_state(POWER_AWAKE);
    }
}

bool power_mgr_touch_wake(void)
{
    const bool was_off = (s_pwr.state == POWER_OFF);
    power_mgr_note_activity();
    return was_off;
}

void power_mgr_tick(void)
{
    const int64_t idle_us = now_us() - s_pwr.last_activity_us;
    power_state_t want = POWER_AWAKE;
    if (s_pwr.off_after_ms != 0 && idle_us >= (int64_t)s_pwr.off_after_ms * 1000) {
        want = POWER_OFF;
    } else if (s_pwr.dim_after_ms != 0 && idle_us >= (int64_t)s_pwr.dim_after_ms * 1000) {
        want = POWER_DIM;
    }
    if (want != s_pwr.state) {
        apply_state(want);
    }
}

bool power_mgr_screen_off(void) { return s_pwr.state == POWER_OFF; }

bool power_mgr_awake(void) { return s_pwr.state == POWER_AWAKE; }

uint8_t power_mgr_brightness(void) { return s_pwr.brightness; }
