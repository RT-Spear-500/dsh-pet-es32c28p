/**
 * @file main.c
 * @brief ESP32-S3 桌宠固件入口 —— M0 骨架
 *
 * M0 目标：**能编译、能在真机点亮、LVGL 跑起来**。
 * 界面部分这一个月的计划是先在 PC 模拟器（esp32/pc-sim）里做，再让固件编译
 * 同一份 esp32/shared/ 源码；本文件现在放的是最小自检画面，用来验证
 * 「SPI 通、面板初始化对、LVGL 刷新链路通」这三件事。
 *
 * 任务划分（见 esp32/docs/architecture.md）：
 *   Core0: WiFi/lwIP、ws_link、audio、led
 *   Core1: lvgl_task（本文件）、pet_fsm、jpeg_dec、touch
 * M0 只有 lvgl_task，固定 Core1。
 */

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "lvgl.h"
#include "nvs_flash.h"

#include "bsp/bsp_display.h"
#include "bsp/bsp_pins.h"

static const char *TAG = "app";

/* ── LVGL 绘制配置 ────────────────────────────────────────────────────
 * 与设计文档一致：两条 partial 缓冲，各 320 x 24 行 RGB565。
 *   320 * 24 * 2 = 15,360 B / 条 → 两条 30,720 B
 * 为什么不是整屏缓冲：整屏 153,600 B 会吃掉 1/3 的内部 SRAM，而 WiFi 还要
 * 几十 KB；24 行是「DMA 效率」与「内部 RAM 占用」的折中。
 * 必须落在 DMA 可访问的内部 RAM —— SPI DMA 不能从 PSRAM 直接取数。 */
#define DRAW_BUF_LINES  24
#define DRAW_BUF_PX     (BSP_LCD_H_RES * DRAW_BUF_LINES)
#define DRAW_BUF_BYTES  (DRAW_BUF_PX * sizeof(uint16_t))

#define LVGL_TASK_PERIOD_MS  30
#define LVGL_TASK_CORE       1
#define LVGL_TASK_PRIO       5
#define LVGL_TASK_STACK      8192

static lv_display_t *s_disp = NULL;
static void         *s_draw_buf1 = NULL;
static void         *s_draw_buf2 = NULL;
static lv_obj_t     *s_heart_label = NULL;
static uint32_t      s_frame_count = 0;

/* ── LVGL 平台适配 ─────────────────────────────────────────────────── */

/** LVGL 时基：毫秒，单调递增。 */
static uint32_t tick_get_cb(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

/**
 * @brief 把 LVGL 画好的一块区域送给面板。
 *
 * M0 是同步实现：bsp_display_flush 返回时像素已经进 SPI FIFO，
 * 所以可以立刻 flush_ready。
 * M1 要改成异步：在 esp_lcd 的 on_color_trans_done 回调里再调
 * lv_display_flush_ready()，期间 lvgl_task 可以继续算下一帧。
 */
static void flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    esp_err_t err = bsp_display_flush(area->x1, area->y1, area->x2, area->y2, px_map);
    if (err != ESP_OK) {
        /* 不要在这里死循环重试：屏挂了也要让系统继续跑，错误反馈到日志 */
        ESP_LOGW(TAG, "flush failed: %s", esp_err_to_name(err));
    }
    lv_display_flush_ready(disp);
    s_frame_count++;
}

static void lvgl_task(void *arg)
{
    ESP_LOGI(TAG, "lvgl_task started on core %d", xPortGetCoreID());
    for (;;) {
        uint32_t t0 = (uint32_t)(esp_timer_get_time() / 1000);
        uint32_t wait = lv_timer_handler();
        uint32_t spent = (uint32_t)(esp_timer_get_time() / 1000) - t0;

        /* 让出 CPU，但保证周期接近 30ms —— 用 LVGL 建议的等待时间，
         * 并夹在我们的目标周期内，避免 LVGL 内部定时器把任务拖爆。 */
        uint32_t delay = wait;
        if (delay > LVGL_TASK_PERIOD_MS) delay = LVGL_TASK_PERIOD_MS;
        if (delay > spent) delay -= spent; else delay = 1;
        vTaskDelay(pdMS_TO_TICKS(delay ? delay : 1));
    }
}

