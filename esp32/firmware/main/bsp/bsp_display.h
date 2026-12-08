/**
 * @file bsp_display.h
 * @brief ILI9341V 面板：SPI 初始化、上电时序、区域刷新、背光。
 *
 * 刻意**不**使用 esp_lcd 的 panel 抽象（esp_lcd_new_panel_xxx）：
 * IDF 没有 ILI9341 的 panel 驱动，自己实现反而少一层间接；我们只需要
 * "发命令 / 发参数 / 发像素" 三件事，用 esp_lcd_panel_io 的 SPI 后端就够了。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 初始化 SPI 总线 + 面板（不含 LVGL）。
 *
 * 上电顺序（见 docs/hardware.md §4）：背光先关 → SPI/面板复位由 CHIP_PU 完成
 * → 发 ILI9341 初始化序列 → 开背光。先开背光会看到一段花屏。
 */
esp_err_t bsp_display_init(void);

/**
 * @brief 背光亮度 0~100（PWM，20 kHz）。
 *
 * 板上背光是 BSS138 MOSFET 开关 —— 栅极给 PWM 就能调平均电流，这也是 P1
 * "无触摸降亮度→关背光"省电的前提。0 = 全灭，100 = 全亮。
 */
void bsp_display_set_brightness(uint8_t percent);

/** 当前背光百分比（0~100）。 */
uint8_t bsp_display_get_brightness(void);

/** @brief 背光开关（等价于 set_brightness(100) / set_brightness(0)）。 */
void bsp_display_backlight(bool on);

/**
 * @brief 把一块 RGB565 像素推给面板，坐标含两端点（左闭右闭）。
 *
 * 调用者保证 (x2-x1+1)*(y2-y1+1) 个像素都有效。**同步阻塞**返回，
 * 便于 M0 阶段先把画面点亮；M1 会改成 DMA 异步 + 完成回调再 flush_ready。
 *
 * @param pixels  RGB565 像素数组，长度 = 宽*高，行优先、无 padding
 */
esp_err_t bsp_display_flush(int x1, int y1, int x2, int y2, const void *pixels);

#ifdef __cplusplus
}
#endif
