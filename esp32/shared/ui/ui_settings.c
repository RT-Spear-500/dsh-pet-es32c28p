/**
 * @file ui_settings.c
 * @brief 板载设置页实现：全屏浮层 + 滚动条目。只画界面，不碰业务（业务全走回调）。
 */

#include "ui/ui_settings.h"

#include <stdio.h>
#include <string.h>

#include "hal/hal.h"
#include "ui/ui_theme.h"
#include "lvgl_private.h" /* LV_EVENT_HIT_TEST 的 lv_hit_test_info_t / lv_area_is_point_on */

/*────────────────────────────────────────────────────────────────────────────
 * 版面常量（320x240 横屏，和 ui_layout.h 的其它区域错开）
 *──────────────────────────────────────────────────────────────────────────*/

#define SET_W 320
#define SET_H 240
#define SET_TITLE_H 34
#define SET_PAD_X 14
#define SET_CONTENT_Y SET_TITLE_H
#define SET_CONTENT_W (SET_W - 2 * SET_PAD_X)
#define SET_CONTENT_H (SET_H - SET_TITLE_H - 8)
#define SET_ROW_H 30
#define SET_ROW_GAP 6
#define SET_BTN_W 28
#define SET_BTN_H 24
#define SET_BTN_Y 3
#define SET_TOGGLE_W 66
#define SET_VAL_W 80
#define SET_VAL_X (SET_CONTENT_W - SET_TOGGLE_W - SET_VAL_W - 16)
#define SET_BTN_PLUS_X (SET_CONTENT_W - SET_BTN_W - 4)
#define SET_BTN_MINUS_X (SET_BTN_PLUS_X - SET_BTN_W - 4)
#define SET_TOGGLE_X (SET_CONTENT_W - SET_TOGGLE_W - 4)
#define SET_SLIDER_X 54
#define SET_SLIDER_W 158
#define SET_SLIDER_H 18        /* 控件高度 = 旋钮直径（LVGL 滑块按控件高度算旋钮） */
#define SET_SLIDER_PAD 5       /* 上下留白，让轨道只有 8 px 粗 */
#define SET_SLIDER_TRACK_H (SET_SLIDER_H - 2 * SET_SLIDER_PAD)
#define SET_SLIDER_Y ((SET_ROW_H - SET_SLIDER_H) / 2)
#define SET_VOL_VAL_X 222
#define SET_VOL_VAL_W (SET_CONTENT_W - SET_VOL_VAL_X - 6)

/** 内部字段 id（只用于找控件，不是业务状态）。 */
typedef enum {
    F_VOLUME = 0,
    F_MUTE,
    F_DIM,
    F_BRIGHT,
    F_LED,
    F_WIFI_PS,
    F_BATT_DIV,
    F_BATT_INFO,
    F_IDLE_ANIM,
    F_SLEEP,
    F_SHOW_FPS,
    F_SSID,
    F_ABOUT,
    F_COUNT
} field_id_t;

static lv_obj_t *s_root;
static lv_obj_t *s_content;
static lv_obj_t *s_val[F_COUNT];
static lv_obj_t *s_vol_slider;
static int s_vol_sent = -1; /**< 上一次回调出去的量化音量（避免每像素都打回调/NVS） */
static ui_settings_state_t s_state;
static bool s_created;
static bool s_visible;
static ui_settings_action_cb s_action_cb;
static void *s_action_user;

/*────────────────────────────────────────────────────────────────────────────
 * 控件工厂
 *──────────────────────────────────────────────────────────────────────────*/

static lv_obj_t *make_label(lv_obj_t *parent, const lv_font_t *font, uint32_t color)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_obj_remove_style_all(label);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
    return label;
}

