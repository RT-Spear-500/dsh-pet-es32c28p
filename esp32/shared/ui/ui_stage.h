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

/** 当前情绪（只读；指示灯等外部状态消费者用）。 */
ui_mood_t ui_stage_get_mood(void);

/** 注册"点空白处"回调（非宠物/非控件的点按）：应用层用来做息屏唤醒、宠物招呼。 */
void ui_stage_set_blank_tap_cb(void (*cb)(void *user), void *user);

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
 * 调试用：把宠物可点区画成虚线框（默认关）。
 *
 * 只给 PC 模拟器（`--show-hit`）和 bring-up 排查用：320×240 上"哪儿能点、热区有没有
 * 跟着动画走"很难靠文字确认，画出来最省事。固件不开，零运行时开销（未开启时函数体为空）。
 *
 * @param on true = 显示，false = 移除。
 */
void ui_stage_debug_hit(bool on);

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

/*────────────────────────────────────────────────────────────────────────────
 * M5：确认闸（「识别出来的这句话，要不要派给 DSH？」）
 *──────────────────────────────────────────────────────────────────────────*/

/**
 * 确认回调：用户点了「派活」(approve=true) 或「算了」(approve=false)。
 * @note 在 LVGL 任务上下文回调。
 */
void ui_stage_set_confirm_cb(void (*cb)(bool approve, void *user), void *user);

/**
 * 显示确认条（舞台底部两个大按钮：派活 / 算了）。
 *
 * 为什么要显式按钮而不是"点宠物=同意"：语音识别错一个字的代价可能很大
 * （"把杯子洗了" vs "把杯子扔了"），确认必须是**明确的两个动作**，
 * 且按钮要大到戴手套/盲按也能点中。
 *
 * @param text 待确认的文本（只用于日志/气泡，按钮文案是固定的）
 */
void ui_stage_show_confirm(const char *text);

/** 隐藏确认条（派活/取消/超时后调用）。 */
void ui_stage_hide_confirm(void);

/** @return 确认条当前是否可见。 */
bool ui_stage_confirm_visible(void);

#ifdef __cplusplus
}
#endif

#endif /* DSH_PET_SHARED_UI_STAGE_H */
