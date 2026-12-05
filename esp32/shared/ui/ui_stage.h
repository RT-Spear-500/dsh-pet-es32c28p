/**
 * @file ui_stage.h
 * @brief 中部舞台：宠物占位块 + 圆形状态环 + 情绪状态点（内部模块）。
 */

#ifndef DSH_PET_SHARED_UI_STAGE_H
#define DSH_PET_SHARED_UI_STAGE_H

#include "lvgl.h"
#include "ui/ui_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * 创建舞台。
 *
 * @param parent    根屏幕
 * @param on_pet_tap 点宠物本体的回调（可为 NULL）
 * @param user      回调上下文
 */
void ui_stage_create(lv_obj_t *parent, void (*on_pet_tap)(void *user), void *user);

/** 切换情绪：状态点颜色 + 状态文字 + 状态环颜色。 */
void ui_stage_set_mood(ui_mood_t mood);

/**
 * 状态环进度。
 * @param permille 0..1000（千分比）。真机用来表示「工作进度 / 按住说话的录音时长」。
 */
void ui_stage_set_ring(int32_t permille);

#ifdef __cplusplus
}
#endif

#endif /* DSH_PET_SHARED_UI_STAGE_H */
