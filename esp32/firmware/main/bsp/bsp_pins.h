/**
 * @file bsp_pins.h
 * @brief 板级引脚定义 —— 全工程唯一真源。
 *
 * 依据：2.8inch_ESP32-S3显示模块硬件原理图.pdf + ESP32-S3芯片IO资源分配表.xlsx
 * 详见 esp32/docs/hardware.md（含每个脚的作用、有效电平、以及为什么这么接）。
 *
 * ⚠️ 改这里的任何一行之前，先回 docs/hardware.md §3 核对原理图。
 * ⚠️ GPIO26-37 被 Octal PSRAM 占死，不要在这里出现。
 */
#pragma once

/* ── LCD（ILI9341V，4-wire SPI，SPI2_HOST）───────────────────────────── */
#define BSP_LCD_MOSI        11
#define BSP_LCD_SCLK        12
#define BSP_LCD_MISO        13
#define BSP_LCD_CS          10
#define BSP_LCD_DC          46      /* 原理图网络名 LCD_RS */
#define BSP_LCD_BL          45      /* 高电平点亮（经 Q4 驱动 LEDK） */
/* LCD RST：没有。屏的 RESET 直接接 CHIP_PU，与整板复位同源。 */

#define BSP_LCD_H_RES       320     /* 横屏 */
#define BSP_LCD_V_RES       240
#define BSP_LCD_PIXEL_CLOCK_HZ  (40 * 1000 * 1000)

/* ── I2C0：触摸(FT6336G) + 音频 codec(ES8311) 共用同一条总线 ───────────── */
#define BSP_I2C_SCL         15
#define BSP_I2C_SDA         16
#define BSP_I2C_FREQ_HZ     400000
#define BSP_TP_I2C_ADDR     0x38    /* FT6336G */
#define BSP_CODEC_I2C_ADDR  0x18    /* ES8311 */

#define BSP_TP_INT          17      /* 低有效 */
#define BSP_TP_RST          18      /* 仅触摸复位，与 LCD 无关 */

/* ── I2S0：全双工音频 ─────────────────────────────────────────────── */
#define BSP_I2S_MCK         4
#define BSP_I2S_BCLK        5
#define BSP_I2S_DOUT        6       /* ESP32 → ES8311 DSDIN（播放） */
#define BSP_I2S_LRCK        7
#define BSP_I2S_DIN         8       /* ES8311 ASDOUT → ESP32（录音） */
#define BSP_AUDIO_EN        1       /* ⚠️ 低电平 = 功放工作 */

/* ── 灯与电 ──────────────────────────────────────────────────────── */
#define BSP_LED_WS2812      42      /* 1 颗 XL-5050RGBC-WS2812B，GRB 顺序 */
#define BSP_LED_COUNT       1
#define BSP_BAT_ADC         9       /* 电池分压，无电量计；未装电池时无效 */

/* ── SD 卡（SDIO 4-bit，板载卡槽）──────────────────────────────────── */
#define BSP_SD_CLK          38
#define BSP_SD_D0           39
#define BSP_SD_CMD          40
#define BSP_SD_D1           41
#define BSP_SD_D2           48
#define BSP_SD_D3           47

/* ── 按键 ────────────────────────────────────────────────────────── */
#define BSP_KEY_BOOT        0       /* 低有效；KEY1 是硬复位，不可编程 */
