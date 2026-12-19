/**
 * @file audio_out.c
 * @brief 喇叭输出实现：I2S TX（16 kHz / 立体声 / 16 bit）+ ES8311（esp_codec_dev）。
 *
 * 【为什么 16 kHz】音效是 190~215 ms 的鸭子叫声，16 kHz 完全够用（语音级），
 * 数据量是 44.1 kHz 的 36%，PSRAM 与 I2S 带宽都省。ES8311 的 MCLK = 256 × fs = 4.096 MHz。
 *
 * 【为什么立体声 I2S】ES8311 在 I2S 从模式下按 LRCK/BCLK 收数据；单声道需要额外配 slot，
 * 而把单声道 PCM 复制成左右声道最省事、也最不容易出错（DAC 两路输出同相）。
 *
 * 【为什么音效放 PSRAM】触摸回调里只发请求，真正读文件在初始化时完成一次，
 * 播放路径零 IO —— 按下到出声的延迟只取决于 I2S DMA 启动（~10 ms 量级）。
 */
#include "audio/audio_out.h"

#include <string.h>
#include <math.h> /* sqrt：录音自检算 RMS */

#include "bsp/bsp_pins.h"
#include "bsp/bsp_touch.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include <inttypes.h> /* PRId32：归一化日志 */
#include "es8311_codec.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "audio/duck_sound.h"
#include "esp_timer.h"

static const char *TAG = "audio";

/* I2S 数据脚：**厂商三个示例（music/echo/ai_chat）一致为 DOUT=GPIO8、DIN=GPIO6**，
 * 而本仓库 early 版 hardware.md 记成了 DOUT=6 / DIN=8（互换了）。
 * 以厂商示例为准（同一块板子随附的 demo 一般已验证）。若实测没声音，先把这里换成 6 再试。 */
#define AUDIO_I2S_DOUT_GPIO 8
#define AUDIO_I2S_DIN_GPIO 6

#define AUDIO_SAMPLE_RATE 16000
#define AUDIO_CHANNELS 2
#define AUDIO_BYTES_PER_SAMPLE 2
#define AUDIO_TASK_STACK 5120 /* play_one 里 1 KB 栈缓冲 + esp_codec_dev 内部调用，留足余量 */
#define AUDIO_TASK_PRIO 4
#define AUDIO_TASK_CORE 0 /* 与解码/网络同核；LVGL 独占 Core 1 */
#define AUDIO_MIC_GAIN_DB 30 /* 麦克风增益（ES8311 上限约 +30 dB）；桌宠距离 30~50 cm */
#define AUDIO_TARGET_PEAK 24000 /* 归一化目标峰值（约 -2.7 dBFS），响但不削顶 */
#define AUDIO_DEFAULT_VOLUME 80 /* 音量：归一化后 80 比原来的 70 明显更清亮 */

/* ─────────── 软件音量（v2） ───────────
 * 之前音量直接写 ES8311 的 DAC 数字音量寄存器（REG32，0.5 dB/step）：
 *   - 每次 ±5% 就是一次 2.5 dB 的硬台阶，正在出声时能听到"拉链/咔"；
 *   - 拖动滑块会一秒内连写好几次 I2C，台阶更密。
 * 现在改成：**codec DAC 固定在 0 dB（最大解析力），音量在 I2S 写之前用
 * 32 位定点增益做**，并按块斜坡（~100 ms 到目标），拖动/点按都不会有台阶声。
 * 0 档由应用层转成静音，这里增益为 0 兜底（不会漏音）。 */
#define AUDIO_VOL_MIN_DB (-50.0f) /* 音量 0 档的 dB（100 档 = 0 dB）；0 档另有静音兜底 */
#define AUDIO_VOL_RAMP_BLOCKS 6   /* 每块约 16 ms：6 块 ≈ 100 ms 平滑到位 */

/** 音效数据（单声道 s16）。src 指向 PSRAM（卡里读的）或 flash（内嵌兜底）。 */
typedef struct {
    const int16_t *pcm;
    size_t samples;
    bool from_card;
} sound_t;

static i2s_chan_handle_t s_tx;
static i2s_chan_handle_t s_rx; /**< 录音通道（M5 语音入口用；扬声器与麦克风共用 I2S0 全双工） */
static esp_codec_dev_handle_t s_dev;
static bool s_ready;

static sound_t s_snd[AUDIO_SND_COUNT];

/* 播放请求：s_gen 每变一次表示"有更新的音效要播"，正在播的立刻收尾。 */
static volatile uint32_t s_gen;
static uint32_t s_write_errors; /**< I2S 写入失败次数（诊断"没声音"用） */
static uint32_t s_read_errors;  /**< I2S 读取失败次数（诊断"录不到"用） */
static bool s_in_open;          /**< 录音通路是否已打开 */
static volatile int s_want = -1;     /**< 可打断当前播放的请求（按下音） */
static volatile bool s_want_release; /**< 排队中的松手音：等当前音效播完再放，不打断 */
static int64_t s_press_us;           /**< 按下音开播时刻（算"固定间隔"用，只给日志） */
static TaskHandle_t s_task;
static volatile int s_volume = AUDIO_DEFAULT_VOLUME; /**< 用户目标音量（0..100） */
static bool s_muted = false;                    /**< 用户静音开关（NVS 持久化在 hal_esp32.c） */
static int32_t s_gain_q15 = 32768;              /**< 当前生效的软件增益 Q15（1.0 = 32768） */
static bool s_out_active;                       /**< 音频任务是否正在出声（起播吸附 / 中途斜坡） */
/**
 * 刚播完一个**短音效**（press/release）：收尾前必须把 I2S DMA 排空再关功放。
 *
 * 【为什么】I2S TX 是 8×256 帧的 DMA 环形缓冲 = **128 ms**。esp_codec_dev_write()
 * 只保证"写进 DMA"，不保证"已经出声"；音效短（松手"哒"只有 108 ms，比 DMA 还短），
 * 写完最后一字节时整段音频仍在 DMA 里没播。若这一拍就 set_out_mute(true)（拉
 * PA 使能脚），**用户听到的松手音就只剩开头几毫秒、甚至完全没声** —— 实测用户
 * 反馈"松手音播放不完整"就是这条路径。
 * 修法：音效结束后再写 140 ms 静音（> DMA 128 ms），把音频尾巴顶出 DMA，最后
 * 才允许 mute —— 被切掉的只是补的静音。
 */
static bool s_snd_drain;                        /**< 有短音效刚结束，收尾前要排空 DMA */
#define AUDIO_DMA_DRAIN_MS 140                  /**< 8×256 帧 = 128 ms，再留 12 ms 余量 */
#define AUDIO_DRAIN_LOG_LIMIT 8                 /**< 这条日志每次点击都会打，前几次留证后收敛 */
static uint32_t s_drain_logs;

/* 软件音量工具（定义在播放路径之前，init 里也要用） */
static int32_t volume_to_gain_q15(int volume);

/* ─────────── 流式 PCM 播放（TTS 下行，protocol.md §5 kind=0x02）───────────
 *
 * 和短音效共用一个 audio_task / 一套 I2S TX，但走**自己的环形缓冲**：
 *   producer = net_task（收到一片 kind=0x02 就调 audio_out_stream_pcm）
 *   consumer = audio_task（一次 16 ms 一块写 I2S，写到片尾就回报 seq）
 *
 * 【为什么 ack 要等"播完"而不是"收下就 ack"】
 * bridge 的滑动窗口只有 3 片（AUDIO_WINDOW=3，见 bridge/ws.mjs#streamPcm）。
 * 若收下即 ack，窗口对 bridge 就形同虚设 —— 网速远快于实时播放，几秒的句子会在
 * 一瞬间全部灌进来，环装不下的部分只能丢，听起来就是"说到一半断了"。
 * 按播放进度 ack 才是真正的背压：播一片要 100 ms，bridge 就每 100 ms 才放一片进来。
 *
 * 【为什么环只要 ~512 ms】
 * 窗口 3 × 100 ms 是稳态水位，再加 ~200 ms 吸收"触摸音效插播"和任务调度抖动即可。
 * 环越大，断线/换会话时要丢掉的残留音频越多，反而更难听。
 */