/** 行底板 + 左侧名称，返回行对象，名称标签可后续用 lv_obj_get_child(row,0) 取。 */
static lv_obj_t *make_row(const char *name)
{
    lv_obj_t *row = lv_obj_create(s_content);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, LV_PCT(100), SET_ROW_H);
    lv_obj_set_style_bg_color(row, lv_color_hex(UI_COLOR_PANEL_HI), 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(row, 10, 0);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_style_border_color(row, lv_color_hex(UI_COLOR_LINE), 0);
    lv_obj_set_style_border_opa(row, 110, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE); /* 吃掉误触，不传给下面 */

    lv_obj_t *label = make_label(row, ui_fonts.small, UI_COLOR_INK);
    lv_obj_set_pos(label, 10, 6);
    lv_label_set_text(label, name);
    return row;
}

/** 行右侧的数值文字（右对齐）。 */
static lv_obj_t *make_value(lv_obj_t *row, int field, int x, int w)
{
    lv_obj_t *label = make_label(row, ui_fonts.small, UI_COLOR_INK_DIM);
    lv_obj_set_pos(label, x, 6);
    lv_obj_set_size(label, w, 18);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_RIGHT, 0);
    s_val[field] = label;
    return label;
}

static void close_clicked_cb(lv_event_t *e)
{
    (void)e;
    ui_settings_hide();
}

static void action_clicked_cb(lv_event_t *e)
{
    const intptr_t code = (intptr_t)lv_event_get_user_data(e);
    const ui_set_action_t action = (ui_set_action_t)(code / 8);
    const int delta = (int)(code % 8) - 2; /* 1→-1, 2→0, 3→+1 */
    if (s_action_cb != NULL) {
        s_action_cb(action, delta, s_action_user);
    }
}

