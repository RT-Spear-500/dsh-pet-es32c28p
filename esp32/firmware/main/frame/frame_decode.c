/**
 * @file frame_decode.c
 * @brief 动画帧解码实现：ROM tjpgd 解「彩色 + 遮罩」两趟 JPEG，直接铺进 LVGL RGB565A8。
 *
 * 关键决策（改之前先读 docs/frame-format.md）：
 *
 * 1. **解码期降采样 1/2**：舞台高 142 px，烘焙帧高 167~267 px，本来就放不下。
 *    tjpgd 的 `scale` 参数在 IDCT 阶段只算需要的系数，1/2 时算力/内存都降到 1/4；
 *    比"解全尺寸再让 LVGL 缩放"省一个数量级。输出 100×134 以内，正好装进舞台。
 *
 * 2. **零拷贝铺图**：RGB565A8 的内存布局是「先整块 RGB565 平面，再整块 A8 平面」，
 *    所以彩色 JPEG 解到 buf 头部、遮罩 JPEG 解到 buf + w*h*2，正好就是 LVGL 要的格式。
 *    注意 `stride` 必须填 `width*2`（彩色平面一行字节数），填 `width*3` 会斜切。
 *
 * 3. **双缓冲 + 单槽**：UI 显示 A 槽时解码器写 B 槽，换图只是换指针；
 *    解码期间到达的新帧覆盖待解码槽（掉帧不排队），慢设备表现为丢帧而非延迟累积。
 *
 * 4. **输入回调必须处理短读**：ROM tjpgd 的 `jd_prepare()` 从工作池切 512 字节读缓冲，
 *    最后一趟可能不足 512，按剩余长度返回即可（返回 0 会被当成流错误）。
 *
 * @note ROM tjpgd 编译期固定 `JD_FORMAT=0`（输出 RGB888），所以这里做 RGB888→RGB565。
 */

#include "assets/local_play.h"
#include "frame/frame_decode.h"

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "rom/tjpgd.h"

static const char *TAG = "frame";

/* 烘焙帧就是**屏幕像素尺寸**（契约 §5：100 宽，高 84~131），所以不再降采样。
 *
 * 历史：早期烘焙是 200 宽、固件用 tjpgd 的 1/2 降采样显示成 100 宽。实测单帧
 * 80 ms（彩 46 / 罩 33），而 15 fps 的预算只有 66 ms —— 一半以上的算力在解
 * 马上就要被丢掉的像素。改成"烘焙即显示分辨率"后解码降到 ~20 ms，带宽也减半。 */
/* 解码槽尺寸上限。**不是**"老板子上的 100x134"了：资源包改统一缩放后，
 * 各动画画布宽高随内容变化（实测最大 266x152，例如放烟花/蝴蝶环绕），
 * 槽太小会直接丢帧（日志"帧尺寸超出缓冲上限"）。留 5% 余量。 */
#define FRAME_SRC_W 280
#define FRAME_SRC_H 168
/** tjpgd 降采样档位：0=1/1, 1=1/2, 2=1/4, 3=1/8。产物已是显示尺寸，取 0。 */
#define FRAME_SCALE 0
#define FRAME_OUT_W ((FRAME_SRC_W + (1 << FRAME_SCALE) - 1) >> FRAME_SCALE)
#define FRAME_OUT_H ((FRAME_SRC_H + (1 << FRAME_SCALE) - 1) >> FRAME_SCALE)
#define FRAME_MAX_PIX ((size_t)FRAME_OUT_W * FRAME_OUT_H)
#define FRAME_SLOT_BYTES (FRAME_MAX_PIX * 3) /* RGB565(w*h*2) + A8(w*h) */

/** 一帧最大负载：200×261 的 color+mask JPEG 实测约 14 KB，给足余量防极端片源。 */
#define FRAME_MAX_PAYLOAD (160 * 1024)

/** tjpgd 工作池：JD_SZBUF(512) + Huffman 表 + 量化表 + MCU 工作区，16 KB 留足余量。 */
#define FRAME_JD_POOL (16 * 1024)

#define FRAME_TASK_STACK 6144
#define FRAME_TASK_PRIO 5
#define FRAME_TASK_CORE 0
#define FRAME_IMAGE_TASK_STACK 4096
#define FRAME_IMAGE_TASK_PRIO 3

#define FRAME_IMAGE_MAX_W 300
#define FRAME_IMAGE_MAX_H 220

typedef enum {
    FRAME_IMAGE_IDLE,
    FRAME_IMAGE_QUEUED,
    FRAME_IMAGE_RUNNING,
    FRAME_IMAGE_DONE,
} frame_image_state_t;

/*────────────────────────────────────────────────────────────────────────────
 * 状态
 *──────────────────────────────────────────────────────────────────────────*/

