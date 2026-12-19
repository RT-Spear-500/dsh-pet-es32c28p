/**
 * @file serial_config.c
 * @brief USB 串口配网（实现说明见 serial_config.h）。
 *
 * 同时监听两条"串口"通道，插哪个 USB 口都能用：
 *   1. **USB Serial/JTAG**（ESP32-S3 原生 USB，Windows 显示为 USB 串行设备）——
 *      现在开发板插的就是这个口（COM3）；
 *   2. **UART0**（板载 USB-UART 桥，GPIO43/44）——老式接法/CH340 口。
 * 两条通道收到的数据走同一行缓冲/协议，回复同时写到两条通道。
 */

#include "net/serial_config.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <inttypes.h>
#include <sys/stat.h>
#include <math.h>

#include "assets/local_assets.h"
#include "assets/local_play.h"
#include "audio/audio_out.h"
#include "bsp/bsp_battery.h"
#include "bsp/bsp_pins.h"
#include "cJSON.h"
#include "driver/gpio.h"
#include "driver/uart.h"
#include "driver/usb_serial_jtag.h"
#include "esp_heap_caps.h"
#include "esp_rom_crc.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "soc/uart_pins.h"
#include "settings/net_config.h"
#include "settings/app_settings.h"
#include "storage/sd_card.h"
#include "hal/hal.h"
#include "hal/hal_esp32.h"
#include "net/net_link.h"
#include "power/deep_sleep.h"
#include "power/clock_sleep.h"
#include "power/power_mgr.h"
#include "pet_menu.h"
#include "app_debug.h"
#include "voice/wake_word.h"

static const char *TAG = "serialcfg";

#define SER_CFG_UART UART_NUM_0
#define SER_CFG_BAUD 115200
#define SER_CFG_RX_BUF 2048
#define SER_CFG_TX_BUF 1024
#define SER_CFG_USJ_RX_BUF 4096
#define SER_CFG_USJ_TX_BUF 1024
#define SER_CFG_LINE_MAX 512
#define SER_CFG_TASK_STACK 8192
#define SER_CFG_TASK_PRIO 3
#define SER_CFG_TASK_CORE 0

static char s_line[SER_CFG_LINE_MAX];
static size_t s_line_len;
static bool s_started;

/* ── 调试文件上传（sdput）──
 * 为什么需要：唤醒词模型（mn5q8_cn 2.2 MB）放在 TF 卡上，但板子只有 USB 串口
 * 能通到 PC，没法直接往卡里写文件。这里开一条"命令 + 裸二进制"通道：
 *   PC: {"cmd":"sdput","path":"/sdcard/srmodels/mn5q8_cn/mn5q8_data","size":2201963}\r\n
 *   设备: PROV:SDPUT ready\r\n   ← PC 收到后再发 size 字节裸数据
 *   设备: PROV:SDPUT done\r\n
 * 校验用 {"cmd":"sdsum","path":...} 回 CRC32（二进制用文本传会膨胀 4/3，不值得）。 */
static FILE *s_put_fp;
static uint32_t s_put_left;
static uint32_t s_put_total;
static uint32_t s_put_done;
static TickType_t s_put_start;
static char s_put_path[160];
static uint16_t s_put_chunk;   /* 每个 ack 的块大小（流控：PC 收到 ack 才发下一块） */
static uint16_t s_put_got;     /* 当前块已收字节 */
static uint8_t *s_put_buf;

/** 有界字符串拷贝（避免 -Werror=stringop-truncation）。 */
static void copy_field(char *dst, size_t dstsz, const char *src)
{
    if (dstsz == 0 || src == NULL) {
        return;
    }
    size_t n = strlen(src);
    if (n >= dstsz) {
        n = dstsz - 1;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/** 回复一行到两条串口通道（PC 端按 `PROV:` 前缀解析；不走 ESP_LOG 免时间戳干扰）。 */
static void reply(const char *line)
{
    const size_t n = strlen(line);
    (void)usb_serial_jtag_write_bytes(line, n, pdMS_TO_TICKS(50));
    (void)usb_serial_jtag_write_bytes("\r\n", 2, pdMS_TO_TICKS(50));
    (void)uart_write_bytes(SER_CFG_UART, line, n);
    (void)uart_write_bytes(SER_CFG_UART, "\r\n", 2);
}

static bool json_str(const cJSON *obj, const char *key, char *dst, size_t dstsz)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!cJSON_IsString(item) || item->valuestring == NULL) {
        return false;
    }
    copy_field(dst, dstsz, item->valuestring);
    return true;
}

/** 逐级创建 path 的父目录（FATFS 的 mkdir 不支持 -p）。 */
static void ensure_parent_dirs(const char *path)
{
    char tmp[160];
    copy_field(tmp, sizeof(tmp), path);
    for (char *p = tmp + 1; *p != '\0'; p++) {
        if (*p != '/') {
            continue;
        }
        *p = '\0';
        (void)mkdir(tmp, 0777); /* 已存在返回 -1/EEXIST，忽略 */
        *p = '/';
    }
}