/** 小圆角按钮；sign: -1 / 0 / +1（0 用于切换或一次性动作）。 */
static lv_obj_t *make_button(lv_obj_t *row, int x, int w, const char *text, ui_set_action_t action,
                             int sign)
{
    lv_obj_t *btn = lv_obj_create(row);
    lv_obj_remove_style_all(btn);
    lv_obj_set_pos(btn, x, SET_BTN_Y);
    lv_obj_set_size(btn, w, SET_BTN_H);
    lv_obj_set_style_bg_color(btn, lv_color_hex(UI_COLOR_PANEL_HI_2), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(btn, 8, 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_border_color(btn, lv_color_hex(UI_COLOR_LINE), 0);
    lv_obj_set_style_border_opa(btn, 140, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_remove_flag(btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(btn, action_clicked_cb, LV_EVENT_CLICKED,
                        (void *)(intptr_t)((int)action * 8 + (2 + sign)));

    lv_obj_t *label = make_label(btn, ui_fonts.small, UI_COLOR_INK);
    lv_obj_set_size(label, w, SET_BTN_H);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(label, text);
    lv_obj_center(label);
    return btn;
}

/*────────────────────────────────────────────────────────────────────────────
 * 状态 → 文字
 *──────────────────────────────────────────────────────────────────────────*/

static void format_dim(char *buf, size_t len, int dim_s)
{
    if (dim_s <= 0) {
        snprintf(buf, len, "常亮");
    } else {
        snprintf(buf, len, "%d 秒", dim_s);
    }
}

/** 音量滑块：0..100，但只按 5 的整数倍上报；<=2 归 0（滑到最左 = 自动静音）。 */
static int volume_quantize(int raw)
{
    if (raw <= 2) {
        return 0;
    }
    const int q = ((raw + 2) / 5) * 5;
    return q > 100 ? 100 : q;
}

static void vol_label_update(int q)
{
    char line[16];
    if (q == 0) {
        snprintf(line, sizeof(line), "静音");
    } else {
        snprintf(line, sizeof(line), "%d", q);
    }
    if (s_val[F_VOLUME] != NULL) {
        lv_label_set_text(s_val[F_VOLUME], line);
    }
}

/**
 * 音量滑块的触摸判定：整条轨道都能点/拖，竖直范围限制在所在行内。
 *
 * LVGL 滑块默认命中区 = 控件矩形 + ext_click_area（之前是 +10）：18 px 高的
 * 滑块变成 38 px 高，比 30 px 的行还高、上下都越出行边界；而且真正响应的是
 * 滑块矩形外扩一圈，而不是视觉上那条轨道，实测手感偏上/偏出。这里打开
 * ADV_HITTEST，把命中范围定为：
 *   - 横向：整条滑块（轨道 + 两端各留 4 px）；
 *   - 纵向：与其所在行完全对齐（不越出行上/下边界）。
 */
static void vol_slider_hit_cb(lv_event_t *e)
{
    lv_obj_t *slider = lv_event_get_target(e);
    lv_hit_test_info_t *info = lv_event_get_hit_test_info(e);
    if (slider == NULL || info == NULL) {
        return;
    }
    lv_area_t a;
    lv_obj_get_coords(slider, &a);
    a.x1 -= 4;
    a.x2 += 4;
    lv_obj_t *row = lv_obj_get_parent(slider);
    if (row != NULL) {
        lv_area_t r;
        lv_obj_get_coords(row, &r);
        a.y1 = r.y1;
        a.y2 = r.y2;
    }
    info->res = lv_area_is_point_on(&a, info->point, 0);
}

static void vol_slider_changed_cb(lv_event_t *e)
{
    lv_obj_t *slider = lv_event_get_target(e);
    const int q = volume_quantize(lv_slider_get_value(slider));
    vol_label_update(q);
    if (q != s_vol_sent) {
        s_vol_sent = q;
        if (s_action_cb != NULL) {
            s_action_cb(UI_SET_VOLUME, q, s_action_user);
        }
    }
}

static void vol_slider_released_cb(lv_event_t *e)
{
    lv_obj_t *slider = lv_event_get_target(e);
    const int q = volume_quantize(lv_slider_get_value(slider));
    lv_slider_set_value(slider, q, LV_ANIM_OFF); /* 松手吸附到 5 的整数倍 */
    vol_label_update(q);
}

/** 状态灯：点按在 关→低→中→高→关 之间轮换（不需要滑块）。 */
static const char *const kLedLevelNames[] = {"关", "低", "中", "高"};

static void led_level_clicked_cb(lv_event_t *e)
{
    (void)e;
    int next = (s_state.led_level + 1) % 4;
    s_state.led_level = next;
    if (s_val[F_LED] != NULL) {
        lv_label_set_text(s_val[F_LED], kLedLevelNames[next]);
    }
    if (s_action_cb != NULL) {
        s_action_cb(UI_SET_LED, next, s_action_user);
    }
}

static void refresh_labels(void)
{
    char line[96];
    if (!s_created) {
        return;
    }

    /* 音量：拖动过程中不要用外部状态回填，否则滑块会被每 450 ms 的刷新拽回去 */
    if (s_vol_slider != NULL && !lv_obj_has_state(s_vol_slider, LV_STATE_PRESSED)) {
        const int q = s_state.volume;
        if (lv_slider_get_value(s_vol_slider) != q) {
            lv_slider_set_value(s_vol_slider, q, LV_ANIM_OFF);
        }
        s_vol_sent = q;
        vol_label_update(q);
    }
    if (s_val[F_MUTE] != NULL) {
        lv_label_set_text(s_val[F_MUTE], s_state.muted ? "静音中" : "有声");
    }
    if (s_val[F_DIM] != NULL) {
        format_dim(line, sizeof(line), s_state.dim_s);
        lv_label_set_text(s_val[F_DIM], line);
    }
    if (s_val[F_BRIGHT] != NULL) {
        snprintf(line, sizeof(line), "%d%%", s_state.bright);
        lv_label_set_text(s_val[F_BRIGHT], line);
    }
    if (s_val[F_LED] != NULL) {
        int lv = s_state.led_level;
        if (lv < 0 || lv > 3) {
            lv = 2;
        }
        lv_label_set_text(s_val[F_LED], kLedLevelNames[lv]);
    }
    if (s_val[F_WIFI_PS] != NULL) {
        lv_label_set_text(s_val[F_WIFI_PS], s_state.wifi_ps ? "开" : "关");
    }
    if (s_val[F_BATT_DIV] != NULL) {
        snprintf(line, sizeof(line), "%d.%02d:1", s_state.batt_div / 1000,
                 (s_state.batt_div % 1000) / 10);
        lv_label_set_text(s_val[F_BATT_DIV], line);
    }
    if (s_val[F_BATT_INFO] != NULL) {
        if (s_state.batt_valid) {
            snprintf(line, sizeof(line), "电池 %d mV · %d%%（ADC %d mV）", s_state.batt_mv,
                     s_state.batt_percent, s_state.batt_adc_mv);
        } else {
            snprintf(line, sizeof(line), "无电池读数（ADC %d mV，可调分压比标定）",
                     s_state.batt_adc_mv);
        }
        lv_label_set_text(s_val[F_BATT_INFO], line);
    }
    if (s_val[F_ABOUT] != NULL) {
        lv_label_set_text(s_val[F_ABOUT], s_state.info[0] ? s_state.info : "DSH PET");
    }
    if (s_val[F_IDLE_ANIM] != NULL) {
        lv_label_set_text(s_val[F_IDLE_ANIM], s_state.idle_anim ? "开" : "关");
    }
    if (s_val[F_SLEEP] != NULL) {
        if (s_state.sleep_after_s <= 0) {
            lv_label_set_text(s_val[F_SLEEP], "关");
        } else if (s_state.sleep_after_s % 3600 == 0) {
            snprintf(line, sizeof(line), "%d 小时", s_state.sleep_after_s / 3600);
            lv_label_set_text(s_val[F_SLEEP], line);
        } else if (s_state.sleep_after_s >= 60) {
            snprintf(line, sizeof(line), "%d 分", s_state.sleep_after_s / 60);
            lv_label_set_text(s_val[F_SLEEP], line);
        } else {
            snprintf(line, sizeof(line), "%d 秒", s_state.sleep_after_s);
            lv_label_set_text(s_val[F_SLEEP], line);
        }
    }
    if (s_val[F_SHOW_FPS] != NULL) {
        lv_label_set_text(s_val[F_SHOW_FPS], s_state.show_fps ? "开" : "关");
    }
    if (s_val[F_SSID] != NULL) {
        lv_label_set_text(s_val[F_SSID], s_state.ssid[0] ? s_state.ssid : "未配置");
    }
}

/*────────────────────────────────────────────────────────────────────────────
 * 公共入口
 *──────────────────────────────────────────────────────────────────────────*/

void ui_settings_create(lv_obj_t *parent)
{
    if (s_created || parent == NULL) {
        return;
    }

    s_root = lv_obj_create(parent);
    lv_obj_remove_style_all(s_root);
    lv_obj_set_pos(s_root, 0, 0);
    lv_obj_set_size(s_root, SET_W, SET_H);
    lv_obj_set_style_bg_color(s_root, lv_color_hex(UI_COLOR_BG), 0);
    lv_obj_set_style_bg_opa(s_root, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_root, 0, 0);
    lv_obj_set_style_border_width(s_root, 0, 0);
    lv_obj_set_style_pad_all(s_root, 0, 0);
    lv_obj_remove_flag(s_root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_root, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *title = make_label(s_root, ui_fonts.body, UI_COLOR_INK);
    lv_obj_set_pos(title, SET_PAD_X, 5);
    lv_label_set_text(title, "设置");

    lv_obj_t *hint = make_label(s_root, ui_fonts.small, UI_COLOR_INK_FAINT);
    lv_obj_set_pos(hint, SET_PAD_X + 52, 8);
    lv_label_set_text(hint, "上下滑动");

    lv_obj_t *close = lv_obj_create(s_root);
    lv_obj_remove_style_all(close);
    lv_obj_set_pos(close, SET_W - 40, 3);
    lv_obj_set_size(close, 34, 28);
    lv_obj_set_style_bg_color(close, lv_color_hex(UI_COLOR_PANEL_HI), 0);
    lv_obj_set_style_bg_opa(close, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(close, 8, 0);
    lv_obj_set_style_border_width(close, 1, 0);
    lv_obj_set_style_border_color(close, lv_color_hex(UI_COLOR_LINE), 0);
    lv_obj_set_style_border_opa(close, 120, 0);
    lv_obj_set_style_pad_all(close, 0, 0);
    lv_obj_remove_flag(close, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(close, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(close, close_clicked_cb, LV_EVENT_CLICKED, NULL);
    {
        lv_obj_t *icon = make_label(close, ui_fonts.icon, UI_COLOR_INK_DIM);
        lv_label_set_text(icon, LV_SYMBOL_CLOSE);
        lv_obj_center(icon);
    }

    s_content = lv_obj_create(s_root);
    lv_obj_remove_style_all(s_content);
    lv_obj_set_pos(s_content, SET_PAD_X, SET_CONTENT_Y);
    lv_obj_set_size(s_content, SET_CONTENT_W, SET_CONTENT_H);
    lv_obj_set_style_bg_opa(s_content, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_content, 0, 0);
    lv_obj_set_style_pad_all(s_content, 0, 0);
    lv_obj_set_style_pad_row(s_content, SET_ROW_GAP, 0);
    lv_obj_set_flex_flow(s_content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_content, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_scroll_dir(s_content, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_content, LV_SCROLLBAR_MODE_OFF);

    /* 声音（滑块：0 = 自动静音；松手吸附 5 的整数倍）/ 静音 */
    {
        lv_obj_t *row = make_row("声音");
        s_vol_slider = lv_slider_create(row);
        lv_obj_set_pos(s_vol_slider, SET_SLIDER_X, SET_SLIDER_Y);
        lv_obj_set_size(s_vol_slider, SET_SLIDER_W, SET_SLIDER_H);
        lv_slider_set_range(s_vol_slider, 0, 100);
        lv_slider_set_value(s_vol_slider, s_state.volume, LV_ANIM_OFF);
        lv_obj_set_style_pad_top(s_vol_slider, SET_SLIDER_PAD, LV_PART_MAIN);
        lv_obj_set_style_pad_bottom(s_vol_slider, SET_SLIDER_PAD, LV_PART_MAIN);
        lv_obj_set_style_pad_left(s_vol_slider, 0, LV_PART_MAIN);
        lv_obj_set_style_pad_right(s_vol_slider, 0, LV_PART_MAIN);
        lv_obj_set_style_bg_color(s_vol_slider, lv_color_hex(UI_COLOR_PANEL_HI_2), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(s_vol_slider, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_radius(s_vol_slider, SET_SLIDER_TRACK_H / 2, LV_PART_MAIN);
        lv_obj_set_style_bg_color(s_vol_slider, lv_color_hex(UI_COLOR_ACCENT), LV_PART_INDICATOR);
        lv_obj_set_style_bg_opa(s_vol_slider, LV_OPA_COVER, LV_PART_INDICATOR);
        lv_obj_set_style_radius(s_vol_slider, SET_SLIDER_TRACK_H / 2, LV_PART_INDICATOR);
        lv_obj_set_style_bg_color(s_vol_slider, lv_color_hex(UI_COLOR_INK), LV_PART_KNOB);
        lv_obj_set_style_bg_opa(s_vol_slider, LV_OPA_COVER, LV_PART_KNOB);
        lv_obj_set_style_radius(s_vol_slider, SET_SLIDER_H / 2, LV_PART_KNOB);
        /* 命中区由 vol_slider_hit_cb 精确限定到整条轨道 + 所在行高度；
         * ext_click_area 只负责让 LVGL 把整行范围内的点送进 HIT_TEST。 */
        lv_obj_add_flag(s_vol_slider, LV_OBJ_FLAG_ADV_HITTEST);
        lv_obj_set_ext_click_area(s_vol_slider, 8);
        lv_obj_add_event_cb(s_vol_slider, vol_slider_hit_cb, LV_EVENT_HIT_TEST, NULL);
        lv_obj_add_event_cb(s_vol_slider, vol_slider_changed_cb, LV_EVENT_VALUE_CHANGED, NULL);
        lv_obj_add_event_cb(s_vol_slider, vol_slider_released_cb, LV_EVENT_RELEASED, NULL);
        make_value(row, F_VOLUME, SET_VOL_VAL_X, SET_VOL_VAL_W);
    }
    {
        lv_obj_t *row = make_row("静音");
        make_button(row, SET_TOGGLE_X, SET_TOGGLE_W, "静音中", UI_SET_MUTE, 0);
        s_val[F_MUTE] = lv_obj_get_child(row, lv_obj_get_child_count(row) - 1);
        /* 上面存的是按钮对象；文字标签是它的子对象，改指向 label。 */
        s_val[F_MUTE] = lv_obj_get_child(s_val[F_MUTE], 0);
    }
    {
        lv_obj_t *row = make_row("息屏");
        make_value(row, F_DIM, SET_VAL_X, SET_VAL_W);
        make_button(row, SET_BTN_MINUS_X, SET_BTN_W, "-", UI_SET_DIM, -1);
        make_button(row, SET_BTN_PLUS_X, SET_BTN_W, "+", UI_SET_DIM, +1);
    }
    {
        lv_obj_t *row = make_row("常亮亮度");
        make_value(row, F_BRIGHT, SET_VAL_X, SET_VAL_W);
        make_button(row, SET_BTN_MINUS_X, SET_BTN_W, "-", UI_SET_BRIGHT, -1);
        make_button(row, SET_BTN_PLUS_X, SET_BTN_W, "+", UI_SET_BRIGHT, +1);
    }
    {
        lv_obj_t *row = make_row("状态灯");
        lv_obj_t *btn = lv_obj_create(row);
        lv_obj_remove_style_all(btn);
        lv_obj_set_pos(btn, SET_TOGGLE_X, SET_BTN_Y);
        lv_obj_set_size(btn, SET_TOGGLE_W, SET_BTN_H);
        lv_obj_set_style_bg_color(btn, lv_color_hex(UI_COLOR_PANEL_HI_2), 0);
        lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(btn, 8, 0);
        lv_obj_set_style_border_width(btn, 1, 0);
        lv_obj_set_style_border_color(btn, lv_color_hex(UI_COLOR_LINE), 0);
        lv_obj_set_style_border_opa(btn, 140, 0);
        lv_obj_set_style_pad_all(btn, 0, 0);
        lv_obj_remove_flag(btn, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(btn, led_level_clicked_cb, LV_EVENT_CLICKED, NULL);
        s_val[F_LED] = make_label(btn, ui_fonts.small, UI_COLOR_INK);
        lv_obj_set_size(s_val[F_LED], SET_TOGGLE_W, SET_BTN_H);
        lv_obj_set_style_text_align(s_val[F_LED], LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_text(s_val[F_LED], kLedLevelNames[s_state.led_level]);
        lv_obj_center(s_val[F_LED]);
    }
    {
        lv_obj_t *row = make_row("WiFi 省电");
        make_button(row, SET_TOGGLE_X, SET_TOGGLE_W, "关", UI_SET_WIFI_PS, 0);
        s_val[F_WIFI_PS] = lv_obj_get_child(row, lv_obj_get_child_count(row) - 1);
        s_val[F_WIFI_PS] = lv_obj_get_child(s_val[F_WIFI_PS], 0);
    }
    {
        lv_obj_t *row = make_row("电池分压比");
        make_value(row, F_BATT_DIV, SET_VAL_X, SET_VAL_W);
        make_button(row, SET_BTN_MINUS_X, SET_BTN_W, "-", UI_SET_BATT_DIV, -1);
        make_button(row, SET_BTN_PLUS_X, SET_BTN_W, "+", UI_SET_BATT_DIV, +1);
    }
    {
        lv_obj_t *row = make_row("电池");
        lv_obj_t *info = make_label(row, ui_fonts.small, UI_COLOR_INK_DIM);
        lv_obj_set_pos(info, 10, 6);
        lv_obj_set_size(info, SET_CONTENT_W - 20, 18);
        s_val[F_BATT_INFO] = info;
    }
    {
        lv_obj_t *row = make_row("待机小动作");
        make_button(row, SET_TOGGLE_X, SET_TOGGLE_W, "开", UI_SET_IDLE_ANIM, 0);
        s_val[F_IDLE_ANIM] = lv_obj_get_child(row, lv_obj_get_child_count(row) - 1);
        s_val[F_IDLE_ANIM] = lv_obj_get_child(s_val[F_IDLE_ANIM], 0);
    }
    {
        /* 自动关机（真 deep sleep，BOOT 唤醒）：轮换候选由固件按当前息屏时间筛选，
         * 0 表示关闭。只改"息屏后多久自动关机"，真正关机还要电池读数有效 + 没有录音/TTS。 */
        lv_obj_t *row = make_row("自动关机");
        make_button(row, SET_TOGGLE_X, SET_TOGGLE_W, "关", UI_SET_SLEEP, 0);
        s_val[F_SLEEP] = lv_obj_get_child(row, lv_obj_get_child_count(row) - 1);
        s_val[F_SLEEP] = lv_obj_get_child(s_val[F_SLEEP], 0);
    }
    {
        lv_obj_t *row = make_row("显示 FPS");
        make_button(row, SET_TOGGLE_X, SET_TOGGLE_W, "关", UI_SET_SHOW_FPS, 0);
        s_val[F_SHOW_FPS] = lv_obj_get_child(row, lv_obj_get_child_count(row) - 1);
        s_val[F_SHOW_FPS] = lv_obj_get_child(s_val[F_SHOW_FPS], 0);
    }
    {
        /* 网络配置入口：点一下重启进 SoftAP 配网页（填 WiFi/bridge/token）。 */
        lv_obj_t *row = make_row("WiFi 配网");
        make_value(row, F_SSID, SET_VAL_X, SET_VAL_W);
        make_button(row, SET_TOGGLE_X, SET_TOGGLE_W, "配网", UI_SET_PROVISION, 0);
    }
    {
        lv_obj_t *row = make_row("系统");
        make_button(row, SET_CONTENT_W - 4 - 64, 60, "重启", UI_SET_REBOOT, 0);
        make_button(row, SET_CONTENT_W - 4 - 64 - 4 - 96, 92, "恢复默认", UI_SET_RESET, 0);
    }
    {
        lv_obj_t *row = lv_obj_create(s_content);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, LV_PCT(100), 44);
        lv_obj_set_style_pad_all(row, 0, 0);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_t *line = make_label(row, ui_fonts.small, UI_COLOR_INK_FAINT);
        lv_obj_set_pos(line, 6, 0);
        lv_obj_set_size(line, SET_CONTENT_W - 12, 44);
        lv_label_set_long_mode(line, LV_LABEL_LONG_WRAP);
        s_val[F_ABOUT] = line;
    }

    s_created = true;
    refresh_labels();
    dsh_hal_log(DSH_HAL_LOG_INFO, "ui.settings", "created");
}

void ui_settings_set_action_cb(ui_settings_action_cb cb, void *user)
{
    s_action_cb = cb;
    s_action_user = user;
}

void ui_settings_set_state(const ui_settings_state_t *st)
{
    if (st == NULL) {
        return;
    }
    s_state = *st;
    refresh_labels();
}

void ui_settings_show(void)
{
    if (!s_created || s_visible) {
        return;
    }
    s_visible = true;
    lv_obj_remove_flag(s_root, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_root);
    lv_obj_scroll_to_y(s_content, 0, LV_ANIM_OFF);
    refresh_labels();
    dsh_hal_log(DSH_HAL_LOG_INFO, "ui.settings", "open");
}

void ui_settings_hide(void)
{
    if (!s_created || !s_visible) {
        return;
    }
    s_visible = false;
    lv_obj_add_flag(s_root, LV_OBJ_FLAG_HIDDEN);
    dsh_hal_log(DSH_HAL_LOG_INFO, "ui.settings", "close");
}

bool ui_settings_visible(void) { return s_visible; }
