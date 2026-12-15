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

#include <stdio.h>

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
#define RING_ARC_WIDTH 4

/* 状态栏：平时占据气泡带（y=8..54），把原本散在舞台左上/右上/舞台上沿的状态词、
 * 电量、FPS、静音键收进同一条，空出舞台四周。气泡出现时整条让位（由
 * ui_stage_set_status_visible 切换），只留静音键去舞台右上角。
 * 面板 300×38 居中在 46 高的气泡带里，比气泡略矮，切换时不至于视觉跳动。 */
#define BAT_CHIP_W 62
#define BAT_CHIP_H 20
#define SND_CHIP_W 62
#define SND_CHIP_H 24

#define STATUS_W 300
#define STATUS_H 38
#define STATUS_X ((HAL_DISPLAY_WIDTH - STATUS_W) / 2)                    /* 10 */
#define STATUS_Y (UI_BUBBLE_Y + (UI_BUBBLE_H - STATUS_H) / 2)            /* 12 */
#define STATUS_MOOD_DOT_X 14
#define STATUS_MOOD_DOT_Y ((STATUS_H - 7) / 2)                           /* 15 */
#define STATUS_MOOD_DOT_SIZE 7
#define STATUS_MOOD_LABEL_X 26
#define STATUS_MOOD_LABEL_Y ((STATUS_H - 12) / 2)                        /* 13 */
#define STATUS_BAT_X 102
#define STATUS_BAT_Y ((STATUS_H - BAT_CHIP_H) / 2)                       /* 9 */
#define STATUS_FPS_X 172
#define STATUS_FPS_Y ((STATUS_H - 12) / 2)                               /* 13 */
#define SND_CHIP_STATUS_X (STATUS_W - SND_CHIP_W - 8)                     /* 230 */
#define SND_CHIP_STATUS_Y ((STATUS_H - SND_CHIP_H) / 2)                   /* 7 */
/* 气泡显示时静音键退回舞台右上角（24px 高在 320x240 上够点）。 */
#define SND_CHIP_STAGE_X (HAL_DISPLAY_WIDTH - SND_CHIP_W - 8)             /* 250 */
#define SND_CHIP_STAGE_Y 6

/* "声音"胶囊：点击 = 静音开关，长按 = 音量档位轮换。
 * **静音的唯一入口**就是它：静音是"被吵到时的第一反应"，必须一直可见；
 * 曾经也做成"长按宠物"的第二入口，但那和点击的按下/松开音效语义打架（详见 bring-up §7.4），
 * 已取消。 */
#define BAT_BODY_W 18
#define BAT_BODY_H 9
#define BAT_FILL_MAX 12

/* 底部确认条（M5 确认闸，M7.16 加「对话」变三个按钮）：横跨舞台底部。
 * 尺寸上刻意做大：这是"可能花错钱/做错事"的最后一道闸，宁可挡住一点画面。
 * 320 px 宽放三个 82 px 按钮：3×82 + 2×8 = 262，居中 x=29。
 * （宠物动画的脚底在 y≈143，按钮放在 y=108 起，会盖住脚部 —— 确认是短暂的，
 *   可读性优先。） */
#define CONFIRM_W 82
#define CONFIRM_H 30
#define CONFIRM_GAP 8
#define CONFIRM_COUNT 3
#define CONFIRM_X (((HAL_DISPLAY_WIDTH) - (CONFIRM_W * CONFIRM_COUNT + CONFIRM_GAP * (CONFIRM_COUNT - 1))) / 2) /* 29 */
#define CONFIRM_Y (UI_STAGE_H - CONFIRM_H - 4)                                                          /* 108 */

static lv_obj_t *s_stage;
static lv_obj_t *s_ring;
static lv_obj_t *s_pet;      /**< 占位块（真帧到达后隐藏） */
static lv_obj_t *s_pet_img; /**< 真帧图层（lv_image） */
static lv_obj_t *s_hit;     /**< 舞台触摸命中层（透明，仅收事件） */
static bool s_nudge_busy;   /**< 触摸位移动画进行中（换帧兜底时不打架） */
static ui_mood_t s_mood_current;     /**< 当前情绪：给板载指示灯等外部消费者读 */
static lv_obj_t *s_mood_dot;
static lv_obj_t *s_mood_label;
static lv_obj_t *s_status_bar; /**< 气泡带里的状态栏：气泡不显示时展示状态词/电量/FPS/静音键 */
static bool s_status_visible = true;
static lv_obj_t *s_fps_label; /**< 状态栏里的 FPS（仅设置开启时显示） */
static lv_obj_t *s_snd_chip;  /**< 声音胶囊（状态栏内；气泡显示时移到舞台右上角） */
static lv_obj_t *s_bat_chip;  /**< 状态栏里的电量胶囊（无电池时隐藏） */
static lv_obj_t *s_bat_fill;  /**< 电量胶囊里的电量条 */
static lv_obj_t *s_bat_label; /**< 电量百分比文字 */
static lv_obj_t *s_confirm_bar; /**< M5 确认条（派活/对话/算了），默认隐藏 */
static lv_obj_t *s_snd_label; /**< 胶囊里的文字："♪80" / "静音" */
static bool s_snd_long_fired; /**< 声音胶囊长按已触发：抑制随后的 CLICKED，避免"调音量又静音" */

static bool s_press_on_pet;   /**< 本次按下的起点是否在宠物身上（空白处按下/松手必须完全静默） */

