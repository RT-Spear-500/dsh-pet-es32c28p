/**
 * @file dsh_pet_fonts.h
 * @brief 工程自建的中文点阵字库（由 tools/fontgen/gen-fonts.ps1 生成，勿手改）。
 *
 * 【为什么不直接用 LVGL 自带的 CJK 字体】
 *   `lv_font_simsun_16_cjk` / `lv_font_source_han_sans_sc_16_cjk` 名字带 CJK，
 *   但内容只有 **1000 个部首和偏旁**，不是常用汉字。实测 "中/文/连/已" 全缺，
 *   中文界面全是方框，且每次绘制都刷 "glyph dsc. not found for U+XXXX" 警告。
 *   所以本工程用系统黑体（simhei.ttf）+ lv_font_conv 自己切字库。
 *
 * 【字库规格】
 *   - 字符集：GB2312 一级汉字 3755 个 + ASCII 可见字符 + 全角标点，共 3873 字
 *   - 格式：LVGL 原生 `lv_font_t`，4bpp，不压缩（直接位图查表，解码零开销）
 *   - 体积：约 530 KB（16px）+ 400 KB（14px），常驻 flash 只读、不占 RAM
 *
 * 【缺字怎么办】
 *   超出字符集的字会渲染成方框（LVGL 的 font placeholder 行为），不会崩。
 *   若实际使用中常见某类字缺失，把字补进 tools/fontgen/charset.txt 重新生成即可。
 */

#pragma once

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 16px 黑体：气泡正文、状态提示。对齐 FONTS_DEFAULT.body */
extern const lv_font_t dsh_pet_font_16;

/** 14px 黑体：菜单项、次要文字。对齐 FONTS_DEFAULT.small */
extern const lv_font_t dsh_pet_font_14;

/** 80px 时钟数字（仅 0-9、冒号、减号）：时钟待机大字时间。 */
extern const lv_font_t dsh_pet_font_clock_80;

#ifdef __cplusplus
}
#endif
