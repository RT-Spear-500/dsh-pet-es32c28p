/**
 * @file ui_theme.c
 * @brief 主题实现：字体表 + 共享样式表。
 */

#include "ui/ui_theme.h"

#include <string.h>

#include "hal/hal.h"
#include "ui/fonts/dsh_pet_fonts.h"

/*────────────────────────────────────────────────────────────────────────────
 * 字体
 *──────────────────────────────────────────────────────────────────────────*/

/* 【为什么 body/small 用自建字库】
 * bridge 的 `say` 台词、菜单项、状态提示都是中文，而 montserrat 只有 ASCII：
 * 缺字时 LVGL 每秒刷几十行 "glyph dsc. not found for U+8FDE"，既看不见字又把
 * 有用的串口日志淹掉。
 *
 * 注意：LVGL 自带的 lv_font_*_cjk 系列**不能用** —— 它们的名字有误导性，实际
 * 只含 1000 个部首偏旁，实测 "中/文/连/已" 全部缺失。本工程的中文字库由
 * tools/fontgen/gen-fonts.ps1 从系统黑体切出（GB2312 一级汉字 3755 个），
 * 固件与 PC 模拟器共用 shared/ui/fonts/ 下同一份源码。
 *
 * title/tiny/icon 保持 montserrat：title 显示时钟数字，tiny 是坐标读数，
 * icon 要的是 LV_SYMBOL_*（✓/✗/箭头），这些符号只在 montserrat 里。 */
static const ui_fonts_t FONTS_DEFAULT = {
    .title = &lv_font_montserrat_16,
    .body  = &dsh_pet_font_16,
    .small = &dsh_pet_font_14,
    .tiny  = &lv_font_montserrat_10,
    .icon  = &lv_font_montserrat_14,
};

ui_fonts_t ui_fonts;

static ui_fonts_t s_pending_override;
static bool s_has_override;
static bool s_initialized;

const ui_fonts_t *ui_fonts_default(void)
{
    return &FONTS_DEFAULT;
}

bool ui_fonts_override(const ui_fonts_t *fonts)
{
    if (fonts == NULL) {
        return false;
    }
    if (s_initialized) {
        dsh_hal_log(DSH_HAL_LOG_WARN, "ui.theme",
                "ui_fonts_override() called after ui_theme_init(); ignored (styles already bound)");
        return false;
    }
    s_pending_override = *fonts;
    s_has_override = true;
    return true;
}

/*────────────────────────────────────────────────────────────────────────────
 * 样式表
 *──────────────────────────────────────────────────────────────────────────*/

#define RGB(hex) lv_color_hex((uint32_t)(hex))

static lv_style_t s_styles[UI_STYLE_COUNT];

const lv_style_t *ui_style(ui_style_id_t id)
{
    if (id < 0 || id >= UI_STYLE_COUNT) {
        return NULL;
    }
    return &s_styles[id];
}

static void init_screen_style(void)
{
    lv_style_t *s = &s_styles[UI_STYLE_SCREEN];
    lv_style_init(s);
    lv_style_set_bg_color(s, RGB(UI_COLOR_BG_TOP));
    lv_style_set_bg_grad_color(s, RGB(UI_COLOR_BG));
    lv_style_set_bg_grad_dir(s, LV_GRAD_DIR_VER);
    lv_style_set_bg_opa(s, LV_OPA_COVER);
    lv_style_set_radius(s, 0);
    lv_style_set_border_width(s, 0);
    lv_style_set_pad_all(s, 0);
    lv_style_set_text_font(s, ui_fonts.body);
    lv_style_set_text_color(s, RGB(UI_COLOR_INK));
}

