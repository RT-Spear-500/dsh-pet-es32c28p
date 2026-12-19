/**
 * @file main.c
 * @brief PC 模拟器入口：窗口模式 / 无头截图模式 + 演示用的应用层回调。
 *
 * 这里扮演的是**固件应用层**的角色：初始化 HAL、注册事件回调、按状态调用
 * ui_set_* API、循环驱动 ui_app_tick()。shared/ui 与 shared/hal 的代码一行不改
 * 就能搬到 ESP-IDF 的 app_main() 里。
 */

#include <SDL.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hal/hal.h"
#include "sim_display.h"
#include "ui/ui_app.h"
#include "ui/ui_bubble.h" /* --page-hold / --page-per-char：分页停留时长自检 */
#include "ui/ui_clock.h"  /* --clock：时钟待机预览 */
#include "ui/fonts/dsh_pet_fonts.h"
#include "ui/ui_settings.h"
#include "ui/ui_stage.h" /* M5：--confirm 预览确认条 */
#include "ui/ui_theme.h" /* 字库自检：extern 字体符号 */
#include "ui/ui_dock.h" /* 仅演示用：把点中的条目名写进气泡 */

/*────────────────────────────────────────────────────────────────────────────
 * 命令行
 *──────────────────────────────────────────────────────────────────────────*/

typedef struct sim_options {
    const char *shot_path; /**< --shot：非 NULL 即无头截图模式 */
    uint32_t frames;       /**< --frames：截图前渲染多少帧（16ms/帧） */
    uint32_t seconds;      /**< --seconds：窗口模式跑多少秒后自动退出，0 = 手动关 */
    int scale;             /**< --scale：窗口放大倍数 */
    bool open_dock;        /**< --dock：截图前打开 Dock */
    bool open_settings;    /**< --settings：截图前打开板载设置页（验证 M7 布局） */
    bool clock_mode;       /**< --clock：显示时钟待机界面（验证深睡时钟排版） */
    bool menu_settings;    /**< --menu-tap：让 MENU 按钮打开设置页（验证 按钮→设置 接线），配合 --tap 292,220 */
    bool demo_swipe;       /**< --demo-swipe：注入一次「从底部上滑」合成事件 */
    bool ptt_pressed;      /**< --ptt：启动时把「按住说话」置为按下态（视觉验证） */
    bool has_tap;          /**< --tap：注入一次点按（面板坐标） */
    bool has_drag;         /**< --drag：注入一次拖动（验证音量滑块） */
    int drag_x1;
    int drag_y1;
    int drag_x2;
    int drag_y2;
    int drag_steps;        /**< 拖动中间事件数（默认 8，按帧的 20ms 间隔发） */
bool show_hit;         /**< --show-hit：把宠物可点区画成虚线框（回答"哪儿能点"） */
    const char *confirm;   /**< --confirm：直接弹出确认条（验证 M5 确认闸布局） */
    int tap_x;
    int tap_y;
    int tap_hold_ms;
    ui_mood_t mood;        /**< --mood */
    int32_t ring;          /**< --ring：0..1000 */
    const char *bubble;    /**< --bubble：初始台词 */
    uint32_t bubble_clear_at; /**< --bubble-clear：第 N 帧清空气泡（验证"没消息时隐藏整框"） */
    uint32_t page_hold_ms;     /**< --page-hold：单页固定值/上限（默认 12000） */
    uint32_t page_per_char_ms; /**< --page-per-char：每字毫秒，0 = 不按字数（默认 190 = 实测语速） */
    bool font_check;       /**< --font-check：只做中文字库自检然后退出 */
    bool picture;          /**< --picture：直接弹图片浮层（合成测试图，验证布局/遮挡/点击层） */
    bool show_fps;         /**< --fps：打开 FPS 显示（状态栏预览） */
} sim_options_t;

/*────────────────────────────────────────────────────────────────────────────
 * --bubble-preset：三档气泡排版（单行 16px / 两行 14px / 分页）的自检文案
 *
 * 【为什么写死在模拟器里】长文本分页要看"当前是第几页、进度条走到哪"，而这个
 * 工程的气泡字号/宽度是固定像素，验收截图必须每次落到同一页才有意义。160 字
 * 的中文从命令行传容易在 shell 里转义出错（空格/全角标点），截图就不可复现；
 * 固定成预设后 `--bubble-preset long --frames 165` 一行就能重跑本轮验收。
 *
 * 文案只用 GB2312 一级汉字 + 常用全角标点（字符集见 tools/fontgen/charset.txt），
 * 别加「」『』这类字库没有的符号，否则会渲染成方框。
 *──────────────────────────────────────────────────────────────────────────*/
static const char *bubble_preset_text(const char *name)
{
    static const char *const TEXT_SHORT = "Hi! I'm your desk pet.";
    /** 40 字中英混排：14px 恰好排两行（约 25 个汉字 + 15 个半角字符）。 */
    static const char *const TEXT_ZH =
            "任务 done：12 张截图、3 份报告都放进 docs 了，主人要现在验收吗？";
    /** 164 字：超过两行容量，会分成 5 页（每页两行），验证分页/翻页/进度条。 */
    static const char *const TEXT_LONG =
            "主人，今天的活我全干完啦：先帮你把窗口整理成三层，又把右下的通知一条条读完，"
            "然后写了 12 段总结、挑了 3 张最合适的壁纸，最后把明天要用的日程也排好了。"
            "要是还有没做完的，你直接说一声，我马上补；要是都满意，就摸摸我的头，让我睡一会儿吧！"
            "对了，茶几上的水杯别忘了端走，窗台上的花也该浇水啦。晚饭也帮你订好了，是你最爱吃的那家。";

    if (strcmp(name, "short") == 0) {
        return TEXT_SHORT;
    }
    if (strcmp(name, "zh") == 0) {
        return TEXT_ZH;
    }
    if (strcmp(name, "long") == 0) {
        return TEXT_LONG;
    }
    return NULL;
}

