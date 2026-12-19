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
#include <stddef.h>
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
 * **按下音**会打断正在播的音效（触摸反馈要快，不能排队）；**松手音不打断**，
 * 由音频任务在按下音自然播完后补放 —— 这样"嘎—哒"两个听觉事件之间总有固定间隔
 * （= 按下音时长 ≈ 238 ms），不会叠成一团或被截成半声。
 */
void audio_out_play(audio_snd_t which);

/** 设置音量（0~100）。 */
void audio_out_set_volume(int volume);

/**
 * @brief 静音开关。
 *
 * 静音时 `audio_out_play()` **直接丢弃**（不进音频任务、不碰 I2S），
 * 而不是"放出来但关功放"：后者会让已排队的音效在取消静音瞬间一起炸出来。
 */
void audio_out_set_muted(bool muted);

/** 当前是否静音。 */
bool audio_out_is_muted(void);

/** 当前音量（0~100）。 */
int audio_out_get_volume(void);

/* ─────────── 流式 PCM 播放（TTS 下行，protocol.md §5 kind=0x02）───────────
 *
 * 为什么不复用 `audio_out_play`：短音效是"几百毫秒、一次放完、按下就要响"，
 * TTS 是"几秒、100 ms 一片、由 bridge 按滑动窗口推下来"的连续流；后者要求
 * 按实时速率匀速写 I2S，并且**逐片回报 ack**（bridge 收不到 ack 5 秒就丢弃整段）。
 * 把两种语义塞进一个接口只会把"手感"和"流控"都做拧，所以单独开一条通道。
 *
 * 线程模型：producer = net_task（收到 kind=0x02 就投递），consumer = 现有 audio_task。
 * 两边都不阻塞：producer 只做一次 3 KB 级拷贝就返回，consumer 一次写 16 ms 一块。
 */

/** 投递一片流式 PCM 的结果。 */
typedef enum {
    AUDIO_STREAM_QUEUED = 0, /**< 已进环：播完后经 `audio_out_take_played_ack()` 回报 seq */
    AUDIO_STREAM_DROPPED,    /**< 没进环（静音/环满/音频不可用）：调用方应**立即 ack**，别让 bridge 等超时 */
} audio_stream_result_t;

/**
 * @brief 投递一片流式 PCM（非阻塞）。
 *
 * @param pcm      PCM 数据：**小端 16 bit 交错**。故意用 uint8_t* —— 数据来自 WS
 *                 收包缓冲，起始地址的奇偶不确定，按字节取能避开 Xtensa 的 int16
 *                 对齐陷阱，也省掉 net_task 里一次"先对齐再投递"的拷贝。
 * @param frames   每声道的采样帧数（= 字节数 / (2 × channels)）。
 * @param channels 声道数：1（复制到左右）或 2（按原样播）。
 * @param seq      bridge 给这一片的序号，播完原样回报在 `audio_ack` 里。
 */
audio_stream_result_t audio_out_stream_pcm(const uint8_t *pcm, size_t frames, uint8_t channels, uint32_t seq);

/**
 * @brief 取一个"已播完、等 ack"的分片 seq（只能由 net_task 调用）。
 * @return false 表示没有待 ack 的分片。
 */
bool audio_out_take_played_ack(uint32_t *seq);

/**
 * @brief 作废环里所有流式 PCM（协议会话重建/断线时调用）。
 *
 * 只置一个"待清空"标志，真正的清空由 audio_task 执行：环形缓冲的读指针
 * 永远只能由消费者改，否则生产者和消费者会把指针写乱。
 */
void audio_out_stream_reset(void);

/** 是否正在放流式 PCM（TTS 朗读）；指示灯/状态显示用。 */
bool audio_out_stream_busy(void);

/** @brief 时钟待机：关闭功放、I2S 与 codec（单向；退出待机走重启）。 */
void audio_out_suspend(void);

/* ─────────── 录音（M5 语音入口用）───────────
 *
 * ES8311 的 ADC 与 DAC 共用 I2S0：BCLK/LRCK/MCLK 一套，但数据线分开
 * （放 = DSDIN，录 = ASDOUT）。所以录音不用重配 I2S，只要在已有全双工
 * 通道上读数据。I2S 是立体声槽，麦克风有效数据取左声道。
 */

/**
 * @brief 打开录音通路并设置麦克风增益。
 *
 * 不返回错误码：麦克风是可选功能，打不开就安静地返回 false（UI 据此把
 * "按住说话"按钮置灰），而不是让整个系统报错。
 */
bool audio_in_start(void);

/**
 * @brief 读一段**单声道** PCM16（16 kHz）。阻塞到读满或出错。
 *
 * @param mono    输出缓冲（单声道，samples 个 int16）
 * @param samples 期望采样数；16 kHz 下 512 = 32 ms
 * @return 实际读到的采样数；<0 表示失败（之后应调用 audio_in_stop）。
 */
int audio_in_read(int16_t *mono, int samples);

/** 关闭录音通路（不释放 I2S，随时可再开）。 */
void audio_in_stop(void);

/** 麦克风是否可用（audio_out_init 时一并探测）。 */
bool audio_in_ready(void);

/**
 * @brief 录音自检：录 ms 毫秒，统计峰值/均方根并打日志。
 *
 * 只用于上板调试（"麦克风到底有没有声音进来"），正常流程不调用。
 */
void audio_in_selftest(int ms);

/**
 * @brief 回声自检：边录边放一段音效，看麦克风能否收到自己的声音。
 *
 * 比"对着板子说话"更客观：喇叭离麦克风几厘米，一定能收到。峰值明显高于
 * 静音基线就说明 ADC → I2S → 固件这条录音链路是通的。
 */
void audio_in_selftest_echo(int ms);

/** 播放一段正弦测试音（调试用）：amp 为幅度（0~32767）。 */
void audio_out_play_tone(int hz, int ms, int amp);
