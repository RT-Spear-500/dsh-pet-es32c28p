/**
 * @file ui_bar.c
 * @brief 底部底盘：左侧圆形「按住说话」、中间本地时钟、右侧圆形「菜单」。
 *
 * 时钟直接读 HAL 的墙钟（dsh_hal_time_local），这是 shared/ui 里唯一用到时间的地方；
 * 真机未对时时显示 "--:--"，不做假时间。
 */

#include "ui/ui_bar.h"

#include <stdio.h>

#include "hal/hal.h"
#include "ui/ui_layout.h"
#include "ui/ui_theme.h"

#define BAR_BTN_SIZE 28
#define BAR_PTT_X 14
#define BAR_PTT_Y ((UI_BAR_H - BAR_BTN_SIZE) / 2)
#define BAR_MENU_X (HAL_DISPLAY_WIDTH - 14 - BAR_BTN_SIZE) /* 278 */
#define BAR_MENU_Y BAR_PTT_Y
#define LABEL_H 14
#define LABEL_Y ((UI_BAR_H - LABEL_H) / 2)
#define HOLD_LABEL_X (BAR_PTT_X + BAR_BTN_SIZE + 8) /* 50 */
#define HOLD_LABEL_W 56
#define MENU_LABEL_X (BAR_MENU_X - 8 - 56) /* 214 */
#define MENU_LABEL_W 56
#define CLOCK_W 120
#define CLOCK_X ((HAL_DISPLAY_WIDTH - CLOCK_W) / 2)

static lv_obj_t *s_bar;
static lv_obj_t *s_ptt;
static lv_obj_t *s_menu;
static lv_obj_t *s_clock;
static lv_timer_t *s_clock_timer;
static ui_bar_cbs_t s_cbs;
static void *s_user;
static bool s_ptt_down;

static void ptt_press_cb(lv_event_t *e)
{
    (void)e;
    if (s_ptt_down) {
        return;
    }
    s_ptt_down = true;
    if (s_cbs.on_ptt_press != NULL) {
        s_cbs.on_ptt_press(s_user);
    }
}

static void ptt_release_cb(lv_event_t *e)
{
    (void)e;
    if (!s_ptt_down) {
        return;
    }
    s_ptt_down = false;
    if (s_cbs.on_ptt_release != NULL) {
        s_cbs.on_ptt_release(s_user);
    }
}

static void menu_clicked_cb(lv_event_t *e)
{
    (void)e;
    if (s_cbs.on_menu_tap != NULL) {
        s_cbs.on_menu_tap(s_user);
    }
}

static void update_clock(lv_timer_t *timer)
{
    (void)timer;
    dsh_hal_datetime_t now;
    char buf[16];
    if (dsh_hal_time_local(&now)) {
        snprintf(buf, sizeof(buf), "%02u:%02u", (unsigned)now.hour, (unsigned)now.minute);
    } else {
        snprintf(buf, sizeof(buf), "--:--");
    }
    lv_label_set_text(s_clock, buf);
}

static lv_obj_t *create_caption(lv_obj_t *parent, int32_t x, int32_t w, const char *text,
                                lv_text_align_t align)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_obj_remove_style_all(label);
    lv_obj_set_pos(label, x, LABEL_Y);
    lv_obj_set_size(label, w, LABEL_H);
    lv_obj_set_style_text_font(label, ui_fonts.tiny, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(UI_COLOR_INK_FAINT), 0);
    lv_obj_set_style_text_letter_space(label, 2, 0);
    lv_obj_set_style_text_align(label, align, 0);
    lv_label_set_text(label, text);
    return label;
}

/*────────────────────────────────────────────────────────────────────────────
 * 「按住说话」里的麦克风图形
 *
 * LVGL 内置符号字体里没有 microphone（只有 music/volume/call），与其用一个语义
 * 不对的符号，不如用 4 个基础图元拼一个占位 mic —— 几何简单、在 28px 圆钮里
 * 依然清楚，将来换成矢量图标时删掉这个函数即可。
 *──────────────────────────────────────────────────────────────────────────*/

