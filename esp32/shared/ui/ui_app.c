/**
 * @file ui_app.c
 * @brief LVGL 初始化 / display & indev 注册 / flush 路径 / 基础手势 / 对外 API。
 *
 * 这个文件是「模拟器与真机共用同一条渲染路径」的关键：
 *   LVGL 渲染 → flush_cb → dsh_hal_display_flush() → 平台（SDL 纹理 / SPI DMA）
 * 所以模拟器里看到的局部刷新行为、缓冲几何、颜色格式，与真机一致；
 * 唯一被替换的是 hal_* 的实现。
 */

#include "ui/ui_app.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "hal/hal.h"
#include "lvgl.h"
#include "ui/ui_bar.h"
#include "ui/ui_bubble.h"
#include "ui/ui_dock.h"
#include "ui/ui_layout.h"
#include "ui/ui_settings.h"
#include "ui/ui_stage.h"
#include "ui/ui_theme.h"

/*────────────────────────────────────────────────────────────────────────────
 * 绘制缓冲
 *
 * 与真机相同的几何：两块 320x24 的 RGB565 局部缓冲（各 15,360 B，共 30 KB），
 * PARTIAL 模式。保持同一套缓冲几何，版面/刷新类 bug 在 PC 上就会暴露，
 * 而不是等到上板才发现（真机满屏一帧 153,600 B，40MHz SPI 约 31ms，必须局部刷新）。
 *──────────────────────────────────────────────────────────────────────────*/

#define UI_DRAW_BUF_LINES 24
#define UI_DRAW_BUF_BYTES (HAL_DISPLAY_WIDTH * UI_DRAW_BUF_LINES * (int)sizeof(uint16_t))

LV_ATTRIBUTE_MEM_ALIGN static uint16_t s_draw_buf1[HAL_DISPLAY_WIDTH * UI_DRAW_BUF_LINES];
LV_ATTRIBUTE_MEM_ALIGN static uint16_t s_draw_buf2[HAL_DISPLAY_WIDTH * UI_DRAW_BUF_LINES];

/*────────────────────────────────────────────────────────────────────────────
 * 基础手势参数
 *──────────────────────────────────────────────────────────────────────────*/

#define SWIPE_BOTTOM_BAND 64  /**< 起手点必须落在屏幕底部这么多像素内 */
#define SWIPE_OPEN_DY (-28)   /**< 上滑至少 28px 才展开 Dock */
#define SWIPE_CLOSE_DY 24     /**< 下滑至少 24px 才收起 Dock */
#define SWIPE_MAX_DX 80       /**< 允许的横向漂移上限（避免斜划误触） */

/*────────────────────────────────────────────────────────────────────────────
 * 内部状态
 *──────────────────────────────────────────────────────────────────────────*/

static lv_display_t *s_disp;
static lv_indev_t *s_indev;
static lv_obj_t *s_screen;
static ui_app_cbs_t s_cbs;
static bool s_inited;
static lv_obj_t *s_fps_label;
static bool s_fps_enabled;
static uint32_t s_fps_window_start_ms;
static uint32_t s_fps_refresh_count;
static uint32_t s_fps_displayed = UINT32_MAX;

/* 手势状态 */
static bool s_pointer_prev;
static int16_t s_press_x;
static int16_t s_press_y;
static int8_t s_pending_dock; /**< 1 = 待展开，-1 = 待收起，由 ui_app_tick 消费 */
static bool s_pending_menu;   /**< 1 = 菜单入口被请求（设置页/上层接管），由 tick 消费 */

/* 触摸光标（bring-up 诊断用；默认关闭，产量固件里不创建任何对象） */
static bool s_cursor_enabled;
static lv_obj_t *s_cursor;
static lv_obj_t *s_cursor_label;

/*────────────────────────────────────────────────────────────────────────────
 * 日志转发：LVGL 的日志走 HAL，PC 与真机格式一致
 *──────────────────────────────────────────────────────────────────────────*/

