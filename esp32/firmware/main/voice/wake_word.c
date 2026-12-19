/**
 * @file wake_word.c
 * @brief 唤醒词监听：MultiNet（mn5q8_cn）+ TF 卡模型 + 运行时命令词。
 *
 * 为什么是 MultiNet 而不是 WakeNet：
 *   ESP-SR 的 WakeNet 只认官方训练好的固定唤醒词（你好小智/小爱同学…），没有
 *   「你好鲸鲸」。MultiNet 是命令词识别，支持**运行时**用拼音添加自定义命令词
 *   （esp_mn_commands_add/update），不用训练、不用改模型，代价是常驻 CPU 更高
 *   （约 11 ms / 32 ms 帧）而且本质是"命令词"不是专用唤醒词（误唤醒要实测）。
 *
 * 模型为什么放 TF 卡：
 *   mn5q8_cn 模型 2.2 MB，flash 里塞不下（app 分区只剩 ~600 KB）；卡上已有
 *   assets.pack，再放一个 /srmodels 目录不占 flash 分区、不改分区表。
 *
 * 与按住说话共用 I2S RX：
 *   本任务空闲时常开 RX 读 PCM；一旦要录音（PTT 或唤醒后自动录），由录音侧
 *   wake_word_pause() + wake_word_park_wait() 让本任务关掉 RX 再开录；
 *   录完 wake_word_resume() 再由本任务重新打开。两边不会同时 read 同一个 DMA。
 */

#include "voice/wake_word.h"

#include <string.h>

#include "audio/audio_out.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mn_iface.h"
#include "esp_mn_models.h"
#include "esp_mn_speech_commands.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "model_path.h"
#include "storage/sd_card.h"

static const char *TAG = "wake";

/** 模型根目录：/sdcard/srmodels/<model_name>/（每个子目录里有 _MODEL_INFO_）。 */
#define WAKE_MODEL_BASE "/sdcard/srmodels"
/** 命令词 id（只有一条命令，id 固定 1）。 */
#define WAKE_CMD_ID 1
#define WAKE_TASK_STACK 10240
#define WAKE_TASK_PRIO 6
#define WAKE_TASK_CORE 1 /**< LVGL 同核运行，给 CPU0 的 JPEG 解码留出连续时间。 */
/** MultiNet 单次识别超时（ms）：超时后重新 clean 再等下一句。 */
#define WAKE_MN_TIMEOUT_MS 6000
/** 录音共享环：1 s @16 kHz。唤醒任务唯一持有 I2S，录音时从这里取，避免开关 RX 导致电平异常。 */
#define WAKE_RING_SAMPLES 16384

/** 模型名（与 Kconfig 的 CONFIG_SR_MN_CN_MULTINET5_RECOGNITION_QUANT8 对应）。 */
static char s_model_name[] = "mn5q8_cn";

/** 命令词（拼音；同一 id 多条=同义说法）。「鲸鲸」两音节容易和近音词混，
 *  主说法用四音节的「你好鲸鲸」，短的只作为补充。 */
static const char *const kPhrases[] = {
    "ni hao jing jing",
};

static esp_mn_iface_t *s_iface;
static model_iface_data_t *s_model;
static int16_t *s_pcm;
static int s_chunk_samples;
static TaskHandle_t s_task;

static volatile bool s_ready;    /**< 模型加载完成、可开始监听 */
static volatile bool s_pause_req; /**< 请求让出麦克风 */
static volatile bool s_parked;    /**< 已让出：RX 关着、不在 read */
static volatile bool s_rx_open;   /**< 本模块当前持有 RX */
static volatile bool s_stop_req;  /**< 时钟待机：永久停止监听并释放 RX */
static volatile bool s_stopped;   /**< 监听任务已退出 */
static volatile bool s_clean_req; /**< 录音结束：请求 wake 任务 clean 模型（串行访问 MultiNet） */
static volatile uint32_t s_hits;
/** 待交给 LVGL 任务的命中事件（-1 = 没有）。 */
static volatile int32_t s_evt_cmd = -1;
static volatile int32_t s_evt_prob;

static int16_t *s_ring;
static uint32_t s_ring_rd;
static uint32_t s_ring_wr;
static uint32_t s_ring_cnt;
static uint32_t s_ring_drop;
static portMUX_TYPE s_ring_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool s_capture;

