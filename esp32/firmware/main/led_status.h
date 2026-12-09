/**
 * @file led_status.h
 * @brief 板载 RGB 指示灯的环境状态机（单颗 WS2812B，GPIO42）。
 *
 * 屏幕是"主界面"，但它是**单向**的：你不看屏幕的时候（尤其是以后息屏省电），
 * 一颗小灯能把"设备在干嘛"传达出来，还不刺眼。
 *
 * 语义（一眼记）：暖白=待机、琥珀=连网中、红=正在听、蓝=干活中、青=在说话、绿=开心、灭=睡觉。
 * 亮度分 4 档（设置页点击切换）：关 / 低(35%) / 中(70%) / 高(100%)，
 * 统一乘在呼吸峰值上；出厂默认"中"。即使"高"也只是环境灯，不是手电筒。
 *
 * **息屏联动**：屏幕全灭（power_mgr 的 OFF 档）时状态灯也熄灭 —— 屏黑了还亮一颗灯
 * 在夜里很打扰；亮屏后按当时状态自动恢复。暗屏（DIM）不熄，那时还看得见画面。
 *
 * 用法：`ui_app_init()` 之后调一次 `led_status_init()`；LVGL 任务每拍调 `led_status_tick()`
 * （内部 25 Hz 节流，重复调用无开销）。动画全部是软件呼吸，不需要定时器/任务。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "ui/ui_types.h"

/** 一拍输入（应用层每拍从现有状态里取，指示灯本身不碰业务）。 */
typedef struct {
    bool net_ready;      /**< 已连上 bridge（NET_LINK_READY） */
    bool net_connecting; /**< 正在连 WiFi / WebSocket */
    ui_mood_t mood;      /**< 当前情绪（ui_get_mood） */
    bool recording;      /**< 正在录音（按住说话） */
    bool speaking;       /**< 正在放 TTS（audio_out_stream_busy） */
    /**
     * 屏幕已**全灭**（息屏）：状态灯跟着一起熄。
     *
     * 为什么：状态灯的意义是"我不看屏幕时也能知道它在干嘛"，但夜里/桌上没人时
     * 屏都黑了还留一颗呼吸灯就是打扰（还白耗 WS2812B 的几十毫安）。
     * 暗屏（DIM）不算 —— 那还看得见画面，灯继续表达"在听/在干活/断网"。
     */
    bool screen_off;
} led_status_input_t;

/** 记录启动时刻（上电白闪用）。 */
void led_status_init(void);

/** 驱动状态灯：每拍调用，内部节流到 25 Hz；`in` 为 NULL 等价于"全部否"。 */
void led_status_tick(const led_status_input_t *in);

/** 状态灯亮度档位（设置页点击切换）。 */
typedef enum {
    LED_LEVEL_OFF = 0, /**< 关 */
    LED_LEVEL_LOW = 1, /**< 低：峰值的 35% */
    LED_LEVEL_MID = 2, /**< 中：峰值的 70%（出厂默认） */
    LED_LEVEL_HIGH = 3, /**< 高：峰值的 100% */
    LED_LEVEL_COUNT
} led_level_t;

/** 设置亮度档位；0 = 立刻熄灭并跳过后续刷新。 */
void led_status_set_level(uint8_t level);

/** 当前亮度档位（0..3）。 */
uint8_t led_status_get_level(void);

/** 当前是否启用（等价于档位 > 0）。 */
bool led_status_enabled(void);