#define AUDIO_STREAM_RING_FRAMES 8192 /* 8192 帧 @16 kHz = 512 ms（立体声交错，占 32 KB） */
#define AUDIO_STREAM_RING_MASK (AUDIO_STREAM_RING_FRAMES - 1)
#define AUDIO_STREAM_DESC_MAX 16      /* 每分片一条描述（seq + 帧数）；环最多 6 片，16 足够 */
#define AUDIO_STREAM_ACK_MAX 16       /* 已播完待上报的 seq 队列（net_task 每轮来取） */
/** 环里暂时没数据时不立刻收尾：等这么久（期间有新分片到达就继续同一段）。
 *
 * 为什么必须等：bridge 的 5 片是"一次性"发过来的，但设备 WS 读循环是一条一条
 * 收消息，头几片可能先到 —— 旧逻辑环一空就判本段结束、关功放、打"播放结束"，
 * 下一片到了就再开一段。听感上就是每句话开头被切成几截、接缝处还有咔哒声。
 * 120 ms 覆盖 WS 分片间隔；真播完了也只是晚 120 ms 收尾（尾巴落在 TTS 的静音里）。 */
#define AUDIO_STREAM_EMPTY_WAIT_MS 120
#define AUDIO_STREAM_BLOCK_FRAMES 256 /* 一次写 I2S 的帧数 = 16 ms，也就是插播音效的响应粒度 */

_Static_assert((AUDIO_STREAM_RING_FRAMES & AUDIO_STREAM_RING_MASK) == 0,
               "环容量必须是 2 的幂：下标用 & 掩码，省掉每个采样的除法");

/** 一个下行分片在环里的描述：播完这些帧后，把 seq 交给 net_task 去 ack。 */
typedef struct {
    uint32_t seq;
    uint16_t frames;
} stream_desc_t;

static int16_t *s_stream_ring; /**< PSRAM：[帧][左,右] 交错 —— 直接就是 I2S 要的立体声格式 */
static size_t s_stream_cap;    /**< 环容量（帧）；0 = 分配失败（TTS 没声音，短音效照常） */

static portMUX_TYPE s_stream_lock = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_stream_wr; /**< 生产者写位置（绝对帧号，取模用 & MASK） */
static uint32_t s_stream_rd; /**< 消费者读位置（绝对帧号） */
static stream_desc_t s_stream_desc[AUDIO_STREAM_DESC_MAX];
static int s_desc_head;
static int s_desc_count;
static uint32_t s_cur_seq;  /**< 消费者正在播的分片 seq */
static uint16_t s_cur_left; /**< 该分片还剩多少帧没写 */
static uint32_t s_stream_acks[AUDIO_STREAM_ACK_MAX];
static int s_ack_head;
static int s_ack_count;
static volatile bool s_stream_reset_req; /**< 会话重建：请音频任务清空环（读指针只能消费者改） */

/* 统计/日志（生产者侧两个丢弃计数只在 net_task 里自增，不需要锁） */
static uint32_t s_stream_overflow;    /**< 环满/描述表满被丢弃的分片数 */
static uint32_t s_stream_muted_drops; /**< 静音期间丢弃的分片数（和短音效一致：静音就丢） */
static uint32_t s_stream_played_frames; /**< 本段已写进 I2S 的帧数（音频任务侧） */
static volatile bool s_stream_active; /**< 当前是否处于"一段流式播放"中途（日志 + 指示灯读） */

/**
 * @brief 解析 WAV（只支持 PCM s16le / 单声道 / 16 kHz），把 PCM 拷进 PSRAM。
 *
 * 为什么不直接用 WAV 头里的格式：设备端只认一种格式，格式不符直接拒绝并回退内嵌音源，
 * 比"半懂不懂地播错采样率"好排查（采样率错了听起来是快放/慢放）。
 */
static const int16_t *load_wav_from_sd(const char *path, size_t *out_samples)
{
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        return NULL;
    }
    uint8_t hdr[12];
    if (fread(hdr, 1, sizeof(hdr), fp) != sizeof(hdr) || memcmp(hdr, "RIFF", 4) != 0 || memcmp(hdr + 8, "WAVE", 4) != 0) {
        ESP_LOGW(TAG, "%s: 不是 WAV，忽略", path);
        fclose(fp);
        return NULL;
    }
    long data_off = -1;
    size_t data_len = 0;
    uint16_t channels = 0;
    uint32_t rate = 0;
    uint16_t bits = 0;
    for (;;) {
        uint8_t ch[8];
        if (fread(ch, 1, sizeof(ch), fp) != sizeof(ch)) {
            break;
        }
        const uint32_t size = (uint32_t)ch[4] | ((uint32_t)ch[5] << 8) | ((uint32_t)ch[6] << 16) | ((uint32_t)ch[7] << 24);
        if (memcmp(ch, "fmt ", 4) == 0) {
            uint8_t fmt[16];
            if (size < sizeof(fmt) || fread(fmt, 1, sizeof(fmt), fp) != sizeof(fmt)) {
                break;
            }
            const uint16_t format = (uint16_t)(fmt[0] | (fmt[1] << 8));
            channels = (uint16_t)(fmt[2] | (fmt[3] << 8));
            rate = (uint32_t)fmt[4] | ((uint32_t)fmt[5] << 8) | ((uint32_t)fmt[6] << 16) | ((uint32_t)fmt[7] << 24);
            bits = (uint16_t)(fmt[14] | (fmt[15] << 8));
            if (format != 1) {
                ESP_LOGW(TAG, "%s: 非 PCM（format=%u），忽略", path, format);
                break;
            }
            if (size > sizeof(fmt)) {
                fseek(fp, (long)(size - sizeof(fmt)), SEEK_CUR);
            }
        } else if (memcmp(ch, "data", 4) == 0) {
            data_off = ftell(fp);
            data_len = size;
            break;
        } else {
            fseek(fp, (long)size + (long)(size & 1u), SEEK_CUR);
        }
    }
    if (data_off < 0 || data_len == 0 || channels != 1 || rate != AUDIO_SAMPLE_RATE || bits != 16) {
        ESP_LOGW(TAG, "%s: 格式不符（需要 16 kHz/单声道/s16；实际 %u Hz/%u 声道/%u bit），忽略", path, (unsigned)rate,
                 (unsigned)channels, (unsigned)bits);
        fclose(fp);
        return NULL;
    }
    const size_t bytes = data_len;
    int16_t *pcm = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (pcm == NULL) {
        ESP_LOGW(TAG, "%s: PSRAM 不足（%u 字节）", path, (unsigned)bytes);
        fclose(fp);
        return NULL;
    }
    fseek(fp, data_off, SEEK_SET);
    const size_t got = fread(pcm, 1, bytes, fp);
    fclose(fp);
    if (got != bytes) {
        heap_caps_free(pcm);
        return NULL;
    }
    *out_samples = bytes / sizeof(int16_t);
    return pcm;
}

/**
 * @brief 把一段 PCM 归一化到目标峰值（原地）。
 *
 * 为什么需要：插件里的 `click-duck.wav` 峰值只有满幅的 ~3%（-30 dB），
 * 直接放出来几乎听不见 —— 实测麦克风回声只有 176，而同样音量的 1 kHz 正弦
 * 能到 7354。素材响度不可控，所以**在载入时统一拉齐**，别指望素材。
 *
 * 上限 16 倍（+24 dB）：小黄鸭"松开"素材峰值只有 2142（-23 dB），要 ~11 倍才和"按下"
 * 等响；再高就有把底噪放大成噪声的风险，所以封顶 16。
 */