static void print_usage(const char *argv0)
{
    printf("dsh-pet pc-sim —— 320x240 ILI9341 replica (LVGL + SDL2)\n"
           "\n"
           "Usage: %s [options]\n"
           "\n"
           "Window mode (default):\n"
           "  --scale N            window scale 1..4 (default 2 -> 640x480)\n"
           "  --seconds N          auto-exit after N seconds (default 0 = until closed)\n"
           "\n"
           "Headless screenshot mode:\n"
           "  --shot <path>        write a .png / .ppm of the panel and exit\n"
           "  --frames N           frames to render before capture (default 90, ~16ms each)\n"
           "  --dock               open the Dock before capturing\n"
           "  --settings           open the on-board settings page before capturing\n"
           "  --clock              show the clock standby overlay (deep-sleep clock preview)\n"
    "  --menu-tap           let the MENU button open the settings page (pair with --tap 292,220)\n"
           "  --bubble <text>      initial speech-bubble line (UTF-8; long text is auto-wrapped/paged)\n"
           "  --bubble-clear <n>   clear the bubble at frame N (verifies the empty-bubble frame is hidden)\n"
           "  --bubble-preset <n>  preset demo line for bubble layout: short|zh|long\n"
           "                       (zh = 40 chars -> two 14px lines; long = 164 chars -> 5 pages)\n"
           "  --mood <name>        idle|happy|thinking|working|sleeping\n"
           "  --ring <0..1000>     status ring permille (default 720)\n"
           "  --fps                show FPS in the status bar\n"
           "  --font-check         verify CJK font coverage (cmap lookup) and exit\n"
           "\n"
           "Bubble paging timing (both modes; same policy bridge sends in welcome.ui):\n"
           "  --page-hold <ms>     fixed hold per page, or the upper bound when\n"
           "                       --page-per-char > 0 (default 12000, range 1500..60000)\n"
           "  --page-per-char <ms> hold = this page's char count * ms, capped by --page-hold\n"
           "                       (default 190 = measured speech rate; 0 = fixed hold; range 0..2000)\n"
           "\n"
           "Input / interaction helpers:\n"
           "  --tap x,y            inject one click at panel coordinates (e.g. 281,78 hits\n"
    "  --drag x1,y1,x2,y2   inject a press-move-release drag (volume slider check)\n"
           "                       the audio chip; pair with --shot to verify visually)\n"
           "  --confirm <text>     show the confirm bar (three buttons: dispatch/chat/cancel)\n"
           "  --picture            show the picture overlay (synthetic 220x220 test image)\n"
"  --show-hit           draw the pet touch hit-area as a dashed box (screenshot aid)\n"
           "  --demo-swipe         inject a synthetic swipe-up-from-bottom (exercises the\n"
           "                       gesture path: SDL event -> HAL pointer -> LVGL indev -> Dock)\n"
           "  --ptt                start with the push-to-talk button held down (visual check)\n"
           "\n"
           "Examples:\n"
           "  %s --shot docs/idle.png\n"
           "  %s --dock --bubble \"What should I do?\" --shot docs/dock.png\n"
           "  %s --demo-swipe --shot docs/swipe.png\n"
           "  %s --bubble-preset long --frames 165 --shot docs/bubble-long.png\n"
           "  %s --seconds 3\n",
           argv0, argv0, argv0, argv0, argv0, argv0);
}

static bool parse_mood(const char *text, ui_mood_t *out)
{
    if (strcmp(text, "idle") == 0) {
        *out = UI_MOOD_IDLE;
    } else if (strcmp(text, "happy") == 0) {
        *out = UI_MOOD_HAPPY;
    } else if (strcmp(text, "thinking") == 0) {
        *out = UI_MOOD_THINKING;
    } else if (strcmp(text, "working") == 0) {
        *out = UI_MOOD_WORKING;
    } else if (strcmp(text, "sleeping") == 0) {
        *out = UI_MOOD_SLEEPING;
    } else {
        return false;
    }
    return true;
}

