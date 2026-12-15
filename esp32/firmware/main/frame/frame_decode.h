/**
 * @file frame_decode.h
 * @brief 动画帧解码：WS 二进制帧（彩色 JPEG + 灰度遮罩 JPEG）→ LVGL `RGB565A8` 图像。
 *
 * 数据流（三个任务，两个单槽邮箱，**绝不排队**）：
 *
 *   net_task (Core0)                decode_task (Core0)              lvgl_task (Core1)
 *   ────────────────                ───────────────────              ─────────────────
 *   收满一帧二进制消息
 *     └─ frame_decode_submit() ──► 取最新一帧、解两趟 JPEG
 *                                   ├─ 彩色 → RGB565 平面           
 *                                   └─ 遮罩 → A8 平面
 *                                        └─ 交换双缓冲 ──────────► frame_decode_take()
 *                                                                     └─ ui 换图
 *
 * 【为什么单槽 + 最新覆盖】慢设备必须表现为**掉帧**，不能延迟累积。解码期间到达的新帧
 * 直接覆盖待解码槽；LVGL 来不及显示时，`take` 只给最新那张。
 *
 * 【为什么解码时降采样，而不是解码后缩放】
 * 舞台只有 142 px 高，而烘焙帧最高 261 px。tjpgd 的 `scale` 参数是**解码期**降采样
 * （1/2、1/4、1/8），IDCT 只算需要的系数：1/2 时算力、内存都降到 1/4，还省掉 LVGL
 * 每帧缩放开销。100×131 正好装进舞台，细节在 320×240 屏上肉眼无损。
 *
 * 【为什么用 ROM 里的 tjpgd】ESP32-S3 的 ROM 自带 JPEG 解码（`ESP_ROM_HAS_JPEG_DECODE`），
 * 不占 flash、不引入组件依赖；代价是 ROM 编译期固定 `JD_FORMAT=0`（输出 RGB888），
 * 所以这里自己做 RGB888→RGB565 转换（一次减法+移位，可忽略）。
 *
 * @note 线程模型：`frame_decode_submit()` 只能由网络任务调用；
 *       `frame_decode_take()` 只能由 LVGL 任务调用。内部用互斥量保护缓冲交换。
 */

#ifndef DSH_PET_FRAME_DECODE_H
#define DSH_PET_FRAME_DECODE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "lvgl.h"

/** 线上帧头长度（见 docs/frame-format.md §4）。 */
#define FRAME_HEADER_LEN 17
/** `kind = 0x01`：动画帧。 */
#define FRAME_KIND_ANIM 0x01

/** 解码统计（心跳日志用）。 */
typedef struct {
    uint32_t decoded;       /**< 成功解码并交给 UI 的帧数 */
    uint32_t dropped;       /**< 因 seq 过期/来不及显示而丢弃的帧数 */
    uint32_t errors;        /**< JPEG 解码失败次数 */
    uint32_t busy_skips;    /**< 解码忙时被覆盖掉的帧数（正常掉帧，不是错误） */
    uint32_t last_ms;       /**< 最近一帧的解码耗时（毫秒） */
    uint32_t avg_ms;        /**< 解码耗时滑动平均（毫秒） */
    uint32_t color_ms;      /**< 最近一帧彩色平面的解码耗时（毫秒） */
    uint32_t mask_ms;       /**< 最近一帧遮罩平面的解码耗时（毫秒） */
    uint16_t last_w;        /**< 最近一帧输出宽（降采样后） */
    uint16_t last_h;        /**< 最近一帧输出高 */
    uint32_t last_seq;      /**< 最近一帧的 seq */
} frame_decode_stats_t;

/**
 * @brief 初始化解码器：分配 PSRAM 双缓冲、建解码任务。
 * @return ESP_OK 成功；ESP_ERR_NO_MEM 内存不足；其它见 esp_err.h。
 */
esp_err_t frame_decode_init(void);

/**
 * @brief 提交一帧（由网络任务调用；payload 含 17 字节头）。
 *
 * 拷贝进待解码槽后立即返回，不等解码。解码忙时新帧覆盖旧帧（掉帧而非堆积）。
 *
 * @param payload WS 二进制消息负载（含头）。
 * @param len     负载长度。
 * @return true 已接收；false 帧头非法或尺寸超出缓冲上限（会被计为 error）。
 */
bool frame_decode_submit(const uint8_t *payload, size_t len);

