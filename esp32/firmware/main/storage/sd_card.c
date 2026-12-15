/**
 * @file sd_card.c
 * @brief TF 卡挂载（SDMMC 4-bit + FATFS），以及"没有卡检测引脚"下的软件热插拔轮询。
 *
 * 板的 TF 座没有 CD（Card Detect）引脚，热插拔只能靠调用方周期性地碰一下 SDMMC
 * 总线来判断卡在不在 —— 见 sd_card_poll_hotplug() 的头注释。
 */

#include "sd_card.h"

#include <dirent.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "assets/local_assets.h"
#include "assets/local_play.h"
#include "driver/sdmmc_host.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdmmc_cmd.h"

static const char *TAG = "sd";

#if CONFIG_IDF_TARGET_ESP32S3
/* ES3C28P 板载 TF 座：SDMMC 4-bit。与 LCD/I2C/I2S 的引脚完全不重叠。
 * 注意：这些不是芯片 IO_MUX 的默认 SD 引脚，走 GPIO matrix，
 * 所以总线频率压到 20 MHz（IO_MUX 直连才能上 40 MHz）。 */
#define SD_CLK_GPIO 38
#define SD_CMD_GPIO 40
#define SD_D0_GPIO 39
#define SD_D1_GPIO 41
#define SD_D2_GPIO 48
#define SD_D3_GPIO 47
#endif

#define SD_MOUNT_POINT "/sdcard"
/** 读取未对齐的 PSRAM 数据时复用的片内 DMA 暂存区。 */
#define SD_DMA_BUFFER_MAX_BYTES (8 * 512)
#define SD_DMA_BUFFER_MIN_BYTES 512

/* ── 热插拔轮询参数 ────────────────────────────────────────────────────────
 * 板子的 TF 座没有 CD 引脚（见 docs/hardware.md），所以"卡在不在"只能靠软件探。
 * 三个数字都是刻意选的：
 *   - 2000 ms：第 21 批从 5 s 提速到 2 s。插卡/拔卡后用户 2~4 s 内就能看到
 *     气泡与动画切换，不再"插了没反应"；节流仍然保留，避免被挪进每拍循环；
 *   - 连续 2 次失败才认定拔出：单次 I/O 抖动（电源/总线噪声）不能当拔卡；
 *     2 × 2 s ≈ 4 s 给出结论，比旧版 3 × 5 s ≈ 15 s 快得多；
 *   - 日志每 30 次轮询（≈1 分钟）重复提醒一次：UART 115200 下一行日志会阻塞
 *     几毫秒，24 fps 的本地播放对刷屏很敏感（见 docs/roadmap.md 技术债）。
 */
#define SD_POLL_INTERVAL_MS 2000
#define SD_PROBE_FAIL_LIMIT 2
#define SD_LOG_EVERY_N 30
/** 卡上资源包的路径：探活时就靠"随机偏移读 4 字节"强制一次真磁盘访问。 */
#define SD_ASSETS_PATH "/sdcard/assets.pack"
/** 未挂载时每试这么多次打一行重试日志（避免每 2 s 刷屏，又不能让人以为卡坏了）。 */
#define SD_MOUNT_LOG_EVERY 30

static bool s_mounted;
/** 最近一次探活是否成功：与 s_mounted 分开，拔卡但安全闸拒绝卸载时也要能报"读不到" */
static bool s_probe_ok = true;
static char s_info[64];
static sdmmc_card_t *s_card;
static void *s_dma_buffer;

static int64_t s_last_poll_us;   /**< 上次轮询时刻（0 = 还没轮询过） */
static uint8_t s_probe_fails;    /**< 连续探测失败次数（饱和在 SD_PROBE_FAIL_LIMIT） */
static uint16_t s_blocked_count; /**< 连续"卡读不到但不能/没能卸载"次数（只用于日志节流） */
static uint16_t s_mount_tries;   /**< 未挂载期间尝试挂载的次数（日志节流用） */

