/**
 * @file ui_stage.c
 * @brief 舞台：宠物占位块 + 状态环 + 情绪状态点。
 *
 * 美术替换点非常明确：
 *   - 现在 `s_pet` 是一个渐变圆角块 + 两只眼睛 + 一条嘴线，纯粹用来占位和验证
 *     圆形状态环的包围关系；
 *   - 将来换成 `lv_image`（RGB565A8，见 esp32/docs/frame-format.md §3）时，
 *     只替换 pet 对象内部，环、阴影、状态点的几何不用动。
 */

#include "ui/ui_stage.h"

#include "hal/hal.h"
#include "ui/ui_layout.h"
#include "ui/ui_theme.h"

/* 舞台内部几何（相对舞台左上角；舞台起点 y = UI_STAGE_Y） */
#define RING_SIZE 116
#define RING_X ((HAL_DISPLAY_WIDTH - RING_SIZE) / 2) /* 102 */
#define RING_Y 22
#define PET_W 88
#define PET_H 92
#define PET_X ((HAL_DISPLAY_WIDTH - PET_W) / 2) /* 116 */
#define PET_Y 36
#define PET_FEATURE_COLOR 0x9A90AC /**< 占位五官：比身体亮一档才看得见 */
#define SHADOW_W 132
#define SHADOW_H 10
#define SHADOW_X ((HAL_DISPLAY_WIDTH - SHADOW_W) / 2) /* 94 */
#define SHADOW_Y 126

/* **锚点地面**：源画布参考点（水平中心 / 底边）在屏幕上钉住的位置。
 * 所有本地动画的精灵都按这个点摆放 → 角色位置恒定，不再"随机偏移"。
 * 偏移 +17 是让角色脚底落在阴影带上（源画布底边比脚底低约 26px×k）。 */
#define PET_GROUND_X (HAL_DISPLAY_WIDTH / 2)
#define PET_GROUND_Y (SHADOW_Y + 17)
#define MOOD_DOT_X 12
#define MOOD_DOT_Y 10
#define MOOD_DOT_SIZE 7
#define MOOD_LABEL_X 24
#define MOOD_LABEL_Y 5
#define RING_ARC_WIDTH 4

static lv_obj_t *s_stage;
static lv_obj_t *s_ring;
static lv_obj_t *s_pet;      /**< 占位块（真帧到达后隐藏） */
static lv_obj_t *s_pet_img; /**< 真帧图层（lv_image） */
static lv_obj_t *s_hit;     /**< 舞台触摸命中层（透明，仅收事件） */
static bool s_scale_busy;   /**< 触摸缩放动画进行中（防止换帧兜底打架） */
static lv_obj_t *s_mood_dot;
static lv_obj_t *s_mood_label;
static void (*s_on_pet_tap)(void *user);
static void *s_user;

/** 情绪 → 状态点/环的颜色（低饱和，保持摆件气质）。 */
static uint32_t mood_color(ui_mood_t mood)
{
    switch (mood) {
    case UI_MOOD_HAPPY:
        return UI_COLOR_ACCENT_WARM;
    case UI_MOOD_THINKING:
        return 0x7FD1C8; /* 淡青：思考 */
    case UI_MOOD_WORKING:
        return 0xA88BFF; /* 淡紫：忙碌 */
    case UI_MOOD_SLEEPING:
        return 0x5E5870; /* 灰紫：睡着，几乎不发光 */
    case UI_MOOD_IDLE:
    default:
        return UI_COLOR_ACCENT;
    }
}

const char *ui_mood_name(ui_mood_t mood)
{
    switch (mood) {
    case UI_MOOD_HAPPY:
        return "HAPPY";
    case UI_MOOD_THINKING:
        return "THINKING";
    case UI_MOOD_WORKING:
        return "WORKING";
    case UI_MOOD_SLEEPING:
        return "SLEEPING";
    case UI_MOOD_IDLE:
    default:
        return "IDLE";
    }
}

