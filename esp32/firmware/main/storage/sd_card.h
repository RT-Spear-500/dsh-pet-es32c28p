/**
 * @file sd_card.h
 * @brief TF(microSD) 卡挂载：给"本地动画从卡上读"提供 FATFS 文件系统。
 *
 * 为什么板子要插卡：12 MB 的 flash 装不下高清动画（140 宽版本 15 个就 21 MB，
 * 全量 115 个约 200 MB），而 SD 卡随便 8 GB。卡上放**同一个资源包格式**，
 * 只是分辨率更高、动画更全；换素材不用擦片重烧，拷一个文件重启即可。
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

/**
 * 挂载 TF 卡到 `/sdcard`（SDMMC 4-bit，20 MHz）。
 *
 * **不阻塞开机**：没插卡、卡坏、格式不对都只打日志并返回错误，
 * 固件会退回用 flash 里的资源包。重复调用是安全的。
 *
 * @return ESP_OK 表示已挂载；ESP_ERR_NOT_FOUND 表示没卡；其它为挂载失败
 */
esp_err_t sd_card_mount(void);

/**
 * 热插拔轮询：**由调用方周期驱动**（不要为它单独建任务）。
 *
 * 板子的 TF 座**没有卡检测（CD）引脚**（见 docs/hardware.md），"卡在不在"
 * 只能靠软件探测。函数内部自带 **2 s 节流**，重复调用幂等；放在 LVGL 循环里
 * 每拍调也没关系（真正的 SDMMC 访问被节流到 ~2 s 一次）。
 *
 * 行为（第 21 批提速/加固）：
 *   - **未挂载**：每 ~2 s 试一次 sd_card_mount()，插上卡 2~4 s 内自动恢复并打一条
 *     "TF 卡重新插入并挂载"；没插卡时失败日志压到每 ~1 分钟一行；
 *   - **已挂载**：每 ~2 s 探一次卡：
 *       · 资源包来自 flash（运行时没 FATFS I/O）→ 直接发 CMD13（SEND_STATUS）；
 *       · 资源包来自卡 → 对 `/sdcard/assets.pack` 做**随机偏移读 4 字节**。
 *         旧实现用 opendir/readdir，FATFS 根目录缓存会让"卡拔了也探活成功"，
 *         拔卡后设备毫无反应；随机偏移读必然产生真磁盘访问，且走 VFS 锁与
 *         播放器串行化。连续 2 次失败（≈4 s）判定拔出。
 *
 * **卸载安全闸（重要）**：资源包当前来自 TF 卡（`local_assets_source()=="sd"`）时
 * 本模块**不自己卸载**（local_assets 的 FILE* 还开着、local_play 每帧都在读卡）。
 * 应用层（`main.c` 的 `sd_hotplug_tick()`）发现 `sd_card_media_ok()==false` 后，
 * 会先停机 + `local_assets_reload()` 回退 flash，再调用 `sd_card_unmount()`；
 * 只有卡真的卸载过，插回来的卡才会重新走 CMD0/ACMD41 初始化。
 *
 * 注意：探测失败时一次调用可能阻塞到 SDMMC 命令超时（十~百毫秒级），所以调用方
 * 必须保持秒级节流（不要每帧都调）；本函数内部也做了同样节流，双保险。
 */
void sd_card_poll_hotplug(void);

/**
 * 卡当前是否**可读**（挂载 + 最近一次探活成功）。
 *
 * 与 `sd_card_mounted()` 的区别：资源包正在用卡时，拔卡后按安全约束**不卸载**，
 * 于是 mounted 仍是 true、但卡已经读不到 —— 这个接口让应用层能发现"卡没了"，
 * 从而提示用户/回退到内置资源包。
 */
bool sd_card_media_ok(void);

/** 卡是否已挂载（未挂载时资源读取应回退到 flash）。 */
bool sd_card_mounted(void);

/** 卡的容量与文件系统名（给日志用；未挂载时返回空串）。 */
const char *sd_card_info(void);

/*────────────────────────────────────────────────────────────────────────────
 * 读盘错误上报 / 快速重探 / 诊断
 *
 * 背景（第 27 批）：用户反馈"TF 卡有时候会掉，宠物动作突然停顿"。播放路径原来只有
 * "读失败就下一帧再试"——如果坏的是资源包里某一段（坏块/接触不良导致的 CRC），
 * 探活的 4 字节随机读可能一直成功，播放器却会永久卡在同一帧。这里把"读失败"变成
 * 一等信号：计数 + 请求立即重探，主循环据此恢复（详见 bring-up 第 27 批）。
 *──────────────────────────────────────────────────────────────────────────*/

/** @brief 资源/播放路径上报一次 SD 读**失败**（累计计数，并请求下一拍立即重探）。 */
void sd_card_note_io_error(void);

/** @brief 资源/播放路径上报一次 SD 读**成功**（累计计数，用于算误码率）。 */
void sd_card_note_io_ok(void);

/** @brief 请求下一拍立刻探活（不等 2 s 节流）。用于读失败后快速确认卡还在不在。 */
void sd_card_request_recheck(void);

/**
 * @brief 读取诊断计数（串口 `{"cmd":"sd"}` 用）。
 * @param ok       成功读次数（可为 NULL）
 * @param err      失败读次数
 * @param rechecks 因错误触发的立即重探次数
 */
void sd_card_get_io_stats(uint32_t *ok, uint32_t *err, uint32_t *rechecks);

/** 卡上资源包压力读结果（串口 `{"cmd":"sdtest"}` 用）。 */
typedef struct {
    uint32_t chunks;   /**< 实际读的块数 */
    uint32_t ok;       /**< 成功块数 */
    uint32_t err;      /**< 失败块数 */
    uint32_t max_ms;   /**< 单块最长耗时 */
    uint32_t total_ms; /**< 总耗时 */
} sd_card_io_test_t;

/**
 * @brief 对卡上 `/sdcard/assets.pack` 做随机偏移压力读（**只读**，不改卡）。
 *
 * 用途：区分"卡真的读不了"和"播放路径偶发"。PC 端串口命令能立刻得到误码率；
 * 失败块会走 `sd_card_note_io_error()`，因此也会触发一次立即探活。
 *
 * @param chunks      读多少块（1..2000，建议 64~256）
 * @param chunk_bytes 每块字节数（512..32768，建议 4096）
 * @param out         结果
 * @return ESP_OK 完成；ESP_ERR_INVALID_STATE 未挂载；ESP_ERR_NOT_FOUND 卡上没有资源包
 */
esp_err_t sd_card_io_test(uint32_t chunks, uint32_t chunk_bytes, sd_card_io_test_t *out);

/**
 * @brief 主动卸载 FATFS（关机/深睡前，或"卡读不到后重新挂载"前用）。
 *
 * **调用方必须先停机并释放资源包**（`local_play_stop_wait()` + `local_assets_reload()`），
 * 否则 local_assets 的 FILE* 会留在已卸载的 VFS 上。本函数只负责卸载与清状态，
 * 卸载失败也按"已卸载"处理并打日志；下一次 `sd_card_poll_hotplug()` 会自动重挂。
 */
esp_err_t sd_card_unmount(void);