static void init_bubble_styles(void)
{
    lv_style_t *bubble = &s_styles[UI_STYLE_BUBBLE];
    lv_style_init(bubble);
    lv_style_set_bg_color(bubble, RGB(UI_COLOR_BUBBLE));
    /* 「半透明」：面板底色会透一点点上来，但不影响文字可读性。 */
    lv_style_set_bg_opa(bubble, 236);
    lv_style_set_radius(bubble, 16);
    lv_style_set_border_width(bubble, 0);
    lv_style_set_pad_all(bubble, 0);
    lv_style_set_shadow_width(bubble, 14);
    lv_style_set_shadow_color(bubble, RGB(0x000000));
    lv_style_set_shadow_opa(bubble, 70);
    lv_style_set_shadow_offset_y(bubble, 4);

    lv_style_t *text = &s_styles[UI_STYLE_BUBBLE_TEXT];
    lv_style_init(text);
    lv_style_set_text_font(text, ui_fonts.body);
    lv_style_set_text_color(text, RGB(UI_COLOR_BUBBLE_INK));

    lv_style_t *avatar = &s_styles[UI_STYLE_AVATAR];
    lv_style_init(avatar);
    lv_style_set_bg_color(avatar, RGB(UI_COLOR_ACCENT));
    lv_style_set_bg_opa(avatar, LV_OPA_COVER);
    lv_style_set_radius(avatar, LV_RADIUS_CIRCLE);
    lv_style_set_border_width(avatar, 0);
    lv_style_set_pad_all(avatar, 0);
}

static void init_bar_styles(void)
{
    lv_style_t *bar = &s_styles[UI_STYLE_BAR];
    lv_style_init(bar);
    lv_style_set_bg_color(bar, RGB(UI_COLOR_BAR));
    lv_style_set_bg_opa(bar, LV_OPA_COVER);
    lv_style_set_radius(bar, 0);
    lv_style_set_border_width(bar, 1);
    lv_style_set_border_side(bar, LV_BORDER_SIDE_TOP);
    lv_style_set_border_color(bar, RGB(UI_COLOR_LINE));
    lv_style_set_border_opa(bar, 140);
    lv_style_set_pad_all(bar, 0);

    lv_style_t *ptt = &s_styles[UI_STYLE_PTT];
    lv_style_init(ptt);
    lv_style_set_bg_color(ptt, RGB(UI_COLOR_ACCENT_WARM));
    lv_style_set_bg_opa(ptt, LV_OPA_COVER);
    lv_style_set_radius(ptt, LV_RADIUS_CIRCLE);
    lv_style_set_border_width(ptt, 0);
    lv_style_set_pad_all(ptt, 0);
    lv_style_set_shadow_width(ptt, 14);
    lv_style_set_shadow_color(ptt, RGB(UI_COLOR_ACCENT_WARM));
    lv_style_set_shadow_opa(ptt, 80);
    lv_style_set_shadow_spread(ptt, 1);
    lv_style_set_shadow_offset_y(ptt, 2);

    lv_style_t *ptt_down = &s_styles[UI_STYLE_PTT_PRESSED];
    lv_style_init(ptt_down);
    lv_style_set_bg_color(ptt_down, RGB(0xFFC892));
    lv_style_set_shadow_opa(ptt_down, 130);
    lv_style_set_shadow_spread(ptt_down, 4);

    lv_style_t *icon_btn = &s_styles[UI_STYLE_ICON_BUTTON];
    lv_style_init(icon_btn);
    lv_style_set_bg_color(icon_btn, RGB(UI_COLOR_PANEL_HI));
    lv_style_set_bg_opa(icon_btn, LV_OPA_COVER);
    lv_style_set_radius(icon_btn, LV_RADIUS_CIRCLE);
    lv_style_set_border_width(icon_btn, 1);
    lv_style_set_border_color(icon_btn, RGB(UI_COLOR_LINE));
    lv_style_set_border_opa(icon_btn, 160);
    lv_style_set_pad_all(icon_btn, 0);
    lv_style_set_shadow_width(icon_btn, 10);
    lv_style_set_shadow_color(icon_btn, RGB(0x000000));
    lv_style_set_shadow_opa(icon_btn, 80);

    lv_style_t *icon_btn_down = &s_styles[UI_STYLE_ICON_BUTTON_PRESSED];
    lv_style_init(icon_btn_down);
    lv_style_set_bg_color(icon_btn_down, RGB(UI_COLOR_PANEL_HI_2));
}