static void normalize_peak(int16_t *pcm, size_t samples, int16_t target)
{
    if (pcm == NULL || samples == 0) {
        return;
    }
    int32_t peak = 0;
    for (size_t i = 0; i < samples; i++) {
        const int32_t v = pcm[i];
        const int32_t a = v < 0 ? -v : v;
        if (a > peak) {
            peak = a;
        }
    }
    if (peak == 0 || peak >= target) {
        return;
    }
    double gain = (double)target / (double)peak;
    if (gain > 16.0) {
        gain = 16.0;
    }
    for (size_t i = 0; i < samples; i++) {
        int32_t v = (int32_t)((double)pcm[i] * gain);
        if (v > 32767) {
            v = 32767;
        }
        if (v < -32768) {
            v = -32768;
        }
        pcm[i] = (int16_t)v;
    }
    ESP_LOGI(TAG, "音效归一化：峰值 %" PRId32 " → ×%.2f（未归一化前几乎听不见）", peak, gain);
}

/** 初始化 I2S TX 通道（16 kHz / 立体声 / 16 bit，主模式）。 */
static esp_err_t i2s_init(void)
{
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    /* DMA 缓冲 4×256 帧 = 64 ms 太薄：WiFi 中断/日志/解码把音频任务压一下，
     * I2S 就欠载 —— 旧缓冲会被反复重发，听感是"断断续续 + 电音"。
     * 8×256 帧 = 128 ms：是原来的两倍余量，又不会让"最后一段还在 DMA 里"拖太久。
     * auto_clear：真的供不上时发静音（清 DMA），而不是把上一段重复播成电音。 */
    chan_cfg.dma_desc_num = 8;
    chan_cfg.dma_frame_num = 256;
    chan_cfg.auto_clear = true;
    /* 同时要 TX 和 RX：ES8311 的 DSDIN（放）与 ASDOUT（录）是两条独立数据线，
     * 但共用 BCLK/LRCK/MCLK —— I2S0 全双工，一次配置两个方向。 */
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &s_tx, &s_rx), TAG, "i2s_new_channel 失败");

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(AUDIO_SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg =
            {
                .mclk = BSP_I2S_MCK,
                .bclk = BSP_I2S_BCLK,
                .ws = BSP_I2S_LRCK,
                .dout = AUDIO_I2S_DOUT_GPIO,
                .din = AUDIO_I2S_DIN_GPIO, /* ES8311 ASDOUT（录音） */
                .invert_flags = {0},
            },
    };
    std_cfg.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_tx, &std_cfg), TAG, "i2s_channel_init_std_mode(TX) 失败");
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_rx, &std_cfg), TAG, "i2s_channel_init_std_mode(RX) 失败");
    /* ⚠️ **RX 只在录音时开**（见 audio_in_start）。早期在 init 里就把 RX enable 了却
     * 没人读，DMA 缓冲填满后一直停在"溢出"状态 —— 压测（每 200 ms 一次点击 +
     * 音效）26 秒就打出 `Interrupt wdt timeout on CPU0`，coredump 显示
     * CPU0 在 idle、CPU1 在 tick 中断里等锁。不经证实地常开一个没人消费的
     * DMA 通道是这次崩溃的头号嫌疑，所以改成按需开关。 */
    return i2s_channel_enable(s_tx);
}

/** 初始化 ES8311（I2C0 与触摸共用总线）。 */
static esp_err_t codec_init(void)
{
    i2c_master_bus_handle_t bus = NULL;
    ESP_RETURN_ON_ERROR(bsp_touch_bus_get(&bus), TAG, "取 I2C0 总线失败");

    audio_codec_i2c_cfg_t i2c_cfg = {
        .port = 0,
        .addr = ES8311_CODEC_DEFAULT_ADDR, /* 8 位形式，组件内部会 >>1 */
        .bus_handle = bus,
        .clock_speed_hz = 100000,
    };
    const audio_codec_ctrl_if_t *ctrl_if = audio_codec_new_i2c_ctrl(&i2c_cfg);
    if (ctrl_if == NULL) {
        return ESP_FAIL;
    }
    audio_codec_i2s_cfg_t i2s_cfg = {
        .port = I2S_NUM_0,
        .rx_handle = s_rx,
        .tx_handle = s_tx,
    };
    const audio_codec_data_if_t *data_if = audio_codec_new_i2s_data(&i2s_cfg);
    if (data_if == NULL) {
        return ESP_FAIL;
    }
    const audio_codec_gpio_if_t *gpio_if = audio_codec_new_gpio();
    es8311_codec_cfg_t es_cfg = {
        .ctrl_if = ctrl_if,
        .gpio_if = gpio_if,
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_BOTH, /* DAC + ADC：既要放音效，也要录语音 */
        .pa_pin = BSP_AUDIO_EN,
        .pa_reverted = true, /* AUDIO_EN 低电平 = 功放工作 */
        .master_mode = false,
        .use_mclk = true,
        .mclk_div = 256,
    };
    const audio_codec_if_t *codec_if = es8311_codec_new(&es_cfg);
    if (codec_if == NULL) {
        return ESP_FAIL;
    }
    esp_codec_dev_cfg_t dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_IN | ESP_CODEC_DEV_TYPE_OUT,
        .codec_if = codec_if,
        .data_if = data_if, /* 写数据走这里（I2S TX） */
    };
    s_dev = esp_codec_dev_new(&dev_cfg);
    if (s_dev == NULL) {
        return ESP_FAIL;
    }
    esp_codec_dev_sample_info_t fs = {
        .bits_per_sample = 16,
        .channel = AUDIO_CHANNELS,
        .sample_rate = AUDIO_SAMPLE_RATE,
        .mclk_multiple = 256,
    };
    const int err = esp_codec_dev_open(s_dev, &fs);
    if (err != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "esp_codec_dev_open 失败：%d", err);
        return ESP_FAIL;
    }
    esp_codec_dev_set_out_vol(s_dev, 100); /* codec 固定 0 dB：音量全走软件增益 */
    s_gain_q15 = volume_to_gain_q15(s_volume);
    esp_codec_dev_set_out_mute(s_dev, true); /* 空闲静音，出声前再解除（避免功放底噪） */
    return ESP_OK;
}

/*─────────────────────────── 软件音量（见文件顶部说明）───────────────────────────*/

/** 音量百分比 → 线性增益 Q15（0..100 → -50..0 dB，线性 dB 曲线）。 */
static int32_t volume_to_gain_q15(int volume)
{
    if (volume <= 0) {
        return 0;
    }
    const float db = AUDIO_VOL_MIN_DB + (float)volume * (50.0f / 100.0f);
    const float gain = powf(10.0f, db / 20.0f);
    int32_t q = (int32_t)(gain * 32768.0f + 0.5f);
    return q > 32768 ? 32768 : q;
}

/**
 * @brief 把整块 PCM 乘上当前软件增益（原地）。
 *
 * 起播第一块直接吸附到目标增益（不然每个音效开头 100 ms 都是淡入，鸭子叫变轻）；
 * 播放中途增益变化才走斜坡，拖动音量条听到的是平滑过渡，不是台阶。
 */
static void volume_apply_block(int16_t *buf, size_t samples)
{
    const int32_t target = volume_to_gain_q15(s_volume);
    if (!s_out_active) {
        s_gain_q15 = target;
        s_out_active = true;
    } else {
        const int32_t diff = target - s_gain_q15;
        if (diff != 0) {
            int32_t step = diff / AUDIO_VOL_RAMP_BLOCKS;
            if (step == 0) {
                step = (diff > 0) ? 1 : -1;
            }
            s_gain_q15 += step;
        }
    }
    const int32_t g = s_gain_q15;
    if (g <= 0) {
        memset(buf, 0, samples * sizeof(int16_t));
        return;
    }
    if (g >= 32768) {
        return;
    }
    for (size_t i = 0; i < samples; i++) {
        const int32_t v = buf[i];
        int32_t s = v * g + (v >= 0 ? 16384 : -16384); /* +0.5 LSB 四舍五入 */
        s >>= 15;
        if (s > 32767) {
            s = 32767;
        } else if (s < -32768) {
            s = -32768;
        }
        buf[i] = (int16_t)s;
    }
}