/* 宠物"可点区域"：真实精灵的矩形 + 一圈外扩。
 * **为什么不全屏可点**：M0 时宠物还是占位块、屏幕上没别的东西，用整块舞台当命中区
 * 最省事；有了真动画之后，"点空白处也算戳宠物"就不对了 —— 明明没碰到角色却有反应，
 * 而且以后要在舞台上加滑动手势/长按别的功能时，这种全屏命中会全部抢走。
 * 现在：点一下必须落在宠物身上（外扩 14 px 容错），长按仍然整块舞台可用（见下）。 */
#define PET_HIT_PAD 14
static lv_area_t s_pet_hit = {0, 0, 0, 0}; /**< 屏幕坐标（含舞台 y 偏移） */
static lv_obj_t *s_hit_debug;            /**< 调试：把可点区画成虚线框（只有模拟器会开） */

/* 图片浮层（聊天/碎碎念配图、内置演示图）：全屏遮罩 + 居中图 + 点一下继续 */
static lv_obj_t *s_root_parent;          /**< ui_stage_create 的 parent：浮层懒创建时挂这里 */
static lv_obj_t *s_pic_scrim;            /**< 全屏遮罩（点击关闭） */
static lv_obj_t *s_pic_img;              /**< 居中图片 */
static lv_obj_t *s_pic_hint;             /**< "点一下继续" */
static uint32_t s_pic_deadline;          /**< 自动收起时刻（lv_tick_get 基准；0 = 不自动收） */
#define PIC_DEFAULT_MS 6000u
static lv_area_t s_last_pet_area;        /**< 上一帧精灵的屏幕矩形（换动画时要把旧区域也失效） */
static bool s_have_pet_area;

/** 触摸点是否落在宠物身上（没有 indev / 还没布局时一律返回 false）。 */
static bool touch_on_pet(void)
{
    lv_indev_t *indev = lv_indev_active();
    if (indev == NULL) {
        return false;
    }
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    return p.x >= s_pet_hit.x1 && p.x <= s_pet_hit.x2 && p.y >= s_pet_hit.y1 && p.y <= s_pet_hit.y2;
}
/** 把调试框对齐到当前可点区（没有调试框时什么也不做）。 */
static void hit_debug_refresh(void)
{
    if (s_hit_debug == NULL) {
        return;
    }
    lv_obj_set_pos(s_hit_debug, s_pet_hit.x1, s_pet_hit.y1);
    lv_obj_set_size(s_hit_debug, s_pet_hit.x2 - s_pet_hit.x1 + 1, s_pet_hit.y2 - s_pet_hit.y1 + 1);
}

/**
 * 调试用：把宠物"可点区"画成虚线框。
 *
 * 只在 PC 模拟器（--show-hit）里开，固件不调用：它的用途是回答"到底哪里能点"
 * 这类问题 —— 截图里一眼就能看到热区跟角色是否对齐，而不必靠读代码猜。
 */
void ui_stage_debug_hit(bool on)
{
    if (!on) {
        if (s_hit_debug != NULL) {
            lv_obj_delete(s_hit_debug);
            s_hit_debug = NULL;
        }
        return;
    }
    if (s_hit_debug != NULL) {
        return;
    }
    s_hit_debug = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(s_hit_debug);
    lv_obj_set_style_bg_opa(s_hit_debug, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_hit_debug, 2, 0);
    lv_obj_set_style_border_color(s_hit_debug, lv_color_hex(0xFFD34D), 0);
    lv_obj_set_style_border_opa(s_hit_debug, LV_OPA_70, 0);
    lv_obj_set_style_radius(s_hit_debug, 6, 0);
    lv_obj_remove_flag(s_hit_debug, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    hit_debug_refresh();
}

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
 *   - 按下立刻下坠 4 px（translate_y），抬起弹回 —— 手指有即时反馈；
 *   - 单击再叠一个 6 px 弹跳（约 230 ms），像被戳了一下；
 *   - 同时本地立刻播一个"点击回应"动画（不等待网络），DSH 的正式回应随后覆盖。
 * 这三层是"手感"的关键：**任何操作都必须在一帧内给出可见反馈**。
 *
 * 【为什么是位移而不是缩放】缩放（`lv_image_set_scale`）对 RGB565A8 真帧走的是 LVGL
 * 图像变换重采样，实测点击瞬间会有一帧撕裂/变形；位移只改 style translate，不碰像素。
 * ─────────────────────────────────────────────────────────────────────────── */

/** 只移动真帧图层（占位块不参与：它有自己的呼吸动画）。 */
static void anim_pet_offset_cb(void *var, int32_t v)
{
    lv_obj_set_style_translate_y((lv_obj_t *)var, v, 0);
}

/** 位移动画收尾：一定回到 0，避免"按下后宠物一直歪着"。 */
static void pet_offset_ready_cb(lv_anim_t *a)
{
    (void)a;
    s_nudge_busy = false;
    if (s_pet_img != NULL) {
        lv_obj_set_style_translate_y(s_pet_img, 0, 0);
    }
}

/**
 * 摸头手感：改**位移**而不是缩放。
 *
 * 【为什么不用缩放】真帧是 RGB565A8 的 lv_image，`lv_image_set_scale` 走的是 LVGL 的
 * 图像变换路径（软件重采样）。真机上按下的那一帧会短暂撕裂/变形（用户实测，约 1 帧）：
 * 变换渲染 + 双槽 PSRAM 帧缓冲 + 局部刷新叠在一起，很容易在图像边界出一帧错位。
 * 位移只改 style translate，不碰任何像素变换 —— 效果是"被按下去一点"，代价几乎为零，
 * 而且无论怎么叠动画都不可能画错。
 */
static void pet_nudge(int16_t dy, uint32_t dur_ms)
{
    if (s_pet_img == NULL || lv_obj_has_flag(s_pet_img, LV_OBJ_FLAG_HIDDEN)) {
        return;
    }
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_pet_img);
    lv_anim_set_values(&a, lv_obj_get_style_translate_y(s_pet_img, 0), dy);
    lv_anim_set_duration(&a, dur_ms);
    lv_anim_set_exec_cb(&a, anim_pet_offset_cb);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_user_data(&a, NULL);
    s_nudge_busy = true;
    lv_anim_set_ready_cb(&a, pet_offset_ready_cb);
    lv_anim_start(&a);
}

