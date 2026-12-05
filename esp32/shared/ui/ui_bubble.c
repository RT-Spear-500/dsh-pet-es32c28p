/**
 * @file ui_bubble.c
 * @brief 顶部对话气泡：圆角半透明底板 + 小尾巴 + 头像点 + 打字机。
 *
 * 中文字体说明：M0 只装 Montserrat（ASCII）。台词完全由上层通过
 * ui_bubble_set_text() 传入 UTF-8，打字机按 UTF-8 码点推进，不截断汉字；
 * 将来 ui_fonts.body 换成 CJK 字库后这里不需要任何改动。
 */

#include "ui/ui_bubble.h"

#include <string.h>

#include "hal/hal.h"
#include "ui/ui_layout.h"
#include "ui/ui_theme.h"

#define TEXT_CAP 192 /**< 一行台词的最大字节数（UTF-8），超长省略 */
#define TYPEWRITER_PERIOD_MS 28
#define AVATAR_SIZE 16
#define AVATAR_X 12
#define TEXT_X 38
#define TEXT_W (UI_BUBBLE_W - TEXT_X - 14)

static lv_obj_t *s_root;
static lv_obj_t *s_label;
static lv_timer_t *s_typer;
static char s_full[TEXT_CAP];
static char s_prefix[TEXT_CAP];
static size_t s_len;
static size_t s_shown;

/** 返回 UTF-8 码点占用的字节数（只看首字节，足够安全）。 */
static size_t utf8_seq_len(unsigned char lead)
{
    if (lead < 0x80u) {
        return 1;
    }
    if ((lead & 0xE0u) == 0xC0u) {
        return 2;
    }
    if ((lead & 0xF0u) == 0xE0u) {
        return 3;
    }
    if ((lead & 0xF8u) == 0xF0u) {
        return 4;
    }
    return 1; /* 非法首字节：按单字节推进，避免死循环 */
}

static void apply_prefix(void)
{
    if (s_shown >= s_len) {
        lv_label_set_text(s_label, s_full);
        return;
    }
    memcpy(s_prefix, s_full, s_shown);
    s_prefix[s_shown] = '\0';
    lv_label_set_text(s_label, s_prefix);
}

static void typer_cb(lv_timer_t *timer)
{
    (void)timer;
    if (s_shown >= s_len) {
        lv_timer_pause(s_typer);
        return;
    }
    s_shown += utf8_seq_len((unsigned char)s_full[s_shown]);
    if (s_shown > s_len) {
        s_shown = s_len;
    }
    apply_prefix();
    if (s_shown >= s_len) {
        lv_timer_pause(s_typer);
    }
}

static lv_obj_t *create_tail(lv_obj_t *parent)
{
    lv_obj_t *tail = lv_obj_create(parent);
    lv_obj_remove_style_all(tail);
    lv_obj_set_size(tail, UI_BUBBLE_TAIL, UI_BUBBLE_TAIL);
    lv_obj_set_pos(tail, UI_BUBBLE_X + (UI_BUBBLE_W - UI_BUBBLE_TAIL) / 2,
                   UI_BUBBLE_Y + UI_BUBBLE_H - UI_BUBBLE_TAIL / 2);
    lv_obj_set_style_bg_color(tail, lv_color_hex(UI_COLOR_BUBBLE), 0);
    lv_obj_set_style_bg_opa(tail, 236, 0);
    lv_obj_set_style_radius(tail, 3, 0);
    /* 方形旋转 45° 当小尾巴：上半被气泡盖住，下半露出一个尖。 */
    lv_obj_set_style_transform_rotation(tail, 450, 0);
    lv_obj_set_style_transform_pivot_x(tail, UI_BUBBLE_TAIL / 2, 0);
    lv_obj_set_style_transform_pivot_y(tail, UI_BUBBLE_TAIL / 2, 0);
    lv_obj_remove_flag(tail, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    return tail;
}

void ui_bubble_create(lv_obj_t *parent)
{
    if (s_root != NULL || parent == NULL) {
        return;
    }

    /* 先建尾巴、后建气泡：气泡在上层，尾巴上半被遮住 → 看起来是一个整体。 */
    create_tail(parent);

    s_root = lv_obj_create(parent);
    lv_obj_remove_style_all(s_root);
    lv_obj_add_style(s_root, ui_style(UI_STYLE_BUBBLE), 0);
    lv_obj_set_pos(s_root, UI_BUBBLE_X, UI_BUBBLE_Y);
    lv_obj_set_size(s_root, UI_BUBBLE_W, UI_BUBBLE_H);
    lv_obj_remove_flag(s_root, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *avatar = lv_obj_create(s_root);
    lv_obj_remove_style_all(avatar);
    lv_obj_add_style(avatar, ui_style(UI_STYLE_AVATAR), 0);
    lv_obj_set_pos(avatar, AVATAR_X, (UI_BUBBLE_H - AVATAR_SIZE) / 2);
    lv_obj_set_size(avatar, AVATAR_SIZE, AVATAR_SIZE);
    lv_obj_remove_flag(avatar, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    s_label = lv_label_create(s_root);
    lv_obj_remove_style_all(s_label);
    lv_obj_add_style(s_label, ui_style(UI_STYLE_BUBBLE_TEXT), 0);
    lv_obj_set_pos(s_label, TEXT_X, (UI_BUBBLE_H - 18) / 2);
    lv_obj_set_size(s_label, TEXT_W, 18);
    lv_label_set_long_mode(s_label, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_align(s_label, LV_TEXT_ALIGN_LEFT, 0);
    lv_label_set_text(s_label, "");

    s_typer = lv_timer_create(typer_cb, TYPEWRITER_PERIOD_MS, NULL);
    lv_timer_pause(s_typer);
}

void ui_bubble_set_text(const char *utf8)
{
    if (s_root == NULL || s_label == NULL) {
        return;
    }
    if (utf8 == NULL) {
        ui_bubble_clear();
        return;
    }

    strncpy(s_full, utf8, sizeof(s_full) - 1);
    s_full[sizeof(s_full) - 1] = '\0';
    s_len = strlen(s_full);
    s_shown = 0;

    if (s_len == 0) {
        lv_label_set_text(s_label, "");
        lv_timer_pause(s_typer);
        return;
    }

    apply_prefix();
    lv_timer_reset(s_typer);
    lv_timer_resume(s_typer);
}

void ui_bubble_clear(void)
{
    if (s_label == NULL) {
        return;
    }
    s_len = 0;
    s_shown = 0;
    s_full[0] = '\0';
    lv_label_set_text(s_label, "");
    lv_timer_pause(s_typer);
}

bool ui_bubble_is_typing(void)
{
    return s_typer != NULL && s_shown < s_len;
}
