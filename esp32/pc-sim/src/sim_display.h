/**
 * @file sim_display.h
 * @brief PC 模拟器的显示后端：SDL2 窗口 + CPU framebuffer + 截图。
 *
 * 关键设计：**不用 LVGL 自带的 SDL 驱动**。
 * LVGL 只把画好的局部矩形交给 dsh_hal_display_flush()（shared/ui/ui_app.c），HAL 的实现
 * 再把矩形贴到这里的 framebuffer/纹理上——这就是真机 SPI flush 的等价路径，
 * 因此模拟器里看到的应该是"面板真实内容"，而不是另一套渲染。
 */

#ifndef DSH_PET_PC_SIM_DISPLAY_H
#define DSH_PET_PC_SIM_DISPLAY_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * 初始化显示后端。
 *
 * @param scale    窗口放大倍数（1..4；2 = 640x480 窗口）
 * @param headless true = 不创建窗口（截图模式），只保留 CPU framebuffer
 * @return true 成功
 */
bool sim_display_init(int scale, bool headless);

/** 销毁窗口/渲染器并 SDL_Quit。 */
void sim_display_shutdown(void);

/** 是否真的开了窗口（headless 时为 false）。 */
bool sim_display_is_windowed(void);

/** 窗口缩放倍数（headless 时返回 1）。 */
int sim_display_scale(void);

/**
 * HAL flush 的落点：把 RGB565 矩形贴到 CPU framebuffer（窗口模式下同时更新纹理）。
 *
 * @param x,y,w,h 面板坐标（越界会被裁剪）
 * @param pixels  w*h 个 RGB565，行距 = w
 */
void sim_display_blit(int32_t x, int32_t y, int32_t w, int32_t h, const uint16_t *pixels);

/** 每帧调用一次：把最新纹理呈现到窗口（headless 空操作）。 */
void sim_display_present(void);

/**
 * 处理 SDL 事件（鼠标 → 面板坐标、关窗、ESC/Q 退出）。
 *
 * @return false 表示用户要求退出
 */
bool sim_display_pump_events(void);

/** 当前鼠标指针状态（面板坐标；headless 恒为松开）。 */
void sim_display_pointer(bool *pressed, int16_t *x, int16_t *y);

/**
 * 把 CPU framebuffer 存成图片（.png 或 .ppm）。
 * @return true 成功
 */
bool sim_display_save(const char *path);

/** CPU framebuffer（RGB565，HAL_DISPLAY_WIDTH x HAL_DISPLAY_HEIGHT）。 */
const uint16_t *sim_display_framebuffer(void);

#ifdef __cplusplus
}
#endif

#endif /* DSH_PET_PC_SIM_DISPLAY_H */