/**
 * @brief 播放一个音效到结束（或被打断）。
 *
 * 单声道 → 立体声在栈缓冲里转：每次 256 采样（1 KB 单声道 → 2 KB 立体声），
 * 16 kHz 下每块 16 ms，足够细的粒度来响应"打断"。
 *
 * 功放静音（codec out mute）**不在这里管**：流式 TTS 和音效共用同一个输出，
 * 谁都不许在自己结束时把功放关掉（那会把正在说话的句子掐成静音）。
 * 开关统一由 audio_task 在"整轮没活干"时决定。
 */
static void play_one(const sound_t *s)
{
    enum { BLOCK = 256 };
    int16_t buf[BLOCK * AUDIO_CHANNELS];
    const uint32_t gen = s_gen;
    size_t off = 0;
    while (off < s->samples) {
        if (s_gen != gen) {
            break; /* 有更新的音效 → 立刻让位 */
        }
        const size_t n = (s->samples - off < BLOCK) ? (s->samples - off) : BLOCK;
        for (size_t i = 0; i < n; i++) {
            const int16_t v = s->pcm[off + i];
            buf[i * 2] = v;
            buf[i * 2 + 1] = v;
        }
        volume_apply_block(buf, n * AUDIO_CHANNELS);
        const int bytes = (int)(n * AUDIO_CHANNELS * AUDIO_BYTES_PER_SAMPLE);
        const int wrote = esp_codec_dev_write(s_dev, buf, bytes);
        if (wrote < 0) {
            s_write_errors++;
            if (s_write_errors <= 3) {
                ESP_LOGE(TAG, "I2S 写入失败（%d）：音效听不到就查这里", wrote);
            }
        }
        off += n;
    }
}

/*─────────────────────────── 流式 PCM：环形缓冲 ───────────────────────────*/

/**
 * @brief 从环里取最多 16 ms 写进 I2S（音频任务调用）。
 *
 * 读指针只有本任务改；写指针只有 net_task 改。生产者在发布前也不会写
 * `[rd, wr)` 这段，所以**取数据不需要占临界区** —— 临界区只用来交换指针/描述/ack，
 * 里面绝不拷贝 PSRAM（Core0 上的 WiFi 中断不能被几百微秒地屏蔽）。
 *
 * @return true 写了数据；false 表示环空（本段流式播放结束）。
 */
static bool stream_write_block(void)
{
    size_t take = 0;
    uint32_t rd = 0;
    bool descriptor_ok = true;

    taskENTER_CRITICAL(&s_stream_lock);
    const size_t avail = (size_t)(s_stream_wr - s_stream_rd);
    if (avail > 0) {
        if (s_cur_left == 0 && s_desc_count > 0) {
            s_cur_seq = s_stream_desc[s_desc_head].seq;
            s_cur_left = s_stream_desc[s_desc_head].frames;
            s_desc_head = (s_desc_head + 1) % AUDIO_STREAM_DESC_MAX;
            s_desc_count--;
        }
        /* 块不能跨片：片尾就是 ack 点，必须知道"这一块写到哪一片为止" */
        take = avail < AUDIO_STREAM_BLOCK_FRAMES ? avail : AUDIO_STREAM_BLOCK_FRAMES;
        if (s_cur_left > 0 && take > s_cur_left) {
            take = s_cur_left;
        }
        descriptor_ok = (s_cur_left > 0);
        rd = s_stream_rd;
    }
    taskEXIT_CRITICAL(&s_stream_lock);
    if (take == 0) {
        return false;
    }
    if (!descriptor_ok) {
        /* 正常不会发生（描述表与数据在同一个临界区里发布）；真发生了就丢，
         * 顶多这一片不 ack，bridge 5 秒超时中止本段，不会把环写乱。 */
        ESP_LOGW(TAG, "流式 PCM 描述缺失：丢弃 %u 帧", (unsigned)take);
        taskENTER_CRITICAL(&s_stream_lock);
        s_stream_rd = rd + (uint32_t)take;
        taskEXIT_CRITICAL(&s_stream_lock);
        return true;
    }

    if (!s_stream_active) {
        /* 空闲 → 开播：只打一行，避免每片都刷屏（UART 115200 下一行日志要几毫秒） */
        s_stream_active = true;
        s_stream_played_frames = 0;
        ESP_LOGI(TAG, "流式播放开始：seq=%u 起（%d Hz / 立体声 / 16 bit）", (unsigned)s_cur_seq,
                 AUDIO_SAMPLE_RATE);
        /* 解除功放静音必须在**第一块写完之前**：反过来的话开的头 16 ms 会被硬件 mute 吃掉 */
        if (!s_muted) {
            esp_codec_dev_set_out_mute(s_dev, false);
        }
    }

    int16_t buf[AUDIO_STREAM_BLOCK_FRAMES * AUDIO_CHANNELS];
    const size_t base = (size_t)(rd & AUDIO_STREAM_RING_MASK);
    const size_t first = (base + take <= s_stream_cap) ? take : (s_stream_cap - base);
    memcpy(buf, &s_stream_ring[base * AUDIO_CHANNELS], first * AUDIO_CHANNELS * sizeof(int16_t));
    if (first < take) { /* 跨环尾：剩下那段从 0 开始 */
        memcpy(&buf[first * AUDIO_CHANNELS], &s_stream_ring[0],
               (take - first) * AUDIO_CHANNELS * sizeof(int16_t));
    }

    volume_apply_block(buf, take * AUDIO_CHANNELS);
    const int bytes = (int)(take * AUDIO_CHANNELS * AUDIO_BYTES_PER_SAMPLE);
    const int wrote = esp_codec_dev_write(s_dev, buf, bytes);
    if (wrote < 0) {
        s_write_errors++;
        if (s_write_errors <= 3) {
            ESP_LOGE(TAG, "I2S 写入失败（%d）：TTS 听不到就查这里", wrote);
        }
    }

    taskENTER_CRITICAL(&s_stream_lock);
    s_stream_rd = rd + (uint32_t)take;
    if (s_cur_left > 0 && take >= s_cur_left) {
        /* 片尾：把 seq 放进待 ack 队列，由 net_task 在 WS 循环里发 audio_ack。
         * ack 必须从 net_task 发（socket 写入不可并发），所以这里只交接、不发送。 */
        s_cur_left = 0;
        if (s_ack_count < AUDIO_STREAM_ACK_MAX) {
            const int slot = (s_ack_head + s_ack_count) % AUDIO_STREAM_ACK_MAX;
            s_stream_acks[slot] = s_cur_seq;
            s_ack_count++;
        } else {
            /* 队列满 = net_task 卡了很久（正常每 250 ms 至少取一次），
             * 不阻塞播放：丢这次 ack，bridge 侧最多 5 s 超时中止这一段。 */
            static uint32_t ack_lost;
            if (++ack_lost == 1 || (ack_lost % 20) == 0) {
                ESP_LOGW(TAG, "audio_ack 队列满，丢弃 seq=%u（累计 %u 次）", (unsigned)s_cur_seq,
                         (unsigned)ack_lost);
            }
        }
    } else if (s_cur_left > 0) {
        s_cur_left = (uint16_t)(s_cur_left - take);
    }
    taskEXIT_CRITICAL(&s_stream_lock);

    s_stream_played_frames += (uint32_t)take;
    return true;
}

/** 清空环（只在音频任务里执行：读指针只能消费者改）。 */
static void stream_clear(void)
{
    uint32_t dropped;
    taskENTER_CRITICAL(&s_stream_lock);
    dropped = s_stream_wr - s_stream_rd;
    s_stream_wr = 0;
    s_stream_rd = 0;
    s_desc_head = 0;
    s_desc_count = 0;
    s_cur_left = 0;
    s_ack_head = 0;
    s_ack_count = 0;
    taskEXIT_CRITICAL(&s_stream_lock);
    s_stream_active = false;
    s_stream_played_frames = 0;
    if (dropped > 0) {
        ESP_LOGW(TAG, "流式播放重置：丢弃 %u 帧（约 %u ms）—— 协议会话重建，旧音频不再播",
                 (unsigned)dropped, (unsigned)(((uint64_t)dropped * 1000) / AUDIO_SAMPLE_RATE));
    }
}