/** 输出槽（双缓冲之一）。 */
typedef struct {
    uint8_t *buf;       /**< PSRAM：RGB565 平面 + A8 平面 */
    lv_image_dsc_t dsc; /**< 给 LVGL 的描述符（每帧按实际 w/h 重填） */
} frame_slot_t;

static frame_slot_t s_slots[2];
static int s_display_slot = -1; /**< UI 正在显示的槽；解码器永远不写它 */
static int s_ready_slot = -1;   /**< 已解好、等 UI 取的槽 */
static uint32_t s_ready_seq;

/** 负载双缓冲：网络任务写一个，解码任务读另一个。 */
static uint8_t *s_payload[2];
static uint32_t s_payload_len[2];
static int s_pending = -1; /**< 待解码的负载槽，-1 = 无 */
static int s_decoding = -1; /**< 正在解码的负载槽，-1 = 空闲 */

static SemaphoreHandle_t s_lock;
static SemaphoreHandle_t s_signal;
static SemaphoreHandle_t s_image_lock;
static SemaphoreHandle_t s_image_signal;
/** 生产者互斥：网络推流（decode_task）与本地播放（local_play_task）是**两个任务**，
 * 都会调 render_pair 往两个槽里写。不串行化就会出现"刚发布的 ready 槽被另一个
 * 生产者当空闲槽覆盖""两人同时写 s_mask_tmp"——表现就是点击瞬间一帧撕裂/错位。 */
static SemaphoreHandle_t s_prod;
static int s_writing_seq = -1;  /**< 正在写的槽（UI 不能取它）；-1 = 空闲。用 s_lock 保护 */
static bool s_yield_logged;     /**< "推流让位/恢复"只各打一条日志，用于验证点击不再打架 */
static bool s_ready;

static uint8_t *s_img_buf;
static lv_image_dsc_t s_img_dsc;
static const uint8_t *s_image_jpeg;
static size_t s_image_len;
static frame_image_state_t s_image_state;
static bool s_image_success;
static uint16_t s_image_w;
static uint16_t s_image_h;

static void frame_image_task(void *arg);

static uint8_t s_jd_pool[FRAME_JD_POOL] __attribute__((aligned(4)));
static frame_decode_stats_t s_stats;

/** 遮罩解码临时平面（PSRAM）。遮罩可能以半分辨率烘焙（省 flash），先解到这里再放大。 */
static uint8_t *s_mask_tmp;

/** 本地播放用的自增序号（与网络 seq 无关，只用于日志/统计）。 */
static uint32_t s_local_seq;
static uint32_t s_last_seq; /**< 最近一次交给 UI 的 seq（过期的直接丢） */
#define FRAME_SEQ_RESET_GAP 128 /**< seq 回退超过这么多 → 认为对端换了会话 */

/*────────────────────────────────────────────────────────────────────────────
 * JPEG 解码
 *──────────────────────────────────────────────────────────────────────────*/

/** 一次解码的上下文：既是输入源，也是输出目标。 */
typedef struct {
    const uint8_t *jpeg;
    size_t len;
    size_t pos;

    uint16_t *rgb565; /**< 彩色目标平面（NULL 表示这次解遮罩） */
    uint8_t *a8;      /**< 遮罩目标平面（NULL 表示这次解彩色） */
    uint16_t out_w;   /**< 输出宽（降采样后），用来算行偏移 */
} jd_ctx_t;

/** tjpgd 输入回调：从内存流里搬 N 字节到它自己的缓冲。 */
static UINT jd_input(JDEC *jd, BYTE *buff, UINT nbyte)
{
    jd_ctx_t *c = (jd_ctx_t *)jd->device;
    const size_t remain = c->len - c->pos;
    const UINT n = (UINT)(remain < nbyte ? remain : nbyte);
    if (n > 0) {
        if (buff != NULL) {
            memcpy(buff, c->jpeg + c->pos, n);
        }
        c->pos += n;
    }
    return n;
}

/**
 * tjpgd 输出回调：每个 MCU 块解好就回调一次，矩形坐标是**降采样后的输出坐标**。
 *
 * ROM 版固定输出 RGB888（3 字节/像素），这里直接转 RGB565 写进目标平面；
 * 解遮罩时取 R 通道当 alpha（遮罩是真正的单通道灰度 JPEG，解出来 R=G=B）。
 */
static UINT jd_output(JDEC *jd, void *bitmap, JRECT *rect)
{
    jd_ctx_t *c = (jd_ctx_t *)jd->device;
    const uint8_t *src = (const uint8_t *)bitmap;
    const int rect_w = rect->right - rect->left + 1;

    for (int y = rect->top; y <= (int)rect->bottom; y++) {
        const size_t row = (size_t)y * c->out_w;
        for (int x = rect->left; x <= (int)rect->right; x++) {
            const int i = (((y - rect->top) * rect_w) + (x - rect->left)) * 3;
            const uint8_t r = src[i + 0];
            const uint8_t g = src[i + 1];
            const uint8_t b = src[i + 2];
            if (c->rgb565 != NULL) {
                c->rgb565[row + x] =
                    (uint16_t)(((uint16_t)(r & 0xF8) << 8) | ((uint16_t)(g & 0xFC) << 3) | (b >> 3));
            } else {
                c->a8[row + x] = r;
            }
        }
    }
    return 1;
}

