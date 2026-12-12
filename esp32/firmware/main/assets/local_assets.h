/**
 * @file local_assets.h
 * @brief 读 `assets` flash 分区里的**本地动画资源包**（格式见 bake/tools/pack-assets.mjs）。
 *
 * 设计要点：
 *   - 资源包是**只读**的，构建期由 PC 生成、烧进独立分区，设备端不做文件系统
 *     （理由见 pack-assets.mjs 头部注释）。
 *   - 启动时只把 15 个动画的索引读进内存（不到 1 KB），帧表在**开始播放某个动画时**
 *     才读（每个约 4 KB）—— 3500 帧的帧表全塞内存没必要。
 *   - 读帧用 esp_partition_read 读进 PSRAM 缓冲，一次一帧（约 4 KB），
 *     不 mmap 整个 11 MB 分区：省地址空间，也不用担心 cache 映射限制。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

/** 一个本地动画的元信息（指向资源包索引，不拥有内存）。 */
typedef struct {
    char name[48];      /**< UTF-8 动画名，与 bridge 的 anim.name 完全一致（v2 格式，最长 47 字节） */
    uint16_t frames;    /**< 帧数 */
    uint8_t fps;        /**< 原始帧率（源动画的 fps，播放端可再限速） */
    bool loop;          /**< 是否无限循环（待机/呼吸类） */
    uint16_t width;     /**< 彩色平面宽（= 显示尺寸） */
    uint16_t height;    /**< 彩色平面高 */
    uint16_t mask_w;    /**< 遮罩存储尺寸（通常是宽高的一半） */
    uint16_t mask_h;    /**< 遮罩存储高 */
    int16_t anchor_x;   /**< 源参考点（水平中心）在本画布中的 x（v3 锚点） */
    int16_t anchor_y;   /**< 源参考点（底边）在本画布中的 y（v3 锚点） */
} local_anim_t;

/**
 * 挂载资源包：查找分区、校验头部魔数/版本，把动画索引读进内存。
 *
 * 没有分区或分区为空（只烧了 app，没烧 assets）时返回 ESP_ERR_NOT_FOUND 并打日志，
 * **不阻塞开机** —— 没资源包时推流照样能用，只是热点动画不流畅。
 */
esp_err_t local_assets_init(void);

/**
 * 只释放当前资源包（关 FILE*、释放帧表缓存、清空索引），**不重新扫描**。
 *
 * 给"卡读不到 → 卸载 FATFS → 再重扫"用：必须先断开卡上的文件句柄，
 * 卸载 VFS 才不会留下悬空 FILE*；调用方随后自行调 `local_assets_reload()`。
 */
void local_assets_release(void);

/**
 * 重新扫描资源包（先 `local_assets_release()`，再按"卡优先、flash 兜底"重新 init）。
 *
 * 用途：TF 卡拔出/插回后，让设备不必重启就切到内置包或回到卡上包。
 * **调用方必须先 `local_play_stop_wait()`**（不能让播放任务在我们关 FILE* 时读帧），
 * 成功后原动画索引作废，需要重新 `local_play_start()`。
 */
esp_err_t local_assets_reload(void);

/**
 * 启动时是否遇到了**资源包版本不符**（给 main 弹启动气泡用，别在播放路径里调用）。
 *
 * 为什么需要它：`local_assets_init()` 只会返回一个笼统的错误码 —— 卡上/分区里的包
 * 旧了、根本没包、分区没烧，对用户来说都是"没有本地动画"。版本号在 init 读 header
 * 时已经看到过，这里直接取记下来的值（**不会**再去读一遍分区/卡）。
 *
 * 语义（刻意保守，避免误报）：只有 **最终没有装载到任何可用资源包**、且过程中见过
 * 版本不符时才返回 true。卡上包旧但 flash 包新并成功兜底的情况不算 —— 那时播放在
 * 正常跑（只是少了几十个动画），不该弹"错误"气泡去打扰用户，日志里已有记录。
 *
 * @param got    输出：看到的不符版本号（可为 NULL）
 * @param expect 输出：固件期望的版本号（可为 NULL）
 * @return true 表示"提示用户重新打包/拷贝资源"是有意义的
 */
bool local_assets_version_mismatch(uint16_t *got, uint16_t *expect);

/** 资源来自哪里："sd" / "flash" / "none"（日志与心跳用）。 */
const char *local_assets_source(void);

/** 本地动画数量（0 表示没有资源包）。 */
int local_assets_count(void);

/** 按下标取动画元信息（越界返回 NULL）。 */
const local_anim_t *local_assets_get(int index);

/** 按名字查动画（找不到返回 NULL）。 */
const local_anim_t *local_assets_find(const char *name);

/**
 * 读某动画的帧表到内部缓存（切动画时调用一次，约 4 KB 读 + 字符串比较）。
 * @return 成功时后续 local_assets_read_frame 可用
 */
esp_err_t local_assets_prepare(const local_anim_t *anim);

/**
 * 读一帧的彩色/遮罩 JPEG 字节（帧表必须已 prepare）。
 *
 * @param anim    动画
 * @param frame   帧下标
 * @param col_buf 彩色输出缓冲
 * @param col_cap 容量
 * @param col_len 实际长度
 * @param mask_buf 遮罩输出缓冲
 * @param mask_cap 容量
 * @param mask_len 实际长度
 * @return ESP_OK 成功；缓冲不够返回 ESP_ERR_INVALID_SIZE
 */
esp_err_t local_assets_read_frame(const local_anim_t *anim, int frame, uint8_t *col_buf, size_t col_cap,
                                  size_t *col_len, uint8_t *mask_buf, size_t mask_cap, size_t *mask_len);

/** 资源包占用字节数（日志用）。 */
uint32_t local_assets_pack_bytes(void);

/**
 * @brief 调试注入：让接下来 n 次"从 SD 读资源"强制失败（0 = 关闭）。
 *
 * 用于**验证播放器读盘熔断/自愈**这条新路径（第 27 批）——总不能真去拔卡或制造坏块。
 * 只在串口调试命令 `{"cmd":"sdfail","count":N}` 里用；正常逻辑不会调用。
 * 注入的失败同样计入 `sd_card_note_io_error()`，因此会触发立即探活，行为与真失败一致。
 */
void local_assets_debug_fail_reads(uint32_t n);
