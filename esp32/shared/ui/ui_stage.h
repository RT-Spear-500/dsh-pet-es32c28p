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

/**
 * 注册"提示文案"回调：静音/音量变化时用它弹一条气泡反馈。
 *
 * 为什么走回调而不是直接调 ui_set_bubble_text：舞台是纯控件，不认识"应用层
 * 怎么展示提示"；气泡在 ui_app 层，由它决定怎么显示。传 NULL 取消。
 */
void ui_stage_set_notice_cb(void (*cb)(const char *text, void *user), void *user);

/** 切换情绪：状态点颜色 + 状态文字 + 状态环颜色。 */
void ui_stage_set_mood(ui_mood_t mood);

/**
 * 状态环进度。
 * @param permille 0..1000（千分比）。真机用来表示「工作进度 / 按住说话的录音时长」。
 */
void ui_stage_set_ring(int32_t permille);

/**
 * 重新读一遍 HAL 的静音/音量并刷新右上角声音胶囊。
 *
 * 什么时候需要：HAL 侧状态被外部改动过（例如开机从 NVS 恢复音量、
 * 或用户在别处改了音量），UI 需要同步显示。用户直接点胶囊时内部会自动刷新。
 */
void ui_stage_refresh_audio(void);

/**
 * 显示一帧真实宠物动画（RGB565A8，来自 bridge 推流或 TF 卡）。
 *
 * 第一帧到达时隐藏占位块（渐变圆角块 + 五官），此后只换图不重建对象 ——
 * 15 fps 下每帧重建控件会带来可观的布局开销。
 *
 * @param dsc LVGL 图像描述符；其 `data` 必须在调用后保持有效（固件里是 PSRAM 双缓冲，
 *            由调用方保证在下次换图前不被覆盖）。
 * @note 必须在 LVGL 任务上下文调用。
 */
void ui_stage_set_pet_frame(const lv_image_dsc_t *dsc, int16_t anchor_x, int16_t anchor_y);

#ifdef __cplusplus
}
#endif

#endif /* DSH_PET_SHARED_UI_STAGE_H */
