/**
 * @file local_assets.c
 * @brief 本地动画资源包读取（flash `assets` 分区，格式见 pack-assets.mjs）。
 */

#include "local_assets.h"

#include <inttypes.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "sdkconfig.h"

static const char *TAG = "assets";

#define PACK_MAGIC 0x4b505344u /* 'DSPK' 小端 */
#define PACK_VERSION 1
#define PACK_HEADER_BYTES 32
#define PACK_ANIM_ENTRY_BYTES 64
#define PACK_FRAME_ENTRY_BYTES 16
#define PACK_MAX_ANIMS 64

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

static const esp_partition_t *s_part;
static anim_entry_t s_anims[PACK_MAX_ANIMS];
static int s_count;
static uint32_t s_pack_bytes;

/** 当前已读帧表的动画（同一时间只有一个在播） */
static const local_anim_t *s_prepared;
static frame_entry_t *s_frame_table;
static uint16_t s_frame_table_frames;

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

esp_err_t local_assets_init(void)
{
    if (s_part != NULL) {
        return ESP_OK;
    }

    /* 自定义数据分区（partitions.csv 里 subtype=0x40）。找不到就是没烧资源包。 */
    s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x40, "assets");
    if (s_part == NULL) {
        ESP_LOGW(TAG, "没有 assets 分区：热点动画不可用（推流不受影响）");
        return ESP_ERR_NOT_FOUND;
    }

    uint8_t hdr[PACK_HEADER_BYTES];
    esp_err_t err = esp_partition_read(s_part, 0, hdr, sizeof(hdr));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "读分区头失败：%s", esp_err_to_name(err));
        s_part = NULL;
        return err;
    }
    const uint32_t magic = rd32(hdr + 0);
    const uint16_t version = rd16(hdr + 4);
    const int count = rd16(hdr + 6);
    if (magic != PACK_MAGIC) {
        ESP_LOGW(TAG, "assets 分区没有资源包（magic=0x%08" PRIx32 "），热点动画不可用", magic);
        s_part = NULL;
        return ESP_ERR_INVALID_STATE;
    }
    if (version != PACK_VERSION) {
        ESP_LOGE(TAG, "资源包版本 %u 与固件期望 %u 不符，请重新烧写 assets.pack", version, PACK_VERSION);
        s_part = NULL;
        return ESP_ERR_INVALID_VERSION;
    }
    if (count <= 0 || count > PACK_MAX_ANIMS) {
        ESP_LOGE(TAG, "资源包动画数异常：%d", count);
        s_part = NULL;
        return ESP_ERR_INVALID_SIZE;
    }
    s_pack_bytes = rd32(hdr + 8);

    /* 读整段动画索引（count × 64 B） */
    const size_t index_bytes = (size_t)count * PACK_ANIM_ENTRY_BYTES;
    uint8_t *index = heap_caps_malloc(index_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (index == NULL) {
        ESP_LOGE(TAG, "索引分配失败（%u 字节）", (unsigned)index_bytes);
        s_part = NULL;
        return ESP_ERR_NO_MEM;
    }
    err = esp_partition_read(s_part, PACK_HEADER_BYTES, index, index_bytes);
    if (err != ESP_OK) {
        free(index);
        ESP_LOGE(TAG, "读索引失败：%s", esp_err_to_name(err));
        s_part = NULL;
        return err;
    }

    for (int i = 0; i < count; i++) {
        const uint8_t *e = index + (size_t)i * PACK_ANIM_ENTRY_BYTES;
        anim_entry_t *a = &s_anims[i];
        memset(a, 0, sizeof(*a));
        memcpy(a->meta.name, e, sizeof(a->meta.name) - 1);
        a->meta.frames = rd16(e + 32);
        a->meta.fps = e[34];
        a->meta.loop = (e[35] & 0x01) != 0;
        a->meta.width = rd16(e + 36);
        a->meta.height = rd16(e + 38);
        a->meta.mask_w = rd16(e + 40);
        a->meta.mask_h = rd16(e + 42);
        a->frame_table_off = rd32(e + 44);
        if (a->meta.frames == 0 || a->meta.width == 0 || a->meta.height == 0) {
            ESP_LOGW(TAG, "跳过异常动画条目：%s", a->meta.name);
        }
    }
    free(index);
    s_count = count;

    /* 帧表缓存按最大动画帧数分配（一次分配，切动画复用） */
    uint16_t max_frames = 0;
    for (int i = 0; i < count; i++) {
        if (s_anims[i].meta.frames > max_frames) {
            max_frames = s_anims[i].meta.frames;
        }
    }
    s_frame_table = heap_caps_malloc((size_t)max_frames * PACK_FRAME_ENTRY_BYTES,
                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_frame_table == NULL) {
        ESP_LOGE(TAG, "帧表缓存分配失败（%u 帧）", max_frames);
        s_count = 0;
        s_part = NULL;
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "本地资源包就绪：%d 个动画 / %.2f MiB（分区 %s @0x%" PRIx32 "，%u KB）", s_count,
             (double)s_pack_bytes / (1024.0 * 1024.0), s_part->label, s_part->address,
             (unsigned)(s_part->size / 1024));
    return ESP_OK;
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

esp_err_t local_assets_prepare(const local_anim_t *anim)
{
    if (s_part == NULL || anim == NULL || s_frame_table == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_prepared == anim) {
        return ESP_OK;
    }
    /* 由 meta 指针反查条目，拿到帧表偏移 */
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
    esp_err_t err = esp_partition_read(s_part, entry->frame_table_off, s_frame_table, bytes);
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
    if (s_part == NULL || anim == NULL || col_buf == NULL || mask_buf == NULL || col_len == NULL ||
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
    esp_err_t err = esp_partition_read(s_part, color_off, col_buf, color_len);
    if (err != ESP_OK) {
        return err;
    }
    err = esp_partition_read(s_part, mask_off, mask_buf, mask_len_v);
    if (err != ESP_OK) {
        return err;
    }
    *col_len = color_len;
    *mask_len = mask_len_v;
    return ESP_OK;
}

uint32_t local_assets_pack_bytes(void) { return s_pack_bytes; }