static void mic_bar(lv_obj_t *parent, int32_t x, int32_t y, int32_t w, int32_t h, int32_t radius)
{
    lv_obj_t *part = lv_obj_create(parent);
    lv_obj_remove_style_all(part);
    lv_obj_set_pos(part, x, y);
    lv_obj_set_size(part, w, h);
    lv_obj_set_style_bg_color(part, lv_color_hex(UI_COLOR_BAR), 0);
    lv_obj_set_style_bg_opa(part, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(part, radius, 0);
    lv_obj_remove_flag(part, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
}

static void create_mic_glyph(lv_obj_t *parent)
{
    /* 拾音头：竖胶囊 */
    mic_bar(parent, 11, 4, 6, 10, 3);

    /* 拾音罩：下半圆（0°..180° 顺时针经过 90° 底部） */
    lv_obj_t *cradle = lv_arc_create(parent);
    lv_obj_set_size(cradle, 12, 12);
    lv_obj_set_pos(cradle, 8, 7);
    lv_obj_remove_style(cradle, NULL, LV_PART_KNOB);
    lv_obj_set_style_pad_all(cradle, 0, LV_PART_KNOB);
    lv_obj_set_style_bg_opa(cradle, 0, 0);
    lv_obj_set_style_border_width(cradle, 0, 0);
    lv_obj_set_style_arc_width(cradle, 2, LV_PART_MAIN);
    lv_obj_set_style_arc_color(cradle, lv_color_hex(UI_COLOR_BAR), LV_PART_MAIN);
    lv_obj_set_style_arc_rounded(cradle, true, LV_PART_MAIN);
    lv_obj_set_style_arc_width(cradle, 2, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(cradle, lv_color_hex(UI_COLOR_BAR), LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(cradle, true, LV_PART_INDICATOR);
    lv_arc_set_bg_angles(cradle, 0, 180);
    lv_arc_set_angles(cradle, 0, 180); /* 指示弧与底轨重合 → 实心半圆 */
    lv_obj_remove_flag(cradle, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    /* 立柱 + 底座 */
    mic_bar(parent, 13, 18, 2, 3, 1);
    mic_bar(parent, 9, 21, 10, 2, 1);
}

void ui_bar_create(lv_obj_t *parent, const ui_bar_cbs_t *cbs, void *user)
{
    if (s_bar != NULL || parent == NULL) {
        return;
    }
    if (cbs != NULL) {
        s_cbs = *cbs;
    }
    s_user = user;

    s_bar = lv_obj_create(parent);
    lv_obj_remove_style_all(s_bar);
    lv_obj_add_style(s_bar, ui_style(UI_STYLE_BAR), 0);
    lv_obj_set_pos(s_bar, 0, UI_BAR_Y);
    lv_obj_set_size(s_bar, HAL_DISPLAY_WIDTH, UI_BAR_H);
    lv_obj_remove_flag(s_bar, LV_OBJ_FLAG_SCROLLABLE);

    /* 左：按住说话 */
    s_ptt = lv_obj_create(s_bar);
    lv_obj_remove_style_all(s_ptt);
    lv_obj_add_style(s_ptt, ui_style(UI_STYLE_PTT), 0);
    lv_obj_add_style(s_ptt, ui_style(UI_STYLE_PTT_PRESSED), LV_STATE_PRESSED);
    lv_obj_set_pos(s_ptt, BAR_PTT_X, BAR_PTT_Y);
    lv_obj_set_size(s_ptt, BAR_BTN_SIZE, BAR_BTN_SIZE);
    lv_obj_add_flag(s_ptt, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_ptt, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_ptt, ptt_press_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_ptt, ptt_release_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(s_ptt, ptt_release_cb, LV_EVENT_PRESS_LOST, NULL);

    create_mic_glyph(s_ptt);
    create_caption(s_bar, HOLD_LABEL_X, HOLD_LABEL_W, "HOLD", LV_TEXT_ALIGN_LEFT);

    /* 中：本地时钟 */
    s_clock = lv_label_create(s_bar);
    lv_obj_remove_style_all(s_clock);
    lv_obj_set_pos(s_clock, CLOCK_X, (UI_BAR_H - 20) / 2);
    lv_obj_set_size(s_clock, CLOCK_W, 20);
    lv_obj_set_style_text_font(s_clock, ui_fonts.body, 0);
    lv_obj_set_style_text_color(s_clock, lv_color_hex(UI_COLOR_INK), 0);
    lv_obj_set_style_text_letter_space(s_clock, 1, 0);
    lv_obj_set_style_text_align(s_clock, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(s_clock, "--:--");

    create_caption(s_bar, MENU_LABEL_X, MENU_LABEL_W, "MENU", LV_TEXT_ALIGN_RIGHT);

    /* 右：菜单 */
    s_menu = lv_obj_create(s_bar);
    lv_obj_remove_style_all(s_menu);
    lv_obj_add_style(s_menu, ui_style(UI_STYLE_ICON_BUTTON), 0);
    lv_obj_add_style(s_menu, ui_style(UI_STYLE_ICON_BUTTON_PRESSED), LV_STATE_PRESSED);
    lv_obj_set_pos(s_menu, BAR_MENU_X, BAR_MENU_Y);
    lv_obj_set_size(s_menu, BAR_BTN_SIZE, BAR_BTN_SIZE);
    lv_obj_add_flag(s_menu, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_menu, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_menu, menu_clicked_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *menu_icon = lv_label_create(s_menu);
    lv_obj_remove_style_all(menu_icon);
    lv_obj_set_style_text_font(menu_icon, ui_fonts.icon, 0);
    lv_obj_set_style_text_color(menu_icon, lv_color_hex(UI_COLOR_INK_DIM), 0);
    lv_label_set_text(menu_icon, LV_SYMBOL_LIST);
    lv_obj_center(menu_icon);

    update_clock(NULL);
    s_clock_timer = lv_timer_create(update_clock, 1000, NULL);
}

void ui_bar_set_ptt_pressed(bool pressed)
{
    if (s_ptt == NULL) {
        return;
    }
    if (pressed) {
        lv_obj_add_state(s_ptt, LV_STATE_PRESSED);
    } else {
        lv_obj_remove_state(s_ptt, LV_STATE_PRESSED);
    }
    s_ptt_down = pressed;
}

bool ui_bar_ptt_contains(int16_t x, int16_t y)
{
    if (s_ptt == NULL) {
        return false;
    }
    const int32_t px = BAR_PTT_X;
    const int32_t py = UI_BAR_Y + BAR_PTT_Y;
    return x >= px && x < px + BAR_BTN_SIZE && y >= py && y < py + BAR_BTN_SIZE;
}
