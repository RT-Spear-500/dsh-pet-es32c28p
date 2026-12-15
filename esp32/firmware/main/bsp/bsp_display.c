/**
 * @file bsp_display.c
 * @brief ILI9341V 面板驱动（SPI2_HOST + esp_lcd_panel_io）
 *
 * 初始化序列来自厂商 demo 的 ili9341.c（已在真机上验证过能点亮），
 * 见 2.8inch_.../1-示例程序_Demo/ESP-IDF/2.8inch_ESP32-S3_LVGL/components/
 *    lvgl_esp32_drivers/lvgl_tft/ili9341.c
 * 我们只是把它的"disp_spi_*"换成 IDF 官方的 esp_lcd_panel_io，别的照抄 —— 不自己编。
 */

#include "bsp_display.h"
#include "bsp_pins.h"

#include <string.h>
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "driver/ledc.h"
#include "esp_check.h"
#include "esp_lcd_io_spi.h"
#include "esp_lcd_panel_io.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "bsp_disp";

/** 当前背光百分比（0 = 关，100 = 全亮）。 */
static uint8_t s_backlight_percent;

/* 颜色反相。ILI9341 的 IPS 屏常见需要 INVON，厂商 demo 也是这么做的。
 * 上板若发现"黑底变白底"，把这里改 0 即可（见 docs/bring-up.md）。 */
#define BSP_LCD_INVERT_COLOR 1

static esp_lcd_panel_io_handle_t s_io = NULL;

/* ── 厂商初始化序列 ────────────────────────────────────────────────── */
typedef struct {
    uint8_t cmd;
    uint8_t data[16];
    uint8_t databytes; /* bit7 = 发完延时 100ms，0xFF = 表尾 */
} lcd_init_cmd_t;

static const lcd_init_cmd_t s_init_cmds[] = {
    {0xCF, {0x00, 0xC1, 0x30}, 3},
    {0xED, {0x64, 0x03, 0x12, 0x81}, 4},
    {0xE8, {0x85, 0x00, 0x78}, 3},
    {0xCB, {0x39, 0x2C, 0x00, 0x34, 0x02}, 5},
    {0xF7, {0x20}, 1},
    {0xEA, {0x00, 0x00}, 2},
    {0xC0, {0x13}, 1},  /* Power control */
    {0xC1, {0x13}, 1},
    {0xC5, {0x22, 0x35}, 2}, /* VCOM */
    {0xC7, {0xBD}, 1},
    {0x21, {0}, 0},          /* INVON */
    {0x36, {0x28}, 1},       /* MADCTL：横屏（厂商 LANDSCAPE 档位值） */
    {0xB6, {0x0A, 0x82}, 2},
    {0x3A, {0x55}, 1},       /* COLMOD：16bit RGB565 */
    {0xF6, {0x01, 0x30}, 2},
    {0xB1, {0x00, 0x1B}, 2},
    {0xF2, {0x00}, 1},
    {0x26, {0x01}, 1},
    {0xE0, {0x0F, 0x35, 0x31, 0x0B, 0x0F, 0x06, 0x49, 0xA7, 0x33, 0x07, 0x0F, 0x03, 0x0C, 0x0A, 0x00}, 15},
    {0xE1, {0x00, 0x0A, 0x0F, 0x04, 0x11, 0x08, 0x36, 0x58, 0x4D, 0x07, 0x10, 0x0C, 0x32, 0x34, 0x0F}, 15},
    {0x11, {0}, 0x80},       /* Sleep Out + 100ms */
    {0x29, {0}, 0x80},       /* Display On + 100ms */
    {0, {0}, 0xFF},
};

/* ── 内部小工具 ────────────────────────────────────────────────────── */

static esp_err_t lcd_cmd(uint8_t cmd)
{
    return esp_lcd_panel_io_tx_param(s_io, cmd, NULL, 0);
}

static esp_err_t lcd_cmd_data(uint8_t cmd, const void *data, size_t len)
{
    return esp_lcd_panel_io_tx_param(s_io, cmd, data, len);
}

static esp_err_t lcd_set_window(int x1, int y1, int x2, int y2)
{
    /* 注意：esp_lcd_panel_io_tx_param(io, cmd, param, len) 是**一次调用同时发命令和参数**
     * （命令走 DC=0，参数走 DC=1）。所以不要先单独 lcd_cmd(0x2A) 再发数据 ——
     * 那样会把 0x2A 当参数又发一遍，窗口地址全乱。 */
    uint8_t col[4] = { (uint8_t)(x1 >> 8), (uint8_t)(x1 & 0xFF),
                       (uint8_t)(x2 >> 8), (uint8_t)(x2 & 0xFF) };
    uint8_t row[4] = { (uint8_t)(y1 >> 8), (uint8_t)(y1 & 0xFF),
                       (uint8_t)(y2 >> 8), (uint8_t)(y2 & 0xFF) };
    ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(s_io, 0x2A, col, 4), TAG, "CASET");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(s_io, 0x2B, row, 4), TAG, "RASET");
    return lcd_cmd(0x2C); /* RAMWR，无参数，随后用 tx_color 推像素 */
}

/* ── 对外接口 ──────────────────────────────────────────────────────── */

