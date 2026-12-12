/**
 * @file local_assets.c
 * @brief 本地动画资源包读取：**TF 卡优先，flash 兜底**。
 *
 * 两个数据源的格式完全相同（见 pack-assets.mjs），只是分辨率/动画数量不同：
 *   - TF 卡：140 宽全量 115 个动画（约 200 MB），换素材拷文件即可；
 *   - flash：100 宽 15 个热点动画（约 11 MB），没插卡也能玩。
 *
 * 上层（local_play / net_link）只看到 `local_anim_t`，不关心数据来自哪里 ——
 * 这样"卡上更高清""没卡就降级"完全是透明行为。
 */

#include "local_assets.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "storage/sd_card.h"

static const char *TAG = "assets";

#define PACK_MAGIC 0x4b505344u /* 'DSPK' 小端 */
#define PACK_VERSION 3         /* v3：+ 每动画锚点（修角色忽大忽小/随机偏移） */
#define PACK_HEADER_BYTES 32
#define PACK_ANIM_ENTRY_BYTES 80
#define PACK_FRAME_ENTRY_BYTES 16
#define PACK_MAX_ANIMS 256
#define PACK_SD_PATH "/sdcard/assets.pack"

/** 帧表条目：包内绝对偏移 + 长度。 */
typedef struct {
    uint32_t color_off;
    uint32_t color_len;
    uint32_t mask_off;
    uint32_t mask_len;
} frame_entry_t;

/** 索引里的每个动画：元信息 + 帧表位置。 */
typedef struct {
    local_anim_t meta;
    uint32_t frame_table_off;
} anim_entry_t;

/** 数据来源。 */
typedef enum {
    SRC_NONE = 0,
    SRC_FLASH,
    SRC_SD,
} src_t;

static src_t s_src;
static const esp_partition_t *s_part;
static FILE *s_fp;
/** 调试注入：剩余"强制读失败"次数（见 local_assets_debug_fail_reads）。 */
static volatile uint32_t s_debug_fail_reads;
static anim_entry_t s_anims[PACK_MAX_ANIMS];
static int s_count;
static uint32_t s_pack_bytes;
static char s_desc[80];

/* 版本校验结果：init 读 header 时记下来，给 main 的启动提示用。
 * 为什么不在查询函数里重读 header：那要再碰一次分区/文件，启动路径上没必要；
 * 而且 init 之后 s_fp 可能还开着，重读会把播放器的读偏移搅乱。 */
static bool s_version_seen;     /**< init 过程中见过版本不符 */
static uint16_t s_seen_version; /**< 看到的那个不符版本号（SD 与 flash 都有时取后一个） */

/** 当前已读帧表的动画（同一时间只有一个在播） */
static const local_anim_t *s_prepared;
static frame_entry_t *s_frame_table;
static uint16_t s_frame_table_frames;

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }

