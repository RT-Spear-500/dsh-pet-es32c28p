/**
 * @file led_status.c
 * @brief 板载 RGB 指示灯的状态机实现（呼吸动画 + 优先级）。
 *
 * 设计取舍：
 *   - **不做任务/定时器**：灯只是 25 Hz 的动画，挂在 LVGL 任务里算一帧颜色就够，
 *     多一个任务反而多一份栈和调度开销。
 *   - **优先级写死在一处**（见 pick_mode）：用户正在做的事（录音 > 说话 >
 *     干活 > 思考）永远盖过"待机呼吸"；断网盖过情绪 —— 因为"为什么没反应"比
 *     "它现在开心吗"更重要。
 *   - **亮度上限 170**：单颗 WS2812B 满亮能到 20 mA/通道，贴着屏幕会晃眼；
 *     状态灯只要"能看见颜色"，不要"照亮桌面"。
 *   - **亮度档位**：关/低(35%)/中(70%)/高(100%) 统一乘在峰值上，只改亮度不改色；
 *     设置页点击切换，持久化在 app_settings（默认"中"）。
 *   - 呼吸用三角波（0→峰值→0），整数运算；周期/hi/lo 都在表里，改表即可调。
 */
#include "led_status.h"

#include <stddef.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "hal/hal.h"

static const char *TAG = "led";

/** 上电白闪时长。 */
#define LED_BOOT_MS 900

/** 刷新节流：25 Hz 足够顺滑，也不至于让 RMT 一直在发。 */
#define LED_TICK_MS 40

/** 呼吸样式的峰值颜色 + 周期 + 最低亮度（千分比，0 = 可以完全熄）。 */
typedef struct {
    uint8_t r;
    uint8_t g;
    uint8_t b;
    uint16_t period_ms;
    uint16_t min_permille;
} led_style_t;

/** 与 led_mode_t 一一对应（顺序必须一致）。 */
static const led_style_t kStyles[] = {
    /* BOOT */ {150, 150, 150, 0, 1000},       /* 常亮，由 BOOT 时长控制 */
    /* CONNECTING */ {150, 70, 0, 1400, 120},  /* 琥珀慢呼吸：正在找电脑 */
    /* IDLE */ {70, 46, 24, 5200, 30},         /* 暖白极慢呼吸：还活着 */
    /* THINKING */ {0, 90, 78, 1200, 180},     /* 青：在想 */
    /* WORKING */ {0, 55, 160, 900, 220},      /* 蓝：在干活 */
    /* HAPPY */ {0, 140, 46, 1500, 140},       /* 绿：做完了 */
    /* LISTENING */ {170, 8, 0, 700, 200},     /* 红：正在听 */
    /* SPEAKING */ {0, 140, 120, 520, 320},    /* 青绿快脉冲：在说话 */
    /* SLEEPING */ {0, 0, 0, 0, 0},            /* 熄 */
};

typedef enum {
    LED_MODE_BOOT = 0,
    LED_MODE_CONNECTING,
    LED_MODE_IDLE,
    LED_MODE_THINKING,
    LED_MODE_WORKING,
    LED_MODE_HAPPY,
    LED_MODE_LISTENING,
    LED_MODE_SPEAKING,
    LED_MODE_SLEEPING,
    LED_MODE_COUNT,
} led_mode_t;

static const char *const kModeNames[LED_MODE_COUNT] = {
    "boot", "connecting", "idle", "thinking", "working", "happy", "listening", "speaking", "sleeping",
};

/** 各档位对峰值的缩放（千分比）；OFF 用 0，且 tick 在 OFF 时直接早退。 */
static const uint16_t kLevelScale[LED_LEVEL_COUNT] = {0, 350, 700, 1000};

static uint8_t s_level = LED_LEVEL_MID;

static struct {
    int64_t boot_us;
    uint32_t last_tick_ms;
    led_mode_t mode;
    bool mode_valid;
    bool blanked; /**< 当前因为"屏幕全灭"被强制熄灯（恢复时按状态重刷一帧） */
} s_led;

static uint32_t now_ms(void) { return (uint32_t)(esp_timer_get_time() / 1000); }

void led_status_set_level(uint8_t level)
{
    if (level >= LED_LEVEL_COUNT) {
        level = LED_LEVEL_MID;
    }
    if (s_level == level) {
        return;
    }
    s_level = level;
    s_led.mode_valid = false; /* 换档立刻刷一帧，不等节流 */
    if (level == LED_LEVEL_OFF) {
        dsh_hal_led_set(0, 0, 0);
    }
    static const char *const names[LED_LEVEL_COUNT] = {"关", "低", "中", "高"};
    ESP_LOGI(TAG, "状态灯 → %s（峰值缩放 %u‰）", names[level], (unsigned)kLevelScale[level]);
}

uint8_t led_status_get_level(void) { return s_level; }

bool led_status_enabled(void) { return s_level != LED_LEVEL_OFF; }