/** 文件 CRC32（校验 sdput 上传是否完整；PC 端用 zlib.crc32 对比）。 */
static bool file_crc32(const char *path, uint32_t *out_size, uint32_t *out_crc)
{
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        return false;
    }
    static uint8_t buf[4096];
    uint32_t crc = 0;
    uint32_t total = 0;
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) {
        crc = esp_rom_crc32_le(crc, buf, (uint32_t)n);
        total += (uint32_t)n;
    }
    fclose(fp);
    *out_size = total;
    *out_crc = crc;
    return true;
}

/**
 * TF 卡诊断：mounted=挂载成功, media=最近探活可读, source=当前资源包来源(sd/flash/none)。
 *
 * 第 27 批起附带读盘统计：ioOk/ioErr = 资源读取路径成功/失败次数，
 * rechecks = 因读失败触发的"立即重探"次数，playErr = 播放器累计错误帧数。
 * 用户反馈"卡偶尔掉"时，用这几个数就能区分"卡真读不了"和"播放器偶发"。
 */
static void reply_sd(void)
{
    uint32_t io_ok = 0;
    uint32_t io_err = 0;
    uint32_t rechecks = 0;
    uint32_t played = 0;
    uint32_t play_err = 0;
    uint32_t avg_ms = 0;
    sd_card_get_io_stats(&io_ok, &io_err, &rechecks);
    local_play_get_stats(&played, &play_err, &avg_ms);

    char buf[384];
    snprintf(buf, sizeof(buf),
             "PROV:SD {\"mounted\":%s,\"media\":%s,\"source\":\"%s\",\"info\":\"%s\","
             "\"ioOk\":%lu,\"ioErr\":%lu,\"rechecks\":%lu,\"played\":%lu,\"playErr\":%lu,\"avgMs\":%lu}",
             sd_card_mounted() ? "true" : "false", sd_card_media_ok() ? "true" : "false",
             local_assets_source(), sd_card_info(), (unsigned long)io_ok, (unsigned long)io_err,
             (unsigned long)rechecks, (unsigned long)played, (unsigned long)play_err,
             (unsigned long)avg_ms);
    reply(buf);
}

/** SD 压力读测试：`{"cmd":"sdtest","chunks":64}`，随机偏移读 4 KB/块，只读。 */
static void reply_sd_test(uint32_t chunks)
{
    sd_card_io_test_t res;
    const esp_err_t err = sd_card_io_test(chunks, 4096, &res);
    if (err != ESP_OK) {
        char buf[96];
        snprintf(buf, sizeof(buf), "PROV:ERR sdtest_%s", esp_err_to_name(err));
        reply(buf);
        return;
    }
    char buf[256];
    snprintf(buf, sizeof(buf),
             "PROV:SDTEST {\"chunks\":%lu,\"ok\":%lu,\"err\":%lu,\"maxMs\":%lu,\"totalMs\":%lu}",
             (unsigned long)res.chunks, (unsigned long)res.ok, (unsigned long)res.err,
             (unsigned long)res.max_ms, (unsigned long)res.total_ms);
    reply(buf);
}

static void reply_status(void)
{
    const net_config_t *cfg = net_config_get();
    char buf[256];
    snprintf(buf, sizeof(buf),
             "PROV:STATUS {\"ssid\":\"%s\",\"host\":\"%s\",\"port\":%u,"
             "\"tokenLen\":%u,\"passSet\":%s,\"fromNvs\":%s}",
             cfg->ssid[0] != '\0' ? cfg->ssid : "", cfg->host[0] != '\0' ? cfg->host : "",
             (unsigned)cfg->port, (unsigned)strlen(cfg->token),
             cfg->pass[0] != '\0' ? "true" : "false", net_config_from_nvs() ? "true" : "false");
    reply(buf);
}