static uint16_t rd16u(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/**
 * 从 SD 读一段包内数据（带重试 + 诊断计数，第 27 批）。
 *
 * 为什么要重试：SDMMC 走 GPIO matrix（不是 IO_MUX 直连）上到 20 MHz，偶发 CRC/超时
 * 在廉价卡上很常见 —— 一次失败就放弃会让播放器卡在同一帧（用户看到的"动作突然停顿"）。
 * 重试 2 次（共 3 次尝试）通常就能过去；三次都失败才认为是真的坏块/卡掉线。
 *
 * 每次失败都会 `sd_card_note_io_error()`：主循环据此在下一拍立即探活，不用等满 2 s。
 */
static esp_err_t pack_read_sd(uint32_t off, void *buf, size_t len)
{
    /* 调试注入（第 27 批）：串口 sdfail 命令让读失败，用来验证熔断/自愈路径。 */
    if (s_debug_fail_reads > 0) {
        s_debug_fail_reads--;
        sd_card_note_io_error();
        if (s_debug_fail_reads == 0) {
            ESP_LOGW(TAG, "调试注入：读盘失败次数已用完（本次 off=%" PRIu32 "）", off);
        }
        return ESP_FAIL;
    }

    /* 诊断日志节流：24 fps 下坏块会每帧失败，不能刷屏（UART 会拖慢渲染）。 */
    static uint32_t retry_ok_logged;
    static uint32_t fail_logged;

    for (int attempt = 0; attempt < 3; attempt++) {
        if (s_fp != NULL && fseek(s_fp, (long)off, SEEK_SET) == 0 && fread(buf, 1, len, s_fp) == len) {
            sd_card_note_io_ok();
            if (attempt > 0 && retry_ok_logged < 10) {
                retry_ok_logged++;
                ESP_LOGW(TAG, "SD 读重试成功（off=%" PRIu32 " len=%u，第 %d 次尝试）", off, (unsigned)len,
                         attempt + 1);
            }
            return ESP_OK;
        }
        sd_card_note_io_error();
        if (attempt < 2) {
            vTaskDelay(pdMS_TO_TICKS(2));
        }
    }

    fail_logged++;
    if (fail_logged <= 5 || (fail_logged % 50) == 0) {
        ESP_LOGW(TAG, "SD 读失败（off=%" PRIu32 " len=%u，累计 %" PRIu32 " 次）", off, (unsigned)len, fail_logged);
    }
    return ESP_FAIL;
}

/**
 * 从当前数据源读一段包内数据。
 * @param off 包内绝对偏移
 */
static esp_err_t pack_read(uint32_t off, void *buf, size_t len)
{
    if (s_src == SRC_FLASH) {
        return esp_partition_read(s_part, off, buf, len);
    }
    if (s_src == SRC_SD) {
        return pack_read_sd(off, buf, len);
    }
    return ESP_ERR_INVALID_STATE;
}

/** 读头部 + 动画索引 + 分配帧表缓存（两个数据源共用的装载流程）。 */
static esp_err_t load_pack(void)
{
    uint8_t hdr[PACK_HEADER_BYTES];
    esp_err_t err = pack_read(0, hdr, sizeof(hdr));
    if (err != ESP_OK) {
        return err;
    }
    const uint32_t magic = rd32(hdr + 0);
    const uint16_t version = rd16(hdr + 4);
    const int count = rd16(hdr + 6);
    if (magic != PACK_MAGIC) {
        ESP_LOGW(TAG, "没有资源包（magic=0x%08" PRIx32 "）", magic);
        return ESP_ERR_INVALID_STATE;
    }
    if (version != PACK_VERSION) {
        ESP_LOGE(TAG, "资源包版本 %u 与固件期望 %u 不符（重新打包并烧写/拷贝）", version, PACK_VERSION);
        /* 记下来：最终可能因为"另一个源压根没有包"而返回 ESP_ERR_NOT_FOUND，
         * main 只能靠这个把"版本旧了"和"根本没资源"区分开（否则用户看不到提示）。 */
        s_version_seen = true;
        s_seen_version = version;
        return ESP_ERR_INVALID_VERSION;
    }
    if (count <= 0 || count > PACK_MAX_ANIMS) {
        ESP_LOGE(TAG, "资源包动画数异常：%d", count);
        return ESP_ERR_INVALID_SIZE;
    }
    s_pack_bytes = rd32(hdr + 8);

    const size_t index_bytes = (size_t)count * PACK_ANIM_ENTRY_BYTES;
    uint8_t *index = heap_caps_malloc(index_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (index == NULL) {
        ESP_LOGE(TAG, "索引分配失败（%u 字节）", (unsigned)index_bytes);
        return ESP_ERR_NO_MEM;
    }
    err = pack_read(PACK_HEADER_BYTES, index, index_bytes);
    if (err != ESP_OK) {
        free(index);
        ESP_LOGE(TAG, "读索引失败：%s", esp_err_to_name(err));
        return err;
    }

    uint16_t max_frames = 0;
    for (int i = 0; i < count; i++) {
        const uint8_t *e = index + (size_t)i * PACK_ANIM_ENTRY_BYTES;
        anim_entry_t *a = &s_anims[i];
        memset(a, 0, sizeof(*a));
        memcpy(a->meta.name, e, sizeof(a->meta.name) - 1);
        a->meta.frames = rd16(e + 48);
        a->meta.fps = e[50];
        a->meta.loop = (e[51] & 0x01) != 0;
        a->meta.width = rd16(e + 52);
        a->meta.height = rd16(e + 54);
        a->meta.mask_w = rd16(e + 56);
        a->meta.mask_h = rd16(e + 58);
        a->frame_table_off = rd32(e + 60);
        a->meta.anchor_x = (int16_t)rd16u(e + 68);
        a->meta.anchor_y = (int16_t)rd16u(e + 70);
        if (a->meta.frames == 0 || a->meta.width == 0 || a->meta.height == 0) {
            ESP_LOGW(TAG, "跳过异常动画条目：%s", a->meta.name);
            continue;
        }
        if (a->meta.frames > max_frames) {
            max_frames = a->meta.frames;
        }
    }
    free(index);

    s_frame_table = heap_caps_malloc((size_t)max_frames * PACK_FRAME_ENTRY_BYTES,
                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_frame_table == NULL) {
        ESP_LOGE(TAG, "帧表缓存分配失败（%u 帧）", max_frames);
        return ESP_ERR_NO_MEM;
    }
    s_count = count;
    return ESP_OK;
}

/** 尝试从 TF 卡装载（卡上 pack 通常分辨率更高、动画更全）。 */
static esp_err_t try_sd(void)
{
    if (!sd_card_mounted()) {
        return ESP_ERR_NOT_FOUND;
    }
    s_fp = fopen(PACK_SD_PATH, "rb");
    if (s_fp == NULL) {
        ESP_LOGI(TAG, "卡上没有 %s，用 flash 资源包", PACK_SD_PATH);
        return ESP_ERR_NOT_FOUND;
    }
    s_src = SRC_SD;
    const esp_err_t err = load_pack();
    if (err != ESP_OK) {
        fclose(s_fp);
        s_fp = NULL;
        s_src = SRC_NONE;
        return err;
    }
    const local_anim_t *a0 = s_count > 0 ? &s_anims[0].meta : NULL;
    snprintf(s_desc, sizeof(s_desc), "TF 卡 %s", PACK_SD_PATH);
    ESP_LOGI(TAG, "本地资源包就绪：%d 个动画 / %.2f MiB（%s，首个 %s %ux%u）", s_count,
             (double)s_pack_bytes / (1024.0 * 1024.0), s_desc, a0 ? a0->name : "-",
             a0 ? (unsigned)a0->width : 0, a0 ? (unsigned)a0->height : 0);
    return ESP_OK;
}

/** 尝试从 flash 的 assets 分区装载。 */
static esp_err_t try_flash(void)
{
    s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x40, "assets");
    if (s_part == NULL) {
        ESP_LOGW(TAG, "没有 assets 分区：热点动画不可用（推流不受影响）");
        return ESP_ERR_NOT_FOUND;
    }
    s_src = SRC_FLASH;
    const esp_err_t err = load_pack();
    if (err != ESP_OK) {
        s_part = NULL;
        s_src = SRC_NONE;
        return err;
    }
    snprintf(s_desc, sizeof(s_desc), "flash %s @0x%" PRIx32, s_part->label, s_part->address);
    ESP_LOGI(TAG, "本地资源包就绪：%d 个动画 / %.2f MiB（%s，%u KB）", s_count,
             (double)s_pack_bytes / (1024.0 * 1024.0), s_desc, (unsigned)(s_part->size / 1024));
    return ESP_OK;
}

esp_err_t local_assets_init(void)
{
    if (s_src != SRC_NONE) {
        return ESP_OK;
    }
    /* 卡优先：卡上是 140 宽全量；卡不在/没文件时静默回退到 flash。 */
    esp_err_t err = try_sd();
    if (err == ESP_OK) {
        return ESP_OK;
    }
    return try_flash();
}

bool local_assets_version_mismatch(uint16_t *got, uint16_t *expect)
{
    /* s_src != SRC_NONE 说明最终有可用资源包：哪怕过程中见过旧版本（例如卡上包旧、
     * flash 包新并成功兜底），播放也是正常的，不该报给用户。 */
    if (!s_version_seen || s_src != SRC_NONE) {
        return false;
    }
    if (got != NULL) {
        *got = s_seen_version;
    }
    if (expect != NULL) {
        *expect = PACK_VERSION;
    }
    return true;
}

void local_assets_release(void)
{
    /* 关掉旧的文件句柄（来自 SD 的包）：卡被拔掉时 fclose 可能返回错误，
     * 但 FatFs 会把它失效掉，不会留下可用的悬空 FILE*。 */
    if (s_fp != NULL) {
        fclose(s_fp);
        s_fp = NULL;
    }
    /* 帧表缓存是 load_pack 里 malloc 的：不释放的话每次重扫漏 ~4 KB PSRAM。 */
    if (s_frame_table != NULL) {
        free(s_frame_table);
        s_frame_table = NULL;
    }
    s_src = SRC_NONE;
    s_part = NULL;
    s_count = 0;
    s_prepared = NULL;
    s_frame_table_frames = 0;
    s_version_seen = false;
    s_seen_version = 0;
    s_desc[0] = '\0';
}

esp_err_t local_assets_reload(void)
{
    local_assets_release();
    ESP_LOGI(TAG, "资源包重新扫描（卡优先、flash 兜底）");
    return local_assets_init();
}

int local_assets_count(void) { return s_count; }

const local_anim_t *local_assets_get(int index)
{
    if (index < 0 || index >= s_count) {
        return NULL;
    }
    return &s_anims[index].meta;
}

const local_anim_t *local_assets_find(const char *name)
{
    if (name == NULL || s_count == 0) {
        return NULL;
    }
    for (int i = 0; i < s_count; i++) {
        if (strncmp(s_anims[i].meta.name, name, sizeof(s_anims[i].meta.name)) == 0) {
            return &s_anims[i].meta;
        }
    }
    return NULL;
}

const char *local_assets_source(void)
{
    switch (s_src) {
    case SRC_SD:
        return "sd";
    case SRC_FLASH:
        return "flash";
    default:
        return "none";
    }
}

esp_err_t local_assets_prepare(const local_anim_t *anim)
{
    if (s_src == SRC_NONE || anim == NULL || s_frame_table == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_prepared == anim) {
        return ESP_OK;
    }
    const anim_entry_t *entry = NULL;
    for (int i = 0; i < s_count; i++) {
        if (&s_anims[i].meta == anim) {
            entry = &s_anims[i];
            break;
        }
    }
    if (entry == NULL) {
        return ESP_ERR_NOT_FOUND;
    }
    const size_t bytes = (size_t)anim->frames * PACK_FRAME_ENTRY_BYTES;
    const esp_err_t err = pack_read(entry->frame_table_off, s_frame_table, bytes);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "读帧表失败（%s）：%s", anim->name, esp_err_to_name(err));
        s_prepared = NULL;
        return err;
    }
    s_prepared = anim;
    s_frame_table_frames = anim->frames;
    return ESP_OK;
}