/** @return 0 继续执行，1 = 已处理（help），-1 = 参数错误 */
static int parse_args(int argc, char **argv, sim_options_t *opt)
{
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
            print_usage(argv[0]);
            return 1;
        } else if (strcmp(arg, "--shot") == 0 && i + 1 < argc) {
            opt->shot_path = argv[++i];
        } else if (strcmp(arg, "--frames") == 0 && i + 1 < argc) {
            const long v = strtol(argv[++i], NULL, 10);
            if (v < 1 || v > 6000) {
                fprintf(stderr, "[sim] --frames out of range (1..6000)\n");
                return -1;
            }
            opt->frames = (uint32_t)v;
        } else if (strcmp(arg, "--seconds") == 0 && i + 1 < argc) {
            const long v = strtol(argv[++i], NULL, 10);
            if (v < 1 || v > 3600) {
                fprintf(stderr, "[sim] --seconds out of range (1..3600)\n");
                return -1;
            }
            opt->seconds = (uint32_t)v;
        } else if (strcmp(arg, "--scale") == 0 && i + 1 < argc) {
            const long v = strtol(argv[++i], NULL, 10);
            if (v < 1 || v > 4) {
                fprintf(stderr, "[sim] --scale out of range (1..4)\n");
                return -1;
            }
            opt->scale = (int)v;
        } else if (strcmp(arg, "--show-hit") == 0) {
        opt->show_hit = true;
    } else if (strcmp(arg, "--confirm") == 0 && i + 1 < argc) {
            opt->confirm = argv[++i];
        } else if (strcmp(arg, "--picture") == 0) {
            opt->picture = true;
        } else if (strcmp(arg, "--dock") == 0) {
            opt->open_dock = true;
        } else if (strcmp(arg, "--settings") == 0) {
            opt->open_settings = true;
        } else if (strcmp(arg, "--clock") == 0) {
            opt->clock_mode = true;
        } else if (strcmp(arg, "--menu-tap") == 0) {
            opt->menu_settings = true;
        } else if (strcmp(arg, "--tap") == 0 && i + 1 < argc) {
            const char *spec = argv[++i];
            int tx = 0;
            int ty = 0;
            int hold_ms = 60;
            const int parsed = sscanf(spec, "%d,%d,%d", &tx, &ty, &hold_ms);
            if (parsed < 2 || tx < 0 || ty < 0 || tx >= HAL_DISPLAY_WIDTH || ty >= HAL_DISPLAY_HEIGHT || hold_ms < 1 || hold_ms > 5000) {
                fprintf(stderr, "[sim] --tap expects x,y inside %dx%d\n", HAL_DISPLAY_WIDTH, HAL_DISPLAY_HEIGHT);
                return -1;
            }
            opt->has_tap = true;
            opt->tap_x = tx;
            opt->tap_y = ty;
            opt->tap_hold_ms = hold_ms;
        } else if (strcmp(arg, "--drag") == 0 && i + 1 < argc) {
            const char *spec = argv[++i];
            int x1 = 0, y1 = 0, x2 = 0, y2 = 0, steps = 8;
            const int parsed = sscanf(spec, "%d,%d,%d,%d,%d", &x1, &y1, &x2, &y2, &steps);
            if (parsed < 4 || x1 < 0 || y1 < 0 || x2 < 0 || y2 < 0 || x1 >= HAL_DISPLAY_WIDTH ||
                y1 >= HAL_DISPLAY_HEIGHT || x2 >= HAL_DISPLAY_WIDTH || y2 >= HAL_DISPLAY_HEIGHT ||
                steps < 1 || steps > 40) {
                fprintf(stderr, "[sim] --drag expects x1,y1,x2,y2[,steps] inside %dx%d\n", HAL_DISPLAY_WIDTH,
                        HAL_DISPLAY_HEIGHT);
                return -1;
            }
            opt->has_drag = true;
            opt->drag_x1 = x1;
            opt->drag_y1 = y1;
            opt->drag_x2 = x2;
            opt->drag_y2 = y2;
            opt->drag_steps = steps;
        } else if (strcmp(arg, "--demo-swipe") == 0) {
            opt->demo_swipe = true;
        } else if (strcmp(arg, "--ptt") == 0) {
            opt->ptt_pressed = true;
        } else if (strcmp(arg, "--font-check") == 0) {
            opt->font_check = true;
        } else if (strcmp(arg, "--bubble") == 0 && i + 1 < argc) {
            opt->bubble = argv[++i];
        } else if (strcmp(arg, "--bubble-clear") == 0 && i + 1 < argc) {
            opt->bubble_clear_at = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(arg, "--bubble-preset") == 0 && i + 1 < argc) {
            const char *preset = bubble_preset_text(argv[++i]);
            if (preset == NULL) {
                fprintf(stderr, "[sim] unknown --bubble-preset (short|zh|long)\n");
                return -1;
            }
            opt->bubble = preset;
        } else if (strcmp(arg, "--mood") == 0 && i + 1 < argc) {
            if (!parse_mood(argv[++i], &opt->mood)) {
                fprintf(stderr, "[sim] unknown --mood value\n");
                return -1;
            }
        } else if (strcmp(arg, "--ring") == 0 && i + 1 < argc) {
            const long v = strtol(argv[++i], NULL, 10);
            if (v < 0 || v > 1000) {
                fprintf(stderr, "[sim] --ring out of range (0..1000)\n");
                return -1;
            }
            opt->ring = (int32_t)v;
        } else if (strcmp(arg, "--fps") == 0) {
            opt->show_fps = true;
        } else if (strcmp(arg, "--page-hold") == 0 && i + 1 < argc) {
            const long v = strtol(argv[++i], NULL, 10);
            if (v < 1500 || v > 60000) {
                fprintf(stderr, "[sim] --page-hold out of range (1500..60000)\n");
                return -1;
            }
            opt->page_hold_ms = (uint32_t)v;
        } else if (strcmp(arg, "--page-per-char") == 0 && i + 1 < argc) {
            const long v = strtol(argv[++i], NULL, 10);
            if (v < 0 || v > 2000) {
                fprintf(stderr, "[sim] --page-per-char out of range (0..2000)\n");
                return -1;
            }
            opt->page_per_char_ms = (uint32_t)v;
        } else {
            fprintf(stderr, "[sim] unknown or incomplete argument: %s\n", arg);
            print_usage(argv[0]);
            return -1;
        }
    }
    return 0;
}

/*────────────────────────────────────────────────────────────────────────────
 * 合成输入：把 SDL 事件推进队列，用来在无人值守时跑通「手势 → HAL → LVGL」整条链路
 *──────────────────────────────────────────────────────────────────────────*/

static void push_mouse_event(Uint32 type, int32_t panel_x, int32_t panel_y)
{
    const int scale = sim_display_scale();
    SDL_Event ev;
    SDL_zero(ev);
    ev.type = type;
    if (type == SDL_MOUSEMOTION) {
        ev.motion.x = (Sint32)(panel_x * scale);
        ev.motion.y = (Sint32)(panel_y * scale);
        ev.motion.state = SDL_BUTTON_LMASK;
    } else {
        ev.button.button = SDL_BUTTON_LEFT;
        ev.button.state = (type == SDL_MOUSEBUTTONDOWN) ? SDL_PRESSED : SDL_RELEASED;
        ev.button.clicks = 1;
        ev.button.x = (Sint32)(panel_x * scale);
        ev.button.y = (Sint32)(panel_y * scale);
    }
    SDL_PushEvent(&ev);
}

/**
 * 一次「从底部上滑」：在 200ms 按下（屏幕底部），300ms 抬起（上移 48px）。
 * @param stage 0 = 未开始，1 = 已按下，2 = 已完成
 */
static void inject_demo_swipe(int *stage, uint64_t elapsed_ms)
{
    if (*stage == 0 && elapsed_ms >= 200) {
        push_mouse_event(SDL_MOUSEBUTTONDOWN, HAL_DISPLAY_WIDTH / 2, HAL_DISPLAY_HEIGHT - 20);
        *stage = 1;
    } else if (*stage == 1 && elapsed_ms >= 300) {
        push_mouse_event(SDL_MOUSEBUTTONUP, HAL_DISPLAY_WIDTH / 2, HAL_DISPLAY_HEIGHT - 68);
        *stage = 2;
    }
}

