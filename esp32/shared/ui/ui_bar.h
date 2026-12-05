/**
 * @file ui_bar.h
 * @brief 底部底盘：按住说话 + 时钟 + 菜单（内部模块）。
 */

#ifndef DSH_PET_SHARED_UI_BAR_H
#define DSH_PET_SHARED_UI_BAR_H

#include <stdbool.h>

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 底盘事件回调（由 ui_app.c 桥接到对外的 ui_app_cbs_t）。 */
typedef struct ui_bar_cbs {
    void (*on_ptt_press)(void *user);
    void (*on_ptt_release)(void *user);
    void (*on_menu_tap)(void *user);
} ui_bar_cbs_t;

/** 创建底盘。parent 是根屏幕。 */
void ui_bar_create(lv_obj_t *parent, const ui_bar_cbs_t *cbs, void *user);

/**
 * 外部同步「按住说话」的按下态（例如固件侧录音状态比 UI 事件晚一拍）。
 * 内部按下事件也会自动进入按下态，这里用于外部强制覆盖。
 */
void ui_bar_set_ptt_pressed(bool pressed);

/**
 * 判断一个屏幕坐标是否落在「按住说话」按钮上。
 * ui_app.c 的滑动手势识别用它排除「从 PTT 上开始的上滑」。
 */
bool ui_bar_ptt_contains(int16_t x, int16_t y);

#ifdef __cplusplus
}
#endif

#endif /* DSH_PET_SHARED_UI_BAR_H */