audio_stream_result_t audio_out_stream_pcm(const uint8_t *pcm, size_t frames, uint8_t channels, uint32_t seq)
{
    if (!s_ready || s_task == NULL || s_stream_ring == NULL || pcm == NULL || frames == 0) {
        return AUDIO_STREAM_DROPPED;
    }
    if (channels != 1 && channels != 2) {
        ESP_LOGW(TAG, "流式 PCM 声道数不支持：%u（只认 1/2）", (unsigned)channels);
        return AUDIO_STREAM_DROPPED;
    }
    if (frames > s_stream_cap) {
        ESP_LOGW(TAG, "流式 PCM 分片 %u 帧，超过环容量 %u 帧，丢弃", (unsigned)frames, (unsigned)s_stream_cap);
        return AUDIO_STREAM_DROPPED;
    }
    /* 静音：和 audio_out_play 一致 —— 直接丢弃，不碰 I2S。
     * 调用方会立即 ack，于是 bridge 很快把整句走完，而不是攒到 5 s 超时；
     * 也不能"照常写入、只是关功放"，因为取消静音的一瞬间会补放一堆旧话。 */
    if (s_muted) {
        if (++s_stream_muted_drops == 1 || (s_stream_muted_drops % 100) == 0) {
            ESP_LOGW(TAG, "静音中，丢弃流式 PCM seq=%u（累计 %u 片）", (unsigned)seq,
                     (unsigned)s_stream_muted_drops);
        }
        return AUDIO_STREAM_DROPPED;
    }

    /* 1) 空间检查。
     * 读指针只会前进（消费者/重置），所以这里通过后，拷贝期间空间只会更宽裕。 */
    taskENTER_CRITICAL(&s_stream_lock);
    const size_t used = (size_t)(s_stream_wr - s_stream_rd);
    const uint32_t wr = s_stream_wr;
    const bool desc_full = (s_desc_count == AUDIO_STREAM_DESC_MAX);
    taskEXIT_CRITICAL(&s_stream_lock);
    if (desc_full || used + frames > s_stream_cap) {
        /* 溢出的处理原则：**丢新分片，绝不等待/阻塞 net_task**。等 16 ms 再重试
         * 也没有意义（实时播放的环本来就在按 100 ms 排空），而且一旦在这里阻塞，
         * 心跳/动画帧都会被拖住。调用方会立刻 ack，让 bridge 继续走下一片。 */
        s_stream_overflow++;
        if (s_stream_overflow == 1 || (s_stream_overflow % 50) == 0) {
            ESP_LOGW(TAG, "流式 PCM 环满：丢弃 seq=%u（%u 帧，%u 已用/{%u 容量}），累计丢 %u 片",
                     (unsigned)seq, (unsigned)frames, (unsigned)used, (unsigned)s_stream_cap,
                     (unsigned)s_stream_overflow);
        }
        return AUDIO_STREAM_DROPPED;
    }

    /* 2) 拷进环。只写 [wr, wr+frames)：消费者只读 [rd, wr)，两段不重叠，
     * 所以这段拷贝**不需要临界区**（见 stream_write_block 的说明）。 */
    const size_t base = (size_t)(wr & AUDIO_STREAM_RING_MASK);
    const size_t first = (base + frames <= s_stream_cap) ? frames : (s_stream_cap - base);
    if (channels == 1) {
        /* 单声道复制到左右：I2S 配的是立体声槽，ES8311 两路 DAC 同相输出 */
        for (size_t i = 0; i < first; i++) {
            const uint8_t *p = &pcm[i * 2];
            const int16_t v = (int16_t)(uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
            const size_t idx = (base + i) * AUDIO_CHANNELS;
            s_stream_ring[idx] = v;
            s_stream_ring[idx + 1] = v;
        }
        for (size_t i = first; i < frames; i++) { /* 跨环尾 */
            const uint8_t *p = &pcm[i * 2];
            const int16_t v = (int16_t)(uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
            const size_t idx = (i - first) * AUDIO_CHANNELS;
            s_stream_ring[idx] = v;
            s_stream_ring[idx + 1] = v;
        }
    } else {
        for (size_t i = 0; i < first; i++) {
            const uint8_t *p = &pcm[i * 4];
            const size_t idx = (base + i) * AUDIO_CHANNELS;
            s_stream_ring[idx] = (int16_t)(uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
            s_stream_ring[idx + 1] = (int16_t)(uint16_t)((uint16_t)p[2] | ((uint16_t)p[3] << 8));
        }
        for (size_t i = first; i < frames; i++) {
            const uint8_t *p = &pcm[i * 4];
            const size_t idx = (i - first) * AUDIO_CHANNELS;
            s_stream_ring[idx] = (int16_t)(uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
            s_stream_ring[idx + 1] = (int16_t)(uint16_t)((uint16_t)p[2] | ((uint16_t)p[3] << 8));
        }
    }

    /* 3) 发布：推进写指针 + 记描述，然后唤醒音频任务。三件事同临界区，
     * 保证消费者绝不会看到"有数据没描述"或"有描述没数据"。 */
    taskENTER_CRITICAL(&s_stream_lock);
    s_stream_wr = wr + (uint32_t)frames;
    const int slot = (s_desc_head + s_desc_count) % AUDIO_STREAM_DESC_MAX;
    s_stream_desc[slot].seq = seq;
    s_stream_desc[slot].frames = (uint16_t)frames;
    s_desc_count++;
    taskEXIT_CRITICAL(&s_stream_lock);

    xTaskNotifyGive(s_task);
    return AUDIO_STREAM_QUEUED;
}

bool audio_out_take_played_ack(uint32_t *seq)
{
    if (seq == NULL) {
        return false;
    }
    bool had = false;
    taskENTER_CRITICAL(&s_stream_lock);
    if (s_ack_count > 0) {
        *seq = s_stream_acks[s_ack_head];
        s_ack_head = (s_ack_head + 1) % AUDIO_STREAM_ACK_MAX;
        s_ack_count--;
        had = true;
    }
    taskEXIT_CRITICAL(&s_stream_lock);
    return had;
}

void audio_out_stream_reset(void)
{
    if (s_stream_ring == NULL || s_task == NULL) {
        return;
    }
    /* 只置标志：读指针只能由音频任务改（否则消费者手里的 rd 会覆盖重置后的 0） */
    s_stream_reset_req = true;
    xTaskNotifyGive(s_task);
}

/*─────────────────────────── 音频任务 ───────────────────────────*/

/**
 * @brief 唯一的 I2S 写任务：短音效 + 流式 TTS，按优先级在一个循环里排队。
 *
 * 【和短音效并发的策略：插播，不混音、不打断整句】
 * 说话时用户点屏幕 → 音效**优先播完**（鸭子叫 ~200 ms），TTS 数据留在环里等着，
 * 播完音效立刻从刚才的位置继续 —— 整句不会丢，只是被"嘎"了一声。
 * 为什么不做混音：混音要逐采样相加 + 削顶保护，响度不可控（鸭子音效已归一化到
 * 峰值 24000，叠在语音上会削顶失真）；而"插播"只需要在 16 ms 块边界让一次位。
 * 为什么不打断音效直接继续说话：鸭子叫本来就是对触摸的即时反馈，砍掉它手感就没了。
 */
static void audio_task(void *arg)
{
    (void)arg;
    bool output_on = false;
    for (;;) {
        /* 睡到有活：流式分片入环 / 短音效请求 / 重置请求都会 notify */
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        if (s_stream_reset_req) {
            s_stream_reset_req = false;
            stream_clear();
        }

        for (;;) {
            /* 1) 按下音优先插播（播放中若有更新的按下音，play_one 自己会让位） */
            const int which = s_want;
            if (which >= 0) {
                s_want = -1;
                if (which < AUDIO_SND_COUNT && s_snd[which].pcm != NULL && s_snd[which].samples > 0) {
                    if (!output_on) {
                        /* 静音时不动功放（audio_out_play 已在入口丢弃请求，这里只是二重保险） */
                        if (!s_muted) {
                            esp_codec_dev_set_out_mute(s_dev, false);
                        }
                        output_on = true;
                    }
                    if (which == AUDIO_SND_PRESS) {
                        s_press_us = esp_timer_get_time();
                    }
                    play_one(&s_snd[which]);
                    s_snd_drain = true; /* 收尾前把 DMA 排空，别把音尾 mute 掉 */
                }
                continue;
            }
            /* 1.5) 排队的松手音：**在按下音自然播完之后**才轮到这里，所以"嘎—哒"两个听觉
             * 事件不会叠在一起（以前松手音也 s_gen++，快速点击时会把按下音截成半声，
             * 听起来就是"松开被按下盖住了"）。 */
            if (s_want_release) {
                s_want_release = false;
                if (!s_muted && s_snd[AUDIO_SND_RELEASE].pcm != NULL && s_snd[AUDIO_SND_RELEASE].samples > 0) {
                    if (!output_on) {
                        esp_codec_dev_set_out_mute(s_dev, false);
                        output_on = true;
                    }
                    /* 这一行就是"按下和松开之间有固定间隔"的证据。注意它记的是**开始写入**的
                     * 时刻：I2S DMA 里往往还压着按下音最后 ~40 ms 没播完，所以数值会略小于
                     * 素材时长（238 ms）。两段在同一条 I2S 流里首尾相接，声学上不会叠音。 */
                    if (s_press_us != 0) {
                        const uint32_t press_ms =
                            (uint32_t)((uint64_t)s_snd[AUDIO_SND_PRESS].samples * 1000 / AUDIO_SAMPLE_RATE);
                        ESP_LOGI(TAG, "松手音接续：按下音后 %lld ms 开始写入（按下素材 %u ms，首尾相接不叠音）",
                                 (long long)((esp_timer_get_time() - s_press_us) / 1000), (unsigned)press_ms);
                    }
                    play_one(&s_snd[AUDIO_SND_RELEASE]);
                    s_snd_drain = true;
                }
                continue;
            }
            /* 2) 流式 PCM：一块 16 ms 写出去；块与块之间回来查音效/重置。
             *    功放的解除静音由 stream_write_block 在**开播第一块之前**做，
             *    这里只记"输出已经打开"，收尾时统一关。 */
            if (!stream_write_block()) {
                if (s_stream_reset_req) {
                    break; /* 交给外层清空，别在旧数据上继续循环 */
                }
                /* 从没开播过（纯音效唤醒/环本来就空）→ 直接收尾，别白等 120 ms */
                if (!s_stream_active) {
                    break;
                }
                /* 环空 ≠ 本段播完：等下一个分片（net_task 入环会 notify）。
                 * 等不到才真的收尾 —— 见 AUDIO_STREAM_EMPTY_WAIT_MS 的说明。 */
                if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(AUDIO_STREAM_EMPTY_WAIT_MS)) == 0) {
                    break;
                }
                continue;
            }
            output_on = true;
            if (s_stream_reset_req) {
                break; /* 交给外层清空，别在旧数据上继续循环 */
            }
        }

        /* 没活了：**先排空 DMA 再关功放**（短音效的尾巴还在 DMA 里，见 s_snd_drain 说明） */
        if (s_snd_drain && output_on) {
            s_snd_drain = false;
            int16_t silence[256 * AUDIO_CHANNELS] = {0};
            const uint32_t gen0 = s_gen;
            uint32_t written_ms = 0;
            while (written_ms < AUDIO_DMA_DRAIN_MS) {
                /* 用户又点了一下/松手音排队了：立刻让位给新音效，别为旧尾巴拖延迟 */
                if (s_gen != gen0 || s_want >= 0 || s_want_release) {
                    break;
                }
                esp_codec_dev_write(s_dev, silence, (int)sizeof(silence));
                written_ms += (uint32_t)(1000u * 256u / AUDIO_SAMPLE_RATE);
            }
            if (s_drain_logs < AUDIO_DRAIN_LOG_LIMIT) {
                s_drain_logs++;
                ESP_LOGI(TAG, "音效收尾：补 %u ms 静音排空 I2S DMA，再关功放（否则音尾被 mute 切掉）",
                         (unsigned)written_ms);
            }
        }
        s_out_active = false;
        if (output_on) {
            esp_codec_dev_set_out_mute(s_dev, true);
            output_on = false;
        }
        if (s_stream_active) {
            s_stream_active = false;
            const uint32_t ms = (uint32_t)(((uint64_t)s_stream_played_frames * 1000) / AUDIO_SAMPLE_RATE);
            ESP_LOGI(TAG, "流式播放结束：%u 帧 / %u ms", (unsigned)s_stream_played_frames, (unsigned)ms);
            s_stream_played_frames = 0;
        }
    }
}


esp_err_t audio_out_init(void)
{
    /* 1) 先准备音源：卡上好，没卡用内嵌（内嵌一定存在） */
    /* 文件名带 duck- 前缀：上一版卡上留着 press.wav/release.wav（咔哒音），沿用旧名会让
     * 新"小黄鸭"音效被旧卡文件悄悄顶掉（实测就是这么被覆盖的）。换名后默认走内嵌新素材，
     * 想用卡自定义的人按新名字放文件即可（见 docs/bring-up.md §6.3）。 */
    const char *names[AUDIO_SND_COUNT] = {"/sdcard/sound/duck-press.wav", "/sdcard/sound/duck-release.wav"};
    const int16_t *fallback[AUDIO_SND_COUNT] = {duck_sound_press, duck_sound_release};
    const size_t fallback_n[AUDIO_SND_COUNT] = {sizeof(duck_sound_press) / sizeof(duck_sound_press[0]),
                                                sizeof(duck_sound_release) / sizeof(duck_sound_release[0])};
    for (int i = 0; i < AUDIO_SND_COUNT; i++) {
        size_t n = 0;
        const int16_t *pcm = load_wav_from_sd(names[i], &n);
        if (pcm != NULL) {
            /* 卡上的 wav 可能响度很低（插件原素材峰值只有 ~3%），载入时统一拉齐 */
            normalize_peak((int16_t *)pcm, n, AUDIO_TARGET_PEAK);
            s_snd[i] = (sound_t){.pcm = pcm, .samples = n, .from_card = true};
            ESP_LOGI(TAG, "音效来自 TF 卡：%s（%u 采样）", names[i], (unsigned)n);
        } else {
            s_snd[i] = (sound_t){.pcm = fallback[i], .samples = fallback_n[i], .from_card = false};
            ESP_LOGI(TAG, "音效用内嵌兜底：%s（%u 采样，已在生成时归一化）", names[i], (unsigned)fallback_n[i]);
        }
    }

    /* 2) I2S + codec。失败只禁用音频，不影响宠物本体。 */
    esp_err_t err = i2s_init();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "I2S 初始化失败（%s），本次运行没有声音", esp_err_to_name(err));
        return err;
    }
    err = codec_init();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "ES8311 初始化失败（I2C 地址 0x18 / SDA=%d SCL=%d），本次运行没有声音", BSP_I2C_SDA, BSP_I2C_SCL);
        return err;
    }
    /* **开机就把 RX 关掉**。esp_codec_dev_open() 会因为 dev_type=IN|OUT 把录音通道
     * 一起打开；不录音的时候没人读它，DMA 只会空转（"没人消费的 DMA 通道不要常开"）。
     * 真正录音时 audio_in_start() 再开回来。 */
    if (i2s_channel_disable(s_rx) == ESP_OK) {
        ESP_LOGI(TAG, "录音通道已就绪（未录音时保持关闭）");
    }
    /* 流式 PCM 环（TTS 下行）放 PSRAM：32 KB 不占内部 RAM，也不和帧缓冲抢地方。
     * 分配失败只意味着"听不到 TTS"，短音效和 UI 全部照常（降级而不是崩）。 */
    s_stream_ring = heap_caps_malloc((size_t)AUDIO_STREAM_RING_FRAMES * AUDIO_CHANNELS * sizeof(int16_t),
                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_stream_cap = (s_stream_ring != NULL) ? AUDIO_STREAM_RING_FRAMES : 0;
    if (s_stream_ring == NULL) {
        ESP_LOGW(TAG, "流式 PCM 环分配失败（%d KB PSRAM）：TTS 将没有声音，短音效不受影响",
                 (int)((AUDIO_STREAM_RING_FRAMES * AUDIO_CHANNELS * (int)sizeof(int16_t)) / 1024));
    }
    if (xTaskCreatePinnedToCore(audio_task, "audio_out", AUDIO_TASK_STACK, NULL, AUDIO_TASK_PRIO, &s_task, AUDIO_TASK_CORE) !=
        pdPASS) {
        ESP_LOGW(TAG, "音频任务创建失败");
        s_stream_cap = 0;
        return ESP_FAIL;
    }
    s_ready = true;

    ESP_LOGI(TAG, "音频就绪：%d Hz / 立体声 / 音量 %d（软件增益，codec 固定 0 dB；ES8311 @0x18）%s",
             AUDIO_SAMPLE_RATE, s_volume, s_stream_ring != NULL ? "，流式 PCM 环 512 ms" : "");
    return ESP_OK;
}