esp_err_t bsp_display_init(void)
{
    /* 1) 背光先关 —— 先开背光会在初始化序列跑完前显示一段随机花屏。
     *
     * 【为什么用 LEDC 而不是普通 GPIO】M6 要"无触摸 → 降亮度 → 关背光"省电；
     * BSS138 这级 MOSFET 就是开关，栅极上给 PWM 就能调平均电流（20 kHz，人眼看不到闪、
     * 也在音频带外）。纯 GPIO 只能全开/全关，"降到 10%"做不到。
     * 初始化时 duty=0（关），等面板初始化序列跑完再开。 */
    ledc_timer_config_t bl_timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_8_BIT,
        .timer_num = LEDC_TIMER_0,
        .freq_hz = 20000,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ESP_RETURN_ON_ERROR(ledc_timer_config(&bl_timer), TAG, "ledc timer");
    ledc_channel_config_t bl_ch = {
        .gpio_num = BSP_LCD_BL,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0,
        .timer_sel = LEDC_TIMER_0,
        .duty = 0,
        .hpoint = 0,
        .intr_type = LEDC_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(ledc_channel_config(&bl_ch), TAG, "ledc channel");
    bsp_display_backlight(false);

    /* 2) SPI2 总线 */
    spi_bus_config_t buscfg = {
        .mosi_io_num = BSP_LCD_MOSI,
        .miso_io_num = BSP_LCD_MISO,
        .sclk_io_num = BSP_LCD_SCLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        /* 一次最多推一整屏：320*240*2 = 153600 B */
        .max_transfer_sz = BSP_LCD_H_RES * BSP_LCD_V_RES * 2,
    };
    ESP_RETURN_ON_ERROR(spi_bus_initialize(SPI2_HOST, &buscfg, SPI_DMA_CH_AUTO),
                        TAG, "spi_bus_initialize");

    /* 3) 面板 IO（esp_lcd 的 SPI 后端）：负责 CS/DC 时序与队列 */
    esp_lcd_panel_io_spi_config_t io_cfg = {
        .cs_gpio_num = BSP_LCD_CS,
        .dc_gpio_num = BSP_LCD_DC,
        .spi_mode = 0,
        .pclk_hz = BSP_LCD_PIXEL_CLOCK_HZ,
        .trans_queue_depth = 10,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
        /* M0 阶段同步刷新；M1 在这里挂 on_color_trans_done 做 DMA 异步 */
        .on_color_trans_done = NULL,
        .user_ctx = NULL,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)SPI2_HOST,
                                                 &io_cfg, &s_io),
                        TAG, "new_panel_io_spi");

    /* 4) 初始化序列。
     *    注意屏的 RESET 接 CHIP_PU，没有独立复位脚 —— 走到这里之前的
     *    上电瞬态已经完成复位，所以这里不重发软复位（厂商 demo 同样不发）。 */
    for (int i = 0; s_init_cmds[i].databytes != 0xFF; i++) {
        const lcd_init_cmd_t *c = &s_init_cmds[i];
        esp_err_t err = lcd_cmd_data(c->cmd, c->data, c->databytes & 0x1F);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "init cmd 0x%02X failed: %s", c->cmd, esp_err_to_name(err));
            return err;
        }
        if (c->databytes & 0x80) {
            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }

    /* 5) 颜色反相（覆盖表中的 0x21，方便上板时一处开关调试） */
    lcd_cmd(BSP_LCD_INVERT_COLOR ? 0x21 : 0x20);

    /* 6) 开背光 */
    bsp_display_backlight(true);

    ESP_LOGI(TAG, "ILI9341 ready: %dx%d @ %d MHz", BSP_LCD_H_RES, BSP_LCD_V_RES,
             BSP_LCD_PIXEL_CLOCK_HZ / 1000000);
    return ESP_OK;
}

void bsp_display_set_brightness(uint8_t percent)
{
    if (percent > 100) {
        percent = 100;
    }
    /* 8 bit duty：0 = 全灭，255 = 全亮。百分数→duty 用四舍五入，10% ≈ 26/255 */
    const uint32_t duty = ((uint32_t)percent * 255u + 50u) / 100u;
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, duty);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
    s_backlight_percent = percent;
}

uint8_t bsp_display_get_brightness(void) { return s_backlight_percent; }

void bsp_display_backlight(bool on) { bsp_display_set_brightness(on ? 100 : 0); }

esp_err_t bsp_display_flush(int x1, int y1, int x2, int y2, const void *pixels)
{
    if (x1 < 0) x1 = 0;
    if (y1 < 0) y1 = 0;
    if (x2 >= BSP_LCD_H_RES)  x2 = BSP_LCD_H_RES - 1;
    if (y2 >= BSP_LCD_V_RES)  y2 = BSP_LCD_V_RES - 1;
    if (x2 < x1 || y2 < y1) return ESP_OK;

    esp_err_t err = lcd_set_window(x1, y1, x2, y2);
    if (err != ESP_OK) return err;

    size_t len = (size_t)(x2 - x1 + 1) * (size_t)(y2 - y1 + 1) * 2;
    err = esp_lcd_panel_io_tx_color(s_io, 0x2C, pixels, len);
    if (err != ESP_OK) {
        return err;
    }

    /* HAL flush 是同步接口：等 SPI DMA 读完缓冲后，LVGL 才能复用它。 */
    return esp_lcd_panel_io_tx_param(s_io, -1, NULL, 0);
}