/**
 * 解一张 JPEG 到目标平面。
 *
 * @param jpeg    JPEG 数据。
 * @param len     长度。
 * @param rgb565  彩色目标（与 a8 二选一）。
 * @param a8      遮罩目标（与 rgb565 二选一）。
 * @param[out] out_w 输出宽。
 * @param[out] out_h 输出高。
 * @return true 成功。
 */
static bool decode_one(const uint8_t *jpeg, size_t len, uint16_t *rgb565, uint8_t *a8, uint16_t *out_w,
                       uint16_t *out_h, uint16_t max_w, uint16_t max_h)
{
    JDEC jd;
    jd_ctx_t ctx = {
        .jpeg = jpeg,
        .len = len,
        .pos = 0,
        .rgb565 = rgb565,
        .a8 = a8,
        .out_w = 0,
    };

    JRESULT res = jd_prepare(&jd, jd_input, s_jd_pool, sizeof(s_jd_pool), &ctx);
    if (res != JDR_OK) {
        /* 回显前 8 字节：合法 JPEG 必以 FF D8 FF E0/E1 开头。若不是，说明喂进来的
         * 数据本身错了（偏移/拼接问题），跟 tjpgd 无关 —— 这一条日志能立刻区分
         * "码流不支持" 和 "我们喂错了"。 */
        ESP_LOGW(TAG, "jd_prepare 失败: %d（%s）长度=%u 开头=%02X %02X %02X %02X %02X %02X %02X %02X",
                 (int)res, res == JDR_MEM1 ? "工作池不够" : res == JDR_INP ? "输入流错误" : "数据格式错误",
                 (unsigned)len, len > 0 ? jpeg[0] : 0, len > 1 ? jpeg[1] : 0, len > 2 ? jpeg[2] : 0,
                 len > 3 ? jpeg[3] : 0, len > 4 ? jpeg[4] : 0, len > 5 ? jpeg[5] : 0,
                 len > 6 ? jpeg[6] : 0, len > 7 ? jpeg[7] : 0);
        return false;
    }

    /* 输出尺寸按降采样档位换算：ceil(w / 2^scale) */
    const uint16_t ow = (uint16_t)((jd.width + (1u << FRAME_SCALE) - 1) >> FRAME_SCALE);
    const uint16_t oh = (uint16_t)((jd.height + (1u << FRAME_SCALE) - 1) >> FRAME_SCALE);
    if (ow == 0 || oh == 0 || ow > max_w || oh > max_h) {
        ESP_LOGW(TAG, "图像尺寸 %ux%u 超出缓冲上限（%ux%u）", (unsigned)ow, (unsigned)oh, (unsigned)max_w,
                 (unsigned)max_h);
        return false;
    }
    ctx.out_w = ow;

    res = jd_decomp(&jd, jd_output, FRAME_SCALE);
    if (res != JDR_OK) {
        ESP_LOGW(TAG, "jd_decomp 失败: %d", (int)res);
        return false;
    }
    *out_w = ow;
    *out_h = oh;
    return true;
}

/** 解析线上帧头（小端，见 docs/frame-format.md §4）。 */
typedef struct {
    uint32_t seq;
    uint16_t w;
    uint16_t h;
    uint32_t color_len;
    uint32_t mask_len;
} frame_header_t;

static bool parse_header(const uint8_t *p, size_t len, frame_header_t *out)
{
    if (len < FRAME_HEADER_LEN + 2 || p[0] != FRAME_KIND_ANIM) {
        return false;
    }
    memcpy(&out->seq, p + 1, 4);
    memcpy(&out->w, p + 5, 2);
    memcpy(&out->h, p + 7, 2);
    memcpy(&out->color_len, p + 9, 4);
    memcpy(&out->mask_len, p + 13, 4);
    /* 长度字段必须自洽，否则后面按偏移取数据会越界 */
    if (out->color_len == 0 || out->mask_len == 0) {
        return false;
    }
    if ((size_t)FRAME_HEADER_LEN + out->color_len + out->mask_len > len) {
        return false;
    }
    return true;
}

/**
 * 诊断用：采样统计解码结果，和 PC 侧参考值对比就能判断"解对了没有"。
 *
 * 只看 w/h 不够 —— 解错色彩空间、alpha 反相、平面错位都能通过 w/h 检查。
 * alpha 覆盖率 + 中心像素色是最便宜的两个独立校验量。
 */