static void lv_log_forward_cb(lv_log_level_t level, const char *buf)
{
    char line[192];
    size_t len = 0;
    if (buf == NULL) {
        return;
    }
    len = strlen(buf);
    while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r')) {
        len--;
    }
    if (len >= sizeof(line)) {
        len = sizeof(line) - 1;
    }
    memcpy(line, buf, len);
    line[len] = '\0';

    dsh_hal_log_level_t hal_level = (level <= LV_LOG_LEVEL_ERROR) ? (dsh_hal_log_level_t)level : DSH_HAL_LOG_INFO;
    dsh_hal_log(hal_level, "lvgl", "%s", line);
}

/*────────────────────────────────────────────────────────────────────────────
 * display：LVGL → HAL
 *──────────────────────────────────────────────────────────────────────────*/

static void display_flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    dsh_hal_rect_t rect;
    rect.x = (int16_t)area->x1;
    rect.y = (int16_t)area->y1;
    rect.w = (int16_t)(area->x2 - area->x1 + 1);
    rect.h = (int16_t)(area->y2 - area->y1 + 1);

    /* RGB565：LVGL 的 px_map 就是本机字节序的 uint16_t 数组，行距 = w。 */
    dsh_hal_display_flush(&rect, (const uint16_t *)px_map);

    if (s_fps_enabled && lv_display_flush_is_last(disp)) {
        s_fps_refresh_count++;
    }

    /* 同步 flush：HAL 返回即数据已提交，LVGL 可以继续用这块缓冲。 */
    lv_display_flush_ready(disp);
}

/*────────────────────────────────────────────────────────────────────────────
 * indev：HAL 指针 + 共享层滑动手势
 *──────────────────────────────────────────────────────────────────────────*/

static void handle_swipe_release(int16_t x, int16_t y)
{
    const int32_t dx = (int32_t)x - (int32_t)s_press_x;
    const int32_t dy = (int32_t)y - (int32_t)s_press_y;
    const int32_t adx = (dx < 0) ? -dx : dx;

    /* 从「按住说话」上起手不算 swipe（那是长按说话，松手时可能略微上移）。 */
    if (ui_bar_ptt_contains(s_press_x, s_press_y)) {
        return;
    }
    /* 设置页打开时不响应全屏手势：页面内部要能自由上下滚动。 */
    if (ui_settings_visible()) {
        return;
    }

    if (!ui_dock_visible()) {
        if (s_press_y >= HAL_DISPLAY_HEIGHT - SWIPE_BOTTOM_BAND && dy <= SWIPE_OPEN_DY &&
            adx <= SWIPE_MAX_DX) {
            dsh_hal_log(DSH_HAL_LOG_DEBUG, "ui", "swipe up detected (dy=%d) -> menu", (int)dy);
            /* 有 on_open_menu 就交给上层（设置页），否则保持旧行为弹 Dock。 */
            if (s_cbs.on_open_menu != NULL) {
                s_pending_menu = true;
            } else {
                s_pending_dock = 1;
            }
        }
    } else if (dy >= SWIPE_CLOSE_DY && adx <= SWIPE_MAX_DX * 2) {
        dsh_hal_log(DSH_HAL_LOG_DEBUG, "ui", "swipe down detected (dy=%d) -> close dock", (int)dy);
        s_pending_dock = -1;
    }
}

