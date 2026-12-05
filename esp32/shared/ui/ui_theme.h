/**
 * @file ui_theme.h
 * @brief 视觉主题：配色、字体句柄、共享样式表。
 *
 * 设计约束（320x240 横屏、深色 "atelier" 气质）：
 *   - 这是桌面摆件，不是手机 App：低饱和、少动效、信息密度克制；
 *   - 主强调色是宠物发色的淡紫蓝（periwinkle），暖琥珀只给「按住说话」；
 *   - 所有尺寸都以像素为单位直接写死（没有 DPI 缩放），因为面板固定。
 *
 * 中文字体（M0 明确不做）：`ui_fonts` 里的 5 个句柄就是将来切换 CJK 字库的挂点，
 * 用 `ui_fonts_override()` 在 `ui_app_init()` **之前**换掉即可，UI 代码里没有
 * 任何地方写死 `lv_font_montserrat_*`。M0 全部用 ASCII 占位文案。
 */

#ifndef DSH_PET_SHARED_UI_THEME_H
#define DSH_PET_SHARED_UI_THEME_H

#include <stdbool.h>

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/*────────────────────────────────────────────────────────────────────────────
 * 调色板（RGB888，使用处经 lv_color_hex() 转换）
 *──────────────────────────────────────────────────────────────────────────*/

#define UI_COLOR_BG          0x141118 /**< 屏幕底色（顶部略亮的渐变起点） */
#define UI_COLOR_BG_TOP      0x1C1622 /**< 屏幕底色顶部 */
#define UI_COLOR_BAR         0x0F0C13 /**< 底部底盘 */
#define UI_COLOR_PANEL       0x241E2C /**< 面板（Dock 底板） */
#define UI_COLOR_PANEL_HI    0x2F2838 /**< 面板高亮（按钮 / Dock 格子） */
#define UI_COLOR_PANEL_HI_2  0x3A3150 /**< 按下态 */
#define UI_COLOR_LINE        0x3C3448 /**< 分割线 / 描边 */
#define UI_COLOR_INK         0xF3ECF5 /**< 主文字 */
#define UI_COLOR_INK_DIM     0xA398AF /**< 次要文字 */
#define UI_COLOR_INK_FAINT   0x6F647C /**< 弱提示 */
#define UI_COLOR_ACCENT      0x8D9CFF /**< 主强调色（periwinkle，宠物） */
#define UI_COLOR_ACCENT_WARM 0xF0B27A /**< 暖强调（按住说话） */
#define UI_COLOR_BUBBLE      0xF1EAF6 /**< 对话气泡底色 */
#define UI_COLOR_BUBBLE_INK  0x261F30 /**< 气泡文字 */
#define UI_COLOR_ARC_TRACK   0x342C42 /**< 状态环底轨 */
#define UI_COLOR_PET_TOP     0x3B3452 /**< 宠物占位块渐变上端 */
#define UI_COLOR_PET_BOTTOM  0x2C2740 /**< 宠物占位块渐变下端 */
#define UI_COLOR_DANGER      0xE08A8A /**< 未连接 / 出错 */

/*────────────────────────────────────────────────────────────────────────────
 * 字体句柄
 *──────────────────────────────────────────────────────────────────────────*/

/**
 * UI 使用的全部字体。M0 指向 LVGL 内置 Montserrat（**仅 ASCII**）。
 *
 * 将来接中文字库（例如把思源黑体的 14/16px 子集编进 flash 或放 TF 卡）时：
 *
 *     ui_fonts_t cjk = {
 *         .title = &lv_font_cjk_16, .body = &lv_font_cjk_14,
 *         .small = &lv_font_cjk_12, .tiny = &lv_font_cjk_12,
 *         .icon  = ui_fonts_default()->icon,   // 图标仍用内置符号字体
 *     };
 *     ui_fonts_override(&cjk);
 *     ui_app_init();
 *
 * 必须在 ui_app_init() 之前调用：样式表在初始化时就把字体指针写死进 lv_style_t。
 */
typedef struct ui_fonts {
    const lv_font_t *title; /**< 大标题（16px） */
    const lv_font_t *body;  /**< 正文（14px）：气泡、时钟 */
    const lv_font_t *small; /**< 小字（12px）：状态 / Dock 标题 */
    const lv_font_t *tiny;  /**< 极小字（10px）：Dock 格子标签 */
    const lv_font_t *icon;  /**< 图标符号（LV_SYMBOL_* 需要 Montserrat：14px） */
} ui_fonts_t;

/** 当前生效的字体表（ui_theme_init() 之后可读）。 */
extern ui_fonts_t ui_fonts;

/** 内置默认字体表（ASCII 占位）。 */
const ui_fonts_t *ui_fonts_default(void);

/**
 * 覆盖字体表。只覆盖非 NULL 字段。
 * 必须在 ui_app_init() 之前调用，否则返回 false 并打 WARN（样式已固化）。
 */
bool ui_fonts_override(const ui_fonts_t *fonts);

/*────────────────────────────────────────────────────────────────────────────
 * 共享样式表
 *
 * LVGL 的 lv_style_t 是按引用共享的：同类控件挂同一个 style，比对每个控件
 * 设置 20 个 style 属性省 RAM（真机上这点很重要）。控件级的少量差异仍用
 * lv_obj_set_style_* 覆盖。
 *──────────────────────────────────────────────────────────────────────────*/

typedef enum ui_style_id {
    UI_STYLE_SCREEN = 0,       /**< 根屏幕：渐变底色 + 默认字体 */
    UI_STYLE_BUBBLE,           /**< 对话气泡底板 */
    UI_STYLE_BUBBLE_TEXT,      /**< 气泡文字 */
    UI_STYLE_AVATAR,           /**< 气泡左侧小头像圆点 */
    UI_STYLE_BAR,              /**< 底部底盘 */
    UI_STYLE_PTT,              /**< 按住说话按钮（常态） */
    UI_STYLE_PTT_PRESSED,      /**< 按住说话按钮（按下态，LV_STATE_PRESSED 选择器） */
    UI_STYLE_ICON_BUTTON,      /**< 圆形图标按钮（菜单） */
    UI_STYLE_ICON_BUTTON_PRESSED,
    UI_STYLE_DOCK_SHEET,       /**< Dock 底板 */
    UI_STYLE_DOCK_ITEM,        /**< Dock 格子（常态） */
    UI_STYLE_DOCK_ITEM_PRESSED,
    UI_STYLE_HANDLE,           /**< Dock 顶部拖拽条 */
    UI_STYLE_MOOD_DOT,         /**< 舞台左上状态点 */
    UI_STYLE_COUNT
} ui_style_id_t;

/** 初始化主题：填充 ui_fonts 与全部共享样式。只能成功执行一次。 */
void ui_theme_init(void);

/** 取共享样式（未初始化时返回 NULL）。 */
const lv_style_t *ui_style(ui_style_id_t id);

#ifdef __cplusplus
}
#endif

#endif /* DSH_PET_SHARED_UI_THEME_H */