static void report_frame(const frame_slot_t *slot, uint16_t ow, uint16_t oh, uint32_t seq, uint32_t cost_ms,
                         uint32_t color_ms, uint32_t mask_ms)
{
    const uint16_t *rgb = (const uint16_t *)slot->buf;
    const uint8_t *a8 = slot->buf + (size_t)ow * oh * 2;
    const size_t total = (size_t)ow * oh;

    /* alpha 覆盖率（每 64 像素采一个点，够稳且几乎不耗时） */
    uint32_t opaque = 0;
    uint32_t samples = 0;
    for (size_t i = 0; i < total; i += 64) {
        samples++;
        if (a8[i] > 127) opaque++;
    }
    const uint32_t cover_pct = samples ? (opaque * 100u) / samples : 0;
    /* 中心像素：宠物通常占中段，颜色最直观 */
    const uint16_t center = rgb[(size_t)(oh / 2) * ow + (ow / 2)];

    s_stats.decoded++;
    s_stats.last_ms = cost_ms;
    s_stats.color_ms = color_ms;
    s_stats.mask_ms = mask_ms;
    s_stats.avg_ms = s_stats.avg_ms == 0 ? cost_ms : (s_stats.avg_ms * 7 + cost_ms) / 8;
    s_stats.last_w = ow;
    s_stats.last_h = oh;
    s_stats.last_seq = seq;

    /* 前几帧逐帧打、之后每 60 帧打一次，免得刷屏 */
    if (s_stats.decoded <= 5 || (s_stats.decoded % 60) == 0) {
        ESP_LOGI(TAG, "帧 #%" PRIu32 " seq=%" PRIu32 " %ux%u 共%" PRIu32 "ms(彩%" PRIu32 "/罩%" PRIu32
                      ") 遮罩覆盖=%" PRIu32 "%% 中心色=0x%04X",
                 s_stats.decoded, seq, (unsigned)ow, (unsigned)oh, cost_ms, color_ms, mask_ms, cover_pct,
                 center);
    }
}

/*────────────────────────────────────────────────────────────────────────────
 * 渲染
 *──────────────────────────────────────────────────────────────────────────*/

/**
 * 遮罩重采样（双线性）。
 *
 * 遮罩是 alpha 平面，软边 + 大面积透明，**降到一半分辨率再放大几乎看不出来**，
 * 而它的 JPEG 体积能降到 1/4 —— 这是本地资源包能塞进 flash 的关键（见 pack-assets.mjs）。
 * 注意重采样用双线性而不是最近邻：最近邻会让角色边缘出现 2px 的锯齿台阶，
 * 在 2.8" 小屏上很明显。
 *
 * 尺寸相同的常见情况直接 memcpy，不做插值。
 */
static void alpha_resample(const uint8_t *src, int sw, int sh, uint8_t *dst, int dw, int dh)
{
    if (sw == dw && sh == dh) {
        memcpy(dst, src, (size_t)dw * dh);
        return;
    }
    for (int y = 0; y < dh; y++) {
        const int sy = (y * sh) / dh;
        const int sy2 = (sy + 1 < sh) ? sy + 1 : sh - 1;
        const int fy = ((y * sh) % dh) * 256 / dh; /* 0..255 权重 */
        const uint8_t *r0 = src + (size_t)sy * sw;
        const uint8_t *r1 = src + (size_t)sy2 * sw;
        uint8_t *out = dst + (size_t)y * dw;
        for (int x = 0; x < dw; x++) {
            const int sx = (x * sw) / dw;
            const int sx2 = (sx + 1 < sw) ? sx + 1 : sw - 1;
            const int fx = ((x * sw) % dw) * 256 / dw;
            const int top = r0[sx] * (256 - fx) + r0[sx2] * fx;
            const int bot = r1[sx] * (256 - fx) + r1[sx2] * fx;
            out[x] = (uint8_t)((top * (256 - fy) + bot * fy) >> 16);
        }
    }
}

/**
 * 把一对 JPEG（彩色 + 遮罩）解进"当前不在显示的那个槽"，并标记为待显示。
 *
 * **网络推流与本地播放共用这一条渲染路径**，区别只在数据来自哪里（PSRAM 负载缓冲
 * vs flash 资源包）。好处是两条路径的像素结果完全一致，不会出现"本地播的和推流的
 * 看起来不一样"这种难以定位的问题。
 *
 * **但它是两个任务在同时调用**：网络帧由 decode_task 解，本地动画由 local_play_task 解。
 * 两个生产者必须互斥（s_prod），否则会出现：① 刚发布的 ready 槽被另一个生产者当成
 * 空闲槽覆盖；② 两人同时用 s_mask_tmp，遮罩数据互相串味。两者肉眼都表现为
 * "某一帧撕裂/错位"，且只在两个生产者同时活跃时出现（本地播放一开就踩）。
 *
 * @param seq 仅用于日志/统计
 * @return true 成功
 */
