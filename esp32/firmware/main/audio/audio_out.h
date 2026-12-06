/**
 * @file audio_out.h
 * @brief 喇叭输出：ES8311 codec + I2S TX，播放短音效（小黄鸭"嘎"）。
 *
 * 设计取舍：
 *   - 只做**播放**（DAC），录音（ADC/MEMS）留给语音输入那一批，避免一次性引入双工复杂度。
 *   - 音效优先从 TF 卡 /sdcard/sound 下的 wav 读；没插卡就用内嵌兜底音源（duck_sound.h）。
 *     两段音效一共 ~13 KB，塞进 flash 成本可忽略，而"没卡就没声音"体验很差。
 *   - 播放走独立任务（Core 0），不与 LVGL/解码抢 CPU；触摸回调里只置一个请求，
 *     保证手感（按下立刻有"嘎"，不能等 200 ms 的启动音）。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

/** 音效种类：按下 / 松手。 */
typedef enum {
    AUDIO_SND_PRESS = 0,
    AUDIO_SND_RELEASE = 1,
    AUDIO_SND_COUNT,
} audio_snd_t;

/**
 * @brief 初始化 I2S + ES8311 + 功放使能。
 *
 * 失败不致命：主流程继续跑，只是没声音（`audio_out_ready()` 返回 false）。
 * 用的是 I2C0（与 FT6336G 共用总线，通过 `bsp_touch_bus_get()` 拿句柄）。
 */
esp_err_t audio_out_init(void);

/** 音频是否可用（codec 打开成功）。 */
bool audio_out_ready(void);

/**
 * @brief 请求播放一个音效（异步，立刻返回）。
 *
 * 已有音效在播时**打断**它：按下→松手通常隔 100 ms 内，必须让"松手"立刻响，
 * 否则两段音效叠在一起听起来像卡带。
 */
void audio_out_play(audio_snd_t which);

/** 设置音量（0~100）。 */
void audio_out_set_volume(int volume);