esp_err_t local_assets_read_frame(const local_anim_t *anim, int frame, uint8_t *col_buf, size_t col_cap,
                                  size_t *col_len, uint8_t *mask_buf, size_t mask_cap, size_t *mask_len)
{
    if (s_src == SRC_NONE || anim == NULL || col_buf == NULL || mask_buf == NULL || col_len == NULL ||
        mask_len == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (anim != s_prepared) {
        const esp_err_t err = local_assets_prepare(anim);
        if (err != ESP_OK) {
            return err;
        }
    }
    if (frame < 0 || frame >= (int)s_frame_table_frames) {
        return ESP_ERR_INVALID_ARG;
    }
    const uint8_t *e = (const uint8_t *)&s_frame_table[frame];
    const uint32_t color_off = rd32(e + 0);
    const uint32_t color_len = rd32(e + 4);
    const uint32_t mask_off = rd32(e + 8);
    const uint32_t mask_len_v = rd32(e + 12);
    if (color_len > col_cap || mask_len_v > mask_cap) {
        ESP_LOGE(TAG, "缓冲不够：帧 %d 彩色 %" PRIu32 "/%u 遮罩 %" PRIu32 "/%u", frame, color_len,
                 (unsigned)col_cap, mask_len_v, (unsigned)mask_cap);
        return ESP_ERR_INVALID_SIZE;
    }
    esp_err_t err = pack_read(color_off, col_buf, color_len);
    if (err != ESP_OK) {
        return err;
    }
    err = pack_read(mask_off, mask_buf, mask_len_v);
    if (err != ESP_OK) {
        return err;
    }
    *col_len = color_len;
    *mask_len = mask_len_v;
    return ESP_OK;
}

uint32_t local_assets_pack_bytes(void) { return s_pack_bytes; }

void local_assets_debug_fail_reads(uint32_t n)
{
    s_debug_fail_reads = n;
    ESP_LOGW(TAG, "调试注入：接下来 %" PRIu32 " 次 SD 资源读强制失败%s", n, n == 0 ? "（已关闭）" : "");
}
