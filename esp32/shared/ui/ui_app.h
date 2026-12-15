/**
 * @file ui_app.h
 * @brief 共享 UI 的唯一入口 —— PC 模拟器与 ESP-IDF 固件都只调这一个头文件。
 *
 * 典型用法（两端完全一致）：
 *
 *     dsh_hal_init();
 *     ui_app_set_callbacks(&cbs);   // 可选：不接就只是纯界面
 *     ui_app_init();
 *     for (;;) { ui_app_tick(); dsh_hal_delay_ms(2); }   // 固件里是 FreeRTOS 任务循环
 *
 * 职责划分：
 *   - 本模块负责 LVGL 初始化、display/indev 注册、flush 路径（经 dsh_hal_display_flush）、
 *     基础手势（底部上滑开 Dock、Dock 上下滑收起）与对外状态 API；
 *   - 业务状态（连没连上、播哪个动画、按住说话要不要开麦）一律在固件/模拟器的
 *     应用层，通过回调与这些 setter 交互。
 *
 * **固件原样编译清单**：esp32/shared/hal/hal.h + esp32/shared/ui/ 下全部 .c/.h 文件。
 * 固件只需要提供 hal.h 的 ESP-IDF 实现（M1）。
 */

#ifndef DSH_PET_SHARED_UI_APP_H
#define DSH_PET_SHARED_UI_APP_H

#include <stdbool.h>
#include <stdint.h>

#include "lvgl.h"
#include "ui/ui_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/*────────────────────────────────────────────────────────────────────────────
 * 生命周期
 *──────────────────────────────────────────────────────────────────────────*/

/**
 * 初始化 LVGL、注册 320x240 RGB565 display（双 320x24 局部缓冲 + 自定义 flush）
 * 与指针 indev，并创建全部界面。
 *
 * 必须在 dsh_hal_init() 之后、且只调用一次。成功返回 0。
 */
int ui_app_init(void);

/** 注册应用层回调（在 ui_app_init() 前后调用都可以）。 */
void ui_app_set_callbacks(const ui_app_cbs_t *cbs);

/**
 * 驱动 LVGL 定时器与共享状态机：内部调用 lv_timer_handler()。
 * 主循环里尽量频繁调用（建议 >= 60Hz）；空闲时开销很小。
 */
void ui_app_tick(void);

/**
 * 强制整屏重绘一次并立即刷新（截图模式 / 首帧兜底用）。
 * 真机正常运行时不需要调用。
 */
void ui_app_render_now(void);

/** 显示或隐藏状态栏里的刷新帧率计数（气泡显示时随状态栏一起让位）。 */
void ui_app_set_fps_enabled(bool enabled);

/** 当前测得的刷新帧率；FPS 显示关闭或还没测满 1 s 时返回 -1。 */
int ui_app_get_fps(void);

/*────────────────────────────────────────────────────────────────────────────
 * 状态驱动（应用层 → UI）
 *──────────────────────────────────────────────────────────────────────────*/

/** 在顶部气泡显示一句台词（UTF-8，带打字机效果）。NULL/空串视为清空。 */
void ui_set_bubble_text(const char *utf8);

/** 清空气泡台词。 */
void ui_clear_bubble(void);

/** 切换宠物情绪（状态点颜色 + 状态文字 + 状态环颜色）。 */
void ui_set_mood(ui_mood_t mood);

/** 读当前情绪（指示灯等外部状态消费者用）。 */
ui_mood_t ui_get_mood(void);

/** 状态环进度，0..1000 千分比（工作进度 / 录音时长）。 */
void ui_set_status_ring(int32_t permille);

/**
 * 显示一帧真实宠物动画（RGB565A8）。
 *
 * 首帧到达时自动隐藏占位块；之后每帧只换图，不重建控件。
 * `dsc->data` 必须在下次换图前保持有效（固件里是 PSRAM 双缓冲）。
 * 必须在 LVGL 任务上下文调用。
 */
void ui_set_pet_frame(const lv_image_dsc_t *dsc);

/**
 * 带锚点的换帧（本地播放动画用）。
 *
 * @param anchor_x 源参考点（水平中心）在本帧画布中的 x；传 INT16_MIN 表示"没有锚点"，
 *                 退化为按画布居中 + 底部贴阴影摆放（推流帧走这条路径）。
 * @param anchor_y 源参考点（底边）在本帧画布中的 y
 *
 * 为什么需要锚点：不同动画的裁切框大小/位置不同，若一律"画布居中"摆放，
 * 宽特效动画会让角色看起来忽大忽小、忽左忽右。锚点把源坐标系固定住，
 * 所有动画的角色就都站在同一个位置。
 */
void ui_set_pet_frame_ex(const lv_image_dsc_t *dsc, int16_t anchor_x, int16_t anchor_y);

/** 打开 Dock 菜单（等同底盘菜单按钮 / 底部上滑）。 */
void ui_dock_open(void);

/** 收起 Dock 菜单。 */
void ui_dock_close(void);

/** Dock 是否打开（含滑入动画中）。 */
bool ui_dock_is_open(void);

/**
 * 外部同步「按住说话」按下态（例如固件录音状态与触摸事件不同步时）。
 * 一般不需要：按钮自己的按下/松开事件已经会更新外观。
 */
void ui_set_ptt_pressed(bool pressed);

/**
 * 打开/关闭「触摸光标」诊断层（bring-up 专用，默认关闭）。
 *
 * 打开后手指按下会在屏幕上实时画一个圆圈 + 当前映射坐标：
 *   - 圆圈位置 = 经过 HAL 坐标变换后的**屏幕坐标**（即 UI 认为你点的地方）
 *   - 亮绿色 = 按下，暗黄色 = 抬起（颜色本身就是"事件到没到"的证据）
 *   - 文字形如 `160,120`，就是 LVGL 收到并用于命中的坐标
 *
 * 用途：接真机标定触摸时，如果串联不上日志，直接看这个圆圈就能判断
 * "手指在这、UI 认为在那"差了多少，比读数快得多。端口/换屏后可复用。
 */
void ui_debug_set_touch_cursor(bool on);

#ifdef __cplusplus
}
#endif

#endif /* DSH_PET_SHARED_UI_APP_H */