static bool render_pair(const uint8_t *color, size_t color_len, const uint8_t *mask, size_t mask_len, uint32_t seq, const void *owner)
{
    /* 两个生产者必须排队：这条路径同时被 24fps 本地播放和 15fps 网络推流调用，
     * 一旦交错就是"半帧旧、半帧新"的撕裂（也正是点击时那一帧的由来）。 */
    xSemaphoreTake(s_prod, portMAX_DELAY);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    const int target = (s_display_slot == 0) ? 1 : 0;
    s_writing_seq = target;
    xSemaphoreGive(s_lock);

    frame_slot_t *slot = &s_slots[target];
    bool ok = false;
    uint16_t ow = 0;
    uint16_t oh = 0;
    uint16_t mw = 0;
    uint16_t mh = 0;
    uint32_t color_ms = 0;
    uint32_t mask_ms = 0;
    uint8_t *alpha = NULL;

    const int64_t t0 = esp_timer_get_time();
    if (!decode_one(color, color_len, (uint16_t *)slot->buf, NULL, &ow, &oh, FRAME_OUT_W, FRAME_OUT_H)) {
        s_stats.errors++;
        goto done;
    }
    color_ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
    /* 遮罩平面紧跟在彩色平面之后（RGB565A8 的布局就是这样） */
    const int64_t tmask = esp_timer_get_time();
    alpha = slot->buf + (size_t)ow * oh * 2;
    if (s_mask_tmp == NULL || !decode_one(mask, mask_len, NULL, s_mask_tmp, &mw, &mh, FRAME_OUT_W, FRAME_OUT_H)) {
        s_stats.errors++;
        goto done;
    }
    if (mw > ow || mh > oh) {
        /* 遮罩比彩色还大说明烘焙端配错了，铺上去必然错位 */
        s_stats.errors++;
        ESP_LOGW(TAG, "遮罩 %ux%u 大于彩色 %ux%u", (unsigned)mw, (unsigned)mh, (unsigned)ow, (unsigned)oh);
        goto done;
    }
    alpha_resample(s_mask_tmp, mw, mh, alpha, ow, oh);
    mask_ms = (uint32_t)((esp_timer_get_time() - tmask) / 1000);

    slot->dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    slot->dsc.header.cf = LV_COLOR_FORMAT_RGB565A8;
    slot->dsc.header.flags = 0;
    slot->dsc.header.w = ow;
    slot->dsc.header.h = oh;
    slot->dsc.header.stride = (uint32_t)ow * 2; /* 彩色平面一行字节数，不是 w*3 */
    slot->dsc.header.reserved_2 = 0;
    slot->dsc.data_size = (uint32_t)((size_t)ow * oh * 3);
    slot->dsc.data = slot->buf;
    /* reserved 不是 LVGL 的字段：借它把"这帧属于哪个本地动画"带给 UI，
     * 摆放时用帧自己的锚点，而不是"当前正在播的动画"（见 frame_decode_render_owned）。 */
    slot->dsc.reserved = (void *)owner;
    slot->dsc.reserved_2 = NULL;

    const uint32_t cost_ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
    report_frame(slot, ow, oh, seq, cost_ms, color_ms, mask_ms);
    ok = true;

done:
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_writing_seq = -1;
    if (ok) {
        s_ready_slot = target;
        s_ready_seq = seq;
    }
    xSemaphoreGive(s_lock);
    xSemaphoreGive(s_prod);
    return ok;
}

/*────────────────────────────────────────────────────────────────────────────
 * 解码任务
 *──────────────────────────────────────────────────────────────────────────*/

/** 解一个已认领的负载槽（s_decoding 已指向它，且已从 s_pending 摘除）。 */
static void decode_job(int job)
{
    const uint8_t *data = s_payload[job];
    const uint32_t len = s_payload_len[job];

    frame_header_t hdr;
    if (!parse_header(data, len, &hdr)) {
        s_stats.errors++;
        ESP_LOGW(TAG, "帧头非法（长度 %" PRIu32 "）", len);
        return;
    }
    /* 水位 = max(已显示, 已解好待显示)。只比 last_seq 是不够的：解码任务可以在
     * UI 还没取走上一帧时先解好下一帧，若此时来了一帧更旧的，只比 last_seq 会漏判，
     * 于是"新帧刚解好就被旧帧覆盖"，画面出现倒退。 */
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const uint32_t watermark = (s_last_seq > s_ready_seq) ? s_last_seq : s_ready_seq;
    xSemaphoreGive(s_lock);

    /* 新会话防护：seq 大幅回退（正常推流只单调增）只可能是对端重开了会话，
     * 此时必须清掉水位，否则下面会把**每一帧**都当过期帧丢掉。
     * 128 的余量足以区分"正常乱序"和"换了会话"。 */
    if (hdr.seq + FRAME_SEQ_RESET_GAP < watermark) {
        ESP_LOGW(TAG, "seq 大幅回退（%" PRIu32 " 远小于 %" PRIu32 "），按新推流会话处理", hdr.seq, watermark);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_last_seq = 0;
        s_ready_seq = 0;
        xSemaphoreGive(s_lock);
    } else if (hdr.seq <= watermark) {
        /* 过期帧（UI 已经显示更新的）直接丢：宁可掉帧也不要让画面倒退 */
        s_stats.dropped++;
        return;
    }

    /* 本地一次性动作（摸头回应等）播放期间，屏幕归它：此时若继续画网络推流，
     * 两套不同动画会以帧粒度互相覆盖 —— 用户看到的就是"点一下闪一下/撕裂"。
     * 循环动画（待机/呼吸）不拦：常驻状态下让推流接管是正常行为。 */
    if (local_play_active() && !local_play_is_looping()) {
        s_stats.dropped++;
        if (!s_yield_logged) {
            s_yield_logged = true;
            ESP_LOGI(TAG, "推流帧让位：本地一次性动画播放中（此刻起丢弃推流帧）");
        }
        return;
    }
    if (s_yield_logged) {
        s_yield_logged = false;
        ESP_LOGI(TAG, "推流帧恢复：本地一次性动画结束");
    }

    const uint8_t *color = data + FRAME_HEADER_LEN;
    const uint8_t *mask = color + hdr.color_len;
    render_pair(color, hdr.color_len, mask, hdr.mask_len, hdr.seq, NULL);
}