static void ring_push(const int16_t *pcm, int n)
{
    if (s_ring == NULL) {
        return;
    }
    taskENTER_CRITICAL(&s_ring_mux);
    for (int i = 0; i < n; i++) {
        if (s_ring_cnt >= WAKE_RING_SAMPLES) {
            s_ring_drop++;
            break;
        }
        s_ring[s_ring_wr] = pcm[i];
        s_ring_wr = (s_ring_wr + 1) % WAKE_RING_SAMPLES;
        s_ring_cnt++;
    }
    taskEXIT_CRITICAL(&s_ring_mux);
}

void wake_word_capture_begin(void)
{
    if (!s_ready || s_ring == NULL) {
        return;
    }
    taskENTER_CRITICAL(&s_ring_mux);
    s_ring_rd = 0;
    s_ring_wr = 0;
    s_ring_cnt = 0;
    s_ring_drop = 0;
    taskEXIT_CRITICAL(&s_ring_mux);
    s_capture = true;
    s_pause_req = false; /* 命中后暂停等主任务处理；一开始录音就恢复读 RX */
    s_clean_req = false;
}

void wake_word_capture_end(void)
{
    s_capture = false;
    /* 不在这里碰 MultiNet：detect/clean 必须都在 wake 任务里串行执行。
     * wake 任务看到 s_clean_req 后会自己 clean，再继续监听。 */
    s_clean_req = true;
    s_pause_req = false;
}