/**
 * @brief 在面板坐标 (x,y) 注入一次点按（按下 → 抬起）。
 *
 * 为什么需要：静音胶囊这类新品，上板验证一次要半分钟，而"点中了没有"
 * 完全可以在 PC 侧用合成事件 + 截图看图标变化来确认（共享 UI 代码是同一份）。
 * stage: 0=未开始 1=已按下（等待抬起）
 */
static void inject_demo_tap(const sim_options_t *opt, int *stage, uint64_t elapsed_ms)
{
    if (!opt->has_tap) {
        return;
    }
    /* 同时注入拖动时，把点按挪到拖动之后（240 + steps*20 + 120 结束）——
     * 用于验证"先滚动到某一行、再点该行的按钮"这类组合操作。 */
    const uint64_t t_press = 200u + (opt->has_drag ? 900u : 0u);
    if (*stage == 0 && elapsed_ms >= t_press) {
        push_mouse_event(SDL_MOUSEBUTTONDOWN, opt->tap_x, opt->tap_y);
        *stage = 1;
    } else if (*stage == 1 && elapsed_ms >= (uint64_t)(t_press + opt->tap_hold_ms)) {
        push_mouse_event(SDL_MOUSEBUTTONUP, opt->tap_x, opt->tap_y);
        *stage = 2;
    }
}

/**
 * @brief 注入一次"按下 → 拖动 → 抬起"（验证音量滑块）。
 *
 * 时间线：200 ms 按下 → 每 20 ms 一步（steps 步，线性插值到终点）→ 最后一步后再 120 ms 抬起。
 * 为什么一定要拖动而不是只点：LVGL 滑块的"点轨道跳变"行为各版本不一致，
 * 只有真拖动才能证明"按住拖动确实连续改值、松手吸附 5 的倍数"这条链路。
 *
 * @param stage 0=未开始；1=已按下；2..(steps+1)=拖动中；steps+2=抬起完成
 */
static void inject_demo_drag(const sim_options_t *opt, int *stage, uint64_t elapsed_ms)
{
    if (!opt->has_drag) {
        return;
    }
    const uint64_t t_press = 200;
    const uint64_t t_move0 = 240;
    const uint64_t t_release = t_move0 + (uint64_t)opt->drag_steps * 20u + 120u;
    if (*stage == 0 && elapsed_ms >= t_press) {
        push_mouse_event(SDL_MOUSEBUTTONDOWN, opt->drag_x1, opt->drag_y1);
        *stage = 1;
        return;
    }
    if (*stage >= 1 && *stage <= opt->drag_steps) {
        const int step = *stage - 1;
        const uint64_t due = t_move0 + (uint64_t)step * 20u;
        if (elapsed_ms >= due) {
            const int x = opt->drag_x1 + (opt->drag_x2 - opt->drag_x1) * (step + 1) / opt->drag_steps;
            const int y = opt->drag_y1 + (opt->drag_y2 - opt->drag_y1) * (step + 1) / opt->drag_steps;
            push_mouse_event(SDL_MOUSEMOTION, x, y);
            (*stage)++;
        }
        return;
    }
    if (*stage == opt->drag_steps + 1 && elapsed_ms >= t_release) {
        push_mouse_event(SDL_MOUSEBUTTONUP, opt->drag_x2, opt->drag_y2);
        *stage = opt->drag_steps + 2;
    }
}

/*────────────────────────────────────────────────────────────────────────────
 * 演示应用层：把 UI 事件翻译成气泡/情绪变化（真机上换成状态机 + bridge）
 *──────────────────────────────────────────────────────────────────────────*/

static ui_mood_t s_demo_mood = UI_MOOD_IDLE;

static void demo_on_pet_tap(void *user)
{
    (void)user;
    s_demo_mood = (ui_mood_t)(((int)s_demo_mood + 1) % (int)UI_MOOD_COUNT);
    ui_set_mood(s_demo_mood);
    ui_set_status_ring(300 + 140 * (int32_t)s_demo_mood);
    ui_set_bubble_text("That tickles! Tap me again.");
}

static void demo_on_ptt_press(void *user)
{
    (void)user;
    ui_set_ptt_pressed(true);
    ui_set_status_ring(0);
    ui_set_bubble_text("Listening...");
}

static void demo_on_ptt_release(void *user)
{
    (void)user;
    ui_set_ptt_pressed(false);
    ui_set_status_ring(720);
    ui_set_bubble_text("Sending to dsh-pet...");
}

/** 演示用的设置状态：模拟器里没有 NVS/HAL，条目改动只落在这个结构里。 */
static ui_settings_state_t s_demo_settings = {
    .volume = 80,
    .muted = false,
    .dim_s = 45,
    .bright = 100,
    .led_level = 2,
    .wifi_ps = false,
    .batt_div = 5000,
    .batt_valid = true,
    .batt_adc_mv = 771,
    .batt_mv = 3855,
    .batt_percent = 51,
    .idle_anim = true,
    .sleep_after_s = 900,
    .show_fps = false,
    .ssid = "RMi-1600",
    .info = "固件 M7 | ready | IP 10.217.235.164 | RSSI -17 dBm | ps=0",
};
static int s_demo_off_s = 90;

static int demo_sleep_step_count(void)
{
    static const int steps[] = {0, 300, 900, 1800, 3600, 7200};
    int count = 1;
    for (size_t i = 1; i < sizeof(steps) / sizeof(steps[0]); i++) {
        if (s_demo_off_s == 0 || steps[i] >= s_demo_off_s) {
            count++;
        }
    }
    return count;
}

static int demo_sleep_step(int index)
{
    if (index <= 0) {
        return 0;
    }
    static const int steps[] = {300, 900, 1800, 3600, 7200};
    int visible_index = 0;
    int last = 0;
    for (size_t i = 0; i < sizeof(steps) / sizeof(steps[0]); i++) {
        if (s_demo_off_s != 0 && steps[i] < s_demo_off_s) {
            continue;
        }
        last = steps[i];
        if (++visible_index == index) {
            return last;
        }
    }
    return last;
}