/** 处理一行 JSON。返回 true 表示配置已保存、即将重启。 */
static bool handle_line(char *line)
{
    cJSON *root = cJSON_Parse(line);
    if (root == NULL || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        reply("PROV:ERR bad_json");
        return false;
    }

    const cJSON *cmd = cJSON_GetObjectItemCaseSensitive(root, "cmd");
    if (cJSON_IsString(cmd) && cmd->valuestring != NULL) {
        if (strcmp(cmd->valuestring, "status") == 0) {
            cJSON_Delete(root);
            reply_status();
            return false;
        }
        if (strcmp(cmd->valuestring, "ping") == 0) {
            cJSON_Delete(root);
            reply("PROV:PONG");
            return false;
        }
        if (strcmp(cmd->valuestring, "reboot") == 0) {
            cJSON_Delete(root);
            reply("PROV:REBOOT");
            vTaskDelay(pdMS_TO_TICKS(150)); /* 先把回复发出去再重启 */
            esp_restart();
            return false;
        }
        if (strcmp(cmd->valuestring, "sd") == 0) {
            cJSON_Delete(root);
            reply_sd();
            return false;
        }
        if (strcmp(cmd->valuestring, "sdfail") == 0) {
            /* 调试/自动化：强制接下来 N 次 SD 资源读失败，验证播放器"读盘熔断 → 自愈"。
             * 例：{"cmd":"sdfail","count":20}；count=0 关闭注入。 */
            const cJSON *count_item = cJSON_GetObjectItemCaseSensitive(root, "count");
            uint32_t count = cJSON_IsNumber(count_item) ? (uint32_t)count_item->valuedouble : 20;
            cJSON_Delete(root);
            local_assets_debug_fail_reads(count);
            reply("PROV:SDFAIL");
            return false;
        }
        if (strcmp(cmd->valuestring, "sdtest") == 0) {
            /* 调试/诊断：随机偏移压力读卡上资源包，量化误码率（只读，不改卡）。
             * chunks 缺省 64（256 KB），上限 2000（8 MB）；读失败会驱动一次立即探活。 */
            const cJSON *chunks_item = cJSON_GetObjectItemCaseSensitive(root, "chunks");
            uint32_t chunks = cJSON_IsNumber(chunks_item) ? (uint32_t)chunks_item->valuedouble : 64;
            cJSON_Delete(root);
            if (chunks == 0 || chunks > 2000) {
                reply("PROV:ERR bad_chunks");
            } else {
                reply_sd_test(chunks);
            }
            return false;
        }
        if (strcmp(cmd->valuestring, "sdput") == 0) {
            /* 把 PC 上的文件写进 TF 卡（唤醒词模型 2.2 MB 靠它上传）。
             * 流控：PC 每发一块（默认 4 KB）等设备回 SDCHUNK 再发下一块，
             * 避免 USB RX 环形缓冲在 SD 写盘卡顿时溢出丢字节。只允许 /sdcard/ 下。 */
            char path[sizeof(s_put_path)];
            const cJSON *size_item = cJSON_GetObjectItemCaseSensitive(root, "size");
            const cJSON *chunk_item = cJSON_GetObjectItemCaseSensitive(root, "chunk");
            const uint32_t size = cJSON_IsNumber(size_item) ? (uint32_t)size_item->valuedouble : 0;
            uint32_t chunk = cJSON_IsNumber(chunk_item) ? (uint32_t)chunk_item->valuedouble : 2048;
            if (chunk < 512 || chunk > 16384) {
                chunk = 2048;
            }
            const bool ok = json_str(root, "path", path, sizeof(path)) && size > 0 &&
                            size <= 16u * 1024u * 1024u && strncmp(path, "/sdcard/", 8) == 0;
            cJSON_Delete(root);
            if (!s_started) {
                reply("PROV:ERR not_ready");
                return false;
            }
            if (!ok) {
                reply("PROV:ERR bad_sdput");
                return false;
            }
            if (!sd_card_mounted()) {
                reply("PROV:ERR no_sd");
                return false;
            }
            ensure_parent_dirs(path);
            FILE *fp = fopen(path, "wb");
            if (fp == NULL) {
                reply("PROV:ERR sdput_open");
                return false;
            }
            if (s_put_buf == NULL || s_put_chunk != chunk) {
                free(s_put_buf);
                s_put_buf = heap_caps_malloc(chunk, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                if (s_put_buf == NULL) {
                    s_put_buf = malloc(chunk);
                }
                if (s_put_buf == NULL) {
                    fclose(fp);
                    reply("PROV:ERR sdput_nomem");
                    return false;
                }
                s_put_chunk = (uint16_t)chunk;
            }
            s_put_fp = fp;
            s_put_left = size;
            s_put_total = size;
            s_put_done = 0;
            s_put_got = 0;
            s_put_start = xTaskGetTickCount();
            copy_field(s_put_path, sizeof(s_put_path), path);
            char buf[128];
            snprintf(buf, sizeof(buf), "PROV:SDPUT ready %u chunk=%u", (unsigned)size,
                     (unsigned)s_put_chunk);
            reply(buf);
            ESP_LOGI(TAG, "开始接收文件：%s（%u 字节）", s_put_path, (unsigned)size);
            return false;
        }
        if (strcmp(cmd->valuestring, "sdsum") == 0) {
            /* 校验卡上文件：{"cmd":"sdsum","path":"/sdcard/...",} → 长度 + CRC32。 */
            char path[sizeof(s_put_path)];
            const bool ok = json_str(root, "path", path, sizeof(path));
            cJSON_Delete(root);
            uint32_t size = 0;
            uint32_t crc = 0;
            if (!ok) {
                reply("PROV:ERR bad_sdsum");
            } else if (!file_crc32(path, &size, &crc)) {
                reply("PROV:ERR sdsum_open");
            } else {
                char buf[320];
                snprintf(buf, sizeof(buf), "PROV:SDSUM {\"path\":\"%s\",\"size\":%u,\"crc32\":\"%08x\"}",
                         path, (unsigned)size, (unsigned)crc);
                reply(buf);
            }
            return false;
        }
        if (strcmp(cmd->valuestring, "wake") == 0) {
            /* 唤醒词诊断：wake（状态）/ wake sim=1（模拟命中，验证自动录音链路）。 */
            const cJSON *sim_item = cJSON_GetObjectItemCaseSensitive(root, "sim");
            const bool sim = cJSON_IsNumber(sim_item) && sim_item->valuedouble != 0;
            cJSON_Delete(root);
            if (sim) {
                wake_word_debug_simulate();
            }
            char buf[160];
            snprintf(buf, sizeof(buf),
                     "PROV:WAKE {\"ready\":%s,\"hits\":%lu,\"sim\":%s,\"model\":\"mn5q8_cn\"}",
                     wake_word_is_ready() ? "true" : "false", (unsigned long)wake_word_hits(),
                     sim ? "true" : "false");
            reply(buf);
            return false;
        }
        if (strcmp(cmd->valuestring, "mic") == 0) {
            /* 麦克风自检：走和"唤醒自动录音"完全相同的共享环通路，打峰值/RMS。
             * 用来区分"麦克风/增益问题"和"录音通路切换问题"。 */
            const cJSON *ms_item = cJSON_GetObjectItemCaseSensitive(root, "ms");
            int ms = cJSON_IsNumber(ms_item) ? (int)ms_item->valuedouble : 1500;
            if (ms < 200 || ms > 10000) {
                ms = 1500;
            }
            cJSON_Delete(root);
            reply("PROV:MIC start");
            if (wake_word_is_ready()) {
                int16_t buf[320];
                int32_t peak = 0;
                double sumsq = 0.0;
                uint32_t total = 0;
                wake_word_capture_begin();
                const TickType_t t0 = xTaskGetTickCount();
                while ((xTaskGetTickCount() - t0) < pdMS_TO_TICKS(ms)) {
                    const int got = wake_word_capture_read(buf, 320, 50);
                    for (int i = 0; i < got; i++) {
                        const int32_t v = buf[i];
                        const int32_t a = (v < 0) ? -v : v;
                        if (a > peak) {
                            peak = a;
                        }
                        sumsq += (double)v * (double)v;
                    }
                    total += (uint32_t)got;
                }
                wake_word_capture_end();
                const double rms = total ? sqrt(sumsq / (double)total) : 0.0;
                ESP_LOGI(TAG, "共享环录音自检：%d ms / %" PRIu32 " 帧，峰值 %" PRId32 "，RMS %.0f",
                         ms, total, peak, rms);
            } else {
                wake_word_pause();
                wake_word_park_wait(500);
                audio_in_selftest(ms);
                wake_word_resume();
            }
            reply("PROV:MIC done");
            return false;
        }
        if (strcmp(cmd->valuestring, "saysim") == 0) {
            /* 调试/自动化：注入一条网络台词，验证"收到 → 到点收起 → 空内容隐藏整框"。
             * holdMs 缺省 0 = 设备兜底超时（12 s）；例：{"cmd":"saysim","text":"测试","holdMs":3000}。 */
            const cJSON *text_item = cJSON_GetObjectItemCaseSensitive(root, "text");
            const cJSON *hold_item = cJSON_GetObjectItemCaseSensitive(root, "holdMs");
            const uint32_t hold = cJSON_IsNumber(hold_item) ? (uint32_t)hold_item->valuedouble : 0;
            if (!cJSON_IsString(text_item) || text_item->valuestring[0] == '\0') {
                cJSON_Delete(root);
                reply("PROV:ERR bad_text");
                return false;
            }
            char text[NET_SAY_MAX];
            snprintf(text, sizeof(text), "%s", text_item->valuestring);
            cJSON_Delete(root);
            net_link_debug_inject_say(text, hold);
            reply("PROV:SAYSIM");
            return false;
        }
        if (strcmp(cmd->valuestring, "menu") == 0) {
            /* 调试/自动化：模拟点一下互动菜单的第 N 项（0..12，契约见 pet_menu_item_t）。
             * 只记一个待执行值，真正的播放由 LVGL 任务取走执行（LVGL 非线程安全）。 */
            const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, "item");
            const int idx = cJSON_IsNumber(item) ? (int)item->valuedouble : -1;
            cJSON_Delete(root);
            if (idx < 0 || idx >= PET_MENU_COUNT) {
                reply("PROV:ERR bad_item");
            } else {
                pet_menu_request(idx);
                reply("PROV:MENU");
            }
            return false;
        }
        if (strcmp(cmd->valuestring, "chat") == 0) {
            /* 调试/自动化：绕过 ASR 直接发一条 /chat（验证"只聊天不派活"链路）。 */
            char text[200];
            const cJSON *tv = cJSON_GetObjectItemCaseSensitive(root, "text");
            const char *src = cJSON_IsString(tv) ? tv->valuestring : "";
            copy_field(text, sizeof(text), src);
            const bool ok = text[0] != '\0' && net_link_send_chat(text);
            cJSON_Delete(root);
            reply(ok ? "PROV:CHAT" : "PROV:ERR chat");
            return false;
        }
        if (strcmp(cmd->valuestring, "img") == 0) {
            /* 调试/自动化：让 bridge 下发一张配图（name 省略 = 随机挑）。 */
            char name[64];
            name[0] = '\0';
            const cJSON *nv = cJSON_GetObjectItemCaseSensitive(root, "name");
            if (cJSON_IsString(nv) && nv->valuestring != NULL) {
                copy_field(name, sizeof(name), nv->valuestring);
            }
            const bool ok = net_link_send_cmd_image(name);
            cJSON_Delete(root);
            reply(ok ? "PROV:IMG" : "PROV:ERR img");
            return false;
        }
        if (strcmp(cmd->valuestring, "sound") == 0) {
            /* 调试/自动化：直接播一段触摸音效（不必真的去点屏幕），验证
             * "短音效收尾排空 DMA 再关功放" 的修复（日志里能看到 140 ms 排空）。 */
            char kind[16];
            kind[0] = '\0';
            const cJSON *kv = cJSON_GetObjectItemCaseSensitive(root, "kind");
            if (cJSON_IsString(kv) && kv->valuestring != NULL) {
                copy_field(kind, sizeof(kind), kv->valuestring);
            }
            cJSON_Delete(root);
            if (strcmp(kind, "press") == 0) {
                dsh_hal_audio_play(DSH_HAL_SOUND_PRESS);
                reply("PROV:SOUND press");
            } else if (strcmp(kind, "release") == 0) {
                dsh_hal_audio_play(DSH_HAL_SOUND_RELEASE);
                reply("PROV:SOUND release");
            } else {
                reply("PROV:ERR bad_kind");
            }
            return false;
        }
        if (strcmp(cmd->valuestring, "picture") == 0) {
            /* 调试/自动化：模拟点互动菜单「图片」（内置图 + 向 bridge 要配图）。 */
            cJSON_Delete(root);
            pet_menu_request(PET_MENU_IMAGE);
            reply("PROV:PICTURE");
            return false;
        }
        if (strcmp(cmd->valuestring, "bat") == 0) {
            /* 电池诊断（实装电池后标定/排查用）：同时给原始码、ADC mV、换算电压、百分比。
             * 例：{"cmd":"bat"} → PROV:BAT {"valid":1,"div":2000,...} */
            int adc_mv = 0;
            int bat_mv_raw = 0;
            const bool have_raw = bsp_battery_read_raw(&adc_mv, &bat_mv_raw);
            int mv = 0;
            int pct = 0;
            const bool valid = bsp_battery_read(&mv, &pct);
            char line[220];
            snprintf(line, sizeof(line),
                     "PROV:BAT {\"valid\":%d,\"div\":%d,\"adcMv\":%d,\"batMv\":%d,"
                     "\"percent\":%d,\"raw\":%d,\"chargingPin\":\"none\"}",
                     valid ? 1 : 0, bsp_battery_get_divider(), have_raw ? adc_mv : 0,
                     valid ? mv : (have_raw ? bat_mv_raw : 0), valid ? pct : 0,
                     bsp_battery_read_counts());
            cJSON_Delete(root);
            reply(line);
            return false;
        }
        if (strcmp(cmd->valuestring, "batdiv") == 0) {
            /* 运行期改分压比并落盘（换板/换电阻时不用重烧）。例：{"cmd":"batdiv","den":2000} */
            const cJSON *dv = cJSON_GetObjectItemCaseSensitive(root, "den");
            const int den = cJSON_IsNumber(dv) ? (int)dv->valuedouble : 0;
            cJSON_Delete(root);
            if (den < 1000 || den > 20000) {
                reply("PROV:ERR bad_den");
            } else {
                app_settings_set_batt_div(den);
                bsp_battery_set_divider(den);
                /* 不在串口任务里写 flash（栈在 PSRAM，关 cache 会 assert）：交给 LVGL 任务落盘。 */
                app_debug_request_settings_save();
                char line[64];
                snprintf(line, sizeof(line), "PROV:BATDIV %d", den);
                reply(line);
            }
            return false;
        }
        if (strcmp(cmd->valuestring, "sleepafter") == 0) {
            /* 设置"息屏后多久自动深睡"（秒，0=关）。例：{"cmd":"sleepafter","s":60} */
            const cJSON *sv = cJSON_GetObjectItemCaseSensitive(root, "s");
            const int sec = cJSON_IsNumber(sv) ? (int)sv->valuedouble : -1;
            cJSON_Delete(root);
            if (sec < 0 || sec > 7200) {
                reply("PROV:ERR bad_seconds");
            } else {
                app_settings_set_sleep_after(sec);
                app_debug_request_settings_save();
                char line[64];
                snprintf(line, sizeof(line), "PROV:SLEEPAFTER %d", sec);
                reply(line);
            }
            return false;
        }
        if (strcmp(cmd->valuestring, "sleep") == 0) {
            /* 立即深睡（验收用）：真正的清理在 LVGL 任务里做，这里只置标志。
             * 可选 timer=N（秒）：N 秒后 RTC 定时唤醒，用于无人值守的自动化验收。 */
            const cJSON *tv2 = cJSON_GetObjectItemCaseSensitive(root, "timer");
            const int timer_s = cJSON_IsNumber(tv2) ? (int)tv2->valuedouble : 0;
            cJSON_Delete(root);
            app_debug_request_deep_sleep(timer_s);
            reply("PROV:SLEEP");
            return false;
        }
        if (strcmp(cmd->valuestring, "sleepinfo") == 0) {
            /* 时钟待机诊断：上次退出时钟待机的原因 + 累计次数 + 当前时间是否已校准。 */
            const deep_sleep_wake_t why = deep_sleep_wake_cause();
            const clock_sleep_wake_t cwk = clock_sleep_last_wake();
            char line[256];
            snprintf(line, sizeof(line),
                     "PROV:SLEEPINFO {\"mode\":\"clock\",\"wake\":\"%s\",\"count\":%u,\"boot\":%u,"
                     "\"reset\":%d,\"clockWake\":\"%s\",\"clockWakeCount\":%u,"
                     "\"timeValid\":%d,\"sleepAfter\":%d,\"screenOff\":%d}",
                     deep_sleep_wake_name(why), (unsigned)deep_sleep_wake_count(),
                     (unsigned)deep_sleep_boot_seq(),
                     (int)esp_reset_reason(), clock_sleep_wake_name(cwk),
                     (unsigned)clock_sleep_wake_count(), dsh_hal_esp32_time_valid() ? 1 : 0,
                     (int)app_settings_get()->sleep_after_s,
                     power_mgr_screen_off() ? 1 : 0);
            cJSON_Delete(root);
            reply(line);
            return false;
        }
        if (strcmp(cmd->valuestring, "tpint") == 0) {
            /* 验收深睡唤醒用：触摸 INT(GPIO17) 空闲必须是高电平，否则 EXT1 低唤醒会立刻醒。 */
            char line[64];
            snprintf(line, sizeof(line), "PROV:TPINT level=%d", gpio_get_level(BSP_TP_INT));
            cJSON_Delete(root);
            reply(line);
            return false;
        }
        if (strcmp(cmd->valuestring, "audio") == 0) {
            /* 功放/编解码诊断：PA 脚实际电平 + 音量/静音状态。
             * AUDIO_EN 低=功放工作；若播放后仍是高，优先怀疑 GPIO hold 没释放。 */
            char line[160];
            snprintf(line, sizeof(line),
                     "PROV:AUDIO {\"ready\":%d,\"muted\":%d,\"volume\":%d,\"paLevel\":%d}",
                     audio_out_ready() ? 1 : 0, audio_out_is_muted() ? 1 : 0,
                     audio_out_get_volume(), gpio_get_level(BSP_AUDIO_EN));
            cJSON_Delete(root);
            reply(line);
            return false;
        }
        if (strcmp(cmd->valuestring, "tone") == 0) {
            /* 极轻的测试音（默认 880 Hz / 200 ms / amp 300），排查喇叭链路用；
             * 串口任务里直接写 I2S 只用于诊断，正常播放仍走 audio_out 任务。 */
            const cJSON *hv = cJSON_GetObjectItemCaseSensitive(root, "hz");
            const cJSON *mv = cJSON_GetObjectItemCaseSensitive(root, "ms");
            const cJSON *av = cJSON_GetObjectItemCaseSensitive(root, "amp");
            int hz = cJSON_IsNumber(hv) ? (int)hv->valuedouble : 880;
            int ms = cJSON_IsNumber(mv) ? (int)mv->valuedouble : 200;
            int amp = cJSON_IsNumber(av) ? (int)av->valuedouble : 300;
            cJSON_Delete(root);
            if (hz < 100 || hz > 4000 || ms < 20 || ms > 2000 || amp < 1 || amp > 8000) {
                reply("PROV:ERR bad_tone");
            } else {
                audio_out_play_tone(hz, ms, amp);
                char line[96];
                snprintf(line, sizeof(line), "PROV:TONE {\"hz\":%d,\"ms\":%d,\"paLevel\":%d}", hz,
                         ms, gpio_get_level(BSP_AUDIO_EN));
                reply(line);
            }
            return false;
        }
        if (strcmp(cmd->valuestring, "ui") == 0) {
            /* 状态栏/状态环验收：ring 是当前环的千分比（录音电平 / FPS / 电量仲裁后的值），
             * fps=-1 表示 FPS 显示关闭或还没测满 1 s。 */
            int32_t ring = -1;
            int fps = -1;
            int percent = 0;
            bool valid = false;
            app_debug_ui_status(&ring, &fps, &percent, &valid);
            char line[128];
            snprintf(line, sizeof(line),
                     "PROV:UI {\"ring\":%ld,\"fps\":%d,\"batValid\":%d,\"batPercent\":%d}",
                     (long)ring, fps, valid ? 1 : 0, percent);
            cJSON_Delete(root);
            reply(line);
            return false;
        }
        if (strcmp(cmd->valuestring, "fps") == 0) {
            /* 打开/关闭状态栏 FPS 显示（同时落盘 NVS fps）。例：{"cmd":"fps","on":1} */
            const cJSON *ov = cJSON_GetObjectItemCaseSensitive(root, "on");
            const bool on = cJSON_IsTrue(ov) ||
                            (cJSON_IsNumber(ov) && ov->valuedouble != 0);
            cJSON_Delete(root);
            app_settings_set_show_fps(on);
            app_debug_request_settings_save();
            app_debug_request_fps(on);
            char line[48];
            snprintf(line, sizeof(line), "PROV:FPS {\"on\":%d}", on ? 1 : 0);
            reply(line);
            return false;
        }
        if (strcmp(cmd->valuestring, "asr") == 0) {
            /* 调试/自动化：注入一条"识别完成"事件（走真实语音事件队列）→ 设备
             * 像真识别一样把文本上屏并弹出「派活/对话/算了」确认条。 */
            char text[200];
            const cJSON *tv = cJSON_GetObjectItemCaseSensitive(root, "text");
            const char *src = cJSON_IsString(tv) ? tv->valuestring : "";
            copy_field(text, sizeof(text), src);
            const bool ok = text[0] != '\0' && app_debug_inject_asr(text);
            cJSON_Delete(root);
            reply(ok ? "PROV:ASR" : "PROV:ERR asr");
            return false;
        }
        if (strcmp(cmd->valuestring, "confirm") == 0) {
            /* 调试/自动化：模拟点确认条按钮（dispatch=派活 / chat=对话 / cancel=算了）。 */
            char action[16];
            action[0] = '\0';
            const cJSON *av = cJSON_GetObjectItemCaseSensitive(root, "action");
            if (cJSON_IsString(av) && av->valuestring != NULL) {
                copy_field(action, sizeof(action), av->valuestring);
            }
            cJSON_Delete(root);
            int act = -1;
            if (strcmp(action, "dispatch") == 0) {
                act = 0;
            } else if (strcmp(action, "chat") == 0) {
                act = 1;
            } else if (strcmp(action, "cancel") == 0) {
                act = 2;
            }
            if (act < 0) {
                reply("PROV:ERR bad_action");
            } else {
                app_debug_inject_confirm(act);
                reply(act == 0 ? "PROV:CONFIRM dispatch" : act == 1 ? "PROV:CONFIRM chat" : "PROV:CONFIRM cancel");
            }
            return false;
        }
    }

    /* 以当前配置为底：只覆盖 JSON 里出现的字段（密码/token 留空 = 不修改）。 */
    net_config_t cfg = *net_config_get();
    bool touched = false;

    char ssid[NET_CFG_SSID_MAX];
    if (json_str(root, "ssid", ssid, sizeof(ssid)) && ssid[0] != '\0') {
        copy_field(cfg.ssid, sizeof(cfg.ssid), ssid);
        touched = true;
    }
    char pass[NET_CFG_PASS_MAX];
    if (json_str(root, "pass", pass, sizeof(pass)) && pass[0] != '\0') {
        copy_field(cfg.pass, sizeof(cfg.pass), pass);
        touched = true;
    }
    char host[NET_CFG_HOST_MAX];
    if (json_str(root, "host", host, sizeof(host)) && host[0] != '\0') {
        copy_field(cfg.host, sizeof(cfg.host), host);
        touched = true;
    }
    const cJSON *port = cJSON_GetObjectItemCaseSensitive(root, "port");
    if (cJSON_IsNumber(port) && port->valueint > 0 && port->valueint <= 65535) {
        cfg.port = (uint16_t)port->valueint;
        touched = true;
    }
    char token[NET_CFG_TOKEN_MAX];
    if (json_str(root, "token", token, sizeof(token)) && token[0] != '\0') {
        copy_field(cfg.token, sizeof(cfg.token), token);
        touched = true;
    }
    cJSON_Delete(root);

    if (!touched) {
        reply("PROV:ERR no_fields");
        return false;
    }
    if (cfg.ssid[0] == '\0' || cfg.host[0] == '\0' || cfg.port == 0) {
        reply("PROV:ERR invalid");
        return false;
    }
    if (net_config_save(&cfg) != ESP_OK) {
        reply("PROV:ERR nvs");
        return false;
    }
    reply("PROV:OK");
    ESP_LOGI(TAG, "串口配置已保存：SSID \"%s\" → bridge %s:%u（密码 %u 字节，token %u 字节）",
             cfg.ssid, cfg.host, (unsigned)cfg.port, (unsigned)strlen(cfg.pass),
             (unsigned)strlen(cfg.token));
    return true;
}