int wake_word_capture_read(int16_t *out, int samples, uint32_t timeout_ms)
{
    if (!s_capture || out == NULL || samples <= 0) {
        return 0;
    }
    const TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(timeout_ms);
    int got = 0;
    for (;;) {
        taskENTER_CRITICAL(&s_ring_mux);
        const int avail = (int)s_ring_cnt;
        const int take = (samples - got < avail) ? (samples - got) : avail;
        for (int i = 0; i < take; i++) {
            out[got + i] = s_ring[s_ring_rd];
            s_ring_rd = (s_ring_rd + 1) % WAKE_RING_SAMPLES;
            s_ring_cnt--;
        }
        taskEXIT_CRITICAL(&s_ring_mux);
        got += take;
        if (got >= samples) {
            return got;
        }
        if (xTaskGetTickCount() >= deadline) {
            return got;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
}

static void wake_park(void)
{
    /* 只标记"让出"，**不关 I2S RX**。实测 i2s_channel_disable/enable 来回切之后，
     * 录音电平会掉到极小（RMS 0.6%、偶发满幅尖峰，用户反馈"录音一直很小"）。
     * 现在录音也从本任务的共享环取 PCM，RX 索性从开机就常开，谁也不去关它。 */
    s_parked = true;
}

static esp_err_t wake_setup(void)
{
    if (!sd_card_mounted()) {
        ESP_LOGW(TAG, "TF 卡未挂载：唤醒词不可用（按住说话照常）");
        return ESP_ERR_INVALID_STATE;
    }
    if (!audio_in_ready()) {
        ESP_LOGW(TAG, "麦克风不可用：唤醒词关闭");
        return ESP_ERR_INVALID_STATE;
    }

    srmodel_list_t *models = esp_srmodel_init(WAKE_MODEL_BASE);
    if (models == NULL || models->num == 0) {
        ESP_LOGW(TAG, "卡上没有模型（%s）：唤醒词关闭（按住说话照常）", WAKE_MODEL_BASE);
        return ESP_ERR_NOT_FOUND;
    }
    if (esp_srmodel_exists(models, s_model_name) < 0) {
        ESP_LOGW(TAG, "模型列表里没有 %s：唤醒词关闭", s_model_name);
        return ESP_ERR_NOT_FOUND;
    }

    ESP_LOGI(TAG, "内部 RAM 空闲：加载前 %u B（PSRAM %u B）",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    s_iface = esp_mn_handle_from_name(s_model_name);
    if (s_iface == NULL) {
        ESP_LOGW(TAG, "MultiNet 句柄创建失败（%s）", s_model_name);
        return ESP_ERR_NOT_SUPPORTED;
    }
    s_model = s_iface->create(s_model_name, WAKE_MN_TIMEOUT_MS);
    if (s_model == NULL) {
        ESP_LOGW(TAG, "模型加载失败（PSRAM 不足？）：唤醒词关闭");
        return ESP_ERR_NO_MEM;
    }

    esp_mn_commands_alloc(s_iface, s_model);
    (void)esp_mn_commands_clear();
    int added = 0;
    for (size_t i = 0; i < sizeof(kPhrases) / sizeof(kPhrases[0]); i++) {
        if (s_iface->check_speech_command && !s_iface->check_speech_command(s_model, kPhrases[i])) {
            ESP_LOGW(TAG, "命令词无法解析，跳过：%s", kPhrases[i]);
            continue;
        }
        if (esp_mn_commands_add(WAKE_CMD_ID, kPhrases[i]) == ESP_OK) {
            added++;
        } else {
            ESP_LOGW(TAG, "命令词添加失败：%s", kPhrases[i]);
        }
    }
    if (added == 0) {
        ESP_LOGW(TAG, "没有可用命令词：唤醒词关闭");
        return ESP_ERR_INVALID_STATE;
    }
    esp_mn_error_t *err = esp_mn_commands_update();
    ESP_LOGI(TAG, "内部 RAM 空闲：命令表更新后 %u B（PSRAM %u B）",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    if (err != NULL && err->num > 0) {
        ESP_LOGW(TAG, "有 %d 条命令词没能进入语言模型（第一条：%s）", err->num,
                 (err->phrases != NULL && err->phrases[0] != NULL && err->phrases[0]->string != NULL)
                     ? err->phrases[0]->string
                     : "?");
    }

    ESP_LOGI(TAG, "内部 RAM 空闲：模型创建后 %u B（PSRAM %u B）",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    s_chunk_samples = s_iface->get_samp_chunksize(s_model);
    if (s_chunk_samples <= 0) {
        ESP_LOGW(TAG, "模型帧大小异常（%d）", s_chunk_samples);
        return ESP_ERR_INVALID_STATE;
    }
    s_pcm = heap_caps_malloc((size_t)s_chunk_samples * sizeof(int16_t),
                             MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (s_pcm == NULL) {
        ESP_LOGW(TAG, "PCM 缓冲分配失败（%d 样本）", s_chunk_samples);
        return ESP_ERR_NO_MEM;
    }
    s_ring = heap_caps_malloc((size_t)WAKE_RING_SAMPLES * sizeof(int16_t),
                              MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_ring == NULL) {
        ESP_LOGW(TAG, "录音共享环分配失败（%d KB PSRAM）：唤醒词关闭",
                 (int)(WAKE_RING_SAMPLES * sizeof(int16_t) / 1024));
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "唤醒词就绪：模型 %s，%d 样本/帧（%d Hz），命令词 %d 条，"
                  "等待「你好鲸鲸」…（参数：%d ms 超时，CPU 常驻 ~11ms/32ms 帧）",
             s_model_name, s_chunk_samples, s_iface->get_samp_rate(s_model), added,
             WAKE_MN_TIMEOUT_MS);
    return ESP_OK;
}

static void wake_task(void *arg)
{
    (void)arg;
    if (wake_setup() != ESP_OK) {
        s_stopped = true;
        vTaskDelete(NULL);
        return;
    }
    s_parked = true;
    s_ready = true;

    for (;;) {
        if (s_stop_req) {
            break;
        }
        if (!s_rx_open) {
            if (!audio_in_start()) {
                vTaskDelay(pdMS_TO_TICKS(500));
                continue;
            }
            s_rx_open = true;
        }
        /* 读一帧 PCM。audio_in_read 是阻塞读（凑够样本才返回），这里按模型的
         * chunk 大小读，正好一帧喂一次 detect。 */
        const int got = audio_in_read(s_pcm, s_chunk_samples);
        if (s_stop_req) {
            break;
        }
        /* 录音期间：同一份 PCM 塞进共享环给 voice_task，跳过识别（避免把用户的
         * 命令词再当唤醒词）。这样录音和监听走同一条 I2S 通路，电平保持一致。 */
        if (got > 0 && s_capture) {
            ring_push(s_pcm, got);
            continue;
        }
        if (s_clean_req) {
            /* 录音刚结束：由本任务（唯一碰 MultiNet 的上下文）clean 一次，丢弃
             * 录音期间残留的识别状态。放在 voice_task 里 clean 会和这里的
             * detect 并发写同一个模型，轻则漏唤醒，重则识别状态错乱。 */
            s_clean_req = false;
            s_iface->clean(s_model);
        }
        if (s_pause_req) {
            /* 让出期间继续读、直接丢掉：RX 常开才能保持录音电平正常，
             * 同时把 DMA 里的旧帧排空，恢复监听时不会吃到几十毫秒前的音频。 */
            wake_park();
            continue;
        }
        s_parked = false;
        if (got != s_chunk_samples) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        const esp_mn_state_t st = s_iface->detect(s_model, s_pcm);
        if (st != ESP_MN_STATE_DETECTED) {
            continue;
        }
        esp_mn_results_t *res = s_iface->get_results(s_model);
        if (res != NULL && res->num > 0) {
            s_hits++;
            s_evt_cmd = res->command_id[0];
            s_evt_prob = (int32_t)(res->prob[0] * 1000.0f);
            ESP_LOGI(TAG, "唤醒命中：cmd=%d prob=%d.%03d（第 %u 次）「%s」",
                     (int)res->command_id[0], (int)s_evt_prob / 1000, (int)s_evt_prob % 1000,
                     (unsigned)s_hits, res->string);
        }
        s_iface->clean(s_model);
        /* 命中后先让出麦克风：主任务处理期间（提示音/开录音）不能被本任务抢读。 */
        s_pause_req = true;
        wake_park();
    }
    if (s_rx_open) {
        audio_in_stop();
        s_rx_open = false;
    }
    s_ready = false;
    s_stopped = true;
    vTaskDelete(NULL);
}

esp_err_t wake_word_init(void)
{
    if (s_task != NULL) {
        return ESP_OK;
    }
    /* 栈放 PSRAM：唤醒任务 10 KB + 串口任务 8 KB 全放内部 RAM 会把 WiFi 的
     * rx buffer 挤掉（实测 WiFi 初始化 "malloc buffer fail"，只拿到 7/16 个）。
     * 任务栈放 PSRAM 只是略慢，不影响识别。 */
    if (xTaskCreatePinnedToCoreWithCaps(wake_task, "wake", WAKE_TASK_STACK, NULL, WAKE_TASK_PRIO,
                                        &s_task, WAKE_TASK_CORE,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        s_task = NULL;
        ESP_LOGW(TAG, "唤醒任务创建失败");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

bool wake_word_is_ready(void)
{
    return s_ready;
}

void wake_word_pause(void)
{
    s_pause_req = true;
}

void wake_word_park_wait(uint32_t timeout_ms)
{
    if (!s_ready) {
        return; /* 模型没起来（没卡/没模型）：麦克风本来就是我们独占的，不用等 */
    }
    s_pause_req = true;
    const TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(timeout_ms);
    while (!s_parked && xTaskGetTickCount() < deadline) {
        vTaskDelay(pdMS_TO_TICKS(5));
    }
}

void wake_word_resume(void)
{
    s_pause_req = false;
}

void wake_word_shutdown(void)
{
    if (s_task == NULL) {
        return;
    }
    s_stop_req = true;
    s_pause_req = true;
    const TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(2000);
    while (!s_stopped && xTaskGetTickCount() < deadline) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (s_stopped) {
        ESP_LOGI(TAG, "唤醒监听已停止（时钟待机：麦克风 RX 已关）");
    } else {
        ESP_LOGW(TAG, "唤醒监听未在 2 s 内退出（时钟待机继续，下一步会关 I2S）");
    }
}

bool wake_word_take_event(int32_t *command_id, int32_t *prob_milli)
{
    if (s_evt_cmd < 0) {
        return false;
    }
    if (command_id != NULL) {
        *command_id = s_evt_cmd;
    }
    if (prob_milli != NULL) {
        *prob_milli = s_evt_prob;
    }
    s_evt_cmd = -1;
    return true;
}

void wake_word_debug_simulate(void)
{
    s_evt_cmd = WAKE_CMD_ID;
    s_evt_prob = 1000;
    s_pause_req = true;
    ESP_LOGI(TAG, "调试：模拟唤醒命中（cmd=%d）", WAKE_CMD_ID);
}

uint32_t wake_word_hits(void)
{
    return s_hits;
}
