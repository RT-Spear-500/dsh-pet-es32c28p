/**
 * @file deep_sleep.h
 * @brief 深度睡眠：唤醒源配置 / 启动 / 唤醒原因识别。
 *
 * 为什么单独一个模块：deep sleep 不是"关个外设"这么简单 —— 它要先把唤醒源
 * 落到 RTC 域（EXT1 + 触摸 INT + RTC 上拉），再保持几个关键输出电平，
 * 最后才 `esp_deep_sleep_start()`。这些属于板级知识（bsp_pins.h），不该散在 main.c。
 *
 * 硬件限制（见 docs/hardware.md）：
 *   - 没有可编程按键，KEY2=BOOT(GPIO0) 按住会进下载模式，所以**只用触摸 INT(GPIO17)**
 *     作为唤醒源；FT6336G 由 VCC3V3 常供，深睡时 INT 仍然有效（空闲高、按下拉低）。
 *   - 没有 VBUS 检测脚，固件无法区分"插着 USB"和"电池供电"；是否允许自动深睡由
 *     调用方按"电池读数有效 + 设置项"决定。
 *   - 唤醒 = 整机复位重启（约 2 s），WiFi/唤醒词都要重新初始化；因此默认只在
 *     息屏一段时间后进入，不适合"经常抬头看一眼"的场景。
 *
 * 调用约定（全部在 LVGL 任务）：
 *   app_main 开头读一次 deep_sleep_wake_cause() 打日志/决定问候语；
 *   空闲判断在 main.c 的 lvgl_task 里（它掌握录音/TTS/设置页等忙状态）；
 *   真正进入前调用 deep_sleep_enter() —— 它只负责"保持电平 + 配唤醒源 + 睡"，
 *   落盘/停播放/卸载 TF 卡由 main.c 在调用前完成。
 */

#pragma once

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 本次启动是否由深睡唤醒，以及唤醒源。 */
typedef enum {
    DEEP_SLEEP_WAKE_NONE = 0, /**< 普通上电/复位/低电关机后手动重启 */
    DEEP_SLEEP_WAKE_TOUCH,    /**< 触摸屏 INT(GPIO17) 拉低唤醒 */
    DEEP_SLEEP_WAKE_TIMER,    /**< RTC 定时器唤醒（仅串口验收用，生产路径不设置） */
    DEEP_SLEEP_WAKE_OTHER,    /**< 其它 EXT1 源（预留给以后加按键） */
} deep_sleep_wake_t;

/** 读唤醒原因（可在 app_main 很早就调用；普通启动返回 NONE）。 */
deep_sleep_wake_t deep_sleep_wake_cause(void);

/** 唤醒原因的中文短名（日志用，永不为 NULL）。 */
const char *deep_sleep_wake_name(deep_sleep_wake_t why);

/** 本次启动是否由深睡唤醒的累计次数（RTC 内存，普通上电从 0 开始）。 */
uint32_t deep_sleep_wake_count(void);

/** RTC 启动序号（每上电/唤醒 +1；掉电归零）——验收时用来确认"确实重启过"。 */
uint32_t deep_sleep_boot_seq(void);

/**
 * @brief 验收用：给下一次深睡加一个 RTC 定时唤醒（秒；0 = 只保留触摸唤醒）。
 *
 * 只给串口 `{"cmd":"sleep","timer":N}` 用 —— 自动化测试里没人摸屏幕，
 * 用定时器把设备叫回来才能验证"睡下去 + 能重启回来"这条链路；
 * 生产路径永远传 0（只认触摸）。
 */
void deep_sleep_set_test_timer(uint32_t seconds);

/**
 * @brief 进入深度睡眠（不返回）。
 *
 * 进入前请先完成：设置落盘、停播放、关背光/灯、卸载 FATFS。
 * 本函数会保持触摸 RST 高、功放 SHUTDOWN 高（关功放），配置 GPIO17 上拉 +
 * EXT1 低电平唤醒，然后 `esp_deep_sleep_start()`。
 *
 * @param reason 日志用的原因（例如"息屏 900 s"），只用于串口排查。
 */
void deep_sleep_enter(const char *reason) __attribute__((noreturn));

#ifdef __cplusplus
}
#endif