/* ── 摸头手感 ────────────────────────────────────────────────────────────────
 * 【为什么需要一个独立命中层】
 * 真动画上来后，占位宠物会被隐藏（它才是原来挂着 CLICKED 回调的对象），而真帧用的
 * lv_image 是不可点的 —— 于是**点宠物毫无反应**，只有菜单能点。这类 bug 在模拟器上
 * 也能复现，但很容易被"触摸是好的（菜单能开）"误导。
 *
 * 修法：在舞台最上层放一个透明、可点的命中层，覆盖整个舞台；它只负责收触摸，
 * 视觉完全透明。z 序在 dock 之下（dock 后创建），所以不会抢菜单/按钮的点击。
 *
 * 【手感】网络往返要 100~500 ms，等 DSH 回来再动就"没反应"。所以：
 *   - 按下立刻把宠物缩小一点（240/256），抬起弹回 —— 手指有即时反馈；
 *   - 单击再叠一个快速回弹（256→214→256，约 180 ms），像被戳了一下；
 *   - 同时本地立刻播一个"点击回应"动画（不等待网络），DSH 的正式回应随后覆盖。
 * 这三层是"手感"的关键：**任何操作都必须在一帧内给出可见反馈**。
 * ─────────────────────────────────────────────────────────────────────────── */

/** 只缩放真帧图层（占位块不参与：它是个容器，缩放会露边）。 */
static void anim_pet_scale_cb(void *var, int32_t v)
{
    lv_image_set_scale((lv_obj_t *)var, (uint16_t)v);
}

/** 缩放动画收尾：标记空闲，并按最终值兜底（释放后一定是 256）。 */
static void scale_anim_ready_cb(lv_anim_t *a)
{
    (void)a;
    s_scale_busy = false;
    if (s_pet_img != NULL) {
        lv_image_set_scale(s_pet_img, 256);
    }
}

static void pet_set_scale(uint16_t scale, uint32_t dur_ms)
{
    if (s_pet_img == NULL || lv_obj_has_flag(s_pet_img, LV_OBJ_FLAG_HIDDEN)) {
        return;
    }
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_pet_img);
    lv_anim_set_values(&a, lv_image_get_scale(s_pet_img), scale);
    lv_anim_set_duration(&a, dur_ms);
    lv_anim_set_exec_cb(&a, anim_pet_scale_cb);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_user_data(&a, NULL);
    s_scale_busy = true;
    lv_anim_set_ready_cb(&a, scale_anim_ready_cb);
    lv_anim_start(&a);
}

static void pet_hit_pressed_cb(lv_event_t *e)
{
    (void)e;
    /* 按下立刻"嘎"一声 —— 触摸反馈的第一层是听觉，越早越好（不等 LVGL 重绘）。 */
    dsh_hal_audio_play(DSH_HAL_SOUND_PRESS);
    (void)e;
    pet_set_scale(240, 70);
}

static void pet_hit_released_cb(lv_event_t *e)
{
    (void)e;
    /* 松手给"收尾"音：按下/松手两个听觉事件分开，手感比单声"啪"更实。 */
    dsh_hal_audio_play(DSH_HAL_SOUND_RELEASE);
    (void)e;
    pet_set_scale(256, 90);
}

static void pet_hit_clicked_cb(lv_event_t *e)
{
    (void)e;
    /* 被戳一下的快速回弹 */
    if (s_pet_img != NULL && !lv_obj_has_flag(s_pet_img, LV_OBJ_FLAG_HIDDEN)) {
        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, s_pet_img);
        lv_anim_set_values(&a, 256, 214);
        lv_anim_set_duration(&a, 70);
        lv_anim_set_playback_duration(&a, 120);
        lv_anim_set_playback_delay(&a, 30);
        lv_anim_set_exec_cb(&a, anim_pet_scale_cb);
        lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
        s_scale_busy = true;
        lv_anim_set_ready_cb(&a, scale_anim_ready_cb);
        lv_anim_start(&a);
    }
    if (s_on_pet_tap != NULL) {
        s_on_pet_tap(s_user);
    }
}