static void decode_task(void *arg)
{
    (void)arg;
    for (;;) {
        xSemaphoreTake(s_signal, portMAX_DELAY);
        /* 一次信号可能对应"解码期间又来了新帧"，所以内层循环取到没有待解码为止 */
        for (;;) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            const int job = s_pending;
            s_pending = -1;
            s_decoding = job;
            xSemaphoreGive(s_lock);

            if (job < 0) {
                break;
            }
            decode_job(job);

            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_decoding = -1;
            const bool more = (s_pending >= 0);
            xSemaphoreGive(s_lock);
            if (!more) {
                break;
            }
        }
    }
}

/*────────────────────────────────────────────────────────────────────────────
 * 公共接口
 *──────────────────────────────────────────────────────────────────────────*/

esp_err_t frame_decode_init(void)
{
    if (s_ready) {
        return ESP_OK;
    }
    s_lock = xSemaphoreCreateMutex();
    s_signal = xSemaphoreCreateBinary();
    s_prod = xSemaphoreCreateMutex();
    s_image_lock = xSemaphoreCreateMutex();
    s_image_signal = xSemaphoreCreateBinary();
    if (s_lock == NULL || s_signal == NULL || s_prod == NULL || s_image_lock == NULL ||
        s_image_signal == NULL) {
        return ESP_ERR_NO_MEM;
    }

    for (int i = 0; i < 2; i++) {
        s_slots[i].buf = heap_caps_malloc(FRAME_SLOT_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        s_payload[i] = heap_caps_malloc(FRAME_MAX_PAYLOAD, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_slots[i].buf == NULL || s_payload[i] == NULL) {
            ESP_LOGE(TAG, "PSRAM 分配失败（槽 %d，每槽 %u + %u 字节）", i, (unsigned)FRAME_SLOT_BYTES,
                     (unsigned)FRAME_MAX_PAYLOAD);
            return ESP_ERR_NO_MEM;
        }
    }

    /* 遮罩临时平面：最大按输出分辨率分配，半分辨率遮罩也放得下 */
    s_mask_tmp = heap_caps_malloc((size_t)FRAME_OUT_W * FRAME_OUT_H, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_mask_tmp == NULL) {
        ESP_LOGE(TAG, "遮罩临时平面分配失败（%u 字节）", (unsigned)((size_t)FRAME_OUT_W * FRAME_OUT_H));
        return ESP_ERR_NO_MEM;
    }

    if (xTaskCreatePinnedToCore(decode_task, "frame_dec", FRAME_TASK_STACK, NULL, FRAME_TASK_PRIO, NULL,
                                FRAME_TASK_CORE) != pdPASS) {
        ESP_LOGE(TAG, "解码任务创建失败");
        return ESP_ERR_NO_MEM;
    }
    /* 静帧解码低频且计算密集，把栈放 PSRAM，给 SDMMC 保留内部 DMA 堆空间。 */
    if (xTaskCreatePinnedToCoreWithCaps(frame_image_task, "image_dec", FRAME_IMAGE_TASK_STACK, NULL,
                                        FRAME_IMAGE_TASK_PRIO, NULL, FRAME_TASK_CORE,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        ESP_LOGE(TAG, "静帧图片解码任务创建失败");
        return ESP_ERR_NO_MEM;
    }

    s_ready = true;
    ESP_LOGI(TAG, "解码器就绪：上限 %dx%d，降采样 %s，占 PSRAM %u KB",
             (int)FRAME_OUT_W, (int)FRAME_OUT_H,
             FRAME_SCALE == 0 ? "无（产物即显示尺寸）" : "1/2",
             (unsigned)((FRAME_SLOT_BYTES * 2 + FRAME_MAX_PAYLOAD * 2) / 1024));
    return ESP_OK;
}

bool frame_decode_submit(const uint8_t *payload, size_t len)
{
    if (!s_ready || payload == NULL || len < FRAME_HEADER_LEN || len > FRAME_MAX_PAYLOAD) {
        return false;
    }
    if (payload[0] != FRAME_KIND_ANIM) {
        return false; /* kind=0x02 是音频，不归这里管 */
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    /* 找一个既不在解码、也不是待解码的负载槽 */
    int target = -1;
    for (int i = 0; i < 2; i++) {
        if (i != s_decoding && i != s_pending) {
            target = i;
            break;
        }
    }
    if (target < 0) {
        /* 两个都占着：覆盖待解码的那个 —— "最新覆盖"策略，慢设备表现为掉帧 */
        target = s_pending;
        s_stats.busy_skips++;
    }
    if (target < 0) {
        xSemaphoreGive(s_lock);
        return false;
    }
    memcpy(s_payload[target], payload, len);
    s_payload_len[target] = (uint32_t)len;
    s_pending = target;
    xSemaphoreGive(s_lock);

    xSemaphoreGive(s_signal);
    return true;
}

const lv_image_dsc_t *frame_decode_take(void)
{
    if (!s_ready) {
        return NULL;
    }
    const lv_image_dsc_t *dsc = NULL;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const int idx = s_ready_slot;
    if (idx >= 0 && idx != s_writing_seq) {
        s_ready_slot = -1;
        s_display_slot = idx;
        s_last_seq = s_ready_seq;
        dsc = &s_slots[idx].dsc; /* 常驻槽内描述符：LVGL 会长期持有这个指针 */
    }
    /* idx == s_writing_seq：另一个生产者正在往这个槽里写（它刚发布、本地播放又立刻
     * 覆盖同一槽）。这一帧宁可晚 16 ms 再取，也不能把"写了一半"的图交给 LVGL。 */
    xSemaphoreGive(s_lock);
    return dsc;
}

bool frame_decode_render(const uint8_t *color, size_t color_len, const uint8_t *mask, size_t mask_len)
{
    return frame_decode_render_owned(color, color_len, mask, mask_len, NULL);
}

bool frame_decode_render_owned(const uint8_t *color, size_t color_len, const uint8_t *mask,
                               size_t mask_len, const void *owner)
{
    if (!s_ready || color == NULL || mask == NULL || color_len == 0 || mask_len == 0) {
        return false;
    }
    s_local_seq++;
    return render_pair(color, color_len, mask, mask_len, s_local_seq, owner);
}

void frame_decode_reset(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_last_seq = 0;
    s_ready_seq = 0;
    xSemaphoreGive(s_lock);
}

void frame_decode_get_stats(frame_decode_stats_t *out)
{
    if (out == NULL) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_stats;
    xSemaphoreGive(s_lock);
}

/*────────────────────────────────────────────────────────────────────────────
 * 静帧图片（聊天/碎碎念配图、内置演示图）
 *
 * 与动画帧的区别：
 *   - **不透明**：没有遮罩 JPEG，A8 平面直接填 255（图片都是实心表情包，方图）；
 *   - **常驻**：解码进单独的 PSRAM 缓冲，不被下一帧动画覆盖 —— 图片浮层要一直显示到
 *     用户点走/超时，而动画槽是"最新覆盖"的；
 *   - **上限 300x220**：比动画槽（280x168）大，够铺满 320x240 屏且不溢出。
 *     按宽度等比烘焙（bridge 侧 ffmpeg 缩放），设备不做缩放（缩放会让 LVGL 每帧
 *     重新采样，真机掉帧）。
 *
 * 线程模型：静帧图片由低优先级后台任务解码；调用方保留 JPEG 缓冲直到取回完成结果。
 *──────────────────────────────────────────────────────────────────────────*/

static bool frame_decode_image_run(const uint8_t *jpeg, size_t len, uint16_t *w_out, uint16_t *h_out)
{
    if (jpeg == NULL || len < 4) {
        return false;
    }
    if (s_img_buf == NULL) {
        const size_t bytes = (size_t)FRAME_IMAGE_MAX_W * FRAME_IMAGE_MAX_H * 3;
        s_img_buf = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_img_buf == NULL) {
            ESP_LOGE(TAG, "静帧图片缓冲分配失败（%u 字节 PSRAM）", (unsigned)bytes);
            return false;
        }
    }

    const int64_t t0 = esp_timer_get_time();
    uint16_t w = 0;
    uint16_t h = 0;
    /**
     * 必须与动画解码互斥，借用生产者锁 s_prod。
     *
     * ROM tjpgd 的工作池 s_jd_pool 是**全进程一份**：jd_prepare 把解析状态写进去，
     * jd_decomp 再接着用它。如果这中间解码任务（24 fps 帧解码）插进来跑了另一张
     * JPEG，工作池就被踩坏 —— 实测症状正是「jd_prepare 成功、jd_decomp 返回 6」，
     * 且每次点图片都复现。静帧图片是低频一次性操作，这里排队等一帧解码（几十 ms）
     * 完全可接受；反过来，让图片解码先拿锁，解码任务也只是延后一帧。
     */
    if (xSemaphoreTake(s_prod, portMAX_DELAY) != pdTRUE) {
        ESP_LOGW(TAG, "静帧图片解码拿不到解码锁，放弃这次图片");
        return false;
    }
    const bool decoded =
            decode_one(jpeg, len, (uint16_t *)s_img_buf, NULL, &w, &h, FRAME_IMAGE_MAX_W, FRAME_IMAGE_MAX_H);
    xSemaphoreGive(s_prod);
    if (!decoded) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_stats.errors++;
        xSemaphoreGive(s_lock);
        ESP_LOGW(TAG, "静帧图片解码失败（%u 字节）", (unsigned)len);
        return false;
    }
    /* 不透明图片：A8 平面全 255（LVGL RGB565A8 的 alpha 平面紧跟在彩色平面后） */
    memset(s_img_buf + (size_t)w * h * 2, 0xFF, (size_t)w * h);

    s_img_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_img_dsc.header.cf = LV_COLOR_FORMAT_RGB565A8;
    s_img_dsc.header.flags = 0;
    s_img_dsc.header.w = w;
    s_img_dsc.header.h = h;
    s_img_dsc.header.stride = (uint32_t)w * 2;
    s_img_dsc.header.reserved_2 = 0;
    s_img_dsc.data_size = (uint32_t)((size_t)w * h * 3);
    s_img_dsc.data = s_img_buf;
    s_img_dsc.reserved = NULL;
    s_img_dsc.reserved_2 = NULL;

    const uint32_t ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
    ESP_LOGI(TAG, "静帧图片解码：%ux%u，%u 字节 → %u ms（不透明 RGB565A8）", (unsigned)w, (unsigned)h,
             (unsigned)len, (unsigned)ms);
    if (w_out != NULL) {
        *w_out = w;
    }
    if (h_out != NULL) {
        *h_out = h;
    }
    return true;
}

static void frame_image_task(void *arg)
{
    (void)arg;
    for (;;) {
        xSemaphoreTake(s_image_signal, portMAX_DELAY);
        xSemaphoreTake(s_image_lock, portMAX_DELAY);
        if (s_image_state != FRAME_IMAGE_QUEUED) {
            xSemaphoreGive(s_image_lock);
            continue;
        }
        const uint8_t *jpeg = s_image_jpeg;
        const size_t len = s_image_len;
        s_image_state = FRAME_IMAGE_RUNNING;
        xSemaphoreGive(s_image_lock);

        uint16_t w = 0;
        uint16_t h = 0;
        const bool success = frame_decode_image_run(jpeg, len, &w, &h);

        xSemaphoreTake(s_image_lock, portMAX_DELAY);
        s_image_success = success;
        s_image_w = w;
        s_image_h = h;
        s_image_state = FRAME_IMAGE_DONE;
        xSemaphoreGive(s_image_lock);
    }
}

bool frame_decode_image(const uint8_t *jpeg, size_t len)
{
    if (!s_ready || jpeg == NULL || len < 4) {
        return false;
    }
    xSemaphoreTake(s_image_lock, portMAX_DELAY);
    if (s_image_state != FRAME_IMAGE_IDLE) {
        xSemaphoreGive(s_image_lock);
        return false;
    }
    s_image_jpeg = jpeg;
    s_image_len = len;
    s_image_state = FRAME_IMAGE_QUEUED;
    xSemaphoreGive(s_image_lock);
    xSemaphoreGive(s_image_signal);
    return true;
}

bool frame_decode_image_take(bool *success_out, const lv_image_dsc_t **dsc_out, uint16_t *w_out,
                             uint16_t *h_out)
{
    if (!s_ready) {
        return false;
    }
    xSemaphoreTake(s_image_lock, portMAX_DELAY);
    if (s_image_state != FRAME_IMAGE_DONE) {
        xSemaphoreGive(s_image_lock);
        return false;
    }
    const bool success = s_image_success;
    if (success_out != NULL) {
        *success_out = success;
    }
    if (dsc_out != NULL) {
        *dsc_out = success ? &s_img_dsc : NULL;
    }
    if (w_out != NULL) {
        *w_out = s_image_w;
    }
    if (h_out != NULL) {
        *h_out = s_image_h;
    }
    s_image_jpeg = NULL;
    s_image_len = 0;
    s_image_state = FRAME_IMAGE_IDLE;
    xSemaphoreGive(s_image_lock);
    return true;
}
