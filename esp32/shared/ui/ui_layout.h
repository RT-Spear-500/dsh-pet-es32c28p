/**
 * @file ui_layout.h
 * @brief 320x240 屏幕的骨架分区（内部头文件，仅 ui_* 模块使用）。
 *
 * 分区（自上而下）：
 *
 *   y=0
 *   ┌──────────────────────────────────────────┐
 *   │ 对话气泡带  y=8..54  (高 46)              │  ← 一行台词 + 小头像
 *   ├──────────────────────────────────────────┤
 *   │ 舞台        y=62..204 (高 142)            │  ← 宠物占位块 + 状态环 + 状态点
 *   │                                          │
 *   ├──────────────────────────────────────────┤
 *   │ 底盘        y=204..240 (高 36)            │  ← 按住说话 / 时钟 / 菜单
 *   └──────────────────────────────────────────┘
 *   Dock：从底部滑入的浮层，y=56..234，盖住舞台与底盘。
 *
 * 这些是 M0 的版面契约：美术替换时只换「舞台里的宠物」与「气泡里的内容」，
 * 三个横带的高度和 Dock 的滑入方向保持不变，避免动画与手势重新调参。
 */

#ifndef DSH_PET_SHARED_UI_LAYOUT_H
#define DSH_PET_SHARED_UI_LAYOUT_H

#include "hal/hal.h"

/* 对话气泡带 */
#define UI_BUBBLE_X 10
#define UI_BUBBLE_Y 8
#define UI_BUBBLE_W (HAL_DISPLAY_WIDTH - 2 * UI_BUBBLE_X) /* 300 */
#define UI_BUBBLE_H 46
#define UI_BUBBLE_TAIL 14

/* 舞台 */
#define UI_STAGE_Y (UI_BUBBLE_Y + UI_BUBBLE_H + 8) /* 62 */
#define UI_STAGE_H (HAL_DISPLAY_HEIGHT - 36 - UI_STAGE_Y) /* 142 */

/* 底部底盘 */
#define UI_BAR_H 36
#define UI_BAR_Y (HAL_DISPLAY_HEIGHT - UI_BAR_H) /* 204 */

/* Dock（从底部滑入的浮层） */
#define UI_DOCK_X 8
#define UI_DOCK_W (HAL_DISPLAY_WIDTH - 2 * UI_DOCK_X) /* 304 */
#define UI_DOCK_H 178
/* 贴底：浮层下沿与屏幕底边齐平。留缝会让底盘按钮从缝里露出一角，脏。 */
#define UI_DOCK_MARGIN_BOTTOM 0
#define UI_DOCK_OPEN_Y (HAL_DISPLAY_HEIGHT - UI_DOCK_H - UI_DOCK_MARGIN_BOTTOM) /* 62 */
#define UI_DOCK_CLOSED_Y HAL_DISPLAY_HEIGHT
#define UI_DOCK_ANIM_MS 220

/* Dock 网格：5 列 x 3 行，13 个条目（最后一行 3 个）。
 * 11 项时是 4x66px；加了 碎碎念/图片（后又有条目进出）后必须更紧凑：
 * 5*52 + 4*5 = 280 ≤ 网格宽 282，3 行 3*38+2*5 = 124 ≤ 网格高 126。 */
#define UI_DOCK_ITEM_W 52
#define UI_DOCK_ITEM_H 38
#define UI_DOCK_GRID_GAP 5
#define UI_DOCK_GRID_X 11
#define UI_DOCK_GRID_Y 44
#define UI_DOCK_ITEM_COUNT 13

#endif /* DSH_PET_SHARED_UI_LAYOUT_H */
