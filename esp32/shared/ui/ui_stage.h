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
 * @brief 更新左上角电量胶囊（百分比 + 电池图形）。
 *
 * @param valid   false = 没装电池/读数无效 → 整个胶囊隐藏（USB 供电时是正常态）
 * @param percent 0..100（越界自动夹紧）
 */
void ui_stage_set_battery(bool valid, int percent);

/**
 * 重新读一遍 HAL 的静音/音量并刷新右上角声音胶囊。
 *
 * 什么时候需要：HAL 侧状态被外部改动过（例如开机从 NVS 恢复音量、
 * 或用户在别处改了音量），UI 需要同步显示。用户直接点胶囊时内部会自动刷新。
 */
void ui_stage_refresh_audio(void);

/**
 * 状态栏显隐：气泡不显示时，状态词/电量/FPS/静音键统一排在气泡带；
 * 气泡出现时整条状态栏让位，只把静音键移到舞台右上角，保证 TTS 期间仍能一键静音。
 */
void ui_stage_set_status_visible(bool visible);

/** FPS 显示：开启时显示在状态栏；fps < 0 表示还没测出（显示 "FPS --"）。 */
void ui_stage_set_fps(bool enabled, int fps);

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
 * 图片浮层（聊天/碎碎念附带的配图，或设备内置的演示图）
 *──────────────────────────────────────────────────────────────────────────*/

/**
 * 全屏展示一张图（RGB565A8），带暗色遮罩、居中、点击关闭、定时自动收起。
 *
 * 为什么全屏而不是塞进气泡：真机 320x240，气泡带只有 300x46；桌面版把配图塞进
 * 气泡是"旁边还有一大片宠物画面"，设备上没有这个余量，缩到 46 px 高就成了缩略图。
 * 全屏浮层 = 把"图片"当成一次性的展示动作（点一下继续），文字回复仍在底层气泡里。
 *
 * @param dsc      图像描述符；**调用后其 data 必须保持有效**（固件里是静态图片缓冲，
 *                 PC 模拟器里是栈/堆上的测试图案），直到下一次 show/hide。
 * @param show_ms  自动收起时间（毫秒；0 = 默认 6000）。点击遮罩会立刻收起。
 * @note 必须在 LVGL 任务上下文调用。
 */
void ui_stage_show_picture(const lv_image_dsc_t *dsc, uint32_t show_ms);

/** 收起图片浮层（幂等）。 */
void ui_stage_hide_picture(void);

/** @return 图片浮层当前是否可见。 */
bool ui_stage_picture_visible(void);

/*────────────────────────────────────────────────────────────────────────────
 * M5：确认闸（「识别出来的这句话，要拿它做什么？」）
 *──────────────────────────────────────────────────────────────────────────*/

/** 确认条上三个按钮的语义（顺序就是屏幕上的从左到右）。 */
typedef enum {
    UI_CONFIRM_DISPATCH = 0, /**< 派活：把这句话当任务发给 DSH（有副作用，主按钮） */
    UI_CONFIRM_CHAT,         /**< 对话：只聊天，不派活（DSH /chat 的语义） */
    UI_CONFIRM_CANCEL,       /**< 算了：什么都不做 */
} ui_confirm_action_t;

/**
 * 确认回调：用户点了「派活」/「对话」/「算了」之一。
 * @note 在 LVGL 任务上下文回调；确认条在回调前已经隐藏。
 */
void ui_stage_set_confirm_cb(void (*cb)(ui_confirm_action_t action, void *user), void *user);

/**
 * 显示确认条（舞台底部三个大按钮：派活 / 对话 / 算了）。
 *
 * 为什么要显式按钮而不是"点宠物=同意"：语音识别错一个字的代价可能很大
 * （"把杯子洗了" vs "把杯子扔了"），确认必须是**明确的动作选择**，
 * 且按钮要大到戴手套/盲按也能点中。
 *
 * 「对话」是 M7.16 从 Dock 移过来的：识别完才需要决定"这句是活儿还是一句话"，
 * 放在结果出来之后比放在 Dock 里少一步（不用先切模式再说话）。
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
