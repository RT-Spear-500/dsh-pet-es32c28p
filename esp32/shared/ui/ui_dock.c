/**
 * @file ui_dock.c
 * @brief 互动菜单（Dock）：底部滑入的浮层 + 5x3 网格 13 项 + 模态遮罩。
 *
 * 这是**与宠物互动的入口**：MENU 按钮 / 底部上滑打开，13 项都是「让它做点什么」
 * （睡觉 / 醒来 / 吃饭 / 玩耍 / 工作 / 余额 / 回应 / 节日 / 特效 / 日常
 *  / 碎碎念 / 图片 + 设置）。
 *
 * 「对话（不干活）」不在这里（M7.16 起）：它属于"识别结果出来之后"的选择，
 * 放进语音确认条（派活 / 对话 / 算了），少一步"先切模式再说话"。
 *
 * 为什么不做成一整页动作列表：真机只有 320x240，115 个动作名里有 12 个用了
 * GB2312 一级字库之外的字（会渲染成方框），而且列表滚起来也认不全；
 * 按「玩什么」分类、由固件在该类里随机挑一个，和桌面版右键菜单的交互一致。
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
#define ICON_Y 4
#define TEXT_Y 18
#define SCRIM_OPA 130

typedef struct dock_item_def {
    const char *symbol; /**< LV_SYMBOL_* 图标（符号字体自带） */
    const char *label;  /**< 中文标签（2 个字，14px 黑体） */
} dock_item_def_t;

/* 顺序 = 固件 pet_menu_item_t 的契约（main.c 的 on_dock_item 按 index 分发）：
 *   0 睡觉  1 醒来  2 吃饭  3 玩耍  4 工作
 *   5 余额  6 回应  7 节日  8 特效  9 日常
 *  10 碎碎念  11 图片  12 设置
 * 前 11 项都是「让它做点什么」，最后一项保留系统入口。
 * （「对话」不在菜单里：它在语音确认条上，见 ui_stage.h。） */
static const dock_item_def_t ITEMS[UI_DOCK_ITEM_COUNT] = {
    { LV_SYMBOL_POWER,      "睡觉" },
    { LV_SYMBOL_EYE_OPEN,   "醒来" },
    { LV_SYMBOL_CHARGE,     "吃饭" },
    { LV_SYMBOL_PLAY,       "玩耍" },
    { LV_SYMBOL_LIST,       "工作" },
    { LV_SYMBOL_DOWNLOAD,   "余额" },
    { LV_SYMBOL_BELL,       "回应" },
    { LV_SYMBOL_HOME,       "节日" },
    { LV_SYMBOL_VIDEO,      "特效" },
    { LV_SYMBOL_DIRECTORY,  "日常" },
    { LV_SYMBOL_AUDIO,      "碎碎念" },
    { LV_SYMBOL_IMAGE,      "图片" },
    { LV_SYMBOL_SETTINGS,   "设置" },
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
    lv_obj_set_size(label, UI_DOCK_ITEM_W, 16);
    /* 中文必须用 CJK 字库（ui_fonts.small = dsh_pet_font_14）；
     * ui_fonts.tiny 是 montserrat_10，只有 ASCII，中文会渲染成方框。 */
    lv_obj_set_style_text_font(label, ui_fonts.small, 0);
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
    lv_label_set_text(title, "互动");

    lv_obj_t *count = lv_label_create(s_sheet);
    lv_obj_remove_style_all(count);
    lv_obj_set_pos(count, UI_DOCK_W - 16 - DOCK_COUNT_W, DOCK_TITLE_Y);
    lv_obj_set_size(count, DOCK_COUNT_W, 16);
    lv_obj_set_style_text_font(count, ui_fonts.small, 0);
    lv_obj_set_style_text_color(count, lv_color_hex(UI_COLOR_INK_FAINT), 0);
    lv_obj_set_style_text_letter_space(count, 1, 0);
    lv_obj_set_style_text_align(count, LV_TEXT_ALIGN_RIGHT, 0);
    lv_label_set_text(count, "点一下");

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
