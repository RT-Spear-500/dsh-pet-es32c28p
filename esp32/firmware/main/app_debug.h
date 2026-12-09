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

#ifdef __cplusplus
}
#endif

#endif /* DSH_PET_APP_DEBUG_H */