bool audio_out_ready(void) { return s_ready; }

void audio_out_play(audio_snd_t which)
{
    if (!s_ready || s_task == NULL || (int)which < 0 || (int)which >= AUDIO_SND_COUNT) {
        return;
    }
    if (s_snd[which].pcm == NULL || s_snd[which].samples == 0) {
        return;
    }
    /* 静音：直接丢弃，不入队不碰 I2S。**不能**"照常放、只是关掉功放" ——
     * 那样取消静音的一瞬间会把攒下来的音效一起放出来（用户会以为是 bug）。 */
    if (s_muted) {
        return;
    }
    /* 每次播放都记一行：这是"触摸 → 音频"链路唯一的旁证（用户报没声音时，
     * 有这行说明固件确实调到了播放，没有就是触摸回调没走到）。 */
    static const char *const kNames[AUDIO_SND_COUNT] = {"press", "release"};
    if (which == AUDIO_SND_RELEASE) {
        /* 松手音**不打断**当前播放：按下音（"嘎"238 ms）还没放完就切到"哒"，会把它截成
         * 半声，用户听到的是"松开被按下盖住了"。这里只排队，音频任务在按下音播完后补放。
         * 若按下音已经放完，这一拍就会立刻播，不会平白多等。 */
        s_want_release = true;
        ESP_LOGI(TAG, "播放音效 %s（%u 采样，排队等按下音播完）", kNames[which], (unsigned)s_snd[which].samples);
        xTaskNotifyGive(s_task);
        return;
    }
    s_want_release = false; /* 新的按下音作废上一次没来得及播的松手音（连点时别补放旧"哒"） */
    ESP_LOGI(TAG, "播放音效 %s（%u 采样）", kNames[which], (unsigned)s_snd[which].samples);
    s_gen++; /* 打断正在播的那一段 */
    s_want = (int)which;
    xTaskNotifyGive(s_task);
}