/**
 * SDMMC 不能直接 DMA 到本板的 PSRAM 帧缓冲。驱动若临时申请 DMA 缓冲，Wi-Fi/语音
 * 初始化后片内 DMA heap 可能已不足一个扇区，导致每帧读卡失败。启动挂载时先保留
 * 4 KiB 并交给 SDMMC host 复用；内存紧张时逐次减半，至少保留一个 512 B 扇区。
 */
static esp_err_t ensure_dma_buffer(void)
{
    if (s_dma_buffer != NULL) {
        return ESP_OK;
    }

    size_t bytes = SD_DMA_BUFFER_MAX_BYTES;
    while (bytes >= SD_DMA_BUFFER_MIN_BYTES) {
        s_dma_buffer = heap_caps_malloc(bytes, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (s_dma_buffer != NULL) {
            ESP_LOGI(TAG, "SDMMC 复用 DMA 缓冲：%u B", (unsigned)heap_caps_get_allocated_size(s_dma_buffer));
            return ESP_OK;
        }
        bytes /= 2;
    }

    ESP_LOGE(TAG, "无法预留 SDMMC DMA 缓冲（最少 %u B）", SD_DMA_BUFFER_MIN_BYTES);
    return ESP_ERR_NO_MEM;
}

static void release_dma_buffer(void)
{
    free(s_dma_buffer);
    s_dma_buffer = NULL;
}

/* 第 27 批：读盘错误诊断 + 快速重探。
 * 计数只需近似（诊断用），用 volatile 32 位整数即可；唯一需要原子性的是
 * s_recheck 标志——用 bool 的读改写，最坏丢一次请求，不影响正确性。 */
static volatile uint32_t s_io_ok_count;
static volatile uint32_t s_io_err_count;
static volatile uint32_t s_recheck_count;
static volatile bool s_recheck_pending;

/**
 * 挂载实现。
 *
 * @param quiet true 时失败日志节流：热插拔轮询期间"没插卡"是常态，每 2 s 打一行
 *              INFO 会把串口刷爆（也拖慢播放），所以只在第 1 次与每 ~1 分钟打一行。
 */
static esp_err_t mount_internal(bool quiet)
{
    if (s_mounted) {
        return ESP_OK;
    }

    esp_vfs_fat_sdmmc_mount_config_t mount_cfg = {
        /* 没插卡时不要自动格式化：卡上的动画数据比"能挂上"重要得多 */
        .format_if_mount_failed = false,
        .max_files = 4,
        .allocation_unit_size = 16 * 1024,
    };

    const esp_err_t dma_err = ensure_dma_buffer();
    if (dma_err != ESP_OK) {
        return dma_err;
    }

    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.max_freq_khz = 20000; /* GPIO matrix 走线，20 MHz 稳（40 MHz 才需要 IO_MUX 直连） */
    /* 8 个扇区（4 KiB）适配当前 JPEG 帧，并由上面预留的缓冲稳定复用。 */
    host.unaligned_multi_block_rw_max_chunk_size = SD_DMA_BUFFER_MAX_BYTES / 512;
    host.dma_aligned_buffer = s_dma_buffer;

    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 4;
#if CONFIG_IDF_TARGET_ESP32S3
    slot.clk = SD_CLK_GPIO;
    slot.cmd = SD_CMD_GPIO;
    slot.d0 = SD_D0_GPIO;
    slot.d1 = SD_D1_GPIO;
    slot.d2 = SD_D2_GPIO;
    slot.d3 = SD_D3_GPIO;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
#endif

    const esp_err_t err = esp_vfs_fat_sdmmc_mount(SD_MOUNT_POINT, &host, &slot, &mount_cfg, &s_card);
    if (err != ESP_OK) {
        release_dma_buffer();
        /* 没插卡是**正常状态**（板子可以只靠 flash），所以正常路径打 INFO 就够了；
         * 轮询路径（quiet）连 INFO 都不打，避免没插卡时每 5 s 一行。 */
        if (quiet) {
            s_mount_tries++;
            /* 热插拔等待期：每 ~1 分钟提醒一次，否则用户分不清"没插卡"和"程序没在试" */
            if (s_mount_tries == 1 || (s_mount_tries % SD_MOUNT_LOG_EVERY) == 0) {
                ESP_LOGI(TAG, "TF 卡未插/不可用（%s）：每 %d ms 自动重试（已试 %u 次）",
                         esp_err_to_name(err), SD_POLL_INTERVAL_MS, (unsigned)s_mount_tries);
            }
        } else {
            ESP_LOGI(TAG, "TF 卡不可用（%s）：本地动画回退到 flash 资源包", esp_err_to_name(err));
        }
        return err;
    }

    s_mounted = true;
    s_probe_ok = true;
    s_mount_tries = 0;
    const sdmmc_card_t *c = s_card;
    /* 容量 = 扇区数 × 扇区大小（不要拿 capacity 直接当字节数） */
    const double bytes = (double)c->csd.capacity * (double)c->csd.sector_size;
    snprintf(s_info, sizeof(s_info), "%s %.1f GB", c->cid.name[0] ? c->cid.name : "SD",
             bytes / (1024.0 * 1024.0 * 1024.0));
    ESP_LOGI(TAG, "TF 卡已挂载：%s（4-bit 20MHz，扇区 %u B）", s_info, (unsigned)c->csd.sector_size);
    return ESP_OK;
}

esp_err_t sd_card_mount(void) { return mount_internal(false); }

bool sd_card_mounted(void) { return s_mounted; }

bool sd_card_media_ok(void) { return s_mounted && s_probe_ok; }

const char *sd_card_info(void) { return s_info; }

/**
 * 资源包是不是正在用 TF 卡。
 *
 * **为什么用"资源来源"而不是 local_play_active() 当安全闸**：待机动画是无限循环，
 * local_play_active() 开机后几乎永远为 true —— 拿它做条件会让"已挂载 → 拔出"
 * 这条路径永远不触发。真正的危险是"有 FATFS 读在飞 / 有打开的 FILE*"：
 *   - local_assets 只在资源包来自 TF 卡时保持 s_fp 打开（也只有那时 local_play
 *     每一帧都在 fseek+fread）；
 *   - 资源包来自 flash 时播放器根本不碰 SD；
 *   - 音效在 audio_out_init 时就读进内存并关掉了文件句柄，运行时不再读卡。
 * 所以"来源是 sd"就是"卡正在被用"的准确判据（比 local_play_active() 严格得多）。
 */
static bool assets_is_on_sd(void) { return strcmp(local_assets_source(), "sd") == 0; }

/**
 * 轻量探活：卡还在不在。
 *
 * 两条路径，按"卡有没有可能正在被 FATFS 读"来选：
 *
 *  1. **资源包没在用卡**（来源是 flash / none）：运行时不存在任何 FATFS I/O，
 *     直接给卡发一条 CMD13（SEND_STATUS）问它在不在。这是**真总线访问**，
 *     不经过 FATFS 的扇区窗口缓存，拔卡一定探得出来；失败也只是返回错误码，
 *     不刷日志。
 *
 *  2. **资源包正在从卡上读**（来源是 sd）：必须走 FATFS —— VFS 的锁会把我们的
 *     opendir/readdir 和 local_play 的 fseek/fread 串起来；裸发 CMD13 会插进
 *     别人正在进行的多扇区传输，把总线搞乱。具体走 probe_pack_read()：对
 *     assets.pack 做一次随机偏移读 4 字节。
 *
 * 为什么不用 opendir/readdir：FATFS 会把根目录扇区缓存住，卡拔了目录项还能
 * 从缓存读出来，探活永远成功（第 20 批实测：用户拔卡后设备毫无反应）。随机
 * 偏移读几乎不可能命中 FATFS 的单窗口缓存，必然真读盘；卡不在时 fread 返回
 * 短读，稳定判失败。
 *
 * 另外**不能**用 stat("/sdcard") 探活：IDF 的 FATFS VFS 对"挂载点本身"做了特判
 * （vfs_fat_stat 看到 "/" 就直接返回"目录"、**不碰磁盘**），卡拔了也照样成功。
 * 也不能无条件探 assets.pack：卡上没放包是合法状态（回退 flash），会误判成拔卡；
 * 所以只有 resources 真在用卡（assets_is_on_sd()）时才走这条路径。
 */
static bool probe_pack_read(void)
{
    FILE *fp = fopen(SD_ASSETS_PATH, "rb");
    if (fp == NULL) {
        return false;
    }
    bool ok = false;
    if (fseek(fp, 0, SEEK_END) == 0) {
        const long size = ftell(fp);
        if (size > 0) {
            long off = (long)(esp_random() % (uint32_t)size);
            if (off > size - 4) {
                off = size - 4;
            }
            if (fseek(fp, off, SEEK_SET) == 0) {
                uint8_t probe[4];
                ok = (fread(probe, 1, sizeof(probe), fp) == sizeof(probe));
            }
        }
    }
    fclose(fp);
    return ok;
}

static bool probe_card(void)
{
    /* 单次探活里再重试一次：一次 CRC/超时在廉价卡 + GPIO matrix 走线上并不罕见，
     * 但"连续 2 次探活都失败"（≈4 s，每次内部 2 次尝试）才判定拔出，避免误报。 */
    for (int attempt = 0; attempt < 2; attempt++) {
        bool ok;
        if (!assets_is_on_sd()) {
            /* 资源包来自 flash：运行时没有 FATFS I/O，直接发 CMD13 问卡在不在。 */
            ok = (sdmmc_get_status(s_card) == ESP_OK);
        } else {
            ok = probe_pack_read();
        }
        if (ok) {
            return true;
        }
        if (attempt == 0) {
            vTaskDelay(pdMS_TO_TICKS(5));
        }
    }
    return false;
}

void sd_card_poll_hotplug(void)
{
    /* 读盘错误触发的"立即重探"：跳过本次节流，让应用层在 ~1 拍内就知道卡还在不在。
     * 只在真的有错误时才发生，所以不会把 2 s 一次的预算打穿。 */
    const bool force = s_recheck_pending;
    if (force) {
        s_recheck_pending = false;
        s_recheck_count++;
        s_last_poll_us = 0;
    }

    const int64_t now_us = esp_timer_get_time();

    /* 函数级节流（头文件里说明了为什么双保险）。首次调用只记时刻就返回：
     * app_main 启动时已经 sd_card_mount() 过一次，这里没必要立刻再试。 */
    if (!force && s_last_poll_us != 0 && now_us - s_last_poll_us < (int64_t)SD_POLL_INTERVAL_MS * 1000) {
        return;
    }
    /* 首次调用只记时刻就返回（开机已经挂载过一次）；force 时不能走这条捷径，
     * 否则"读失败 → 立即重探"会被当成开机首探吞掉。 */
    if (force) {
        s_last_poll_us = now_us;
    } else {
        const bool first_call = (s_last_poll_us == 0);
        s_last_poll_us = now_us;
        if (first_call) {
            return;
        }
    }

    /* ── 未挂载：每 5 s 试一次，等卡插回来 ── */
    if (!s_mounted) {
        if (mount_internal(true) == ESP_OK) {
            ESP_LOGI(TAG, "TF 卡重新插入并挂载：%s（本地资源包仍是启动时装载的那套，换包请重启）", s_info);
            s_probe_fails = 0;
            s_blocked_count = 0;
        }
        return;
    }

    /* ── 已挂载：探活 ── */
    if (probe_card()) {
        if (s_probe_fails > 0) {
            ESP_LOGI(TAG, "TF 卡探测恢复正常（之前连续失败 %u 次，不卸载）", (unsigned)s_probe_fails);
        }
        s_probe_fails = 0;
        s_blocked_count = 0;
        s_probe_ok = true;
        return;
    }

    if (s_probe_fails < SD_PROBE_FAIL_LIMIT) {
        s_probe_fails++;
    }
    if (s_probe_fails < SD_PROBE_FAIL_LIMIT) {
        return; /* 还没到阈值：一次 I/O 失败不能当拔卡 */
    }

    s_probe_ok = false;
    /* 连续 K 次读不到 = 卡被拔出（或卡已彻底坏掉）。 */
    if (s_blocked_count < UINT16_MAX) {
        s_blocked_count++;
    }
    if (s_blocked_count == 1) {
        ESP_LOGW(TAG, "TF 卡疑似被拔出：连续 %d 次探测失败（每 %d ms 一次）", SD_PROBE_FAIL_LIMIT,
                 SD_POLL_INTERVAL_MS);
    }

    /* 安全闸：资源包正在从卡上读 → 宁可继续失败日志，也不拆文件系统。
     * 拆了会留下悬空的 FILE*（local_assets 的 s_fp），播放任务下一帧就踩空。
     * （任务书要求"卸载前 local_play_active()==false"，这里用更严格的判据：
     *  待机循环让 local_play_active() 几乎永远为 true，按它判断等于永不卸载；
     *  "来源是 sd"同时覆盖了"播放器在读卡"和"FILE* 还没关"两件事。） */
    if (assets_is_on_sd()) {
        if (s_blocked_count == 1 || (s_blocked_count % SD_LOG_EVERY_N) == 0) {
            ESP_LOGW(TAG, "本地资源包正在用 TF 卡（source=sd，播放中=%d）：不卸载；读失败只是跳帧，重启后恢复",
                     (int)local_play_active());
        }
        return;
    }

    /* 到这里卸载是安全的：资源包来自 flash（或没有资源包），运行时只有 local_assets
     * 会碰 SD，而它现在没有打开的文件（音效早已读进内存）。 */
    const esp_err_t err = esp_vfs_fat_sdcard_unmount(SD_MOUNT_POINT, s_card);
    /* 不管卸载成功与否都按"已拔出"处理：卡确实读不到了，继续标记已挂载只会让
     * 后面每次 I/O 都报错。卸载失败时 VFS 可能残留注册，重挂会一直 INVALID_STATE
     * —— 那种情况需要重启，日志里说清楚。 */
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "卸载 FATFS 失败（%s）：按已拔出处理，重挂可能失败，必要时重启设备", esp_err_to_name(err));
    } else {
        release_dma_buffer();
    }
    s_mounted = false;
    s_probe_ok = false;
    s_card = NULL;
    s_info[0] = '\0';
    s_probe_fails = 0;
    s_blocked_count = 0;
    s_mount_tries = 0;
    if (err == ESP_OK) {
        /* 立刻再探一次：用户换卡往往是"拔旧卡、插新卡"几秒内完成，
         * 等 5 s 轮询再挂会让"换卡后不用重启"看起来像是没生效。 */
        s_last_poll_us = 0;
        if (mount_internal(true) == ESP_OK) {
            ESP_LOGI(TAG, "TF 卡已拔出：旧 FATFS 已卸载；检测到新卡并已重挂：%s"
                          "（应用层会在下一次状态投影里重扫资源包）",
                     s_info);
            s_probe_fails = 0;
            s_blocked_count = 0;
            s_probe_ok = true;
        } else {
            ESP_LOGI(TAG, "TF 卡已拔出：FATFS 已卸载（本地资源包来自 flash，播放不受影响）；插回来自动重挂");
        }
    }
}