void led_status_init(void)
{
    s_led.boot_us = esp_timer_get_time();
    s_led.last_tick_ms = 0;
    s_led.mode_valid = false;
    s_led.blanked = false;
    dsh_hal_led_set(0, 0, 0);
}

/**
 * @brief 按"用户正在做什么"的优先级选状态。
 *
 * 顺序就是优先级：上电闪 > 录音（用户刚按下）> 断网（为什么没反应）>
 * 说话（有声音）> 干活 > 思考 > 开心 > 待机/睡觉。
 */
static led_mode_t pick_mode(const led_status_input_t *in, uint32_t uptime_ms)
{
    if (uptime_ms < LED_BOOT_MS) {
        return LED_MODE_BOOT;
    }
    if (in == NULL) {
        return LED_MODE_IDLE;
    }
    if (in->recording) {
        return LED_MODE_LISTENING;
    }
    if (!in->net_ready) {
        return LED_MODE_CONNECTING;
    }
    if (in->speaking) {
        return LED_MODE_SPEAKING;
    }
    switch (in->mood) {
        case UI_MOOD_WORKING:
            return LED_MODE_WORKING;
        case UI_MOOD_THINKING:
            return LED_MODE_THINKING;
        case UI_MOOD_HAPPY:
            return LED_MODE_HAPPY;
        case UI_MOOD_SLEEPING:
            return LED_MODE_SLEEPING;
        case UI_MOOD_IDLE:
        default:
            return LED_MODE_IDLE;
    }
}

/** 三角波亮度：0→峰值→0，返回 0..1000 千分比。 */
static uint16_t breathe_permille(uint32_t uptime_ms, const led_style_t *st)
{
    if (st->period_ms == 0) {
        return st->min_permille;
    }
    const uint32_t t = uptime_ms % st->period_ms;
    const uint32_t half = st->period_ms / 2;
    uint32_t up; /* 0..1000 的三角形 */
    if (t < half) {
        up = (half == 0) ? 1000 : (t * 1000) / half;
    } else {
        up = (half == 0) ? 0 : ((st->period_ms - t) * 1000) / half;
    }
    const uint32_t span = 1000 - st->min_permille;
    return (uint16_t)(st->min_permille + (span * up) / 1000);
}

static uint8_t scale_channel(uint8_t peak, uint16_t permille)
{
    return (uint8_t)(((uint32_t)peak * permille) / 1000);
}

void led_status_tick(const led_status_input_t *in)
{
    if (s_level == LED_LEVEL_OFF) {
        return;
    }
    /* 屏幕全灭 → 状态灯一起熄（用户要求"熄屏后别留一盏灯"）。
     * 只做一次硬件写 + 一条日志；亮屏回来后把 mode_valid 清掉，按当时状态重新刷帧。 */
    if (in != NULL && in->screen_off) {
        if (!s_led.blanked) {
            s_led.blanked = true;
            s_led.mode_valid = false;
            dsh_hal_led_set(0, 0, 0);
            ESP_LOGI(TAG, "屏幕全灭 → 状态灯熄灭");
        }
        return;
    }
    if (s_led.blanked) {
        s_led.blanked = false;
        ESP_LOGI(TAG, "屏幕点亮 → 状态灯恢复");
    }
    const uint32_t now = now_ms();
    const uint32_t uptime = now - (uint32_t)(s_led.boot_us / 1000);
    const led_mode_t mode = pick_mode(in, uptime);

    if (!s_led.mode_valid || mode != s_led.mode) {
        s_led.mode = mode;
        s_led.mode_valid = true;
        s_led.last_tick_ms = 0; /* 换状态立刻刷一帧，不等节流 */
        const led_style_t *st = &kStyles[mode];
        ESP_LOGI(TAG, "指示灯 → %s（峰值 %u,%u,%u，周期 %u ms）", kModeNames[mode], (unsigned)st->r,
                 (unsigned)st->g, (unsigned)st->b, (unsigned)st->period_ms);
    }

    if (s_led.last_tick_ms != 0 && (uint32_t)(now - s_led.last_tick_ms) < LED_TICK_MS) {
        return;
    }
    s_led.last_tick_ms = now;

    const led_style_t *st = &kStyles[mode];
    uint16_t brightness;
    if (mode == LED_MODE_BOOT) {
        /* 上电闪白：前 600 ms 常亮，之后线性收掉（LED_BOOT_MS 时正好归零） */
        const uint32_t fade_ms = LED_BOOT_MS - 600;
        if (uptime < 600) {
            brightness = 1000;
        } else if (uptime < LED_BOOT_MS) {
            brightness = (uint16_t)(1000 - ((uptime - 600) * 1000) / fade_ms);
        } else {
            brightness = 0;
        }
    } else {
        brightness = breathe_permille(now, st);
    }
    const uint32_t level_scale = kLevelScale[s_level];
    brightness = (uint16_t)(((uint32_t)brightness * level_scale) / 1000);
    dsh_hal_led_set(scale_channel(st->r, brightness), scale_channel(st->g, brightness),
                    scale_channel(st->b, brightness));
}
