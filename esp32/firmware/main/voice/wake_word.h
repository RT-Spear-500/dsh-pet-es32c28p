/**
 * @file wake_word.h
 * @brief 唤醒词监听（MultiNet 命令词识别，模型放 TF 卡）。
 *
 * 第 29 批：ESP-SR 没有内置「你好鲸鲸」，所以不走 WakeNet，而是用 MultiNet
 * 命令词识别做常驻 KWS：
 *
 *   16 kHz 单声道 PCM → MultiNet detect → 命中「ni hao jing jing / jing jing」
 *   → 事件交给 LVGL 任务 → 提示音 + 气泡 + 自动录音（VAD 断句）
 *
 * 与「按住说话」共用同一条 I2S RX：本模块常驻监听，录音前后用
 * wake_word_pause()/wake_word_resume() 让出麦克风，voice_task 开录音前
 * 调 wake_word_park_wait() 等它真正停下来（避免两边同时读 DMA）。
 *
 * 模型目录：/sdcard/srmodels/mn5q8_cn/（_MODEL_INFO_、mn5q8_data、mn5q8_index）。
 * 卡不在/模型缺失 → 本模块不启动，按住说话照常可用。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 启动唤醒监听（内部起任务；模型加载失败只打日志，不影响其它功能）。 */
esp_err_t wake_word_init(void);

/** 模型是否已就绪（可以开始监听）。 */
bool wake_word_is_ready(void);

/** 请求暂停监听（不阻塞）；voice_task 开录音前用 park_wait 等它真停。 */
void wake_word_pause(void);

/** 等待监听真正停下（RX 已关），最多等 timeout_ms。 */
void wake_word_park_wait(uint32_t timeout_ms);

/** 恢复监听（录音结束/处理完唤醒事件后调用）。 */
void wake_word_resume(void);

/** 时钟待机：永久停止监听并关闭麦克风 RX（退出待机走重启，不需要恢复）。 */
void wake_word_shutdown(void);

/**
 * 取一条唤醒事件。
 *
 * @param command_id 命令词 id（目前固定 1）
 * @param prob_milli 置信度 ×1000（调试用）
 * @return true = 取到一条（只会交给一个消费者）
 */
bool wake_word_take_event(int32_t *command_id, int32_t *prob_milli);

/** 调试：模拟一次唤醒命中（串口 wake sim=1），用于不说话的链路回归。 */
void wake_word_debug_simulate(void);

/** 累计命中次数（诊断）。 */
uint32_t wake_word_hits(void);

/* ── 录音期间共用 I2S ──
 * 录音不再自己开关 I2S RX，而是让本模块唯一持有 RX：监听任务照常读，记录时把同一份
 * PCM 塞进环形缓冲，voice_task 从 wake_word_capture_read() 取。这样录音和监听走同一条
 * 数据通路，不会因为"关 RX → 重开"切换导致录音电平异常（实测切完只剩极小电平）。 */
void wake_word_capture_begin(void);
void wake_word_capture_end(void);
/** 取 PCM（最多 samples 个；timeout_ms 内凑不到就返回已取到的数，0=超时）。 */
int wake_word_capture_read(int16_t *out, int samples, uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif
