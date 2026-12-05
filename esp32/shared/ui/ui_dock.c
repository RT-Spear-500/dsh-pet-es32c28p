/**
 * @file ui_dock.c
 * @brief Dock 菜单骨架：底部滑入的浮层 + 4x3 网格 11 项 + 模态遮罩。
 *
 * 交互：
 *   - 底盘菜单按钮 / 从屏幕底部上滑 → ui_dock_show()
 *   - 点遮罩 / 在 Dock 上向下滑 → ui_dock_hide()
 *   - 点条目 → 回调上层（UI 不实现业务），然后由 ui_app.c 收起 Dock
 */

#include "ui/ui_dock.h"

#include "hal/hal.h"
#include "ui/ui_layout.h"
#include "ui/ui_theme.h"

#define DOCK_TITLE_Y 18
#define DOCK_HANDLE_W 36
#define DOCK_HANDLE_H 4
#define DOCK_HANDLE_Y 10
#define DOCK_COUNT_W 70
#define ICON_Y 5
#define TEXT_Y 21
#define SCRIM_OPA 130

typedef struct dock_item_def {
    const char *symbol; /**< LV_SYMBOL_* 图标（仅占位，真图标后续换成图片） */
    const char *label;  /**< ASCII 占位文案（中文留给 CJK 字库阶段） */
} dock_item_def_t;

/* 顺序与 dsh-pet 桌面右键菜单的主项对齐；M0 只做占位。 */
static const dock_item_def_t ITEMS[UI_DOCK_ITEM_COUNT] = {
    { LV_SYMBOL_ENVELOPE, "CHAT" },
    { LV_SYMBOL_BELL,     "PING" },
    { LV_SYMBOL_IMAGE,    "MEME" },
    { LV_SYMBOL_CHARGE,   "BALANCE" },
    { LV_SYMBOL_TINT,     "WEATHER" },
    { LV_SYMBOL_LIST,     "TODO" },
    { LV_SYMBOL_PLAY,     "WORK" },
    { LV_SYMBOL_POWER,    "SLEEP" },
    { LV_SYMBOL_VIDEO,    "ANIM" },
    { LV_SYMBOL_EYE_OPEN, "DISPLAY" },
    { LV_SYMBOL_SETTINGS, "SETTINGS" },
};

static lv_obj_t *s_scrim;
static lv_obj_t *s_sheet;
static bool s_open;
static void (*s_on_item)(int index, void *user);
static void *s_user;

/*────────────────────────────────────────────────────────────────────────────
 * 动画
 *──────────────────────────────────────────────────────────────────────────*/

static void sheet_y_exec(void *obj, int32_t value)
{
    lv_obj_set_y((lv_obj_t *)obj, value);
}

static void scrim_opa_exec(void *obj, int32_t value)
{
    lv_obj_set_style_bg_opa((lv_obj_t *)obj, (lv_opa_t)value, 0);
}

static void hide_completed_cb(lv_anim_t *anim)
{
    (void)anim;
    if (!s_open && s_scrim != NULL) {
        lv_obj_add_flag(s_scrim, LV_OBJ_FLAG_HIDDEN);
    }
}

static void animate_y(lv_obj_t *obj, int32_t to, uint32_t duration, lv_anim_completed_cb_t done)
{
    lv_anim_delete(obj, sheet_y_exec);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, obj);
    lv_anim_set_values(&a, lv_obj_get_y(obj), to);
    lv_anim_set_duration(&a, duration);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_exec_cb(&a, sheet_y_exec);
    if (done != NULL) {
        lv_anim_set_completed_cb(&a, done);
    }
    lv_anim_start(&a);
}

static void animate_opa(lv_obj_t *obj, lv_opa_t to, uint32_t duration)
{
    lv_anim_delete(obj, scrim_opa_exec);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, obj);
    lv_anim_set_values(&a, (int32_t)lv_obj_get_style_bg_opa(obj, 0), (int32_t)to);
    lv_anim_set_duration(&a, duration);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_exec_cb(&a, scrim_opa_exec);
    lv_anim_start(&a);
}