/** 被戳一下：往下坠 6 px 再弹回（纯位移，不会变形）。 */
static void pet_bounce(void)
{
    if (s_pet_img == NULL || lv_obj_has_flag(s_pet_img, LV_OBJ_FLAG_HIDDEN)) {
        return;
    }
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_pet_img);
    lv_anim_set_values(&a, 0, 6);
    lv_anim_set_duration(&a, 70);
    lv_anim_set_playback_duration(&a, 140);
    lv_anim_set_playback_delay(&a, 20);
    lv_anim_set_exec_cb(&a, anim_pet_offset_cb);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    s_nudge_busy = true;
    lv_anim_set_ready_cb(&a, pet_offset_ready_cb);
    lv_anim_start(&a);
}

/*────────────────────────────────────────────────────────────────────────────
 * 右上角声音胶囊：点击静音 / 长按调音量
 *
 * 交互定案（为什么长按调音量而不是加第二个控件）：240px 高的屏幕上，
 * 静音要"一秒能找到"，音量是低频操作。点击切换静音当作主交互，
 * 长按（≥500 ms）轮换 30→60→80→100，胶囊文字实时显示档位。
 * 状态真源在 HAL（`dsh_hal_audio_get_state`），UI 只负责画出来。
 *──────────────────────────────────────────────────────────────────────────*/

/** 音量轮换档位（回到最响后循环）。 */
static const int kVolumeSteps[] = {30, 60, 80, 100};
#define VOLUME_STEP_COUNT ((int)(sizeof(kVolumeSteps) / sizeof(kVolumeSteps[0])))

/** 把 HAL 里的静音/音量状态同步到胶囊文字。 */
static void snd_chip_refresh(void)
{
    if (s_snd_label == NULL) {
        return;
    }
    dsh_hal_audio_state_t st = {.muted = false, .volume = 80};
    dsh_hal_audio_get_state(&st);
    if (st.muted || st.volume <= 0) {
        lv_label_set_text(s_snd_label, LV_SYMBOL_MUTE);
        lv_obj_set_style_text_color(s_snd_label, lv_color_hex(UI_COLOR_INK_FAINT), 0);
    } else {
        lv_label_set_text_fmt(s_snd_label, LV_SYMBOL_VOLUME_MAX "%d", st.volume);
        lv_obj_set_style_text_color(s_snd_label, lv_color_hex(UI_COLOR_INK_DIM), 0);
    }
}

/** 提示回调：静音/音量变化时弹一条气泡，让操作有明确反馈。 */
static void (*s_blank_cb)(void *user); /**< 点空白处（非宠物、非控件）的回调：唤醒/招呼用 */
static void *s_blank_user;

static void (*s_notice_cb)(const char *text, void *user);
static void *s_notice_user;

static void stage_notice(const char *text)
{
    if (s_notice_cb != NULL) {
        s_notice_cb(text, s_notice_user);
    }
}

void ui_stage_set_notice_cb(void (*cb)(const char *text, void *user), void *user)
{
    s_notice_cb = cb;
    s_notice_user = user;
}

/** 切换静音（唯一入口：右上角声音胶囊；长按宠物不再兼职，见 §7.4 触控地图）。 */
static void audio_toggle_muted(void)
{
    dsh_hal_audio_state_t st = {.muted = false, .volume = 80};
    dsh_hal_audio_get_state(&st);
    /* 音量 0 视作静音：点一下应该"变有声"，而不是把 0 静音再静一次。 */
    const bool to_muted = !(st.muted || st.volume <= 0);
    dsh_hal_audio_set_muted(to_muted);
    snd_chip_refresh();
    if (to_muted) {
        stage_notice("已静音（点右上角喇叭恢复）");
    } else {
        stage_notice("声音已开");
    }
    /* 切回有声时给一声反馈，让"到底有没有声音"立刻可感知。 */
    if (!to_muted) {
        dsh_hal_audio_play(DSH_HAL_SOUND_RELEASE);
    }
}

/** 点击：静音开关。 */
static void snd_chip_clicked_cb(lv_event_t *e)
{
    (void)e;
    /* 长按已经处理过这次触摸 → 忽略紧随其后的 CLICKED，
     * 否则"调音量"会顺手把声音静音掉（用户会以为坏了）。 */
    if (s_snd_long_fired) {
        s_snd_long_fired = false;
        return;
    }
    audio_toggle_muted();
}