/** 往行缓冲喂字节；遇到换行就把 JSON 行交给 handle_line。 */
static bool feed_bytes(const char *buf, int n)
{
    for (int i = 0; i < n; i++) {
        const char c = buf[i];
        if (c == '\r') {
            continue;
        }
        if (c != '\n') {
            if (s_line_len + 1 < sizeof(s_line)) {
                s_line[s_line_len++] = c;
            } else {
                s_line_len = 0; /* 超长行直接丢，等下一行 */
                ESP_LOGW(TAG, "串口输入行超长，已丢弃");
            }
            continue;
        }
        s_line[s_line_len] = '\0';
        s_line_len = 0;
        /* 只认 JSON 行：控制台里人敲的字、串口噪声都不理。 */
        size_t i0 = 0;
        while (s_line[i0] == ' ' || s_line[i0] == '\t') {
            i0++;
        }
        if (s_line[i0] != '{') {
            continue;
        }
        ESP_LOGI(TAG, "收到串口配置行（%u 字节）", (unsigned)strlen(s_line + i0));
        if (handle_line(s_line + i0)) {
            return true;
        }
    }
    return false;
}

static void serial_task(void *arg)
{
    (void)arg;
    char chunk[128];
    for (;;) {
        /* sdput 的裸二进制阶段：按块收（每块 ≤ chunk），写盘后才回 ack。 */
        if (s_put_fp != NULL) {
            const uint16_t room = (uint16_t)(s_put_chunk - s_put_got);
            const uint32_t want = (s_put_left < room) ? s_put_left : room;
            uint8_t tmp[256];
            const size_t cap = (want < sizeof(tmp)) ? want : sizeof(tmp);
            int n = usb_serial_jtag_read_bytes(tmp, cap, pdMS_TO_TICKS(200));
            if (n <= 0) {
                n = uart_read_bytes(SER_CFG_UART, tmp, cap, pdMS_TO_TICKS(200));
            }
            if (n > 0) {
                memcpy(s_put_buf + s_put_got, tmp, (size_t)n);
                s_put_got = (uint16_t)(s_put_got + n);
                s_put_start = xTaskGetTickCount();
                if (s_put_got >= s_put_chunk || (uint32_t)s_put_got >= s_put_left) {
                    const size_t w = fwrite(s_put_buf, 1, s_put_got, s_put_fp);
                    if (w != s_put_got) {
                        fclose(s_put_fp);
                        s_put_fp = NULL;
                        reply("PROV:ERR sdput_write");
                        ESP_LOGW(TAG, "写卡失败：%s", s_put_path);
                    } else {
                        s_put_done += s_put_got;
                        s_put_left -= s_put_got;
                        s_put_got = 0;
                        char buf[64];
                        snprintf(buf, sizeof(buf), "PROV:SDCHUNK %u", (unsigned)s_put_done);
                        reply(buf);
                        if (s_put_left == 0) {
                            fflush(s_put_fp);
                            fclose(s_put_fp);
                            s_put_fp = NULL;
                            char done[256];
                            snprintf(done, sizeof(done), "PROV:SDPUT done %u %s",
                                     (unsigned)s_put_total, s_put_path);
                            reply(done);
                            ESP_LOGI(TAG, "文件接收完成：%s（%u 字节）", s_put_path,
                                     (unsigned)s_put_total);
                        }
                    }
                }
            } else if (xTaskGetTickCount() - s_put_start > pdMS_TO_TICKS(15000)) {
                fclose(s_put_fp);
                s_put_fp = NULL;
                reply("PROV:ERR sdput_timeout");
                ESP_LOGW(TAG, "文件接收超时：%s（还差 %u 字节）", s_put_path, (unsigned)s_put_left);
            }
            continue;
        }
        bool saved = false;
        const int n_usj = usb_serial_jtag_read_bytes(chunk, sizeof(chunk), pdMS_TO_TICKS(30));
        if (n_usj > 0) {
            saved = feed_bytes(chunk, n_usj);
        }
        if (!saved) {
            const int n_uart = uart_read_bytes(SER_CFG_UART, chunk, sizeof(chunk), pdMS_TO_TICKS(30));
            if (n_uart > 0) {
                saved = feed_bytes(chunk, n_uart);
            }
        }
        if (saved) {
            vTaskDelay(pdMS_TO_TICKS(300));
            esp_restart();
        }
    }
}

