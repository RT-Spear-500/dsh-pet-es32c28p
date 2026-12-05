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
    bool demo_swipe;       /**< --demo-swipe：注入一次「从底部上滑」合成事件 */
    bool ptt_pressed;      /**< --ptt：启动时把「按住说话」置为按下态（视觉验证） */
    ui_mood_t mood;        /**< --mood */
    int32_t ring;          /**< --ring：0..1000 */
    const char *bubble;    /**< --bubble：初始台词 */
} sim_options_t;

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
           "  --bubble <text>      initial speech-bubble line (ASCII in M0)\n"
           "  --mood <name>        idle|happy|thinking|working|sleeping\n"
           "  --ring <0..1000>     status ring permille (default 720)\n"
           "\n"
           "Input / interaction helpers:\n"
           "  --demo-swipe         inject a synthetic swipe-up-from-bottom (exercises the\n"
           "                       gesture path: SDL event -> HAL pointer -> LVGL indev -> Dock)\n"
           "  --ptt                start with the push-to-talk button held down (visual check)\n"
           "\n"
           "Examples:\n"
           "  %s --shot docs/idle.png\n"
           "  %s --dock --bubble \"What should I do?\" --shot docs/dock.png\n"
           "  %s --demo-swipe --shot docs/swipe.png\n"
           "  %s --seconds 3\n",
           argv0, argv0, argv0, argv0, argv0);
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
        } else if (strcmp(arg, "--dock") == 0) {
            opt->open_dock = true;
        } else if (strcmp(arg, "--demo-swipe") == 0) {
            opt->demo_swipe = true;
        } else if (strcmp(arg, "--ptt") == 0) {
            opt->ptt_pressed = true;
        } else if (strcmp(arg, "--bubble") == 0 && i + 1 < argc) {
            opt->bubble = argv[++i];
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

/*────────────────────────────────────────────────────────────────────────────
 * 主循环
 *──────────────────────────────────────────────────────────────────────────*/

static int run_headless(const sim_options_t *opt)
{
    hal_log(HAL_LOG_INFO, "sim", "headless capture: %u frames -> %s", (unsigned)opt->frames,
            opt->shot_path);

    int swipe_stage = 0;
    for (uint32_t i = 0; i < opt->frames; i++) {
        if (opt->demo_swipe) {
            inject_demo_swipe(&swipe_stage, (uint64_t)i * 16u);
        }
        (void)sim_display_pump_events(); /* 消费合成事件（headless 下队列照常工作） */
        hal_delay_ms(16);
        ui_app_tick();
    }

    /* 强制一次整屏刷新，确保 framebuffer 完整（模拟真机首帧全刷）。 */
    ui_app_render_now();

    if (!sim_display_save(opt->shot_path)) {
        hal_log(HAL_LOG_ERROR, "sim", "failed to write screenshot: %s", opt->shot_path);
        return 1;
    }
    hal_log(HAL_LOG_INFO, "sim", "screenshot written: %s (%dx%d, dock %s)", opt->shot_path,
            HAL_DISPLAY_WIDTH, HAL_DISPLAY_HEIGHT, ui_dock_is_open() ? "open" : "closed");
    return 0;
}

static int run_windowed(const sim_options_t *opt)
{
    hal_log(HAL_LOG_INFO, "sim", "window mode: %dx%d, %s (Esc/Q closes)", HAL_DISPLAY_WIDTH * opt->scale,
            HAL_DISPLAY_HEIGHT * opt->scale, opt->seconds > 0 ? "auto-exit timer armed" : "run until closed");

    const uint64_t start_ms = SDL_GetTicks64();
    uint64_t report_ms = start_ms;
    uint32_t total_frames = 0;
    uint32_t window_frames = 0;
    int swipe_stage = 0;

    for (;;) {
        if (opt->demo_swipe) {
            inject_demo_swipe(&swipe_stage, SDL_GetTicks64() - start_ms);
        }
        if (!sim_display_pump_events()) {
            hal_log(HAL_LOG_INFO, "sim", "window closed by user");
            break;
        }
        if (opt->seconds > 0 && (SDL_GetTicks64() - start_ms) >= (uint64_t)opt->seconds * 1000u) {
            hal_log(HAL_LOG_INFO, "sim", "auto-exit after %u s", (unsigned)opt->seconds);
            break;
        }

        ui_app_tick();
        sim_display_present();
        total_frames++;
        window_frames++;

        const uint64_t now_ms = SDL_GetTicks64();
        if (now_ms - report_ms >= 1000u) {
            const double elapsed = (double)(now_ms - report_ms) / 1000.0;
            hal_log(HAL_LOG_INFO, "sim", "frames=%u fps=%.1f (total %u)", (unsigned)window_frames,
                    (double)window_frames / elapsed, (unsigned)total_frames);
            window_frames = 0;
            report_ms = now_ms;
        }

        /* 4ms 让出 CPU：LVGL 的定时器粒度是 ms，没必要空转占满一个核。 */
        SDL_Delay(4);
    }

    hal_log(HAL_LOG_INFO, "sim", "exit after %u frames", (unsigned)total_frames);
    return 0;
}

int main(int argc, char **argv)
{
    sim_options_t opt = {
        .shot_path = NULL,
        .frames = 90,
        .seconds = 0,
        .scale = 2,
        .open_dock = false,
        .mood = UI_MOOD_IDLE,
        .ring = 720,
        .bubble = "Hi! I'm your desk pet.",
    };

    const int parsed = parse_args(argc, argv, &opt);
    if (parsed != 0) {
        return (parsed > 0) ? 0 : 1;
    }

    const bool headless = (opt.shot_path != NULL);
    if (!sim_display_init(opt.scale, headless)) {
        return 1;
    }
    if (hal_init() != 0) {
        sim_display_shutdown();
        return 1;
    }

    ui_app_cbs_t cbs = {
        .on_ptt_press = demo_on_ptt_press,
        .on_ptt_release = demo_on_ptt_release,
        .on_menu_tap = demo_on_menu_tap,
        .on_dock_item = demo_on_dock_item,
        .on_pet_tap = demo_on_pet_tap,
        .user = NULL,
    };
    ui_app_set_callbacks(&cbs);

    if (ui_app_init() != 0) {
        hal_log(HAL_LOG_ERROR, "sim", "ui_app_init() failed");
        hal_shutdown();
        sim_display_shutdown();
        return 1;
    }

    s_demo_mood = opt.mood;
    ui_set_mood(opt.mood);
    ui_set_status_ring(opt.ring);
    ui_set_bubble_text(opt.bubble);
    if (opt.ptt_pressed) {
        ui_set_ptt_pressed(true);
    }
    if (opt.open_dock) {
        ui_dock_open();
    }

    const int rc = headless ? run_headless(&opt) : run_windowed(&opt);

    hal_shutdown();
    sim_display_shutdown();
    return rc;
}
