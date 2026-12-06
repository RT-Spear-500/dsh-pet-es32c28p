/**
 * @file sd_card.c
 * @brief TF 卡挂载（SDMMC 4-bit + FATFS）。
 */

#include "sd_card.h"

#include <stdio.h>
#include <string.h>

#include "driver/sdmmc_host.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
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

static bool s_mounted;
static char s_info[64];
static sdmmc_card_t *s_card;

esp_err_t sd_card_mount(void)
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

    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.max_freq_khz = 20000; /* GPIO matrix 走线，20 MHz 稳（40 MHz 才需要 IO_MUX 直连） */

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

    const esp_err_t err =
        esp_vfs_fat_sdmmc_mount("/sdcard", &host, &slot, &mount_cfg, &s_card);
    if (err != ESP_OK) {
        /* 没插卡是**正常状态**（板子可以只靠 flash），所以只打 INFO。 */
        ESP_LOGI(TAG, "TF 卡不可用（%s）：本地动画回退到 flash 资源包", esp_err_to_name(err));
        return err;
    }

    s_mounted = true;
    const sdmmc_card_t *c = s_card;
    /* 容量 = 扇区数 × 扇区大小（不要拿 capacity 直接当字节数） */
    const double bytes = (double)c->csd.capacity * (double)c->csd.sector_size;
    snprintf(s_info, sizeof(s_info), "%s %.1f GB", c->cid.name[0] ? c->cid.name : "SD",
             bytes / (1024.0 * 1024.0 * 1024.0));
    ESP_LOGI(TAG, "TF 卡已挂载：%s（4-bit 20MHz，扇区 %u B）", s_info, (unsigned)c->csd.sector_size);
    return ESP_OK;
}

bool sd_card_mounted(void) { return s_mounted; }

const char *sd_card_info(void) { return s_info; }