static void debug_cursor_update(int32_t x, int32_t y, bool pressed)
{
    if (!s_cursor_enabled) {
        return;
    }
    if (s_cursor == NULL) {
        /* 触摸光标：bring-up 时用来看"手指在哪、映射到了哪"。
         * 不用图（ui_img），纯 lv_obj 画个圆圈 + 坐标文字，零资源依赖。 */
        s_cursor = lv_obj_create(lv_screen_active());
        lv_obj_remove_style_all(s_cursor);
        lv_obj_set_size(s_cursor, 22, 22);
        lv_obj_set_style_radius(s_cursor, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_opa(s_cursor, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(s_cursor, 2, 0);
        lv_obj_clear_flag(s_cursor, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

        s_cursor_label = lv_label_create(lv_screen_active());
        lv_obj_set_style_text_font(s_cursor_label, &lv_font_montserrat_10, 0);
        lv_obj_set_style_text_color(s_cursor_label, lv_color_hex(0xFFE066), 0);
        lv_obj_set_style_bg_opa(s_cursor_label, LV_OPA_50, 0);
        lv_obj_set_style_bg_color(s_cursor_label, lv_color_hex(0x101820), 0);
        lv_obj_set_style_pad_all(s_cursor_label, 2, 0);
        lv_obj_set_style_radius(s_cursor_label, 3, 0);
        lv_obj_clear_flag(s_cursor_label, LV_OBJ_FLAG_CLICKABLE);
    }

    /* 亮绿=按下、暗黄=抬起，颜色本身就是"事件有没有到"的证据 */
    lv_obj_set_style_border_color(s_cursor,
                                  pressed ? lv_color_hex(0x3DFF9E) : lv_color_hex(0xFFE066), 0);
    lv_obj_set_pos(s_cursor, x - 11, y - 11);

    /* 坐标文字放在光标右下，贴边时自动翻到左侧，避免被裁掉 */
    const int32_t lx = (x > HAL_DISPLAY_WIDTH - 60) ? (x - 58) : (x + 14);
    const int32_t ly = (y > HAL_DISPLAY_HEIGHT - 20) ? (y - 22) : (y + 12);
    lv_label_set_text_fmt(s_cursor_label, "%d,%d", (int)x, (int)y);
    lv_obj_set_pos(s_cursor_label, lx, ly);

    lv_obj_move_foreground(s_cursor);
    lv_obj_move_foreground(s_cursor_label);
}

static void pointer_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    dsh_hal_pointer_t p;
    const bool available = dsh_hal_pointer_read(&p);

    if (!available) {
        data->point.x = 0;
        data->point.y = 0;
        data->state = LV_INDEV_STATE_RELEASED;
        return;
    }

    data->point.x = p.x;
    data->point.y = p.y;
    data->state = p.pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;

    debug_cursor_update(p.x, p.y, p.pressed);

    if (p.pressed && !s_pointer_prev) {
        s_press_x = p.x;
        s_press_y = p.y;
    } else if (!p.pressed && s_pointer_prev) {
        handle_swipe_release(p.x, p.y);
    }
    s_pointer_prev = p.pressed;
}

/*────────────────────────────────────────────────────────────────────────────
 * 应用层回调桥接
 *──────────────────────────────────────────────────────────────────────────*/

static void bar_on_ptt_press(void *user)
{
    (void)user;
    if (s_cbs.on_ptt_press != NULL) {
        s_cbs.on_ptt_press(s_cbs.user);
    }
}

static void bar_on_ptt_release(void *user)
{
    (void)user;
    if (s_cbs.on_ptt_release != NULL) {
        s_cbs.on_ptt_release(s_cbs.user);
    }
}

static void bar_on_menu_tap(void *user)
{
    (void)user;
    bool handled = false;
    if (s_cbs.on_open_menu != NULL) {
        handled = s_cbs.on_open_menu(s_cbs.user);
    }
    if (!handled) {
        ui_dock_show(); /* 旧行为：Dock 由 UI 打开 */
    }
    if (s_cbs.on_menu_tap != NULL) {
        s_cbs.on_menu_tap(s_cbs.user);
    }
}

static void dock_on_item(int index, void *user)
{
    (void)user;
    ui_dock_hide(); /* 选中后收起是 UI 的既定行为 */
    if (s_cbs.on_dock_item != NULL) {
        s_cbs.on_dock_item(index, s_cbs.user);
    }
}

static void stage_on_pet_tap(void *user)
{
    (void)user;
    if (s_cbs.on_pet_tap != NULL) {
        s_cbs.on_pet_tap(s_cbs.user);
    }
}

/** 舞台的提示回调：静音/音量变化时用气泡反馈（比只改 10px 图标直观得多）。 */
static void stage_on_notice(const char *text, void *user)
{
    (void)user;
    ui_set_bubble_text(text);
}

/*────────────────────────────────────────────────────────────────────────────
 * 公共 API
 *──────────────────────────────────────────────────────────────────────────*/

int ui_app_init(void)
{
    if (s_inited) {
        return 0;
    }

    lv_init();
    lv_tick_set_cb(dsh_hal_ticks_ms);
    lv_delay_set_cb(dsh_hal_delay_ms);
    lv_log_register_print_cb(lv_log_forward_cb);

    s_disp = lv_display_create(HAL_DISPLAY_WIDTH, HAL_DISPLAY_HEIGHT);
    if (s_disp == NULL) {
        dsh_hal_log(DSH_HAL_LOG_ERROR, "ui", "lv_display_create() failed");
        return -1;
    }
    lv_display_set_color_format(s_disp, LV_COLOR_FORMAT_RGB565);
    lv_display_set_buffers(s_disp, s_draw_buf1, s_draw_buf2, (uint32_t)UI_DRAW_BUF_BYTES,
                           LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(s_disp, display_flush_cb);
    lv_display_set_default(s_disp);

    s_indev = lv_indev_create();
    if (s_indev == NULL) {
        dsh_hal_log(DSH_HAL_LOG_ERROR, "ui", "lv_indev_create() failed");
        return -1;
    }
    lv_indev_set_type(s_indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(s_indev, pointer_read_cb);
    lv_indev_set_display(s_indev, s_disp);

    ui_theme_init();

    s_screen = lv_display_get_screen_active(s_disp);
    if (s_screen == NULL) {
        dsh_hal_log(DSH_HAL_LOG_ERROR, "ui", "no active screen");
        return -1;
    }
    lv_obj_remove_style_all(s_screen);
    lv_obj_add_style(s_screen, ui_style(UI_STYLE_SCREEN), 0);
    lv_obj_remove_flag(s_screen, LV_OBJ_FLAG_SCROLLABLE);

    /* 创建顺序 = 叠放顺序：气泡 → 舞台 → 底盘 → Dock（Dock 最上层）。 */
    ui_bubble_create(s_screen);
    ui_stage_create(s_screen, stage_on_pet_tap, NULL);
    ui_stage_set_notice_cb(stage_on_notice, NULL);
    s_fps_label = lv_label_create(s_screen);
    lv_obj_remove_style_all(s_fps_label);
    lv_obj_set_pos(s_fps_label, 80, UI_STAGE_Y + 5);
    lv_obj_set_style_text_font(s_fps_label, ui_fonts.tiny, 0);
    lv_obj_set_style_text_color(s_fps_label, lv_color_hex(UI_COLOR_INK_FAINT), 0);
    lv_obj_set_style_bg_opa(s_fps_label, LV_OPA_TRANSP, 0);
    lv_obj_clear_flag(s_fps_label, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_label_set_text(s_fps_label, "FPS --");
    if (!s_fps_enabled) {
        lv_obj_add_flag(s_fps_label, LV_OBJ_FLAG_HIDDEN);
    }
    s_fps_window_start_ms = dsh_hal_ticks_ms();
    {
        ui_bar_cbs_t bar_cbs = {
            .on_ptt_press = bar_on_ptt_press,
            .on_ptt_release = bar_on_ptt_release,
            .on_menu_tap = bar_on_menu_tap,
        };
        ui_bar_create(s_screen, &bar_cbs, NULL);
    }
    ui_dock_create(s_screen, dock_on_item, NULL);
    /* 设置页最后创建 → 天然在 Dock 之上；默认隐藏。 */
    ui_settings_create(s_screen);

    s_inited = true;
    dsh_hal_log(DSH_HAL_LOG_INFO, "ui", "LVGL %d.%d.%d ready: %dx%d RGB565, 2x %d-line partial buffers",
            LVGL_VERSION_MAJOR, LVGL_VERSION_MINOR, LVGL_VERSION_PATCH, HAL_DISPLAY_WIDTH,
            HAL_DISPLAY_HEIGHT, UI_DRAW_BUF_LINES);
    return 0;
}

void ui_app_set_callbacks(const ui_app_cbs_t *cbs)
{
    if (cbs == NULL) {
        memset(&s_cbs, 0, sizeof(s_cbs));
        return;
    }
    s_cbs = *cbs;
}

void ui_app_tick(void)
{
    if (!s_inited) {
        return;
    }
    if (s_pending_menu) {
        s_pending_menu = false;
        if (s_cbs.on_open_menu != NULL) {
            (void)s_cbs.on_open_menu(s_cbs.user);
        }
    }
    if (s_pending_dock > 0) {
        s_pending_dock = 0;
        ui_dock_show();
    } else if (s_pending_dock < 0) {
        s_pending_dock = 0;
        ui_dock_hide();
    }
    (void)lv_timer_handler();

    if (s_fps_enabled && s_fps_label != NULL) {
        const uint32_t now = dsh_hal_ticks_ms();
        const uint32_t elapsed = now - s_fps_window_start_ms;
        if (elapsed >= 1000U) {
            const uint32_t fps = (s_fps_refresh_count * 1000U + elapsed / 2U) / elapsed;
            s_fps_refresh_count = 0;
            s_fps_window_start_ms = now;
            if (fps != s_fps_displayed) {
                s_fps_displayed = fps;
                lv_label_set_text_fmt(s_fps_label, "FPS %lu", (unsigned long)fps);
            }
        }
    }
}

void ui_app_set_fps_enabled(bool enabled)
{
    if (s_fps_enabled == enabled && s_fps_label != NULL) {
        return;
    }
    s_fps_enabled = enabled;
    s_fps_refresh_count = 0;
    s_fps_window_start_ms = dsh_hal_ticks_ms();
    s_fps_displayed = UINT32_MAX;
    if (s_fps_label != NULL) {
        if (enabled) {
            lv_label_set_text(s_fps_label, "FPS --");
            lv_obj_remove_flag(s_fps_label, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_fps_label, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

void ui_app_render_now(void)
{
    if (!s_inited || s_disp == NULL || s_screen == NULL) {
        return;
    }
    lv_obj_invalidate(s_screen);
    lv_refr_now(s_disp);
}

/*────────────────────────────────────────────────────────────────────────────
 * 状态驱动 API
 *──────────────────────────────────────────────────────────────────────────*/

void ui_set_bubble_text(const char *utf8)
{
    if (!s_inited) {
        return;
    }
    ui_bubble_set_text(utf8);
}

void ui_clear_bubble(void)
{
    if (!s_inited) {
        return;
    }
    ui_bubble_clear();
}

ui_mood_t ui_get_mood(void) { return ui_stage_get_mood(); }

void ui_set_mood(ui_mood_t mood)
{
    if (!s_inited) {
        return;
    }
    ui_stage_set_mood(mood);
}

void ui_set_status_ring(int32_t permille)
{
    if (!s_inited) {
        return;
    }
    ui_stage_set_ring(permille);
}

void ui_set_pet_frame_ex(const lv_image_dsc_t *dsc, int16_t anchor_x, int16_t anchor_y)
{
    if (!s_inited) {
        return;
    }
    ui_stage_set_pet_frame(dsc, anchor_x, anchor_y);
}

void ui_set_pet_frame(const lv_image_dsc_t *dsc)
{
    if (!s_inited) {
        return;
    }
    ui_stage_set_pet_frame(dsc, INT16_MIN, INT16_MIN);
}

void ui_dock_open(void)
{
    if (!s_inited) {
        return;
    }
    ui_dock_show();
}

void ui_dock_close(void)
{
    if (!s_inited) {
        return;
    }
    ui_dock_hide();
}

bool ui_dock_is_open(void)
{
    if (!s_inited) {
        return false;
    }
    return ui_dock_visible();
}

void ui_set_ptt_pressed(bool pressed)
{
    if (!s_inited) {
        return;
    }
    ui_bar_set_ptt_pressed(pressed);
}

void ui_debug_set_touch_cursor(bool on)
{
    s_cursor_enabled = on;
    if (!on && s_cursor != NULL) {
        lv_obj_delete(s_cursor);
        s_cursor = NULL;
        lv_obj_delete(s_cursor_label);
        s_cursor_label = NULL;
    }
    dsh_hal_log(DSH_HAL_LOG_INFO, "ui", "touch cursor: %s", on ? "on" : "off");
}
