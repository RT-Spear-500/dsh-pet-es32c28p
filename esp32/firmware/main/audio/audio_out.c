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

#include "bsp/bsp_pins.h"
#include "bsp/bsp_touch.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "es8311_codec.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "audio/duck_sound.h"

static const char *TAG = "audio";

/* I2S 数据脚：**厂商三个示例（music/echo/ai_chat）一致为 DOUT=GPIO8、DIN=GPIO6**，
 * 而本仓库 early 版 hardware.md 记成了 DOUT=6 / DIN=8（互换了）。
 * 以厂商示例为准（同一块板子随附的 demo 一般已验证）。若实测没声音，先把这里换成 6 再试。 */
#define AUDIO_I2S_DOUT_GPIO 8
#define AUDIO_I2S_DIN_GPIO 6

#define AUDIO_SAMPLE_RATE 16000
#define AUDIO_CHANNELS 2
#define AUDIO_BYTES_PER_SAMPLE 2
#define AUDIO_TASK_STACK 4096
#define AUDIO_TASK_PRIO 4
#define AUDIO_TASK_CORE 0 /* 与解码/网络同核；LVGL 独占 Core 1 */
#define AUDIO_DEFAULT_VOLUME 70

/** 音效数据（单声道 s16）。src 指向 PSRAM（卡里读的）或 flash（内嵌兜底）。 */
typedef struct {
    const int16_t *pcm;
    size_t samples;
    bool from_card;
} sound_t;

static i2s_chan_handle_t s_tx;
static esp_codec_dev_handle_t s_dev;
static bool s_ready;

static sound_t s_snd[AUDIO_SND_COUNT];

/* 播放请求：s_gen 每变一次表示"有更新的音效要播"，正在播的立刻收尾。 */
static volatile uint32_t s_gen;
static uint32_t s_write_errors; /**< I2S 写入失败次数（诊断"没声音"用） */
static volatile int s_want = -1;
static TaskHandle_t s_task;
static int s_volume = AUDIO_DEFAULT_VOLUME;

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

/** 初始化 I2S TX 通道（16 kHz / 立体声 / 16 bit，主模式）。 */
static esp_err_t i2s_init(void)
{
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num = 4;
    chan_cfg.dma_frame_num = 256;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &s_tx, NULL), TAG, "i2s_new_channel 失败");

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(AUDIO_SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg =
            {
                .mclk = BSP_I2S_MCK,
                .bclk = BSP_I2S_BCLK,
                .ws = BSP_I2S_LRCK,
                .dout = AUDIO_I2S_DOUT_GPIO,
                .din = I2S_GPIO_UNUSED, /* 只播放，不用 RX */
                .invert_flags = {0},
            },
    };
    std_cfg.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_tx, &std_cfg), TAG, "i2s_channel_init_std_mode 失败");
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
        .rx_handle = NULL,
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
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC,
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
        .dev_type = ESP_CODEC_DEV_TYPE_OUT,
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
    esp_codec_dev_set_out_vol(s_dev, s_volume);
    esp_codec_dev_set_out_mute(s_dev, true); /* 空闲静音，出声前再解除（避免功放底噪） */
    return ESP_OK;
}

/**
 * @brief 播放一个音效到结束（或被打断）。
 *
 * 单声道 → 立体声在栈缓冲里转：每次 256 采样（1 KB 单声道 → 2 KB 立体声），
 * 16 kHz 下每块 16 ms，足够细的粒度来响应"打断"。
 */
static void play_one(const sound_t *s)
{
    enum { BLOCK = 256 };
    int16_t buf[BLOCK * AUDIO_CHANNELS];
    esp_codec_dev_set_out_mute(s_dev, false);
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
    esp_codec_dev_set_out_mute(s_dev, true);
}

static void audio_task(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        int which = s_want;
        s_want = -1;
        if (which < 0 || which >= AUDIO_SND_COUNT) {
            continue;
        }
        const sound_t *s = &s_snd[which];
        if (s->pcm != NULL && s->samples > 0) {
            play_one(s);
        }
    }
}

esp_err_t audio_out_init(void)
{
    /* 1) 先准备音源：卡上好，没卡用内嵌（内嵌一定存在） */
    const char *names[AUDIO_SND_COUNT] = {"/sdcard/sound/press.wav", "/sdcard/sound/release.wav"};
    const int16_t *fallback[AUDIO_SND_COUNT] = {duck_sound_press, duck_sound_release};
    const size_t fallback_n[AUDIO_SND_COUNT] = {sizeof(duck_sound_press) / sizeof(duck_sound_press[0]),
                                                sizeof(duck_sound_release) / sizeof(duck_sound_release[0])};
    for (int i = 0; i < AUDIO_SND_COUNT; i++) {
        size_t n = 0;
        const int16_t *pcm = load_wav_from_sd(names[i], &n);
        if (pcm != NULL) {
            s_snd[i] = (sound_t){.pcm = pcm, .samples = n, .from_card = true};
            ESP_LOGI(TAG, "音效来自 TF 卡：%s（%u 采样）", names[i], (unsigned)n);
        } else {
            s_snd[i] = (sound_t){.pcm = fallback[i], .samples = fallback_n[i], .from_card = false};
            ESP_LOGI(TAG, "音效用内嵌兜底：%s（%u 采样）", names[i], (unsigned)fallback_n[i]);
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
    if (xTaskCreatePinnedToCore(audio_task, "audio_out", AUDIO_TASK_STACK, NULL, AUDIO_TASK_PRIO, &s_task, AUDIO_TASK_CORE) !=
        pdPASS) {
        ESP_LOGW(TAG, "音频任务创建失败");
        return ESP_FAIL;
    }
    s_ready = true;
    ESP_LOGI(TAG, "音频就绪：%d Hz / 立体声 / 音量 %d（ES8311 @0x18）", AUDIO_SAMPLE_RATE, s_volume);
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
    /* 每次播放都记一行：这是"触摸 → 音频"链路唯一的旁证（用户报没声音时，
     * 有这行说明固件确实调到了播放，没有就是触摸回调没走到）。 */
    static const char *const kNames[AUDIO_SND_COUNT] = {"press", "release"};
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
    if (s_ready) {
        esp_codec_dev_set_out_vol(s_dev, s_volume);
    }
}