void audio_out_set_volume(int volume)
{
    if (volume < 0) {
        volume = 0;
    }
    if (volume > 100) {
        volume = 100;
    }
    s_volume = volume;
    /* 没在出声时直接吸附（下次起播第一块本来也会吸附，这里只是让状态一致）。 */
    if (!s_out_active) {
        s_gain_q15 = volume_to_gain_q15(volume);
    }
}

void audio_out_set_muted(bool muted)
{
    if (s_muted == muted) {
        return;
    }
    s_muted = muted;
    if (!s_ready) {
        return;
    }
    /* 硬件层面也压住：静音瞬间要立刻没声（软件丢弃只挡新的音效，
     * 正在播的那一段还得靠 codec mute 截断）。
     * 音量已改软件增益，codec 固定 0 dB，解除静音不需要再写音量寄存器。 */
    esp_codec_dev_set_out_mute(s_dev, muted);
    ESP_LOGI(TAG, "静音：%s（音量 %d）", muted ? "开" : "关", s_volume);
}

bool audio_out_is_muted(void)
{
    return s_muted;
}

int audio_out_get_volume(void)
{
    return s_volume;
}
/* ─────────── 录音 ─────────── */

bool audio_in_start(void)
{
    if (!s_ready || s_dev == NULL || s_rx == NULL) {
        return false;
    }
    if (s_in_open) {
        return true;
    }
    /* 录音才开 RX DMA：常开一个没人读的通道会让缓冲一直溢出（见 i2s_init 注释）。 */
    const esp_err_t rx_err = i2s_channel_enable(s_rx);
    if (rx_err != ESP_OK && rx_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "RX 通道开启失败：%s（0x%X）", esp_err_to_name(rx_err), (unsigned)rx_err);
        return false;
    }
    /* ESP_ERR_INVALID_STATE = 通道已经是开的（esp_codec_dev_open 在初始化时把
     * IN/OUT 两个方向一起打开了）。这不是错误：我们只需要读，不需要再开一次。
     * 早期这里把它当失败处理，现象是"按住说话没反应 + 日志 RX 通道开启失败"。 */
    /* 麦克风增益：ES8311 ADC 默认 0 dB 在桌宠高度（30~50 cm）说话太小，
     * 实测 +30 dB 才能让语音到可用电平。 */
    esp_codec_dev_set_in_gain(s_dev, AUDIO_MIC_GAIN_DB);
    s_in_open = true;
    ESP_LOGI(TAG, "录音通路已开（增益 +%d dB）", AUDIO_MIC_GAIN_DB);
    return true;
}

void audio_in_stop(void)
{
    if (!s_in_open) {
        return;
    }
    s_in_open = false;
    /* 录完就把 RX 关掉：不录音时没有人消费这个 DMA 通道，让它一直跑着
     * 只会白白占 CPU/中断（也是"常开未消费"这个反模式的来源）。 */
    const esp_err_t err = i2s_channel_disable(s_rx);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "RX 通道关闭失败：%s", esp_err_to_name(err));
    }
    ESP_LOGI(TAG, "录音通路已关");
}

bool audio_in_ready(void)
{
    return s_ready && s_rx != NULL;
}

int audio_in_read(int16_t *mono, int samples)
{
    if (!s_in_open || s_dev == NULL || mono == NULL || samples <= 0) {
        return -1;
    }
    enum { BLOCK = 256 };
    int16_t buf[BLOCK * AUDIO_CHANNELS];
    int done = 0;
    while (done < samples) {
        const int want = (samples - done < BLOCK) ? (samples - done) : BLOCK;
        const int bytes = want * AUDIO_CHANNELS * AUDIO_BYTES_PER_SAMPLE;
        /* ⚠️ esp_codec_dev_read() 返回的是**状态码**（ESP_CODEC_DEV_OK=0），不是字节数。
         * 早期这里把返回值当字节数处理，于是 0 被当成"没数据"，一直空转读不到。
         * 它按请求长度**阻塞读完**，成功即表示 bytes 个字节都填好了。 */
        const int rc = esp_codec_dev_read(s_dev, buf, bytes);
        if (rc != ESP_CODEC_DEV_OK) {
            s_read_errors++;
            if (s_read_errors <= 3) {
                ESP_LOGE(TAG, "I2S 读取失败（%d）", rc);
            }
            return -1;
        }
        for (int i = 0; i < want; i++) {
            /* 取左声道。ES8311 单麦通常只在左槽有数据；若发现恒为 0，
             * 改成 buf[i * AUDIO_CHANNELS + 1] 试右槽。 */
            mono[done++] = buf[i * AUDIO_CHANNELS];
        }
    }
    return done;
}