/** USB Serial/JTAG 驱动（原生 USB 口，COM3 这种）。 */
static esp_err_t usj_driver_start(void)
{
    if (usb_serial_jtag_is_driver_installed()) {
        return ESP_OK;
    }
    usb_serial_jtag_driver_config_t cfg = {
        .tx_buffer_size = SER_CFG_USJ_TX_BUF,
        .rx_buffer_size = SER_CFG_USJ_RX_BUF,
    };
    return usb_serial_jtag_driver_install(&cfg);
}

/** UART0 驱动（板载 USB-UART 桥口）。 */
static esp_err_t uart_driver_start(void)
{
    if (uart_is_driver_installed(SER_CFG_UART)) {
        return ESP_OK;
    }
    /* UART0 同时是控制台：参数与控制台一致（115200 8N1），只补驱动/环形缓冲。 */
    const uart_config_t cfg = {
        .baud_rate = SER_CFG_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    esp_err_t err = uart_param_config(SER_CFG_UART, &cfg);
    if (err == ESP_OK) {
        err = uart_set_pin(SER_CFG_UART, U0TXD_GPIO_NUM, U0RXD_GPIO_NUM, UART_PIN_NO_CHANGE,
                           UART_PIN_NO_CHANGE);
    }
    if (err == ESP_OK) {
        err = uart_driver_install(SER_CFG_UART, SER_CFG_RX_BUF, SER_CFG_TX_BUF, 0, NULL, 0);
    }
    return err;
}

void serial_config_start(void)
{
    if (s_started) {
        return;
    }
    s_started = true;

    const esp_err_t usj_err = usj_driver_start();
    if (usj_err != ESP_OK) {
        ESP_LOGW(TAG, "USB Serial/JTAG 驱动未装：%s（原生 USB 口配网不可用）", esp_err_to_name(usj_err));
    }
    const esp_err_t uart_err = uart_driver_start();
    if (uart_err != ESP_OK) {
        ESP_LOGW(TAG, "UART0 驱动未装：%s（USB-UART 桥口配网不可用）", esp_err_to_name(uart_err));
    }
    if (usj_err != ESP_OK && uart_err != ESP_OK) {
        ESP_LOGE(TAG, "两条串口通道都不可用，串口配网关闭");
        return;
    }

    /* 栈放 PSRAM：内部 RAM 要留给 WiFi rx buffer（第 29 批唤醒模型占了 PSRAM，
     * 内部 RAM 反而更紧；串口任务 8 KB 栈放内部会挤掉 WiFi 初始化）。 */
    if (xTaskCreatePinnedToCoreWithCaps(serial_task, "serialcfg", SER_CFG_TASK_STACK, NULL,
                                        SER_CFG_TASK_PRIO, NULL, SER_CFG_TASK_CORE,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        ESP_LOGE(TAG, "串口配网任务创建失败");
        return;
    }
    ESP_LOGI(TAG, "串口配网已就绪（USB Serial/JTAG + UART0 @ %d baud）："
                  "电脑运行 esp32/scripts/provision.ps1 可随时下发配置",
             SER_CFG_BAUD);
}