/** 设置条目回调的演示实现：验证 按钮→回调→状态回填 整条链路。 */
static void demo_on_settings_action(ui_set_action_t action, int delta, void *user)
{
    (void)user;
    dsh_hal_log(DSH_HAL_LOG_INFO, "sim.settings", "action=%d delta=%d", (int)action, delta);
    static const int dim_steps[][2] = {{0, 0}, {15, 30}, {30, 60}, {45, 90}, {60, 180}, {120, 300}};
    switch (action) {
        case UI_SET_VOLUME:
            /* 滑块给绝对值：0 = 自动静音，拖出 0 = 自动解除静音。 */
            s_demo_settings.volume = delta < 0 ? 0 : (delta > 100 ? 100 : delta);
            s_demo_settings.muted = (s_demo_settings.volume == 0);
            break;
        case UI_SET_MUTE:
            s_demo_settings.muted = !s_demo_settings.muted;
            break;
        case UI_SET_DIM: {
            int idx = 3;
            for (int i = 0; i < 6; i++) {
                if (s_demo_settings.dim_s == dim_steps[i][0]) idx = i;
            }
            idx += delta;
            if (idx < 0) idx = 0;
            if (idx > 5) idx = 5;
            s_demo_settings.dim_s = dim_steps[idx][0];
            s_demo_off_s = dim_steps[idx][1];
            if (s_demo_settings.sleep_after_s != 0 && s_demo_off_s != 0 &&
                s_demo_settings.sleep_after_s < s_demo_off_s) {
                s_demo_settings.sleep_after_s = s_demo_off_s;
            }
            break;
        }
        case UI_SET_BRIGHT:
            s_demo_settings.bright += delta * 10;
            if (s_demo_settings.bright < 20) s_demo_settings.bright = 20;
            if (s_demo_settings.bright > 100) s_demo_settings.bright = 100;
            break;
        case UI_SET_LED:
            s_demo_settings.led_level = (delta >= 0 && delta <= 3) ? delta : 2;
            break;
        case UI_SET_WIFI_PS: s_demo_settings.wifi_ps = !s_demo_settings.wifi_ps; break;
        case UI_SET_IDLE_ANIM: s_demo_settings.idle_anim = !s_demo_settings.idle_anim; break;
        case UI_SET_SHOW_FPS:
            s_demo_settings.show_fps = !s_demo_settings.show_fps;
            ui_app_set_fps_enabled(s_demo_settings.show_fps);
            break;
        case UI_SET_SLEEP: {
            const int count = demo_sleep_step_count();
            int index = 0;
            for (int i = 0; i < count; i++) {
                if (s_demo_settings.sleep_after_s == demo_sleep_step(i)) {
                    index = i;
                    break;
                }
            }
            s_demo_settings.sleep_after_s = demo_sleep_step((index + 1) % count);
            break;
        }
        case UI_SET_PROVISION:
            /* 真机在这里重启进 SoftAP；模拟器只验证"按钮→回调"链路。 */
            dsh_hal_log(DSH_HAL_LOG_INFO, "sim.settings", "请求配网（真机会重启进 SoftAP）");
            break;
        case UI_SET_BATT_DIV:
            s_demo_settings.batt_div += delta * 100;
            if (s_demo_settings.batt_div < 1000) s_demo_settings.batt_div = 1000;
            if (s_demo_settings.batt_div > 20000) s_demo_settings.batt_div = 20000;
            break;
        case UI_SET_REBOOT:
        case UI_SET_RESET:
            s_demo_settings = (ui_settings_state_t){ .volume = s_demo_settings.volume,
                .dim_s = 45, .bright = 100, .led_level = 2, .batt_div = 5000,
                .batt_valid = true, .batt_adc_mv = 771, .batt_mv = 3855, .batt_percent = 51,
                .idle_anim = true, .sleep_after_s = 900, .show_fps = false, .ssid = "RMi-1600",
                .info = "固件 M7 | ready | IP 10.217.235.164 | RSSI -17 dBm | ps=0" };
            s_demo_off_s = 90;
            break;
        default:
            break;
    }
    ui_settings_set_state(&s_demo_settings);
}

/** 填一组"有电池"的演示状态并打开设置页（--settings / --menu-tap 共用）。 */
static void demo_open_settings(void)
{
    ui_settings_set_state(&s_demo_settings);
    ui_settings_show();
}

/** --menu-tap：模拟"固件把 MENU/上滑接到设置页"的回调（返回 true = 不弹 Dock）。 */
static bool demo_on_open_menu(void *user)
{
    (void)user;
    demo_open_settings();
    return true;
}

static void demo_on_menu_tap(void *user)
{
    (void)user;
    ui_set_bubble_text("What should I do?");
}

static void demo_on_dock_item(int index, void *user)
{
    (void)user;
    char line[96];
    snprintf(line, sizeof(line), "Action: %s", ui_dock_item_text(index));
    ui_set_bubble_text(line);
}

/** --confirm + --tap：点确认条按钮时把语义写进气泡并打日志（验证三按钮布局/可点性）。 */
static void demo_on_confirm(ui_confirm_action_t action, void *user)
{
    (void)user;
    static const char *const kNames[] = {"dispatch", "chat", "cancel"};
    const char *name = (action >= UI_CONFIRM_DISPATCH && action <= UI_CONFIRM_CANCEL) ? kNames[action] : "?";
    dsh_hal_log(DSH_HAL_LOG_INFO, "sim", "confirm action: %s", name);
    char line[64];
    snprintf(line, sizeof(line), "Action: %s", name);
    ui_set_bubble_text(line);
}

/*────────────────────────────────────────────────────────────────────────────
 * 主循环
 *──────────────────────────────────────────────────────────────────────────*/

/*────────────────────────────────────────────────────────────────────────────
 * --picture：图片浮层自检
 *
 * 固件里的图来自 JPEG 解码（ROM tjpgd），PC 模拟器没有解码器；但浮层的
 * 布局/遮挡/点击关闭**都在共享 UI 层**，用一张合成的 RGB565A8 测试图就能
 * 截图验收。画一张"鲸鱼头像"（渐变底 + 圆脸 + 眼睛 + 微笑弧），和桌宠主题一致。
 *──────────────────────────────────────────────────────────────────────────*/
#define SIM_PIC_W 220
#define SIM_PIC_H 220
/* RGB565A8 是**单块**连续内存：w*h*2 的彩色平面紧跟着 w*h 的 alpha 平面。
 * 早期版本把两块拆成两个 static 数组，靠"声明相邻"赌链接器把它们排在一起 ——
 * 截图里会出现规律的横条纹（alpha 平面读飞了），这里改成一块缓冲。 */
static uint8_t s_sim_pic_buf[SIM_PIC_W * SIM_PIC_H * 3];
static uint16_t *const s_sim_pic_rgb = (uint16_t *)s_sim_pic_buf;
static uint8_t *const s_sim_pic_a8 = (uint8_t *)s_sim_pic_buf + SIM_PIC_W * SIM_PIC_H * 2;
static lv_image_dsc_t s_sim_pic_dsc;

static uint16_t sim_rgb565(int r, int g, int b)
{
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | ((b & 0xF8) >> 3));
}

static void sim_pic_put(int x, int y, uint16_t c)
{
    if (x < 0 || x >= SIM_PIC_W || y < 0 || y >= SIM_PIC_H) {
        return;
    }
    s_sim_pic_rgb[y * SIM_PIC_W + x] = c;
}

static void sim_pic_circle(int cx, int cy, int r, uint16_t c)
{
    for (int dy = -r; dy <= r; dy++) {
        for (int dx = -r; dx <= r; dx++) {
            if (dx * dx + dy * dy <= r * r) {
                sim_pic_put(cx + dx, cy + dy, c);
            }
        }
    }
}

static void demo_show_picture(void)
{
    for (int y = 0; y < SIM_PIC_H; y++) {
        /* 竖直渐变：0..255 混合权重 */
        const int w = (y * 255) / (SIM_PIC_H - 1);
        const int r = (24 * (255 - w) + 44 * w) / 255;
        const int g = (46 * (255 - w) + 104 * w) / 255;
        const int b = (78 * (255 - w) + 140 * w) / 255;
        const uint16_t c = sim_rgb565(r, g, b);
        for (int x = 0; x < SIM_PIC_W; x++) {
            s_sim_pic_rgb[y * SIM_PIC_W + x] = c;
            s_sim_pic_a8[y * SIM_PIC_W + x] = 255;
        }
    }
    /* 圆脸 + 眼睛 + 微笑弧（屏幕坐标 y 向下：嘴角比唇心高 = 微笑） */
    sim_pic_circle(110, 100, 62, sim_rgb565(238, 242, 248));
    sim_pic_circle(86, 90, 10, sim_rgb565(18, 24, 38));
    sim_pic_circle(134, 90, 10, sim_rgb565(18, 24, 38));
    sim_pic_circle(86, 86, 3, sim_rgb565(255, 255, 255));
    sim_pic_circle(134, 86, 3, sim_rgb565(255, 255, 255));
    for (int dx = -34; dx <= 34; dx++) {
        const int y = 140 - (dx * dx) / 60;
        sim_pic_circle(110 + dx, y, 2, sim_rgb565(18, 24, 38));
    }
    sim_pic_circle(52, 128, 8, sim_rgb565(240, 150, 160));
    sim_pic_circle(168, 128, 8, sim_rgb565(240, 150, 160));

    s_sim_pic_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_sim_pic_dsc.header.cf = LV_COLOR_FORMAT_RGB565A8;
    s_sim_pic_dsc.header.flags = 0;
    s_sim_pic_dsc.header.w = SIM_PIC_W;
    s_sim_pic_dsc.header.h = SIM_PIC_H;
    s_sim_pic_dsc.header.stride = SIM_PIC_W * 2;
    s_sim_pic_dsc.header.reserved_2 = 0;
    s_sim_pic_dsc.data_size = (uint32_t)sizeof(s_sim_pic_buf);
    s_sim_pic_dsc.data = s_sim_pic_buf;
    s_sim_pic_dsc.reserved = NULL;
    s_sim_pic_dsc.reserved_2 = NULL;
    ui_stage_show_picture(&s_sim_pic_dsc, 0);
}

static int run_headless(const sim_options_t *opt)
{
    dsh_hal_log(DSH_HAL_LOG_INFO, "sim", "headless capture: %u frames -> %s", (unsigned)opt->frames,
            opt->shot_path);

    int swipe_stage = 0;
    int tap_stage = 0;
    int drag_stage = 0;
    for (uint32_t i = 0; i < opt->frames; i++) {
        if (opt->demo_swipe) {
            inject_demo_swipe(&swipe_stage, (uint64_t)i * 16u);
        }
        inject_demo_tap(opt, &tap_stage, (uint64_t)i * 16u);
        inject_demo_drag(opt, &drag_stage, (uint64_t)i * 16u);
        (void)sim_display_pump_events(); /* 消费合成事件（headless 下队列照常工作） */
        if (opt->bubble_clear_at != 0 && i == opt->bubble_clear_at) {
            /* --bubble-clear：验证"没有消息时气泡框隐藏"（清空后整框不再绘制）。 */
            ui_set_bubble_text("");
            dsh_hal_log(DSH_HAL_LOG_INFO, "sim", "bubble cleared at frame %u", (unsigned)i);
        }
        dsh_hal_delay_ms(16);
        ui_app_tick();
    }

    /* --show-hit：把宠物可点区画出来（截图/答疑用；必须在渲染前打开）。 */
    if (opt->show_hit) {
        ui_stage_debug_hit(true);
    }

    /* 强制一次整屏刷新，确保 framebuffer 完整（模拟真机首帧全刷）。 */
    ui_app_render_now();

    if (!sim_display_save(opt->shot_path)) {
        dsh_hal_log(DSH_HAL_LOG_ERROR, "sim", "failed to write screenshot: %s", opt->shot_path);
        return 1;
    }
    dsh_hal_log(DSH_HAL_LOG_INFO, "sim", "screenshot written: %s (%dx%d, dock %s)", opt->shot_path,
            HAL_DISPLAY_WIDTH, HAL_DISPLAY_HEIGHT, ui_dock_is_open() ? "open" : "closed");
    return 0;
}

