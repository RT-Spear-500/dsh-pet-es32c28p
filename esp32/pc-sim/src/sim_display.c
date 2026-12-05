/**
 * @file sim_display.c
 * @brief SDL2 窗口 / 纹理 / CPU framebuffer / 截图实现。
 */

#include "sim_display.h"

#include <stdio.h>
#include <string.h>

#include <SDL.h>

#include "hal/hal.h"
#include "img_write.h"

#define FB_PIXELS ((size_t)HAL_DISPLAY_WIDTH * (size_t)HAL_DISPLAY_HEIGHT)

static uint16_t s_fb[FB_PIXELS];

static SDL_Window *s_window;
static SDL_Renderer *s_renderer;
static SDL_Texture *s_texture;

static bool s_windowed;
static int s_scale = 1;

static bool s_pointer_pressed;
static int16_t s_pointer_x;
static int16_t s_pointer_y;

static int32_t clamp_i32(int32_t value, int32_t lo, int32_t hi)
{
    if (value < lo) {
        return lo;
    }
    if (value > hi) {
        return hi;
    }
    return value;
}

bool sim_display_init(int scale, bool headless)
{
    /* headless 没有窗口，坐标系就是面板坐标（scale=1）：合成事件的换算必须一致。 */
    s_scale = headless ? 1 : ((scale < 1) ? 1 : (scale > 4 ? 4 : scale));
    s_windowed = !headless;
    memset(s_fb, 0, sizeof(s_fb));
    s_pointer_pressed = false;
    s_pointer_x = 0;
    s_pointer_y = 0;

    /* SDL_INIT_EVENTS 必须显式打开：headless 下要用合成事件（--demo-swipe）驱动
     * 同一条输入链路，否则 SDL_PushEvent() 返回 -1（事件队列未初始化）。 */
    const Uint32 subsystems = SDL_INIT_TIMER | SDL_INIT_EVENTS | (s_windowed ? SDL_INIT_VIDEO : 0u);
    if (SDL_Init(subsystems) != 0) {
        fprintf(stderr, "[sim] SDL_Init failed: %s\n", SDL_GetError());
        return false;
    }

    if (!s_windowed) {
        return true;
    }

    s_window = SDL_CreateWindow("dsh-pet pc-sim | 320x240 ILI9341 replica", SDL_WINDOWPOS_CENTERED,
                                SDL_WINDOWPOS_CENTERED, HAL_DISPLAY_WIDTH * s_scale,
                                HAL_DISPLAY_HEIGHT * s_scale, 0);
    if (s_window == NULL) {
        fprintf(stderr, "[sim] SDL_CreateWindow failed: %s\n", SDL_GetError());
        return false;
    }

    /* 先要 vsync（真机 60Hz 的节奏在这）；拿不到就退化成软件渲染，不影响功能。 */
    s_renderer = SDL_CreateRenderer(s_window, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (s_renderer == NULL) {
        s_renderer = SDL_CreateRenderer(s_window, -1, SDL_RENDERER_SOFTWARE);
    }
    if (s_renderer == NULL) {
        fprintf(stderr, "[sim] SDL_CreateRenderer failed: %s\n", SDL_GetError());
        return false;
    }

    s_texture = SDL_CreateTexture(s_renderer, SDL_PIXELFORMAT_RGB565, SDL_TEXTUREACCESS_STREAMING,
                                  HAL_DISPLAY_WIDTH, HAL_DISPLAY_HEIGHT);
    if (s_texture == NULL) {
        fprintf(stderr, "[sim] SDL_CreateTexture failed: %s\n", SDL_GetError());
        return false;
    }
    SDL_RenderSetLogicalSize(s_renderer, HAL_DISPLAY_WIDTH, HAL_DISPLAY_HEIGHT);
    SDL_SetTextureBlendMode(s_texture, SDL_BLENDMODE_NONE);

    SDL_RendererInfo info;
    const char *renderer_name = "unknown";
    if (SDL_GetRendererInfo(s_renderer, &info) == 0 && info.name != NULL) {
        renderer_name = info.name;
    }
    dsh_hal_log(DSH_HAL_LOG_INFO, "sim", "window %dx%d (scale %d, video=%s, renderer=%s)",
            HAL_DISPLAY_WIDTH * s_scale, HAL_DISPLAY_HEIGHT * s_scale, s_scale,
            SDL_GetCurrentVideoDriver(), renderer_name);
    return true;
}

void sim_display_shutdown(void)
{
    if (s_texture != NULL) {
        SDL_DestroyTexture(s_texture);
        s_texture = NULL;
    }
    if (s_renderer != NULL) {
        SDL_DestroyRenderer(s_renderer);
        s_renderer = NULL;
    }
    if (s_window != NULL) {
        SDL_DestroyWindow(s_window);
        s_window = NULL;
    }
    SDL_Quit();
}

bool sim_display_is_windowed(void)
{
    return s_windowed;
}

int sim_display_scale(void)
{
    return s_scale;
}

void sim_display_blit(int32_t x, int32_t y, int32_t w, int32_t h, const uint16_t *pixels)
{
    if (pixels == NULL || w <= 0 || h <= 0) {
        return;
    }

    /* 裁剪到面板范围（LVGL 不会越界，这里只是防御）。 */
    const int32_t x1 = clamp_i32(x, 0, HAL_DISPLAY_WIDTH);
    const int32_t y1 = clamp_i32(y, 0, HAL_DISPLAY_HEIGHT);
    const int32_t x2 = clamp_i32(x + w, 0, HAL_DISPLAY_WIDTH);
    const int32_t y2 = clamp_i32(y + h, 0, HAL_DISPLAY_HEIGHT);
    if (x2 <= x1 || y2 <= y1) {
        return;
    }

    for (int32_t row = 0; row < (y2 - y1); row++) {
        memcpy(&s_fb[(size_t)(y1 + row) * HAL_DISPLAY_WIDTH + (size_t)x1],
               pixels + (size_t)(row + (y1 - y)) * (size_t)w + (size_t)(x1 - x),
               (size_t)(x2 - x1) * sizeof(uint16_t));
    }

    if (s_texture != NULL) {
        SDL_Rect rect = { (int)x1, (int)y1, (int)(x2 - x1), (int)(y2 - y1) };
        const uint16_t *src = pixels + (size_t)(y1 - y) * (size_t)w + (size_t)(x1 - x);
        SDL_UpdateTexture(s_texture, &rect, src, w * (int)sizeof(uint16_t));
    }
}

void sim_display_present(void)
{
    if (s_renderer == NULL || s_texture == NULL) {
        return;
    }
    SDL_RenderClear(s_renderer);
    SDL_RenderCopy(s_renderer, s_texture, NULL, NULL);
    SDL_RenderPresent(s_renderer);
}

bool sim_display_pump_events(void)
{
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        switch (ev.type) {
        case SDL_QUIT:
            return false;
        case SDL_KEYDOWN:
            if (ev.key.keysym.sym == SDLK_ESCAPE || ev.key.keysym.sym == SDLK_q) {
                return false;
            }
            break;
        case SDL_MOUSEBUTTONDOWN:
        case SDL_MOUSEBUTTONUP:
            if (ev.button.button != SDL_BUTTON_LEFT) {
                break;
            }
            s_pointer_pressed = (ev.type == SDL_MOUSEBUTTONDOWN);
            s_pointer_x = (int16_t)clamp_i32(ev.button.x / s_scale, 0, HAL_DISPLAY_WIDTH - 1);
            s_pointer_y = (int16_t)clamp_i32(ev.button.y / s_scale, 0, HAL_DISPLAY_HEIGHT - 1);
            break;
        case SDL_MOUSEMOTION:
            s_pointer_x = (int16_t)clamp_i32(ev.motion.x / s_scale, 0, HAL_DISPLAY_WIDTH - 1);
            s_pointer_y = (int16_t)clamp_i32(ev.motion.y / s_scale, 0, HAL_DISPLAY_HEIGHT - 1);
            break;
        default:
            break;
        }
    }
    return true;
}

void sim_display_pointer(bool *pressed, int16_t *x, int16_t *y)
{
    /* headless 下没有真实鼠标，但合成事件（--demo-swipe）仍会更新同一份状态，
     * 所以这里不按模式清零 —— 手势路径才能被无人值守地验证。 */
    if (pressed != NULL) {
        *pressed = s_pointer_pressed;
    }
    if (x != NULL) {
        *x = s_pointer_x;
    }
    if (y != NULL) {
        *y = s_pointer_y;
    }
}

bool sim_display_save(const char *path)
{
    return img_write_file(path, s_fb, HAL_DISPLAY_WIDTH, HAL_DISPLAY_HEIGHT);
}

const uint16_t *sim_display_framebuffer(void)
{
    return s_fb;
}
