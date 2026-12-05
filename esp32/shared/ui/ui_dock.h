/**
 * @file ui_dock.h
 * @brief 从底部滑入的 Dock 菜单骨架（内部模块）。
 *
 * M0 是 4 列 x 3 行、11 个占位条目（最后一行 3 个）。条目文案是 ASCII 占位，
 * 对应 dsh-pet 桌面版右键菜单里的 11 个动作；具体点击行为由上层回调决定。
 */

#ifndef DSH_PET_SHARED_UI_DOCK_H
#define DSH_PET_SHARED_UI_DOCK_H

#include <stdbool.h>

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * 创建 Dock（含模态遮罩）。parent 是根屏幕，Dock 创建得比其它控件晚 → 天然在最上层。
 *
 * @param on_item 条目点击回调；index 是 0..UI_DOCK_ITEM_COUNT-1
 * @param user    回调上下文
 */
void ui_dock_create(lv_obj_t *parent, void (*on_item)(int index, void *user), void *user);

/** 滑入（动画 220ms）。重复调用无副作用。 */
void ui_dock_show(void);

/** 滑出（动画 220ms），结束后隐藏遮罩。重复调用无副作用。 */
void ui_dock_hide(void);

/** Dock 是否处于打开状态（含滑入动画中）。 */
bool ui_dock_visible(void);

/** 第 index 个条目的占位文案（"CHAT" / "PING" …），越界返回 ""。 */
const char *ui_dock_item_text(int index);

#ifdef __cplusplus
}
#endif

#endif /* DSH_PET_SHARED_UI_DOCK_H */
