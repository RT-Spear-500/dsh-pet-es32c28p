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

/** 卡是否已挂载（未挂载时资源读取应回退到 flash）。 */
bool sd_card_mounted(void);

/** 卡的容量与文件系统名（给日志用；未挂载时返回空串）。 */
const char *sd_card_info(void);
