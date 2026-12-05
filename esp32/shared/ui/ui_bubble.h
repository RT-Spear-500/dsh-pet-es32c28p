/**
 * @file ui_bubble.h
 * @brief 顶部对话气泡（内部模块，只被 ui_app.c 使用）。
 */

#ifndef DSH_PET_SHARED_UI_BUBBLE_H
#define DSH_PET_SHARED_UI_BUBBLE_H

#include <stdbool.h>

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 创建气泡（含小尾巴与左侧头像点）。parent 是根屏幕。 */
void ui_bubble_create(lv_obj_t *parent);

/**
 * 设置台词并启动打字机效果（UTF-8 安全，不会截断多字节字符）。
 * 传 NULL 或空串等价于清空。
 */
void ui_bubble_set_text(const char *utf8);

/** 清空台词并停止打字机。 */
void ui_bubble_clear(void);

/** 台词是否已完整显示（测试/演示用）。 */
bool ui_bubble_is_typing(void);

#ifdef __cplusplus
}
#endif

#endif /* DSH_PET_SHARED_UI_BUBBLE_H */
