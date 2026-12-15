/**
 * @file app_debug.h
 * @brief 上板验收用的调试注入入口（串口命令 `asr` / `confirm` 用）。
 *
 * 为什么单独开一个头：这两条链路（识别结果 → 确认条、按钮 → 派活/对话）都是
 * 在 LVGL 上下文里跑、由真实语音/触摸触发的；没有它们就无法在**不真的说话、
 * 不真的点屏幕**的前提下回归验证。注入点刻意选在真实链路的上游（语音事件队列、
 * 确认回调），而不是另写一套分支 —— 这样验证到的就是线上代码。
 *
 * @note 只在调试命令里调用，生产路径不依赖。
 */

#ifndef DSH_PET_APP_DEBUG_H
#define DSH_PET_APP_DEBUG_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 注入一次「ASR 识别成功」事件（走 bridge 下行同一条语音事件队列）。
 *
 * @param text 识别文本（非空；超长按语音事件容量截断并打日志）
 * @return false 表示参数非法/队列满了（队列深度 4，正常不会）
 */
bool app_debug_inject_asr(const char *text);

/**
 * @brief 模拟点一下确认条按钮（下一拍 LVGL 执行，走与真实点击相同的回调）。
 *
 * @param action 0 = 派活，1 = 对话（只聊天），2 = 算了
 */
void app_debug_inject_confirm(int action);

/**
 * @brief 请求下一拍 LVGL 进入深度睡眠（串口 `{"cmd":"sleep"}` 用）。
 *
 * 深睡前要停播放/落盘/卸载 TF 卡，必须在 LVGL 任务里做，不能从串口任务直接睡。
 */
void app_debug_request_deep_sleep(int timer_s);

/**
 * @brief 读当前 UI 状态（串口 `{"cmd":"ui"}` 用）：状态环值、FPS、电量。
 *
 * 状态环现在按「录音电平 > FPS > 电量 > 默认 720‰」仲裁，验收时不用猜
 * 环画的是哪一个来源：ring 值 + fps(-1=未测出) + 电量一起返回。
 */
void app_debug_ui_status(int32_t *ring, int *fps, int *bat_percent, bool *bat_valid);

/** 请求在 LVGL 任务里切换 FPS 显示（串口 `{"cmd":"fps","on":1}` 用）。 */
void app_debug_request_fps(bool on);

/** 取走 FPS 显示切换请求（LVGL 任务每拍调用）。 */
bool app_debug_take_fps(bool *on);

/**
 * @brief 取走"请求深睡"标志（LVGL 任务每拍调用）。
 *
 * @param[out] out_timer_s 验收用定时唤醒秒数（0 = 只认触摸唤醒）
 * @return true = 有请求
 */
bool app_debug_take_deep_sleep(int *out_timer_s);

/**
 * @brief 请求在 LVGL 任务里落盘设置（串口改完设置后调用）。
 *
 * **不要在串口任务里直接 nvs_commit**：串口任务栈在 PSRAM，写 flash 时要关 cache，
 * IDF 会 assert（spi_flash_disable_interrupts_caches_and_other_cpu）。
 */
void app_debug_request_settings_save(void);

/** 取走"落盘设置"请求（LVGL 任务每拍调用）。 */
bool app_debug_take_settings_save(void);

#ifdef __cplusplus
}
#endif

#endif /* DSH_PET_APP_DEBUG_H */