static lv_obj_t *create_ring(lv_obj_t *parent)
{
    lv_obj_t *ring = lv_arc_create(parent);
    lv_obj_set_size(ring, RING_SIZE, RING_SIZE);
    lv_obj_set_pos(ring, RING_X, RING_Y);
    /* 只保留弧线本身：去掉默认的旋钮与背景块。 */
    lv_obj_remove_style(ring, NULL, LV_PART_KNOB);
    lv_obj_set_style_pad_all(ring, 0, LV_PART_KNOB);
    lv_obj_set_style_bg_opa(ring, 0, 0);
    lv_obj_set_style_border_width(ring, 0, 0);
    lv_obj_remove_flag(ring, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    /* 底部留 90° 缺口（135° → 405°），像一块仪表环。 */
    lv_arc_set_bg_angles(ring, 135, 405);
    lv_arc_set_range(ring, 0, 1000);
    lv_arc_set_value(ring, 720);
    lv_obj_set_style_arc_width(ring, RING_ARC_WIDTH, LV_PART_MAIN);
    lv_obj_set_style_arc_color(ring, lv_color_hex(UI_COLOR_ARC_TRACK), LV_PART_MAIN);
    lv_obj_set_style_arc_width(ring, RING_ARC_WIDTH, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(ring, lv_color_hex(UI_COLOR_ACCENT), LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(ring, true, LV_PART_MAIN);
    lv_obj_set_style_arc_rounded(ring, true, LV_PART_INDICATOR);
    return ring;
}

static lv_obj_t *create_pet(lv_obj_t *parent)
{
    lv_obj_t *pet = lv_obj_create(parent);
    lv_obj_remove_style_all(pet);
    lv_obj_set_pos(pet, PET_X, PET_Y);
    lv_obj_set_size(pet, PET_W, PET_H);
    lv_obj_set_style_bg_color(pet, lv_color_hex(UI_COLOR_PET_TOP), 0);
    lv_obj_set_style_bg_grad_color(pet, lv_color_hex(UI_COLOR_PET_BOTTOM), 0);
    lv_obj_set_style_bg_grad_dir(pet, LV_GRAD_DIR_VER, 0);
    lv_obj_set_style_bg_opa(pet, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(pet, 34, 0);
    lv_obj_set_style_border_width(pet, 1, 0);
    lv_obj_set_style_border_color(pet, lv_color_hex(UI_COLOR_LINE), 0);
    lv_obj_set_style_border_opa(pet, 120, 0);
    lv_obj_set_style_shadow_width(pet, 22, 0);
    lv_obj_set_style_shadow_color(pet, lv_color_hex(0x000000), 0);
    lv_obj_set_style_shadow_opa(pet, 90, 0);
    lv_obj_set_style_shadow_offset_y(pet, 8, 0);
    lv_obj_set_style_pad_all(pet, 0, 0);
    /* 点击统一交给舞台最上层的透明命中层（见 pet_hit_*_cb）：
     * 占位块会被真帧替换并隐藏，不能让它成为唯一的可点对象。 */
    lv_obj_remove_flag(pet, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    /* 占位五官：两个圆点眼睛 + 一条嘴线。真美术进来后整块替换。 */
    static const int16_t eye_x[2] = {26, 54};
    for (int i = 0; i < 2; i++) {
        lv_obj_t *eye = lv_obj_create(pet);
        lv_obj_remove_style_all(eye);
        lv_obj_set_pos(eye, eye_x[i], 32);
        lv_obj_set_size(eye, 8, 8);
        lv_obj_set_style_bg_color(eye, lv_color_hex(PET_FEATURE_COLOR), 0);
        lv_obj_set_style_bg_opa(eye, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(eye, LV_RADIUS_CIRCLE, 0);
        lv_obj_remove_flag(eye, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    }

    lv_obj_t *mouth = lv_obj_create(pet);
    lv_obj_remove_style_all(mouth);
    lv_obj_set_pos(mouth, (PET_W - 12) / 2, 50);
    lv_obj_set_size(mouth, 12, 3);
    lv_obj_set_style_bg_color(mouth, lv_color_hex(PET_FEATURE_COLOR), 0);
    lv_obj_set_style_bg_opa(mouth, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(mouth, 2, 0);
    lv_obj_remove_flag(mouth, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    /* 待机呼吸：上下 3px、1.8s 一个来回。真动画接入后删掉这条。 */
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, pet);
    lv_anim_set_values(&a, PET_Y, PET_Y + 3);
    lv_anim_set_duration(&a, 1800);
    lv_anim_set_playback_duration(&a, 1800);
    lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
    lv_anim_set_exec_cb(&a, (lv_anim_exec_xcb_t)lv_obj_set_y);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_in_out);
    lv_anim_start(&a);

    return pet;
}

void ui_stage_create(lv_obj_t *parent, void (*on_pet_tap)(void *user), void *user)
{
    if (s_stage != NULL || parent == NULL) {
        return;
    }
    s_on_pet_tap = on_pet_tap;
    s_user = user;

    s_stage = lv_obj_create(parent);
    lv_obj_remove_style_all(s_stage);
    lv_obj_set_pos(s_stage, 0, UI_STAGE_Y);
    lv_obj_set_size(s_stage, HAL_DISPLAY_WIDTH, UI_STAGE_H);
    lv_obj_set_style_bg_opa(s_stage, 0, 0);
    lv_obj_set_style_border_width(s_stage, 0, 0);
    lv_obj_set_style_pad_all(s_stage, 0, 0);
    lv_obj_remove_flag(s_stage, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    /* 允许子对象溢出到舞台外：跳跃/高举类动画的精灵会高出舞台顶部，
     * 硬裁会把头顶切掉。溢出只覆盖到气泡下方的空白区，不影响布局。 */
    lv_obj_add_flag(s_stage, LV_OBJ_FLAG_OVERFLOW_VISIBLE);

    s_ring = create_ring(s_stage);

    lv_obj_t *shadow = lv_obj_create(s_stage);
    lv_obj_remove_style_all(shadow);
    lv_obj_set_pos(shadow, SHADOW_X, SHADOW_Y);
    lv_obj_set_size(shadow, SHADOW_W, SHADOW_H);
    lv_obj_set_style_bg_color(shadow, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(shadow, 110, 0);
    lv_obj_set_style_radius(shadow, SHADOW_H / 2, 0);
    lv_obj_remove_flag(shadow, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    /* 真帧图层：先建好但隐藏，第一帧到达时才显示、并隐藏下面的占位块。
     * 建在这里（而不是首帧时创建）是为了固定 z 序：真帧要在状态环之上、阴影之上。 */
    s_pet_img = lv_image_create(s_stage);
    lv_obj_remove_style_all(s_pet_img);
    lv_obj_add_flag(s_pet_img, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(s_pet_img, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    s_pet = create_pet(s_stage);

    s_mood_dot = lv_obj_create(s_stage);
    lv_obj_remove_style_all(s_mood_dot);
    lv_obj_add_style(s_mood_dot, ui_style(UI_STYLE_MOOD_DOT), 0);
    lv_obj_set_pos(s_mood_dot, MOOD_DOT_X, MOOD_DOT_Y);
    lv_obj_set_size(s_mood_dot, MOOD_DOT_SIZE, MOOD_DOT_SIZE);
    lv_obj_remove_flag(s_mood_dot, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    s_mood_label = lv_label_create(s_stage);
    lv_obj_remove_style_all(s_mood_label);
    lv_obj_set_pos(s_mood_label, MOOD_LABEL_X, MOOD_LABEL_Y);
    lv_obj_set_style_text_font(s_mood_label, ui_fonts.tiny, 0);
    lv_obj_set_style_text_color(s_mood_label, lv_color_hex(UI_COLOR_INK_FAINT), 0);
    lv_obj_set_style_text_letter_space(s_mood_label, 2, 0);
    lv_label_set_text(s_mood_label, ui_mood_name(UI_MOOD_IDLE));

    /* 触摸命中层：透明、可点，覆盖整个舞台。放在最后创建 → z 序最高，
     * 但 dock 是之后创建的兄弟对象，仍然在它之上，不会抢按钮。 */
    s_hit = lv_obj_create(s_stage);
    lv_obj_remove_style_all(s_hit);
    lv_obj_set_pos(s_hit, 0, 0);
    lv_obj_set_size(s_hit, HAL_DISPLAY_WIDTH, UI_STAGE_H);
    lv_obj_set_style_bg_opa(s_hit, 0, 0);
    lv_obj_set_style_border_width(s_hit, 0, 0);
    lv_obj_remove_flag(s_hit, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_hit, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_hit, pet_hit_pressed_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_hit, pet_hit_released_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(s_hit, pet_hit_released_cb, LV_EVENT_PRESS_LOST, NULL);
    lv_obj_add_event_cb(s_hit, pet_hit_clicked_cb, LV_EVENT_CLICKED, NULL);

    ui_stage_set_mood(UI_MOOD_IDLE);
}

void ui_stage_set_mood(ui_mood_t mood)
{
    if (mood < 0 || mood >= UI_MOOD_COUNT) {
        mood = UI_MOOD_IDLE;
    }
    if (s_mood_dot != NULL) {
        lv_obj_set_style_bg_color(s_mood_dot, lv_color_hex(mood_color(mood)), 0);
        lv_obj_set_style_shadow_width(s_mood_dot, 8, 0);
        lv_obj_set_style_shadow_color(s_mood_dot, lv_color_hex(mood_color(mood)), 0);
        lv_obj_set_style_shadow_opa(s_mood_dot, 120, 0);
    }
    if (s_ring != NULL) {
        lv_obj_set_style_arc_color(s_ring, lv_color_hex(mood_color(mood)), LV_PART_INDICATOR);
    }
    if (s_mood_label != NULL) {
        lv_label_set_text(s_mood_label, ui_mood_name(mood));
    }
}

void ui_stage_set_ring(int32_t permille)
{
    if (s_ring == NULL) {
        return;
    }
    if (permille < 0) {
        permille = 0;
    }
    if (permille > 1000) {
        permille = 1000;
    }
    lv_arc_set_value(s_ring, permille);
}

void ui_stage_set_pet_frame(const lv_image_dsc_t *dsc, int16_t anchor_x, int16_t anchor_y)
{
    if (s_pet_img == NULL || dsc == NULL || dsc->header.w == 0 || dsc->header.h == 0) {
        return;
    }
    const int32_t w = (int32_t)dsc->header.w;

    int32_t x;
    int32_t y;
    if (anchor_x != INT16_MIN && anchor_y != INT16_MIN) {
        /* **锚点定位**（本地动画）：把"源画布上的固定参考点"钉在屏幕固定位置，
         * 于是所有动画不论裁切框多大，角色都站在同一处、大小一致。
         * 之前一律按画布居中/贴底摆放，宽特效动画会让角色看起来忽大忽小、忽左忽右。 */
        x = PET_GROUND_X - (int32_t)anchor_x;
        y = PET_GROUND_Y - (int32_t)anchor_y;
    } else {
        /* 无锚点（推流帧）：退化为画布居中 + 底部贴阴影，保持 M3 的老行为。 */
        x = (HAL_DISPLAY_WIDTH - w) / 2;
        y = SHADOW_Y - (int32_t)dsc->header.h + 4;
        if (y < 0) {
            y = 0;
        }
    }

    lv_image_set_src(s_pet_img, dsc);
    lv_obj_set_pos(s_pet_img, x, y);
    /* 防御：触摸反馈的缩放动画万一被打断，宠物会永远停在缩小状态。
     * 这里在动画帧到达时兜底恢复 1.0（快速滑动时肉眼看不出来）。 */
    if (lv_image_get_scale(s_pet_img) != 256 && !s_scale_busy) {
        lv_image_set_scale(s_pet_img, 256);
    }

    if (lv_obj_has_flag(s_pet_img, LV_OBJ_FLAG_HIDDEN)) {
        /* 第一帧真实动画到达：换成真美术，占位块（含呼吸动画）从此隐藏 */
        lv_obj_remove_flag(s_pet_img, LV_OBJ_FLAG_HIDDEN);
        if (s_pet != NULL) {
            lv_obj_add_flag(s_pet, LV_OBJ_FLAG_HIDDEN);
        }
    }
}