static void init_dock_styles(void)
{
    lv_style_t *sheet = &s_styles[UI_STYLE_DOCK_SHEET];
    lv_style_init(sheet);
    lv_style_set_bg_color(sheet, RGB(UI_COLOR_PANEL));
    lv_style_set_bg_opa(sheet, LV_OPA_COVER);
    lv_style_set_radius(sheet, 18);
    lv_style_set_border_width(sheet, 1);
    lv_style_set_border_color(sheet, RGB(UI_COLOR_LINE));
    lv_style_set_border_opa(sheet, 150);
    lv_style_set_pad_all(sheet, 0);
    lv_style_set_shadow_width(sheet, 28);
    lv_style_set_shadow_color(sheet, RGB(0x000000));
    lv_style_set_shadow_opa(sheet, 130);
    lv_style_set_shadow_offset_y(sheet, 6);

    lv_style_t *item = &s_styles[UI_STYLE_DOCK_ITEM];
    lv_style_init(item);
    lv_style_set_bg_color(item, RGB(UI_COLOR_PANEL_HI));
    lv_style_set_bg_opa(item, LV_OPA_COVER);
    lv_style_set_radius(item, 12);
    lv_style_set_border_width(item, 1);
    lv_style_set_border_color(item, RGB(UI_COLOR_LINE));
    lv_style_set_border_opa(item, 110);
    lv_style_set_pad_all(item, 0);

    lv_style_t *item_down = &s_styles[UI_STYLE_DOCK_ITEM_PRESSED];
    lv_style_init(item_down);
    lv_style_set_bg_color(item_down, RGB(UI_COLOR_PANEL_HI_2));
    lv_style_set_border_opa(item_down, 190);

    lv_style_t *handle = &s_styles[UI_STYLE_HANDLE];
    lv_style_init(handle);
    lv_style_set_bg_color(handle, RGB(UI_COLOR_LINE));
    lv_style_set_bg_opa(handle, LV_OPA_COVER);
    lv_style_set_radius(handle, LV_RADIUS_CIRCLE);
    lv_style_set_border_width(handle, 0);
    lv_style_set_pad_all(handle, 0);
}

static void init_stage_styles(void)
{
    lv_style_t *dot = &s_styles[UI_STYLE_MOOD_DOT];
    lv_style_init(dot);
    lv_style_set_bg_color(dot, RGB(UI_COLOR_ACCENT));
    lv_style_set_bg_opa(dot, LV_OPA_COVER);
    lv_style_set_radius(dot, LV_RADIUS_CIRCLE);
    lv_style_set_border_width(dot, 0);
    lv_style_set_pad_all(dot, 0);
}

/*────────────────────────────────────────────────────────────────────────────
 * 公共入口
 *──────────────────────────────────────────────────────────────────────────*/

void ui_theme_init(void)
{
    if (s_initialized) {
        return;
    }

    if (s_has_override) {
        const ui_fonts_t *d = &FONTS_DEFAULT;
        ui_fonts = s_pending_override;
        if (ui_fonts.title == NULL) ui_fonts.title = d->title;
        if (ui_fonts.body == NULL) ui_fonts.body = d->body;
        if (ui_fonts.small == NULL) ui_fonts.small = d->small;
        if (ui_fonts.tiny == NULL) ui_fonts.tiny = d->tiny;
        if (ui_fonts.icon == NULL) ui_fonts.icon = d->icon;
    } else {
        ui_fonts = FONTS_DEFAULT;
    }

    init_screen_style();
    init_bubble_styles();
    init_bar_styles();
    init_dock_styles();
    init_stage_styles();

    s_initialized = true;
    dsh_hal_log(DSH_HAL_LOG_INFO, "ui.theme", "theme ready (%d styles)", (int)UI_STYLE_COUNT);
}