void audio_in_selftest(int ms)
{
    if (!audio_in_start()) {
        ESP_LOGW(TAG, "麦克风自检跳过：录音通路不可用");
        return;
    }
    /* 直接读裸 I2S（立体声），分别统计 L/R：确认麦克风数据落在哪个槽，
     * 以及 +24 dB 增益够不够。走 codec_dev 会把两声道数据原样给出，
     * 但"哪一槽有声音"只有分开看才知道。 */
    enum { BLOCK = 256 };
    int16_t buf[BLOCK * AUDIO_CHANNELS];
    const int total = (AUDIO_SAMPLE_RATE * ms) / 1000;
    int frames_done = 0;
    int32_t peak_l = 0;
    int32_t peak_r = 0;
    double sumsq_l = 0.0;
    double sumsq_r = 0.0;
    uint32_t zeros = 0;
    uint32_t total_samples = 0;
    while (frames_done < total) {
        const int want = (total - frames_done < BLOCK) ? (total - frames_done) : BLOCK;
        const int bytes = want * AUDIO_CHANNELS * AUDIO_BYTES_PER_SAMPLE;
        /* ⚠️ esp_codec_dev_read() 返回状态码而不是字节数（这个坑踩过一次）。 */
        const int rc = esp_codec_dev_read(s_dev, buf, bytes);
        if (rc != ESP_CODEC_DEV_OK) {
            ESP_LOGW(TAG, "麦克风自检读取出错（%d）", rc);
            break;
        }
        for (int i = 0; i < want; i++) {
            const int32_t l = buf[i * 2];
            const int32_t r = buf[i * 2 + 1];
            if (l < 0 ? -l > peak_l : l > peak_l) {
                peak_l = l < 0 ? -l : l;
            }
            if (r < 0 ? -r > peak_r : r > peak_r) {
                peak_r = r < 0 ? -r : r;
            }
            sumsq_l += (double)l * (double)l;
            sumsq_r += (double)r * (double)r;
            total_samples++;
            if (l == 0 && r == 0) {
                zeros++;
            }
        }
        frames_done += want;
    }
    audio_in_stop();
    const double rms_l = total_samples ? sqrt(sumsq_l / (double)total_samples) : 0.0;
    const double rms_r = total_samples ? sqrt(sumsq_r / (double)total_samples) : 0.0;
    ESP_LOGI(TAG, "麦克风自检：%d ms / %d 帧，增益 +%d dB", ms, frames_done, AUDIO_MIC_GAIN_DB);
    ESP_LOGI(TAG, "  左槽：峰值 %d，RMS %.0f；右槽：峰值 %d，RMS %.0f；全零样本 %u/%u", (int)peak_l, rms_l,
             (int)peak_r, rms_r, (unsigned)zeros, (unsigned)total_samples);
}

void audio_out_play_tone(int hz, int ms, int amp)
{
    if (!s_ready || s_dev == NULL || hz <= 0 || ms <= 0) {
        return;
    }
    enum { BLOCK = 256 };
    int16_t buf[BLOCK * AUDIO_CHANNELS];
    const int total = (AUDIO_SAMPLE_RATE * ms) / 1000;
    const double step = 2.0 * M_PI * (double)hz / (double)AUDIO_SAMPLE_RATE;
    double phase = 0.0;
    esp_codec_dev_set_out_mute(s_dev, false);
    int done = 0;
    while (done < total) {
        const int n = (total - done < BLOCK) ? (total - done) : BLOCK;
        for (int i = 0; i < n; i++) {
            const int16_t v = (int16_t)((int)((double)amp * sin(phase)));
            buf[i * 2] = v;
            buf[i * 2 + 1] = v;
            phase += step;
            if (phase > 2.0 * M_PI) {
                phase -= 2.0 * M_PI;
            }
        }
        esp_codec_dev_write(s_dev, buf, n * AUDIO_CHANNELS * AUDIO_BYTES_PER_SAMPLE);
        done += n;
    }
    esp_codec_dev_set_out_mute(s_dev, true);
}

/** 自检用的激励任务：放一次真实音效后挂起，由调用方 vTaskDelete 收尾。 */
static void tone_task(void *arg)
{
    (void)arg;
    audio_out_play(AUDIO_SND_PRESS); /* 用真实音效做激励：顺便验证"用户实际听到的声音"有多大 */
    for (;;) {
        vTaskDelay(portMAX_DELAY);
    }
}

void audio_in_selftest_echo(int ms)
{
    if (!audio_in_start()) {
        ESP_LOGW(TAG, "回声自检跳过：录音通路不可用");
        return;
    }
    enum { BLOCK = 256 };
    int16_t buf[BLOCK * AUDIO_CHANNELS];
    const int total = (AUDIO_SAMPLE_RATE * ms) / 1000;
    int frames_done = 0;
    int32_t peak = 0;
    double sumsq = 0.0;
    uint32_t n_samples = 0;

    /* 先把音量拉满，用 1 kHz 满幅正弦做激励：如果喇叭能响、麦克风能听，
     * 峰值会从噪声底跳到几千；若两者都没变化，问题就出在这条链路的某一端，
     * 再"对着麦克风说话"复查即可区分是哪一端。
     *
     * 激励必须在**另一个任务**里放：录制这边读 I2S 是阻塞的，本任务放音会
     * 让 RX DMA 溢出（4×256 帧 ≈ 64 ms），录到的就不是同一时刻的声音了。 */
    const int saved_volume = audio_out_get_volume();
    audio_out_set_volume(100);
    TaskHandle_t tone = NULL;
    xTaskCreatePinnedToCore(tone_task, "selftest_tone", 3072, NULL, 3, &tone, 0);
    int32_t peak_before_tone = 0;
    const int half = total / 2;
    while (frames_done < total) {
        const int want = (total - frames_done < BLOCK) ? (total - frames_done) : BLOCK;
        const int bytes = want * AUDIO_CHANNELS * AUDIO_BYTES_PER_SAMPLE;
        const int rc = esp_codec_dev_read(s_dev, buf, bytes);
        if (rc != ESP_CODEC_DEV_OK) {
            ESP_LOGW(TAG, "回声自检读取出错（%d）", rc);
            break;
        }
        for (int i = 0; i < want; i++) {
            const int32_t l = buf[i * 2];
            const int32_t a = l < 0 ? -l : l;
            if (a > peak) {
                peak = a;
            }
            if (frames_done < half && a > peak_before_tone) {
                peak_before_tone = a;
            }
            sumsq += (double)l * (double)l;
            n_samples++;
        }
        frames_done += want;
    }
    audio_in_stop();
    if (tone != NULL) {
        vTaskDelete(tone);
    }
    audio_out_set_volume(saved_volume);
    const double rms = n_samples ? sqrt(sumsq / (double)n_samples) : 0.0;
    ESP_LOGI(TAG, "回声自检：录 %d 帧，音量 100 + 真实音效激励，左槽峰值 %d（前半段无激励时 %d），RMS %.0f",
             frames_done, (int)peak, (int)peak_before_tone, rms);
    ESP_LOGI(TAG, "  判读：峰值 >> 前半段基线（例如 >1500）→ 喇叭与麦克风都通；"
                  "两者接近 → 喇叭没响或麦克风没听到，可对着麦克风说话再验证");
}

/**
 * @brief 当前是否在放流式 PCM（TTS 朗读）。
 *
 * 给板载指示灯用：朗读时青色暗脉冲，一眼能看出"它正在说话"（屏幕暗着也行）。
 * 只读一个 volatile 标志，不加锁、不阻塞音频任务。
 */
bool audio_out_stream_busy(void) { return s_stream_active; }

/**
 * 自动关机前：关掉整套音频（功放、I2S TX/RX、codec）。
 *
 * 退出待机走整机重启，所以这里不需要可恢复：音频任务挂起、codec 关闭、
 * 功放使能拉高关断，之后 s_ready=false 让所有上行播放/录音入口直接丢弃。
 * 顺序上必须先于 WiFi/显示待机，且调用前先停掉 wake_word（它在读 RX）。
 */
void audio_out_suspend(void)
{
    if (!s_ready && s_task == NULL) {
        return;
    }
    audio_out_stream_reset();
    vTaskDelay(pdMS_TO_TICKS(50)); /* 给音频任务一拍清空流式环并 mute */
    if (s_task != NULL) {
        vTaskSuspend(s_task);
    }
    if (s_dev != NULL) {
        (void)esp_codec_dev_set_out_mute(s_dev, true);
        (void)esp_codec_dev_close(s_dev);
    }
    gpio_set_level(BSP_AUDIO_EN, 1); /* 高 = 功放关断 */
    s_ready = false;
    ESP_LOGI(TAG, "音频已关闭（关机前）：功放关断、I2S 停、codec 关闭");
}