esp_err_t sd_card_unmount(void)
{
    if (!s_mounted) {
        return ESP_OK;
    }
    const esp_err_t err = esp_vfs_fat_sdcard_unmount(SD_MOUNT_POINT, s_card);
    if (err == ESP_OK) {
        release_dma_buffer();
    }
    s_mounted = false;
    s_probe_ok = false;
    s_card = NULL;
    s_info[0] = '\0';
    s_probe_fails = 0;
    s_blocked_count = 0;
    s_mount_tries = 0;
    s_last_poll_us = 0;
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "FATFS 已卸载（关机 / 卡读不到后重挂）");
    } else {
        ESP_LOGW(TAG, "FATFS 卸载返回 %s（关机流程继续）", esp_err_to_name(err));
    }
    return err;
}

/*────────────────────────────────────────────────────────────────────────────
 * 第 27 批：读盘错误诊断 / 快速重探 / 压力读测试
 *──────────────────────────────────────────────────────────────────────────*/

void sd_card_note_io_error(void)
{
    s_io_err_count++;
    s_recheck_pending = true; /* 读失败 → 下一拍立刻探活，别等满 2 s */
}

void sd_card_note_io_ok(void) { s_io_ok_count++; }

void sd_card_request_recheck(void) { s_recheck_pending = true; }