static int run_windowed(const sim_options_t *opt)
{
    dsh_hal_log(DSH_HAL_LOG_INFO, "sim", "window mode: %dx%d, %s (Esc/Q closes)", HAL_DISPLAY_WIDTH * opt->scale,
            HAL_DISPLAY_HEIGHT * opt->scale, opt->seconds > 0 ? "auto-exit timer armed" : "run until closed");

    const uint64_t start_ms = SDL_GetTicks64();
    uint64_t report_ms = start_ms;
    uint32_t total_frames = 0;
    uint32_t window_frames = 0;
    int swipe_stage = 0;
    int tap_stage = 0;
    int drag_stage = 0;

    for (;;) {
        if (opt->demo_swipe) {
            inject_demo_swipe(&swipe_stage, SDL_GetTicks64() - start_ms);
        }
        inject_demo_tap(opt, &tap_stage, SDL_GetTicks64() - start_ms);
        inject_demo_drag(opt, &drag_stage, SDL_GetTicks64() - start_ms);
        if (!sim_display_pump_events()) {
            dsh_hal_log(DSH_HAL_LOG_INFO, "sim", "window closed by user");
            break;
        }
        if (opt->seconds > 0 && (SDL_GetTicks64() - start_ms) >= (uint64_t)opt->seconds * 1000u) {
            dsh_hal_log(DSH_HAL_LOG_INFO, "sim", "auto-exit after %u s", (unsigned)opt->seconds);
            break;
        }

        ui_app_tick();
        sim_display_present();
        total_frames++;
        window_frames++;

        const uint64_t now_ms = SDL_GetTicks64();
        if (now_ms - report_ms >= 1000u) {
            const double elapsed = (double)(now_ms - report_ms) / 1000.0;
            dsh_hal_log(DSH_HAL_LOG_INFO, "sim", "frames=%u fps=%.1f (total %u)", (unsigned)window_frames,
                    (double)window_frames / elapsed, (unsigned)total_frames);
            window_frames = 0;
            report_ms = now_ms;
        }

        /* 4ms 让出 CPU：LVGL 的定时器粒度是 ms，没必要空转占满一个核。 */
        SDL_Delay(4);
    }

    dsh_hal_log(DSH_HAL_LOG_INFO, "sim", "exit after %u frames", (unsigned)total_frames);
    return 0;
}

/*────────────────────────────────────────────────────────────────────────────
 * 中文字库自检
 *
 * 【为什么需要它】中文字库是本工程唯一"二进制资产"：字符集在 charset.txt、
 * 字库由 lv_font_conv 生成、固件和模拟器共用。一旦 cmap 生成有偏差，表现是
 * 屏幕上出现方框 —— 而"方框"在串口里只是一行警告，很容易被淹没。上板一次要
 * 半分钟，所以先在 PC 侧直接查 cmap：命中就打印字形尺寸，没命中就报缺字。
 *   & dsh_pet_pcsim.exe --font-check
 *──────────────────────────────────────────────────────────────────────────*/
static void run_font_check(void)
{
    /* 挑几个"代表性"码点：ASCII、GB2312 一级常用字、GB2312 二级/扩展区、
     * 全角标点。任一类缺失就说明 cmap 分段或字符集生成有问题。 */
    static const struct {
        uint32_t cp;
        const char *what;
    } probes[] = {
        { 0x0020, "空格(ASCII)" },   { 0x0041, "A(ASCII)" },
        { 0x4E2D, "中(一级汉字)" },  { 0x6587, "文(一级汉字)" },
        { 0x8FDE, "连(一级汉字)" },  { 0x63A5, "接(一级汉字)" },
        { 0x3002, "。(全角标点)" },  { 0x2014, "—(破折号)" },
        { 0xFF1F, "？(全角问号)" },
    };
    const struct {
        const char *name;
        const lv_font_t *font;
    } fonts[] = {
        { "dsh_pet_font_16", &dsh_pet_font_16 },
        { "dsh_pet_font_14", &dsh_pet_font_14 },
    };

    int missing = 0;
    for (size_t f = 0; f < sizeof(fonts) / sizeof(fonts[0]); f++) {
        const lv_font_t *font = fonts[f].font;
        const lv_font_fmt_txt_dsc_t *dsc = (const lv_font_fmt_txt_dsc_t *)font->dsc;
        printf("\n%s: line_height=%d base_line=%d bpp=%d cmap_num=%d\n", fonts[f].name,
               (int)font->line_height, (int)font->base_line, dsc ? (int)dsc->bpp : -1,
               dsc ? (int)dsc->cmap_num : -1);
        for (size_t i = 0; i < sizeof(probes) / sizeof(probes[0]); i++) {
            lv_font_glyph_dsc_t g = {0};
            const bool ok = lv_font_get_glyph_dsc(font, &g, probes[i].cp, 0);
            if (ok) {
                printf("  U+%04X %-16s OK   box=%dx%d ofs=(%d,%d) adv=%d\n", (unsigned)probes[i].cp,
                       probes[i].what, (int)g.box_w, (int)g.box_h, (int)g.ofs_x, (int)g.ofs_y,
                       (int)g.adv_w);
            } else {
                printf("  U+%04X %-16s MISSING\n", (unsigned)probes[i].cp, probes[i].what);
                missing++;
            }
        }
    }
    printf("\n结果：%s（缺 %d 个）\n", missing == 0 ? "字库自检通过" : "字库有问题", missing);

    /* 第二段：确认 UI 主题实际绑定的字体指针就是我们刚验过的字库。
     * 曾经踩过的坑：字库本身完全正常（cmap 全命中），但主题里 body 指向别处，
     * 屏幕上照样是方框 —— 只查字库会误判成"字库坏了"。 */
    lv_init();
    ui_theme_init();
    printf("\n主题字体绑定：\n");
    printf("  ui_fonts.body  = %p %s\n", (const void *)ui_fonts.body,
           (ui_fonts.body == &dsh_pet_font_16) ? "(= dsh_pet_font_16 ✓)" : "(不是中文字库 ✗)");
    printf("  ui_fonts.small = %p %s\n", (const void *)ui_fonts.small,
           (ui_fonts.small == &dsh_pet_font_14) ? "(= dsh_pet_font_14 ✓)" : "(不是中文字库 ✗)");
    printf("  ui_fonts.title = %p\n", (const void *)ui_fonts.title);
}