/**
 * @brief 取出最近解码完成的图像描述符（由 LVGL 任务调用）。
 *
 * ⚠️ 返回的是**解码器内部槽里的常驻描述符**，不是拷贝：
 * LVGL 的 `lv_image_set_src()` 只保存这个指针，之后每次重绘都会再解引用它。
 * 早期版本让调用方传一个栈上的 `lv_image_dsc_t*` 出来，函数一返回就变野指针，
 * 现象是屏幕上宠物画不出来、日志里刷 `lv_bin_decoder_info: Image color format is unknown`。
 * 所以 API 直接返回常驻指针，调用方**不要**释放、也不要缓存超过下一次 take。
 *
 * @return 有新帧时返回描述符（`data` 指向 PSRAM 中的 RGB565A8 平面）；否则 NULL。
 */
const lv_image_dsc_t *frame_decode_take(void);

/**
 * @brief 重置推流会话状态（由网络任务在**新会话建立时**调用）。
 *
 * bridge 重启后 `seq` 从 1 重新计数，若不清掉上一会话的 `last_seq`，
 * 解码器会把每一帧都判成"过期帧"丢掉 —— 现象是 `rx_frames` 一直涨、
 * `ok` 一动不动、`dropped` 飞涨（实测 ok 卡在 387、drop 到 2294）。
 * 画面因此定格在最后一帧，但网络看起来完全正常，很能骗人。
 */
/**
 * 直接渲染一对 JPEG（彩色 + 遮罩），跳过网络负载队列。
 *
 * 本地播放（flash 资源包）用它：数据不经 WS 传输，但**走与推流完全相同的解码/上屏
 * 路径**，所以两条路径的像素结果一致。遮罩允许是彩色分辨率的整数分之一
 * （资源包按半分辨率烘焙以省 flash），这里会自动双线性放大。
 *
 * @param color     彩色 JPEG（yuvj420p）
 * @param color_len 长度
 * @param mask      遮罩 JPEG（3 分量，R 通道即 alpha）
 * @param mask_len  长度
 * @return true 已解好并标记待显示
 */
bool frame_decode_render(const uint8_t *color, size_t color_len, const uint8_t *mask, size_t mask_len);

/**
 * 同 {@link frame_decode_render}，但把"这帧属于哪个本地动画"记进描述符的 `reserved`。
 *
 * 为什么需要：UI 摆放本地帧要用动画的锚点，而锚点原来是"取当前正在播的动画"算的 ——
 * 切换动画那一两帧里，当前命令已经是新动画、解码槽里还是旧动画的帧，两者锚点常常差
 * 1 px（宽高相同，尺寸校验拦不住），于是偶发"一帧右移"。把动画指针**跟着帧走**就没有这个窗口。
 *
 * @param owner `const local_anim_t *`（只读，生命周期由资源包持有，长于帧）。
 */
bool frame_decode_render_owned(const uint8_t *color, size_t color_len, const uint8_t *mask,
                               size_t mask_len, const void *owner);

void frame_decode_reset(void);

/**
 * @brief 读统计快照。
 * @param[out] out 统计。
 */
void frame_decode_get_stats(frame_decode_stats_t *out);

/**
 * @brief 将不透明静帧 JPEG 提交到后台解码任务。
 *
 * 输出到独立的常驻 PSRAM 缓冲（300x220 上限，RGB565A8，A8 全 255），不会被动画帧覆盖。
 * 图片按 300x220 等比烘焙，设备不做缩放。提交后调用方必须保持 JPEG 内存有效，直到取回完成结果。
 *
 * @param jpeg JPEG 字节
 * @param len  字节数
 * @return true 已排入后台任务；false 解码器未就绪、输入非法或已有图片任务
 */
bool frame_decode_image(const uint8_t *jpeg, size_t len);

/**
 * @brief 取回已完成的静帧解码结果。
 * @param success_out [out] 解码是否成功
 * @param dsc_out     [out] 成功时的常驻图像描述符
 * @param w_out       [out] 解码宽（可为 NULL）
 * @param h_out       [out] 解码高（可为 NULL）
 * @return true 已完成；false 仍在解码或没有待取结果
 */
bool frame_decode_image_take(bool *success_out, const lv_image_dsc_t **dsc_out, uint16_t *w_out,
                             uint16_t *h_out);

#endif /* DSH_PET_FRAME_DECODE_H */
