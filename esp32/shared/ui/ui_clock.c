/**
 * @file ui_clock.c
 * @brief 时钟待机界面实现（固件与 PC 模拟器共用）。
 */

#include "ui/ui_clock.h"

#include <stdio.h>

#include "hal/hal.h"
#include "lvgl.h"
#include "ui/fonts/dsh_pet_fonts.h"
#include "ui/ui_theme.h"

static lv_obj_t *s_overlay;
static lv_obj_t *s_time;
static lv_obj_t *s_date;
static lv_obj_t *s_hint;

static const char *const kWeekdays[] = {
    "周日", "周一", "周二", "周三", "周四", "周五", "周六",
};

void ui_clock_show(void)
{
    if (s_overlay != NULL) {
        ui_clock_update();
        return;
    }
    lv_obj_t *screen = lv_screen_active();
    if (screen == NULL) {
        return;
    }
    s_overlay = lv_obj_create(screen);
    lv_obj_remove_style_all(s_overlay);
    lv_obj_set_pos(s_overlay, 0, 0);
    lv_obj_set_size(s_overlay, HAL_DISPLAY_WIDTH, HAL_DISPLAY_HEIGHT);
    lv_obj_set_style_bg_color(s_overlay, lv_color_hex(0x05060A), 0);
    lv_obj_set_style_bg_opa(s_overlay, LV_OPA_COVER, 0);
    lv_obj_add_flag(s_overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_overlay, LV_OBJ_FLAG_SCROLLABLE);

    s_time = lv_label_create(s_overlay);
    lv_obj_remove_style_all(s_time);
    lv_obj_set_pos(s_time, 10, 66);
    lv_obj_set_size(s_time, HAL_DISPLAY_WIDTH - 20, 80);
    lv_obj_set_style_text_font(s_time, &dsh_pet_font_clock_80, 0);
    lv_obj_set_style_text_color(s_time, lv_color_hex(0xE9ECFF), 0);
    lv_obj_set_style_text_letter_space(s_time, 2, 0);
    lv_obj_set_style_text_align(s_time, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(s_time, "--:--");

    s_date = lv_label_create(s_overlay);
    lv_obj_remove_style_all(s_date);
    lv_obj_set_pos(s_date, 10, 140);
    lv_obj_set_size(s_date, HAL_DISPLAY_WIDTH - 20, 20);
    lv_obj_set_style_text_font(s_date, ui_fonts.small, 0);
    lv_obj_set_style_text_color(s_date, lv_color_hex(0x9C9AB4), 0);
    lv_obj_set_style_text_letter_space(s_date, 1, 0);
    lv_obj_set_style_text_align(s_date, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(s_date, "");

    s_hint = lv_label_create(s_overlay);
    lv_obj_remove_style_all(s_hint);
    lv_obj_set_pos(s_hint, 10, 210);
    lv_obj_set_size(s_hint, HAL_DISPLAY_WIDTH - 20, 18);
    lv_obj_set_style_text_font(s_hint, ui_fonts.small, 0);
    lv_obj_set_style_text_color(s_hint, lv_color_hex(0x77748E), 0);
    lv_obj_set_style_text_align(s_hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(s_hint, "触摸屏幕或按 BOOT 唤醒");

    lv_obj_move_foreground(s_overlay);
    ui_clock_update();
}

void ui_clock_update(void)
{
    if (s_overlay == NULL) {
        return;
    }
    dsh_hal_datetime_t now;
    char time_buf[16];
    char date_buf[48];
    if (dsh_hal_time_local(&now)) {
        snprintf(time_buf, sizeof(time_buf), "%02u:%02u", (unsigned)now.hour, (unsigned)now.minute);
        const char *wd = kWeekdays[now.weekday < 7 ? now.weekday : 0];
        snprintf(date_buf, sizeof(date_buf), "%u年%u月%u日  %s", (unsigned)now.year,
                 (unsigned)now.month, (unsigned)now.day, wd);
        lv_label_set_text(s_time, time_buf);
        lv_label_set_text(s_date, date_buf);
        lv_label_set_text(s_hint, "触摸屏幕或按 BOOT 唤醒");
    } else {
        lv_label_set_text(s_time, "--:--");
        lv_label_set_text(s_date, "等待同步时间");
        lv_label_set_text(s_hint, "连接 bridge 后自动校准时间");
    }
    lv_refr_now(NULL);
}

bool ui_clock_visible(void) { return s_overlay != NULL; }