/*────────────────────────────────────────────────────────────────────────────
 * 命令行参数编码修复（仅 Windows）
 *
 * 【问题】Windows 上 `main(int argc, char **argv)` 拿到的参数是**系统 ANSI 代码页**
 * （中文 Windows 是 GBK）编码的，不是 UTF-8。于是 `--bubble "中文测试"` 传进来
 * 是 `D6 D0 CE C4 ...`，被当成 UTF-8 解码后变成一堆奇怪的码点（U+0132 / U+00FF…），
 * 屏幕上显示成方框，LVGL 还会刷 "glyph not found" 警告。
 *
 * 【踩坑记录】这个假象极容易被误判成"字库坏了"：字库自检 9 个探针全过，屏幕上
 * 却全是方框。真相是**测试方法**有问题，字库和渲染都是好的。所以这里用
 * GetCommandLineW + CommandLineToArgvW 取 UTF-16 原始命令行，自己转成 UTF-8，
 * 让 `--bubble 中文` 真的能传中文。固件那侧文本来自 WebSocket JSON（UTF-8），
 * 不走 argv，不受此问题影响。
 *
 * 非 Windows 平台直接返回原 argv。
 *──────────────────────────────────────────────────────────────────────────*/
#if defined(_WIN32)
#include <windows.h>

/** @brief 转成 UTF-8 的 argv（进程生命周期内有效）。 */
static char **utf8_argv(int *out_argc)
{
    int wargc = 0;
    LPWSTR *wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
    if (wargv == NULL || wargc <= 0) {
        *out_argc = 0;
        return NULL;
    }
    char **out = (char **)calloc((size_t)wargc + 1, sizeof(char *));
    if (out == NULL) {
        LocalFree(wargv);
        *out_argc = 0;
        return NULL;
    }
    for (int i = 0; i < wargc; i++) {
        const int need = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, NULL, 0, NULL, NULL);
        out[i] = (char *)malloc((size_t)need);
        if (out[i] != NULL) {
            WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, out[i], need, NULL, NULL);
        }
    }
    LocalFree(wargv);
    *out_argc = wargc;
    return out;
}
#else
static char **utf8_argv(int *out_argc)
{
    *out_argc = 0;
    return NULL;
}
#endif

int main(int argc, char **argv)
{
    /* Windows 下 argv 是 GBK 的，先换成 UTF-8，否则 --bubble 传不了中文 */
    int wargc = 0;
    char **wargv = utf8_argv(&wargc);
    if (wargv != NULL && wargc > 0) {
        argc = wargc;
        argv = wargv;
    }

    sim_options_t opt = {
        .shot_path = NULL,
        .frames = 90,
        .seconds = 0,
        .scale = 2,
        .open_dock = false,
        .mood = UI_MOOD_IDLE,
        .ring = 720,
        .bubble = "Hi! I'm your desk pet.",
        .page_hold_ms = 12000,     /* 与固件默认值一致（M7.16 实测语速） */
        .page_per_char_ms = 190,   /* 与固件默认值一致（M7.16 实测语速） */
    };

    const int parsed = parse_args(argc, argv, &opt);
    if (parsed != 0) {
        return (parsed > 0) ? 0 : 1;
    }

    /* 字库自检不需要窗口/显示后端，纯查表 */
    if (opt.font_check) {
        run_font_check();
        return 0;
    }

    const bool headless = (opt.shot_path != NULL);
    if (!sim_display_init(opt.scale, headless)) {
        return 1;
    }
    if (dsh_hal_init() != 0) {
        sim_display_shutdown();
        return 1;
    }

    ui_app_cbs_t cbs = {
        .on_open_menu = opt.menu_settings ? demo_on_open_menu : NULL,
        .on_ptt_press = demo_on_ptt_press,
        .on_ptt_release = demo_on_ptt_release,
        .on_menu_tap = demo_on_menu_tap,
        .on_dock_item = demo_on_dock_item,
        .on_pet_tap = demo_on_pet_tap,
        .user = NULL,
    };
    ui_app_set_callbacks(&cbs);

    if (ui_app_init() != 0) {
        dsh_hal_log(DSH_HAL_LOG_ERROR, "sim", "ui_app_init() failed");
        dsh_hal_shutdown();
        sim_display_shutdown();
        return 1;
    }

    ui_settings_set_action_cb(demo_on_settings_action, NULL);
    ui_stage_set_confirm_cb(demo_on_confirm, NULL);
    /* 电量胶囊预览：固件里由 battery_tick 回填；模拟器固定 76% 方便截图/看排版。 */
    ui_stage_set_battery(true, 76);

    /* 分页停留时长：命令行优先，缺省与固件一致（12 s 上限、190 ms/字 = 实测语速）。
     * 必须在第一次 ui_set_bubble_text() 之前设好 —— page_begin() 里就按它算本页时长。 */
    ui_bubble_set_page_timing(opt.page_hold_ms, opt.page_per_char_ms);
    if (opt.clock_mode) {
        ui_clock_show();
    }

    s_demo_mood = opt.mood;
    ui_set_mood(opt.mood);
    ui_set_status_ring(opt.ring);
    if (opt.show_fps) {
        ui_app_set_fps_enabled(true);
    }
    ui_set_bubble_text(opt.bubble);
    if (opt.ptt_pressed) {
        ui_set_ptt_pressed(true);
    }
    if (opt.open_dock) {
        ui_dock_open();
    }
    if (opt.open_settings) {
        demo_open_settings();
    }
    if (opt.picture) {
        demo_show_picture();
    }
    /* --confirm：把确认条直接弹出来（验证 派活/对话/算了 三按钮布局/可点性）。
     * 必须在渲染循环**之前**显示，否则 --tap 的点按先于确认条出现、点不到。 */
    if (opt.confirm != NULL) {
        ui_stage_show_confirm(opt.confirm);
        ui_set_bubble_text(opt.confirm);
    }

    const int rc = headless ? run_headless(&opt) : run_windowed(&opt);

    dsh_hal_shutdown();
    sim_display_shutdown();
    return rc;
}