void sd_card_get_io_stats(uint32_t *ok, uint32_t *err, uint32_t *rechecks)
{
    if (ok != NULL) {
        *ok = s_io_ok_count;
    }
    if (err != NULL) {
        *err = s_io_err_count;
    }
    if (rechecks != NULL) {
        *rechecks = s_recheck_count;
    }
}

esp_err_t sd_card_io_test(uint32_t chunks, uint32_t chunk_bytes, sd_card_io_test_t *out)
{
    if (out == NULL || chunks == 0 || chunk_bytes == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    if (!s_mounted) {
        return ESP_ERR_INVALID_STATE;
    }
    if (chunks > 2000) {
        chunks = 2000;
    }
    if (chunk_bytes < 512) {
        chunk_bytes = 512;
    }
    if (chunk_bytes > 32768) {
        chunk_bytes = 32768;
    }

    FILE *fp = fopen(SD_ASSETS_PATH, "rb");
    if (fp == NULL) {
        return ESP_ERR_NOT_FOUND;
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return ESP_FAIL;
    }
    const long size = ftell(fp);
    if (size <= (long)chunk_bytes + 512) {
        fclose(fp);
        return ESP_ERR_INVALID_SIZE;
    }

    uint8_t *buf = heap_caps_malloc(chunk_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        buf = malloc(chunk_bytes);
    }
    if (buf == NULL) {
        fclose(fp);
        return ESP_ERR_NO_MEM;
    }

    const int64_t t_all = esp_timer_get_time();
    for (uint32_t i = 0; i < chunks; i++) {
        const long span = size - (long)chunk_bytes;
        long off = (long)(esp_random() % (uint32_t)span);
        off &= ~511L; /* 扇区对齐：避免把"跨扇区"的额外成本算进随机读 */
        const int64_t t0 = esp_timer_get_time();
        const bool ok = (fseek(fp, off, SEEK_SET) == 0) && (fread(buf, 1, chunk_bytes, fp) == chunk_bytes);
        const uint32_t ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
        if (ms > out->max_ms) {
            out->max_ms = ms;
        }
        out->chunks++;
        if (ok) {
            out->ok++;
            sd_card_note_io_ok();
        } else {
            out->err++;
            sd_card_note_io_error();
            ESP_LOGW(TAG, "压力读失败：off=%ld len=%" PRIu32 "（第 %" PRIu32 " 块）", off, chunk_bytes, i + 1);
        }
    }
    out->total_ms = (uint32_t)((esp_timer_get_time() - t_all) / 1000);
    free(buf);
    fclose(fp);
    return ESP_OK;
}
