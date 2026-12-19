/**
 * @file bsp_touch.h
 * @brief FT6336G 单点电容触摸（I2C0，地址 0x38）。
 *
 * 这一层只做两件事：**把原始触点读出来**、**把 raw 坐标变换成屏幕坐标**。
 * 它不碰 LVGL —— LVGL 的 indev 回调在 HAL（`main/hal/hal_esp32.c`）里，
 * 这样模拟器和真机才能共用同一套共享 UI 输入逻辑。
 *
 * ⚠️ 坐标映射**必须上板确认**：触控面板与 LCD 是两块玻璃，FT6336G 报的是触摸面板
 * 自己的坐标（原始方向是 240 宽 × 320 高），而我们把屏按 320×240 横屏用（MADCTL=0x28，
 * 见 bsp_pins.h）。到底该用哪种旋转/镜像，只有真机能定。
 * 为此提供了 `bsp_touch_debug_dump()`：按下时把 raw 与 8 种候选映射一起打进串口，
 * 上板时按一下左上角就能一眼看出哪个变换是对的（详见 docs/bring-up.md）。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "driver/i2c_master.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief raw 坐标 → 屏幕坐标的变换方式。
 *
 * 前 4 种是"纯旋转/镜像"，后 4 种再叠加 XY 交换。上板时用触摸调试模式确定，
 * 确定后把 `bsp_touch_set_transform()` 里选的常量改成默认值即可。
 */
typedef enum bsp_touch_transform {
    BSP_TP_ROT_0 = 0,       /**< x=rx,      y=ry        */
    BSP_TP_ROT_180,         /**< x=W-1-rx,  y=H-1-ry    */
    BSP_TP_MIRROR_X,        /**< x=W-1-rx,  y=ry        */
    BSP_TP_MIRROR_Y,        /**< x=rx,      y=H-1-ry    */
    BSP_TP_SWAP,            /**< x=ry,      y=rx        */
    BSP_TP_SWAP_MIRROR_X,   /**< x=W-1-ry,  y=rx        */
    BSP_TP_SWAP_MIRROR_Y,   /**< x=ry,      y=H-1-rx    */
    BSP_TP_SWAP_BOTH,       /**< x=W-1-ry,  y=H-1-rx    */
    BSP_TP_TRANSFORM_COUNT
} bsp_touch_transform_t;

/** 一次原始读数。`pressed=false` 时其余字段无意义（除非调试想看最后一帧）。 */
typedef struct bsp_touch_raw {
    bool pressed;       /**< 有手指按下 */
    uint8_t points;     /**< TD_STATUS 里的触点数（0 或 1；FT6336G 单点模式） */
    uint8_t event;      /**< XH 高 2 位：0=按下 1=抬起 2=接触中 3=无事件 */
    uint16_t raw_x;     /**< 触摸面板原始 X（12 bit） */
    uint16_t raw_y;     /**< 触摸面板原始 Y（12 bit） */
} bsp_touch_raw_t;

/**
 * @brief 复位触摸芯片并把它配成单点模式。
 *
 * 硬复位走 TP_RST(GPIO18)，与 LCD 的复位无关（LCD RESET 接的是 CHIP_PU）。
 * 必须在 `bsp_display_init()` 之后调用（两者共用 I2C0？不——LCD 走 SPI，
 * 这里只是保证板子供电稳定、时序不抢）。
 */
esp_err_t bsp_touch_init(void);

/**
 * @brief 拿到 I2C0 的 master 总线句柄（按需创建，只建一次）。
 *
 * 触摸与 ES8311 音频 codec（地址 0x18）共用 I2C0，两边都通过这个函数取总线，
 * 避免各自 `i2c_new_master_bus()` 抢同一组引脚。M2 接音频时用它。
 */
esp_err_t bsp_touch_bus_get(i2c_master_bus_handle_t *out_bus);

/** @brief 读一次原始触点。I2C 出错会返回非 0，调用方按"没触碰"处理即可。 */
esp_err_t bsp_touch_read_raw(bsp_touch_raw_t *out);

/** @brief INT 引脚是否为低（有触摸）。只做快速判断，不替代读寄存器。 */
bool bsp_touch_irq_active(void);

/**
 * @brief 设置 FT6336G 的中断模式（寄存器 0xA4 G_MODE）。
 *
 * @param polling true = 0x00 中断轮询模式（有触摸时 INT 保持低，直到主机读走）；
 *                false = 0x01 中断触发模式（默认，仅在触摸沿产生短脉冲）。
 *
 * 时钟待机用轮询模式让低电平唤醒可靠；退出待机走重启，bsp_touch_init 会硬件复位恢复。
 */
esp_err_t bsp_touch_set_irq_polling(bool polling);

/**
 * @brief 设置 raw → 屏幕 的变换方式；不设则用 `BSP_TOUCH_DEFAULT_TRANSFORM`。
 *
 * @param mode 变换方式；越界时忽略并返回 ESP_ERR_INVALID_ARG。
 */
esp_err_t bsp_touch_set_transform(bsp_touch_transform_t mode);

/** @brief 当前变换方式。 */
bsp_touch_transform_t bsp_touch_get_transform(void);

/**
 * @brief 把 raw 坐标按指定变换算成屏幕坐标（纯函数，便于单测/调试）。
 *
 * @param raw    raw 坐标
 * @param mode   变换方式
 * @param out_x  [out] 屏幕 x（已 clamp 到 [0, BSP_LCD_H_RES-1]）
 * @param out_y  [out] 屏幕 y（已 clamp 到 [0, BSP_LCD_V_RES-1]）
 */
void bsp_touch_apply_transform(uint16_t raw_x, uint16_t raw_y, bsp_touch_transform_t mode,
                               int16_t *out_x, int16_t *out_y);

/**
 * @brief 触摸调试：把 raw 与 8 种候选映射一次性打进串口。
 *
 * 上板检查清单的第一步就是它：手指按住**屏幕左上角**，看串口里哪一种变换给出 (0,0)，
 * 那就是正确的那一种。只应在 bring-up 时调用（每次按下会刷 9 行日志）。
 */
void bsp_touch_debug_dump(const bsp_touch_raw_t *raw);

/**
 * @brief 默认变换。**已实测标定**（2026-12-05，实板）。
 *
 * 标定方法：按住 BOOT 进调试模式，点屏幕左上角 / 右下角，看 8 行候选里
 * 哪一行给出 (0,0) / (319,239)。实测三个点：
 *   物理左上角 raw=(237,0)   → 本变换给出 (0,2)
 *   物理右下角 raw=(4,319)   → 本变换给出 (319,235)
 *   屏幕中心   raw=(97,160)  → 本变换给出 (160,142)
 * 8 种候选里只有 SWAP_MIRROR_Y 让两个角同时落位（其余都差一整条边），
 * 说明触摸面板原始方向是「240x320 竖屏，且与 LCD 的 MV 横屏档位差一次
 * XY 交换 + Y 轴镜像」。
 *
 * 换面板/换屏轴方向（改 MADCTL）后必须重新标定本值。
 */
#define BSP_TOUCH_DEFAULT_TRANSFORM BSP_TP_SWAP_MIRROR_Y

#ifdef __cplusplus
}
#endif