/** 长按：音量档位轮换（从当前档位往后找下一档）。 */
static void snd_chip_long_pressed_cb(lv_event_t *e)
{
    (void)e;
    s_snd_long_fired = true;
    dsh_hal_audio_state_t st = {.muted = false, .volume = 80};
    dsh_hal_audio_get_state(&st);
    int next = kVolumeSteps[0];
    for (int i = 0; i < VOLUME_STEP_COUNT; i++) {
        if (kVolumeSteps[i] > st.volume) {
            next = kVolumeSteps[i];
            break;
        }
    }
    dsh_hal_audio_set_volume(next);
    dsh_hal_audio_set_muted(false); /* 调音量隐含"我要听" */
    snd_chip_refresh();
    {
        char line[32];
        snprintf(line, sizeof(line), "音量 %d", next);
        stage_notice(line);
    }
    dsh_hal_audio_play(DSH_HAL_SOUND_RELEASE); /* 用新音量响一声，直接可听 */
}

static void pet_hit_pressed_cb(lv_event_t *e)
{
    (void)e;
    /* 只认落在宠物身上的按下：点空白处不响、不缩放。
     * 同时记下"这次触摸的起点在宠物上"，供 release 判断 —— 否则空白处按下再松开
     * 会播一个"松手音"，用户就会觉得"整个背景都能点"（这正是被问到的那个疑惑）。 */
    s_press_on_pet = touch_on_pet();
    if (!s_press_on_pet) {
        return;
    }
    /* 按下立刻"嘎"一声 —— 触摸反馈的第一层是听觉，越早越好（不等 LVGL 重绘）。 */
    dsh_hal_audio_play(DSH_HAL_SOUND_PRESS);
    pet_nudge(4, 60); /* 被压下去一点 */
}

static void pet_hit_released_cb(lv_event_t *e)
{
    (void)e;
    if (!s_press_on_pet) {
        /* 按下时就不在宠物身上：这不是"戳宠物"，连松手音都不要。 */
        return;
    }
    s_press_on_pet = false;
    if (!touch_on_pet()) {
        /* 按下在宠物身上、松手时手指滑出去了：仍给收尾音并把缩放恢复 1.0，
         * 否则宠物会一直停在按下的缩小状态（比"没响"更难受）。 */
        dsh_hal_audio_play(DSH_HAL_SOUND_RELEASE);
        pet_nudge(0, 90);  /* 松手弹回 */
        return;
    }
    /* 松手给"收尾"音：按下/松手两个听觉事件分开，手感比单声"啪"更实。 */
    dsh_hal_audio_play(DSH_HAL_SOUND_RELEASE);
    pet_nudge(0, 90);  /* 松手弹回 */
}


