/**
 * @file hal_esp32.h
 * @brief ESP32-S3 平台上 HAL 的**额外**接口（`hal.h` 契约之外的部分）。
 *
 * `hal.h` 是两端共用的契约，不能塞平台私货。但固件侧确实需要几个额外入口，
 * 所以单独放这里；共享 UI 代码**绝不**包含本文件。
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 校时：设定当前 Unix 毫秒时间戳。
 *
 * 上电后时间未校准，`dsh_hal_time_local()` 返回 false、UI 显示 `--:--`（不会显示 1970）。
 * M2 接网络后由 SNTP 或 bridge 下发时间，调用本函数后 UI 才会开始显示时钟。
 */
void dsh_hal_esp32_set_unix_ms(int64_t unix_ms);

/** @brief 时间是否已校准。 */
bool dsh_hal_esp32_time_valid(void);

/**
 * @brief 打开/关闭触摸调试输出（bring-up 用）。
 *
 * 打开后每次触摸跳变都会把 raw 与 8 种候选映射打进串口（见 bsp_touch_debug_dump）。
 */
void dsh_hal_esp32_set_touch_debug(bool on);

/** @brief 触摸调试是否打开。 */
bool dsh_hal_esp32_touch_debug(void);

/**
 * @brief 从 NVS 恢复静音/音量（必须在 audio_out_init() 之后调用）。
 *
 * 单独拿出来而不是塞进 dsh_hal_init()：HAL 初始化早于音频子系统，
 * 而音量/mute 要写到已打开的 ES8311 上才有意义。
 */
void dsh_hal_audio_restore(void);

#ifdef __cplusplus
}
#endif