/*────────────────────────────────────────────────────────────────────────────
 * 控件
 *──────────────────────────────────────────────────────────────────────────*/

static void scrim_clicked_cb(lv_event_t *e)
{
    (void)e;
    ui_dock_hide();
}

static void item_clicked_cb(lv_event_t *e)
{
    const int index = (int)(intptr_t)lv_event_get_user_data(e);
    if (s_on_item != NULL) {
        s_on_item(index, s_user);
    }
}

static lv_obj_t *create_item(lv_obj_t *grid, int index)
{
    lv_obj_t *item = lv_obj_create(grid);
    lv_obj_remove_style_all(item);
    lv_obj_add_style(item, ui_style(UI_STYLE_DOCK_ITEM), 0);
    lv_obj_add_style(item, ui_style(UI_STYLE_DOCK_ITEM_PRESSED), LV_STATE_PRESSED);
    lv_obj_set_size(item, UI_DOCK_ITEM_W, UI_DOCK_ITEM_H);
    lv_obj_add_flag(item, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(item, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(item, item_clicked_cb, LV_EVENT_CLICKED, (void *)(intptr_t)index);

    lv_obj_t *icon = lv_label_create(item);
    lv_obj_remove_style_all(icon);
    lv_obj_set_pos(icon, 0, ICON_Y);
    lv_obj_set_size(icon, UI_DOCK_ITEM_W, 14);
    lv_obj_set_style_text_font(icon, ui_fonts.icon, 0);
    lv_obj_set_style_text_color(icon, lv_color_hex(UI_COLOR_INK_DIM), 0);
    lv_obj_set_style_text_align(icon, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(icon, ITEMS[index].symbol);

    lv_obj_t *label = lv_label_create(item);
    lv_obj_remove_style_all(label);
    lv_obj_set_pos(label, 0, TEXT_Y);
    lv_obj_set_size(label, UI_DOCK_ITEM_W, 12);
    lv_obj_set_style_text_font(label, ui_fonts.tiny, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(UI_COLOR_INK_FAINT), 0);
    lv_obj_set_style_text_letter_space(label, 1, 0);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(label, ITEMS[index].label);

    return item;
}

void ui_dock_create(lv_obj_t *parent, void (*on_item)(int index, void *user), void *user)
{
    if (s_sheet != NULL || parent == NULL) {
        return;
    }
    s_on_item = on_item;
    s_user = user;

    /* 模态遮罩：点一下收起 Dock；Dock 打开时压暗舞台。 */
    s_scrim = lv_obj_create(parent);
    lv_obj_remove_style_all(s_scrim);
    lv_obj_set_pos(s_scrim, 0, 0);
    lv_obj_set_size(s_scrim, HAL_DISPLAY_WIDTH, HAL_DISPLAY_HEIGHT);
    lv_obj_set_style_bg_color(s_scrim, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_scrim, 0, 0);
    lv_obj_set_style_radius(s_scrim, 0, 0);
    lv_obj_set_style_border_width(s_scrim, 0, 0);
    lv_obj_add_flag(s_scrim, LV_OBJ_FLAG_HIDDEN | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_scrim, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_scrim, scrim_clicked_cb, LV_EVENT_CLICKED, NULL);

    /* Dock 底板：初始停在屏幕下方（完全不可见、不可点）。 */
    s_sheet = lv_obj_create(parent);
    lv_obj_remove_style_all(s_sheet);
    lv_obj_add_style(s_sheet, ui_style(UI_STYLE_DOCK_SHEET), 0);
    lv_obj_set_pos(s_sheet, UI_DOCK_X, UI_DOCK_CLOSED_Y);
    lv_obj_set_size(s_sheet, UI_DOCK_W, UI_DOCK_H);
    lv_obj_remove_flag(s_sheet, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *handle = lv_obj_create(s_sheet);
    lv_obj_remove_style_all(handle);
    lv_obj_add_style(handle, ui_style(UI_STYLE_HANDLE), 0);
    lv_obj_set_pos(handle, (UI_DOCK_W - DOCK_HANDLE_W) / 2, DOCK_HANDLE_Y);
    lv_obj_set_size(handle, DOCK_HANDLE_W, DOCK_HANDLE_H);
    lv_obj_remove_flag(handle, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(s_sheet);
    lv_obj_remove_style_all(title);
    lv_obj_set_pos(title, 16, DOCK_TITLE_Y);
    lv_obj_set_style_text_font(title, ui_fonts.small, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(UI_COLOR_INK_DIM), 0);
    lv_obj_set_style_text_letter_space(title, 3, 0);
    lv_label_set_text(title, "DOCK");

    lv_obj_t *count = lv_label_create(s_sheet);
    lv_obj_remove_style_all(count);
    lv_obj_set_pos(count, UI_DOCK_W - 16 - DOCK_COUNT_W, DOCK_TITLE_Y + 2);
    lv_obj_set_size(count, DOCK_COUNT_W, 14);
    lv_obj_set_style_text_font(count, ui_fonts.tiny, 0);
    lv_obj_set_style_text_color(count, lv_color_hex(UI_COLOR_INK_FAINT), 0);
    lv_obj_set_style_text_letter_space(count, 1, 0);
    lv_obj_set_style_text_align(count, LV_TEXT_ALIGN_RIGHT, 0);
    lv_label_set_text(count, "11 ITEMS");

    lv_obj_t *grid = lv_obj_create(s_sheet);
    lv_obj_remove_style_all(grid);
    lv_obj_set_pos(grid, UI_DOCK_GRID_X, UI_DOCK_GRID_Y);
    lv_obj_set_size(grid, UI_DOCK_W - 2 * UI_DOCK_GRID_X,
                    UI_DOCK_H - UI_DOCK_GRID_Y - 8);
    lv_obj_set_layout(grid, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(grid, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_flex_align(grid, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_all(grid, 0, 0);
    lv_obj_set_style_pad_row(grid, UI_DOCK_GRID_GAP, 0);
    lv_obj_set_style_pad_column(grid, UI_DOCK_GRID_GAP, 0);
    lv_obj_remove_flag(grid, LV_OBJ_FLAG_SCROLLABLE);

    for (int i = 0; i < UI_DOCK_ITEM_COUNT; i++) {
        create_item(grid, i);
    }
}

void ui_dock_show(void)
{
    if (s_sheet == NULL || s_open) {
        return;
    }
    s_open = true;
    dsh_hal_log(DSH_HAL_LOG_INFO, "ui.dock", "open (%d items)", UI_DOCK_ITEM_COUNT);
    lv_obj_remove_flag(s_scrim, LV_OBJ_FLAG_HIDDEN);
    animate_opa(s_scrim, SCRIM_OPA, UI_DOCK_ANIM_MS);
    animate_y(s_sheet, UI_DOCK_OPEN_Y, UI_DOCK_ANIM_MS, NULL);
}

void ui_dock_hide(void)
{
    if (s_sheet == NULL || !s_open) {
        return;
    }
    s_open = false;
    dsh_hal_log(DSH_HAL_LOG_INFO, "ui.dock", "close");
    animate_opa(s_scrim, 0, UI_DOCK_ANIM_MS - 40);
    animate_y(s_sheet, UI_DOCK_CLOSED_Y, UI_DOCK_ANIM_MS, hide_completed_cb);
}

bool ui_dock_visible(void)
{
    return s_open;
}

const char *ui_dock_item_text(int index)
{
    if (index < 0 || index >= UI_DOCK_ITEM_COUNT) {
        return "";
    }
    return ITEMS[index].label;
}