static void pet_hit_clicked_cb(lv_event_t *e)
{
    (void)e;

    /* 点空白处不是"戳到宠物"：不做回弹/不播戳宠物的音效，但会通知上层一次
     * （唤醒息屏 / 宠物"在呢"招呼这种低风险反馈 —— 完全不响应会让人觉得屏幕死了）。 */
    if (!touch_on_pet()) {
        if (s_blank_cb != NULL) {
            s_blank_cb(s_blank_user);
        }
        return;
    }
    /* 被戳一下的快速回弹（纯位移） */
    pet_bounce();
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

/* 声音胶囊：圆角小药丸 + 一行文字。作为状态栏子对象创建；气泡显示时被移到舞台。 */
static lv_obj_t *create_snd_chip(lv_obj_t *parent)
{
    lv_obj_t *chip = lv_obj_create(parent);
    lv_obj_remove_style_all(chip);
    lv_obj_set_pos(chip, SND_CHIP_STATUS_X, SND_CHIP_STATUS_Y);
    lv_obj_set_size(chip, SND_CHIP_W, SND_CHIP_H);
    lv_obj_set_style_bg_color(chip, lv_color_hex(UI_COLOR_PANEL), 0);
    lv_obj_set_style_bg_opa(chip, LV_OPA_70, 0);
    lv_obj_set_style_radius(chip, SND_CHIP_H / 2, 0);
    lv_obj_set_style_border_width(chip, 1, 0);
    lv_obj_set_style_border_color(chip, lv_color_hex(UI_COLOR_LINE), 0);
    lv_obj_remove_flag(chip, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(chip, LV_OBJ_FLAG_CLICKABLE);
    /* 长按判定用 LVGL 默认 400 ms：再长会让人以为没反应，再短容易把"按重一点"误判成长按。 */
    lv_obj_add_event_cb(chip, snd_chip_clicked_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(chip, snd_chip_long_pressed_cb, LV_EVENT_LONG_PRESSED, NULL);

    s_snd_label = lv_label_create(chip);
    lv_obj_remove_style_all(s_snd_label);
    /* 必须用 icon 字体（montserrat）：它同时有 LV_SYMBOL_* 符号和数字；
     * body 那个 CJK 字库没有 ♪/喇叭符号，tiny(montserrat_10) 没有符号字形。 */
    lv_obj_set_style_text_font(s_snd_label, ui_fonts.icon, 0);
    lv_obj_set_style_text_color(s_snd_label, lv_color_hex(UI_COLOR_INK_DIM), 0);
    lv_obj_center(s_snd_label);
    lv_label_set_text(s_snd_label, LV_SYMBOL_VOLUME_MAX "80");
    return chip;
}

/* 电量胶囊：电池图形（描边 + 内部电量条 + 正极帽）+ 百分比。
 * 颜色：>30% 绿、11~30% 暖橙、≤10% 红；读数无效时整个胶囊隐藏（USB 无电池是正常态）。 */
static lv_obj_t *create_bat_chip(lv_obj_t *parent)
{
    lv_obj_t *chip = lv_obj_create(parent);
    lv_obj_remove_style_all(chip);
    lv_obj_set_pos(chip, STATUS_BAT_X, STATUS_BAT_Y);
    lv_obj_set_size(chip, BAT_CHIP_W, BAT_CHIP_H);
    lv_obj_set_style_bg_color(chip, lv_color_hex(UI_COLOR_PANEL), 0);
    lv_obj_set_style_bg_opa(chip, LV_OPA_70, 0);
    lv_obj_set_style_radius(chip, BAT_CHIP_H / 2, 0);
    lv_obj_set_style_border_width(chip, 1, 0);
    lv_obj_set_style_border_color(chip, lv_color_hex(UI_COLOR_LINE), 0);
    lv_obj_remove_flag(chip, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *body = lv_obj_create(chip);
    lv_obj_remove_style_all(body);
    lv_obj_set_pos(body, 6, (BAT_CHIP_H - BAT_BODY_H) / 2);
    lv_obj_set_size(body, BAT_BODY_W, BAT_BODY_H);
    lv_obj_set_style_bg_opa(body, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(body, 1, 0);
    lv_obj_set_style_border_color(body, lv_color_hex(UI_COLOR_INK_DIM), 0);
    lv_obj_set_style_radius(body, 2, 0);
    lv_obj_remove_flag(body, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    s_bat_fill = lv_obj_create(body);
    lv_obj_remove_style_all(s_bat_fill);
    lv_obj_set_pos(s_bat_fill, 1, 1);
    lv_obj_set_size(s_bat_fill, BAT_FILL_MAX, BAT_BODY_H - 2);
    lv_obj_set_style_bg_color(s_bat_fill, lv_color_hex(0x7FCB9A), 0);
    lv_obj_set_style_bg_opa(s_bat_fill, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_bat_fill, 1, 0);
    lv_obj_remove_flag(s_bat_fill, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    /* 正极帽：贴在电池图形右侧。 */
    lv_obj_t *cap = lv_obj_create(chip);
    lv_obj_remove_style_all(cap);
    lv_obj_set_pos(cap, 6 + BAT_BODY_W, (BAT_CHIP_H - 4) / 2);
    lv_obj_set_size(cap, 2, 4);
    lv_obj_set_style_bg_color(cap, lv_color_hex(UI_COLOR_INK_DIM), 0);
    lv_obj_set_style_bg_opa(cap, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(cap, 1, 0);
    lv_obj_remove_flag(cap, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    s_bat_label = lv_label_create(chip);
    lv_obj_remove_style_all(s_bat_label);
    lv_obj_set_pos(s_bat_label, 6 + BAT_BODY_W + 5, (BAT_CHIP_H - 12) / 2);
    lv_obj_set_size(s_bat_label, BAT_CHIP_W - (6 + BAT_BODY_W + 5) - 4, 12);
    lv_obj_set_style_text_font(s_bat_label, ui_fonts.icon, 0);
    lv_obj_set_style_text_color(s_bat_label, lv_color_hex(UI_COLOR_INK), 0);
    lv_obj_set_style_text_align(s_bat_label, LV_TEXT_ALIGN_LEFT, 0);
    lv_label_set_text(s_bat_label, "100");

    lv_obj_add_flag(chip, LV_OBJ_FLAG_HIDDEN); /* 没读到有效电池前不占视觉 */
    return chip;
}

void ui_stage_set_battery(bool valid, int percent)
{
    if (s_bat_chip == NULL) {
        return;
    }
    if (!valid) {
        lv_obj_add_flag(s_bat_chip, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    if (percent < 0) {
        percent = 0;
    } else if (percent > 100) {
        percent = 100;
    }
    lv_obj_remove_flag(s_bat_chip, LV_OBJ_FLAG_HIDDEN);
    char buf[8];
    snprintf(buf, sizeof(buf), "%d%%", percent);
    lv_label_set_text(s_bat_label, buf);
    const int w = (BAT_FILL_MAX * percent + 50) / 100;
    lv_obj_set_width(s_bat_fill, w > 0 ? w : 1);
    uint32_t color = 0x7FCB9A; /* 电量充足：绿 */
    if (percent <= 10) {
        color = UI_COLOR_DANGER;
    } else if (percent <= 30) {
        color = UI_COLOR_ACCENT_WARM;
    }
    lv_obj_set_style_bg_color(s_bat_fill, lv_color_hex(color), 0);
}

/*────────────────────────────────────────────────────────────────────────────
 * M5 确认闸：底部三个大按钮（派活 / 对话 / 算了）
 *──────────────────────────────────────────────────────────────────────────*/

static void (*s_confirm_cb)(ui_confirm_action_t action, void *user);
static void *s_confirm_user;

static void confirm_btn_cb(lv_event_t *e)
{
    const ui_confirm_action_t action = (ui_confirm_action_t)(uintptr_t)lv_event_get_user_data(e);
    ui_stage_hide_confirm();
    if (s_confirm_cb != NULL) {
        s_confirm_cb(action, s_confirm_user);
    }
}

/** 建一个确认按钮（共用样式，只是配色/文案不同）。 */
static lv_obj_t *create_confirm_btn(lv_obj_t *parent, int32_t x, const char *text, lv_color_t bg, lv_color_t ink,
                                   ui_confirm_action_t action)
{
    lv_obj_t *btn = lv_obj_create(parent);
    lv_obj_remove_style_all(btn);
    lv_obj_set_pos(btn, x, CONFIRM_Y);
    lv_obj_set_size(btn, CONFIRM_W, CONFIRM_H);
    lv_obj_set_style_radius(btn, 8, 0);
    lv_obj_set_style_bg_color(btn, bg, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 6, 0);
    lv_obj_set_style_shadow_opa(btn, LV_OPA_30, 0);
    lv_obj_remove_flag(btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(btn, confirm_btn_cb, LV_EVENT_CLICKED, (void *)(uintptr_t)action);

    lv_obj_t *lab = lv_label_create(btn);
    lv_obj_remove_style_all(lab);
    lv_obj_set_style_text_font(lab, ui_fonts.body, 0);
    lv_obj_set_style_text_color(lab, ink, 0);
    lv_label_set_text(lab, text);
    lv_obj_center(lab);
    return btn;
}

static void create_confirm_bar(lv_obj_t *parent)
{
    /* 用一个透明容器承载，隐藏/显示只操作容器。 */
    s_confirm_bar = lv_obj_create(parent);
    lv_obj_remove_style_all(s_confirm_bar);
    lv_obj_set_pos(s_confirm_bar, 0, 0);
    lv_obj_set_size(s_confirm_bar, HAL_DISPLAY_WIDTH, UI_STAGE_H);
    lv_obj_set_style_bg_opa(s_confirm_bar, 0, 0);
    lv_obj_set_style_border_width(s_confirm_bar, 0, 0);
    lv_obj_set_style_pad_all(s_confirm_bar, 0, 0);
    lv_obj_remove_flag(s_confirm_bar, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    /* 主按钮「派活」填主色；「对话」用同一套面板色 + 主色字（次要动作）；
     * 「算了」面板色 + 普通字（最弱的出口）。 */
    create_confirm_btn(s_confirm_bar, CONFIRM_X, "派活", lv_color_hex(UI_COLOR_ACCENT), lv_color_hex(UI_COLOR_BG),
                       UI_CONFIRM_DISPATCH);
    create_confirm_btn(s_confirm_bar, CONFIRM_X + CONFIRM_W + CONFIRM_GAP, "对话", lv_color_hex(UI_COLOR_PANEL_HI),
                       lv_color_hex(UI_COLOR_ACCENT), UI_CONFIRM_CHAT);
    create_confirm_btn(s_confirm_bar, CONFIRM_X + (CONFIRM_W + CONFIRM_GAP) * 2, "算了", lv_color_hex(UI_COLOR_PANEL_HI),
                       lv_color_hex(UI_COLOR_INK), UI_CONFIRM_CANCEL);
    lv_obj_add_flag(s_confirm_bar, LV_OBJ_FLAG_HIDDEN);
}

void ui_stage_set_confirm_cb(void (*cb)(ui_confirm_action_t action, void *user), void *user)
{
    s_confirm_cb = cb;
    s_confirm_user = user;
}

void ui_stage_show_confirm(const char *text)
{
    (void)text;
    if (s_confirm_bar == NULL) {
        return;
    }
    lv_obj_remove_flag(s_confirm_bar, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_confirm_bar);
}

void ui_stage_hide_confirm(void)
{
    if (s_confirm_bar != NULL) {
        lv_obj_add_flag(s_confirm_bar, LV_OBJ_FLAG_HIDDEN);
    }
}

bool ui_stage_confirm_visible(void)
{
    return s_confirm_bar != NULL && !lv_obj_has_flag(s_confirm_bar, LV_OBJ_FLAG_HIDDEN);
}

/* 气泡带里的状态栏：圆角半透明底板，和气泡同宽，居中在气泡带中。 */
static lv_obj_t *create_status_bar(lv_obj_t *parent)
{
    lv_obj_t *bar = lv_obj_create(parent);
    lv_obj_remove_style_all(bar);
    lv_obj_set_pos(bar, STATUS_X, STATUS_Y);
    lv_obj_set_size(bar, STATUS_W, STATUS_H);
    lv_obj_set_style_bg_color(bar, lv_color_hex(UI_COLOR_PANEL), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_70, 0);
    lv_obj_set_style_radius(bar, STATUS_H / 2, 0);
    lv_obj_set_style_border_width(bar, 1, 0);
    lv_obj_set_style_border_color(bar, lv_color_hex(UI_COLOR_LINE), 0);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    return bar;
}

void ui_stage_create(lv_obj_t *parent, void (*on_pet_tap)(void *user), void *user)
{
    if (s_stage != NULL || parent == NULL) {
        return;
    }
    s_on_pet_tap = on_pet_tap;
    s_user = user;
    s_root_parent = parent;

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

    /* 状态栏挂在根屏幕（与气泡同一层），盖在气泡带上方；气泡显示时整条隐藏。 */
    s_status_bar = create_status_bar(parent);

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
    /* 占位阶段的默认可点区域（真帧到达后由 ui_stage_set_pet_frame 接管）。 */
    s_pet_hit.x1 = PET_X - PET_HIT_PAD;
    s_pet_hit.y1 = UI_STAGE_Y + PET_Y - PET_HIT_PAD;
    s_pet_hit.x2 = PET_X + PET_W + PET_HIT_PAD;
    s_pet_hit.y2 = UI_STAGE_Y + PET_Y + PET_H + PET_HIT_PAD;
    hit_debug_refresh();

    s_mood_dot = lv_obj_create(s_status_bar);
    lv_obj_remove_style_all(s_mood_dot);
    lv_obj_add_style(s_mood_dot, ui_style(UI_STYLE_MOOD_DOT), 0);
    lv_obj_set_pos(s_mood_dot, STATUS_MOOD_DOT_X, STATUS_MOOD_DOT_Y);
    lv_obj_set_size(s_mood_dot, STATUS_MOOD_DOT_SIZE, STATUS_MOOD_DOT_SIZE);
    lv_obj_remove_flag(s_mood_dot, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    s_mood_label = lv_label_create(s_status_bar);
    lv_obj_remove_style_all(s_mood_label);
    lv_obj_set_pos(s_mood_label, STATUS_MOOD_LABEL_X, STATUS_MOOD_LABEL_Y);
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
    /* 长按不再兼职静音（见 bring-up §7.4）：按住再松手等同于点一下。 */


    /* 状态栏里的 FPS（默认隐藏，设置页开启后显示），位置在电量与静音键之间。 */
    s_fps_label = lv_label_create(s_status_bar);
    lv_obj_remove_style_all(s_fps_label);
    lv_obj_set_pos(s_fps_label, STATUS_FPS_X, STATUS_FPS_Y);
    lv_obj_set_style_text_font(s_fps_label, ui_fonts.tiny, 0);
    lv_obj_set_style_text_color(s_fps_label, lv_color_hex(UI_COLOR_INK_DIM), 0);
    lv_obj_set_style_text_letter_space(s_fps_label, 1, 0);
    lv_label_set_text(s_fps_label, "FPS --");
    lv_obj_add_flag(s_fps_label, LV_OBJ_FLAG_HIDDEN);

    /* 静音胶囊在状态栏里创建；气泡出现时由 ui_stage_set_status_visible 挪到舞台右上角。 */
    s_snd_chip = create_snd_chip(s_status_bar);
    snd_chip_refresh();
    s_bat_chip = create_bat_chip(s_status_bar);
    /* 确认条最后建：确认时它必须在最上层（连宠物都不该抢走"派活"的点击）。 */
    create_confirm_bar(s_stage);

    ui_stage_set_mood(UI_MOOD_IDLE);
}

/** 外部改了 HAL 音频状态（例如开机从 NVS 恢复）后，让胶囊重画一次。 */
void ui_stage_refresh_audio(void)
{
    snd_chip_refresh();
}

void ui_stage_set_status_visible(bool visible)
{
    if (s_status_bar == NULL || visible == s_status_visible) {
        return;
    }
    s_status_visible = visible;
    if (visible) {
        lv_obj_remove_flag(s_status_bar, LV_OBJ_FLAG_HIDDEN);
        if (s_snd_chip != NULL) {
            lv_obj_set_parent(s_snd_chip, s_status_bar);
            lv_obj_set_pos(s_snd_chip, SND_CHIP_STATUS_X, SND_CHIP_STATUS_Y);
        }
    } else {
        /* 气泡占位置时状态栏整体让位；静音键是唯一必须常驻的控件，
         * 退回舞台右上角，TTS 正响时也能一键静音。 */
        if (s_snd_chip != NULL && s_stage != NULL) {
            lv_obj_set_parent(s_snd_chip, s_stage);
            lv_obj_set_pos(s_snd_chip, SND_CHIP_STAGE_X, SND_CHIP_STAGE_Y);
        }
        lv_obj_add_flag(s_status_bar, LV_OBJ_FLAG_HIDDEN);
    }
}

void ui_stage_set_fps(bool enabled, int fps)
{
    if (s_fps_label == NULL) {
        return;
    }
    if (!enabled) {
        lv_obj_add_flag(s_fps_label, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_obj_remove_flag(s_fps_label, LV_OBJ_FLAG_HIDDEN);
    if (fps < 0) {
        lv_label_set_text(s_fps_label, "FPS --");
    } else {
        lv_label_set_text_fmt(s_fps_label, "FPS %d", fps > 999 ? 999 : fps);
    }
}

void ui_stage_set_mood(ui_mood_t mood)
{
    if (mood < 0 || mood >= UI_MOOD_COUNT) {
        mood = UI_MOOD_IDLE;
    }
    s_mood_current = mood;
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

    lv_area_t old_area = {0, 0, 0, 0};
    if (s_have_pet_area) {
        old_area = s_last_pet_area;
    }
    lv_image_set_src(s_pet_img, dsc);
    lv_obj_set_pos(s_pet_img, x, y);
    /* 更新"可点区域"：精灵矩形 + 外扩，并换算到屏幕坐标（舞台整体下移 UI_STAGE_Y）。
     * 每帧都更新：不同动画的精灵尺寸差很多（96x118 ~ 248x168），矩形跟着走才不会
     * 出现"看着点在宠物身上、实际点在空白处"的错位。 */
    s_pet_hit.x1 = x - PET_HIT_PAD;
    s_pet_hit.y1 = UI_STAGE_Y + y - PET_HIT_PAD;
    s_pet_hit.x2 = x + w + PET_HIT_PAD;
    s_pet_hit.y2 = UI_STAGE_Y + y + (int32_t)dsc->header.h + PET_HIT_PAD;
    hit_debug_refresh();
    /* 防御：触摸位移动画万一被打断，宠物会永远歪着。
     * 换帧时如果没有动画在跑，就把位移归零（正常有动画时不动它）。 */
    if (lv_obj_get_style_translate_y(s_pet_img, 0) != 0 && !s_nudge_busy) {
        lv_obj_set_style_translate_y(s_pet_img, 0, 0);
    }

    /* 换动画时精灵矩形会变（点击回应 vs 待机；不同动画画布尺寸/锚点都不同）。
     * LVGL 只会失效"对象当前区域"，旧区域若没被完全覆盖，边缘会残留上一帧的像素 ——
     * 表现就是偶发"一帧右移/多一条边"。这里在区域真的变化时，把旧 ∪ 新一起失效。
     * 只在换尺寸时做（同动画换帧区域不变），不会影响帧率。 */
    lv_area_t new_area;
    lv_obj_get_coords(s_pet_img, &new_area);
    if (!s_have_pet_area) {
        s_last_pet_area = new_area;
        s_have_pet_area = true;
    } else if (old_area.x1 != new_area.x1 || old_area.y1 != new_area.y1 || old_area.x2 != new_area.x2 ||
               old_area.y2 != new_area.y2) {
        lv_area_t u;
        u.x1 = LV_MIN(old_area.x1, new_area.x1);
        u.y1 = LV_MIN(old_area.y1, new_area.y1);
        u.x2 = LV_MAX(old_area.x2, new_area.x2);
        u.y2 = LV_MAX(old_area.y2, new_area.y2);
        lv_obj_invalidate_area(lv_screen_active(), &u);
        s_last_pet_area = new_area;
    }

    if (lv_obj_has_flag(s_pet_img, LV_OBJ_FLAG_HIDDEN)) {
        /* 第一帧真实动画到达：换成真美术，占位块（含呼吸动画）从此隐藏 */
        lv_obj_remove_flag(s_pet_img, LV_OBJ_FLAG_HIDDEN);
        if (s_pet != NULL) {
            lv_obj_add_flag(s_pet, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

/** 当前情绪（给指示灯/日志等外部消费者读，不改变任何 UI）。 */
ui_mood_t ui_stage_get_mood(void) { return s_mood_current; }

/*────────────────────────────────────────────────────────────────────────────
 * 图片浮层
 *──────────────────────────────────────────────────────────────────────────*/

static void pic_scrim_clicked_cb(lv_event_t *e)
{
    (void)e;
    ui_stage_hide_picture();
}

/** 每 100 ms 检查一次是否到自动收起时刻（比在应用层排定时器更内聚）。 */
static void pic_tick_cb(lv_timer_t *t)
{
    (void)t;
    if (s_pic_scrim == NULL || lv_obj_has_flag(s_pic_scrim, LV_OBJ_FLAG_HIDDEN)) {
        return;
    }
    if (s_pic_deadline != 0 && (int32_t)(lv_tick_get() - s_pic_deadline) >= 0) {
        ui_stage_hide_picture();
    }
}

/** 懒创建浮层：第一次 show 时才建，省掉不展示图片时的控件/内存。 */
static void pic_create(void)
{
    if (s_pic_scrim != NULL || s_root_parent == NULL) {
        return;
    }
    s_pic_scrim = lv_obj_create(s_root_parent);
    lv_obj_remove_style_all(s_pic_scrim);
    lv_obj_set_pos(s_pic_scrim, 0, 0);
    lv_obj_set_size(s_pic_scrim, HAL_DISPLAY_WIDTH, HAL_DISPLAY_HEIGHT);
    lv_obj_set_style_bg_color(s_pic_scrim, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_pic_scrim, 210, 0);
    lv_obj_set_style_border_width(s_pic_scrim, 0, 0);
    lv_obj_set_style_pad_all(s_pic_scrim, 0, 0);
    lv_obj_remove_flag(s_pic_scrim, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_pic_scrim, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_pic_scrim, pic_scrim_clicked_cb, LV_EVENT_CLICKED, NULL);

    s_pic_img = lv_image_create(s_pic_scrim);
    lv_obj_remove_style_all(s_pic_img);
    lv_obj_remove_flag(s_pic_img, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    s_pic_hint = lv_label_create(s_pic_scrim);
    lv_obj_remove_style_all(s_pic_hint);
    lv_obj_set_style_text_font(s_pic_hint, ui_fonts.small, 0);
    lv_obj_set_style_text_color(s_pic_hint, lv_color_hex(UI_COLOR_INK_DIM), 0);
    lv_label_set_text(s_pic_hint, "点一下继续");
    lv_obj_align(s_pic_hint, LV_ALIGN_BOTTOM_MID, 0, -10);

    lv_obj_add_flag(s_pic_scrim, LV_OBJ_FLAG_HIDDEN);
    lv_timer_create(pic_tick_cb, 100, NULL);
}

void ui_stage_show_picture(const lv_image_dsc_t *dsc, uint32_t show_ms)
{
    if (dsc == NULL || ui_fonts.small == NULL) {
        return;
    }
    pic_create();
    if (s_pic_scrim == NULL) {
        return;
    }
    lv_image_set_src(s_pic_img, dsc);
    lv_obj_center(s_pic_img);
    lv_obj_remove_flag(s_pic_scrim, LV_OBJ_FLAG_HIDDEN);
    /* 置顶：Dock/设置页是后创建的兄弟对象，必须显式提到最前才盖得住 */
    lv_obj_move_foreground(s_pic_scrim);
    s_pic_deadline = lv_tick_get() + (show_ms == 0 ? PIC_DEFAULT_MS : show_ms);
}

void ui_stage_hide_picture(void)
{
    s_pic_deadline = 0;
    if (s_pic_scrim != NULL) {
        lv_obj_add_flag(s_pic_scrim, LV_OBJ_FLAG_HIDDEN);
    }
}

bool ui_stage_picture_visible(void)
{
    return s_pic_scrim != NULL && !lv_obj_has_flag(s_pic_scrim, LV_OBJ_FLAG_HIDDEN);
}

/** 注册"点空白处"回调（应用层用它做唤醒/招呼）。传 NULL 取消。 */
void ui_stage_set_blank_tap_cb(void (*cb)(void *user), void *user)
{
    s_blank_cb = cb;
    s_blank_user = user;
}