/* ── M0 自检画面 ───────────────────────────────────────────────────── */

static void build_boot_screen(void)
{
    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x1A1A1E), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    /* 标题 */
    lv_obj_t *title = lv_label_create(scr);
    lv_label_set_text(title, "DSH PET  ·  M0");
    lv_obj_set_style_text_color(title, lv_color_hex(0xE8E4DC), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 28);

    /* 状态环占位：用弧线，和后面宠物脚下的进度环是同一个部件 */
    lv_obj_t *arc = lv_arc_create(scr);
    lv_obj_set_size(arc, 96, 96);
    lv_obj_align(arc, LV_ALIGN_CENTER, 0, -8);
    lv_arc_set_rotation(arc, 135);
    lv_arc_set_bg_angles(arc, 0, 270);
    lv_arc_set_value(arc, 65);
    lv_obj_remove_flag(arc, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_arc_width(arc, 6, LV_PART_MAIN);
    lv_obj_set_style_arc_width(arc, 6, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(arc, lv_color_hex(0x2E2E36), LV_PART_MAIN);
    lv_obj_set_style_arc_color(arc, lv_color_hex(0x5AA9E6), LV_PART_INDICATOR);

    /* 心跳：帧计数 + 堆余量，用来一眼看出"是不是还在跑" */
    s_heart_label = lv_label_create(scr);
    lv_label_set_text(s_heart_label, "booting...");
    lv_obj_set_style_text_color(s_heart_label, lv_color_hex(0x6E6A63), 0);
    lv_obj_align(s_heart_label, LV_ALIGN_BOTTOM_MID, 0, -16);
}

/** 每秒更新一次自检信息（由 LVGL 定时器驱动，不占额外任务）。 */
static void heartbeat_timer_cb(lv_timer_t *t)
{
    (void)t;
    char buf[96];
    size_t internal_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t spiram_free   = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    snprintf(buf, sizeof(buf), "f=%lu  iRAM=%uK  PSRAM=%uK",
             (unsigned long)s_frame_count,
             (unsigned)(internal_free / 1024),
             (unsigned)(spiram_free / 1024));
    lv_label_set_text(s_heart_label, buf);

    lv_obj_t *arc = lv_obj_get_child(lv_screen_active(), 1);
    if (arc) lv_arc_set_value(arc, (lv_value_precise_t)((s_frame_count / 10) % 100));
}

/* ── 入口 ──────────────────────────────────────────────────────────── */

void app_main(void)
{
    ESP_LOGI(TAG, "=== DSH Pet (ESP32-S3) M0 boot ===");
    ESP_LOGI(TAG, "flash 16MB / octal PSRAM, target %s", CONFIG_IDF_TARGET);

    /* NVS：后面 WiFi 凭据、token、配置都放这里，现在就初始化好 */
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    /* 面板 */
    ESP_ERROR_CHECK(bsp_display_init());

    /* LVGL */
    lv_init();
    lv_tick_set_cb(tick_get_cb);

    s_draw_buf1 = heap_caps_malloc(DRAW_BUF_BYTES, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    s_draw_buf2 = heap_caps_malloc(DRAW_BUF_BYTES, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (!s_draw_buf1 || !s_draw_buf2) {
        ESP_LOGE(TAG, "draw buffer alloc failed (need %d B x2, DMA internal)",
                 DRAW_BUF_BYTES);
        abort();
    }

    s_disp = lv_display_create(BSP_LCD_H_RES, BSP_LCD_V_RES);
    lv_display_set_flush_cb(s_disp, flush_cb);
    lv_display_set_buffers(s_disp, s_draw_buf1, s_draw_buf2, DRAW_BUF_BYTES,
                           LV_DISPLAY_RENDER_MODE_PARTIAL);

    build_boot_screen();
    lv_timer_create(heartbeat_timer_cb, 1000, NULL);

    ESP_LOGI(TAG, "internal free=%u B, PSRAM free=%u B",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

    xTaskCreatePinnedToCore(lvgl_task, "lvgl", LVGL_TASK_STACK, NULL,
                            LVGL_TASK_PRIO, NULL, LVGL_TASK_CORE);
}
