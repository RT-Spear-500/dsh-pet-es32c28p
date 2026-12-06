/**
 * @file main.c
 * @brief 固件入口 —— 把「共享 UI」接到真硬件上。
 *
 * M0 时这里自己搭了一块 LVGL 开机画面；M1 起换成 `esp32/shared/ui`：
 * **和 PC 模拟器编译同一份界面代码**，固件只负责提供 `hal.h` 的实现
 * （`main/hal/hal_esp32.c`）与业务状态机（M2 起）。
 *
 * 任务划分（见 docs/architecture.md §4 双核规划）：
 *   - Core1 `lvgl_task`：唯一碰 LVGL 的任务，30ms 一拍，优先级 5；
 *   - Core0：网络 / WS / 音频 / 灯（M2 加），不碰 LVGL，跨核只走队列/事件。
 * 现在只有一个任务，但钉核与优先级先按最终形态摆好，后面加任务不用重排。
 */

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "bsp/bsp_pins.h"
#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hal/hal.h"
#include "hal/hal_esp32.h"
#include "assets/local_assets.h"
#include "storage/sd_card.h"
#include "audio/audio_out.h"
#include "assets/local_play.h"
#include "frame/frame_decode.h"
#include "net/net_link.h"
#include "nvs_flash.h"
#include "ui/ui_app.h"
#include "ui/ui_stage.h"

static const char *TAG = "app";

/** BOOT 键按住开机 → 触摸诊断模式（串口打印候选映射 + 屏幕触摸光标）。 */
static bool s_bringup_touch;

/** LVGL 任务周期：**10 ms**。
 *
 * 为什么不是 30 ms：本地播放目标是 24 fps（41.7 ms/帧），而帧是"换了源指针"后由
 * 这个循环里的 lv_timer_handler 才真正上屏。30 ms 一拍会把 41.7 ms 量化成 50/60 ms，
 * 实测只有 22.9~23.6 fps 且节奏不匀。10 ms 一拍能把量化误差压到 ±10 ms 内，
 * 代价是空转次数变多（lv_timer_handler 没有脏区时几乎不花钱）。 */
#define LVGL_TASK_PERIOD_MS 10
#define LVGL_TASK_STACK 8192
#define LVGL_TASK_PRIO 5
#define LVGL_TASK_CORE 1

/** BOOT 键（GPIO0，低有效）：开机时按住 → 进触摸调试模式。 */
static bool boot_key_held(void) {
    const gpio_config_t cfg = {
        .pin_bit_mask = 1ULL << BSP_KEY_BOOT,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    if (gpio_config(&cfg) != ESP_OK) {
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(20)); /* 等电平稳定 */
    return gpio_get_level(BSP_KEY_BOOT) == 0;
}

/*────────────────────────────────────────────────────────────────────────────
 * 共享 UI → 应用层回调（M1 只是打日志；M2 换成真正的业务）
 *──────────────────────────────────────────────────────────────────────────*/

static void on_ptt_press(void *user) {
    (void)user;
    ESP_LOGI(TAG, "[ptt] 按下 —— M2：这里开始录音");
}

static void on_ptt_release(void *user) {
    (void)user;
    ESP_LOGI(TAG, "[ptt] 松开 —— M2：这里结束录音并上送 ASR");
}

static void on_menu_tap(void *user) {
    (void)user;
    ESP_LOGI(TAG, "[menu] 点菜单 —— Dock 由 UI 自己滑出，这里只做通知");
}

static void on_dock_item(int index, void *user) {
    (void)user;
    ESP_LOGI(TAG, "[dock] 第 %d 项被点击 —— M2：映射到 cmd.op", index);
}

/* 从本地资源包里挑一个"点击回应"动画（名字前缀匹配），随机化避免每次一样。
 * 挑不到就返回 NULL，此时只靠网络那条路。 */
static const char *pick_local_click_anim(void)
{
    static const char prefix[] = "点击回应";
    static char picked[32];
    const size_t prefix_len = sizeof(prefix) - 1;

    /* 先数一遍，再随机取第 k 个匹配项：避免在栈上攒名字（返回栈指针是 UB）。 */
    uint32_t hits = 0;
    for (int i = 0; i < (int)local_assets_count(); i++) {
        const local_anim_t *a = local_assets_get(i);
        if (a != NULL && strncmp(a->name, prefix, prefix_len) == 0) {
            hits++;
        }
    }
    if (hits == 0) {
        return NULL;
    }
    uint32_t want = esp_random() % hits;
    for (int i = 0; i < (int)local_assets_count(); i++) {
        const local_anim_t *a = local_assets_get(i);
        if (a != NULL && strncmp(a->name, prefix, prefix_len) == 0 && want-- == 0) {
            strncpy(picked, a->name, sizeof(picked) - 1);
            picked[sizeof(picked) - 1] = '\0';
            return picked;
        }
    }
    return NULL;
}

/**
 * 摸头（点宠物）。
 *
 * 手感的核心是"**一帧内就要有反馈**"，所以这里分两路走：
 *   1) 本地立刻播一个"点击回应"动画 —— 不等网络，手指抬起就能看到宠物动；
 *   2) 同时给 bridge 发 `cmd:pet`，让 DSH/PC 端也同步做反应（真正权威的那个
 *      回应随后会以 anim 指令回来，把本地这个覆盖掉）。
 * 如果网络没连上，第 1 步照样生效 —— 断网时摸头也有反应，这是刻意的。
 */
static void on_pet_tap(void *user) {
    (void)user;
    const char *name = pick_local_click_anim();
    if (name != NULL && local_play_start(name, 0, false)) {
        ESP_LOGI(TAG, "[pet] 摸头 → 本地立刻播 %s（不等网络）", name);
    }
    const bool queued = net_link_send_cmd("pet");
    ESP_LOGI(TAG, "[pet] 摸头 → %s", queued ? "已排队通知 bridge（cmd:pet）" : "网络未连接，仅本地响应");
}

/*────────────────────────────────────────────────────────────────────────────
 * 压测：模拟"用户连点"以复现长时间运行崩溃
 *
 * 用户报"长时间运行崩过一次"。没有 coredump 时只能靠这个：
 * 按真实触摸路径（切本地动画 + 放两段音效 + 通知 bridge）高频循环，
 * 让音频功放电流尖峰、动画切换导致的任务竞态、内存增长都暴露出来。
 * DSH_STRESS_TAP_MS = 0 关闭；临时排障时改成正数（例如 200）重烧即可。
 *──────────────────────────────────────────────────────────────────────────*/
#define DSH_STRESS_TAP_MS 0

#if DSH_STRESS_TAP_MS > 0
static void stress_task(void *arg) {
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(8000)); /* 等系统完全就绪 */
    /* 【安静压测】音量压到 1：音频链路（I2S/功放/编解码器）照常完整跑，
     * 但几乎听不见 —— 用户在旁边时也能跑崩溃复现。 */
    audio_out_set_volume(1);
    ESP_LOGW(TAG, "压测开始：每 %d ms 模拟一次点击，音量已压到 1（内存水位看心跳日志）", DSH_STRESS_TAP_MS);
    uint32_t round = 0;
    for (;;) {
        on_pet_tap(NULL);
        dsh_hal_audio_play(DSH_HAL_SOUND_PRESS);
        vTaskDelay(pdMS_TO_TICKS(DSH_STRESS_TAP_MS / 2));
        dsh_hal_audio_play(DSH_HAL_SOUND_RELEASE);
        vTaskDelay(pdMS_TO_TICKS(DSH_STRESS_TAP_MS / 2));
        if ((++round % 300) == 0) {
            ESP_LOGW(TAG, "压测：已完成 %" PRIu32 " 轮（heap=%" PRIu32 " psram=%" PRIu32 "）", round,
                     (uint32_t)esp_get_free_heap_size(),
                     (uint32_t)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        }
    }
}
#endif

/*────────────────────────────────────────────────────────────────────────────
 * LVGL 任务
 *──────────────────────────────────────────────────────────────────────────*/

static void lvgl_task(void *arg) {
    (void)arg;
    const TickType_t period = pdMS_TO_TICKS(LVGL_TASK_PERIOD_MS);
    TickType_t last_wake = xTaskGetTickCount();
    uint32_t ticks = 0;

    net_link_state_t last_state = NET_LINK_IDLE;

    for (;;) {
        ui_app_tick();

        /* 有解好的帧就立刻换图。**每个 tick 都查**（30ms < 15fps 的 66ms 帧间隔），
         * 否则会积压成"一帧显示两次"。换图只是换 LVGL 的源指针，实际绘制在
         * ui_app_tick 内部触发。 */
        {
            /* take 返回的是解码器槽里的**常驻**描述符：LVGL 只保存指针，
             * 所以不能拿栈上的临时结构去喂它。 */
            const lv_image_dsc_t *dsc = frame_decode_take();
            if (dsc != NULL) {
                /* 本地动画用**锚点**摆放（角色位置恒定）；推流帧走旧的中心/贴底逻辑。
                 * 尺寸对不上说明这一帧不是这个本地动画画的，别套锚点。 */
                const local_anim_t *playing = local_play_current_anim();
                if (playing != NULL && dsc->header.w == playing->width && dsc->header.h == playing->height) {
                    ui_set_pet_frame_ex(dsc, playing->anchor_x, playing->anchor_y);
                } else {
                    ui_set_pet_frame(dsc);
                }
            }
        }

        /* 每 15 拍（≈450ms）把网络状态投影到 UI：
         * 气泡显示链路进度，状态环颜色跟着状态走。这是 M2 唯一可见的产出。 */
        if ((ticks % 15) == 0) {
            net_link_status_t st = {0};
            net_link_get_status(&st);

            char say[96];
            if (net_link_take_say(say, sizeof(say))) {
                /* bridge 推来的台词优先（冷启动的 state.say 和后续 say 都走这里） */
                ui_set_bubble_text(say);
            } else if (st.state != last_state) {
                switch (st.state) {
                    case NET_LINK_WIFI:
                        ui_set_bubble_text("正在连接 WiFi…");
                        ui_set_mood(UI_MOOD_THINKING);
                        break;
                    case NET_LINK_WS:
                        ui_set_bubble_text("正在连接电脑…");
                        ui_set_mood(UI_MOOD_THINKING);
                        break;
                    case NET_LINK_READY: {
                        char line[96];
                        if (st.pet_name[0] != '\0') {
                            snprintf(line, sizeof(line), "已连上 %s（%s）", st.pet_name, st.ip);
                        } else {
                            snprintf(line, sizeof(line), "已连上电脑（%s）", st.ip);
                        }
                        ui_set_bubble_text(line);
                        ui_set_mood(UI_MOOD_HAPPY);
                        break;
                    }
                    default:
                        break;
                }
            }

            /* 连上之后，状态环/心情跟着 bridge 的投影走（休眠 > 干活 > 待机） */
            if (st.state == NET_LINK_READY) {
                if (st.sleeping) {
                    ui_set_mood(UI_MOOD_SLEEPING);
                } else if (st.work > 0) {
                    ui_set_mood(UI_MOOD_WORKING);
                } else if (st.work == 0) {
                    ui_set_mood(UI_MOOD_IDLE);
                }
            }
            last_state = st.state;
        }

        ticks++;
        /* 每 30 秒报一次心跳：上板时用它确认"任务没死、帧还在跑" */
        if ((ticks % 1000) == 0) {
            net_link_status_t st = {0};
            net_link_get_status(&st);
            frame_decode_stats_t fs = {0};
            frame_decode_get_stats(&fs);
            ESP_LOGI(TAG,
                     "心跳：tick=%" PRIu32 " heap=%" PRIu32 " psram=%" PRIu32
                     " net=%s ip=%s rssi=%d tx=%ddBm ps=%d rx=%" PRIu32 "/%" PRIu32 " ack=%" PRIu32 "ms reconnect=%" PRIu32,
                     ticks, (uint32_t)esp_get_free_heap_size(),
                     (uint32_t)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                     net_link_state_name(st.state), st.ip[0] ? st.ip : "-", (int)st.rssi,
                     st.tx_dbm, st.ps_mode, st.rx_text, st.rx_frames, st.last_ack_ms, st.reconnects);
            /* 解码侧：解成了几帧、丢了几帧、耗时多少 —— M3 的验收就看这一行 */
            ESP_LOGI(TAG, "解码：ok=%" PRIu32 " drop=%" PRIu32 " err=%" PRIu32 " skip=%" PRIu32
                          " %" PRIu32 "ms(avg %" PRIu32 "ms, 彩%" PRIu32 "/罩%" PRIu32 ") %ux%u seq=%" PRIu32,
                     fs.decoded, fs.dropped, fs.errors, fs.busy_skips, fs.last_ms, fs.avg_ms, fs.color_ms,
                     fs.mask_ms, (unsigned)fs.last_w, (unsigned)fs.last_h, fs.last_seq);
            /* **长时间运行的硬指标**：最小空闲堆/PSRAM 是"自开机以来的最低水位"，
             * 只要它还在往下掉就说明有泄漏；掉到接近 0 就是下一次 OOM 崩溃。 */
            ESP_LOGI(TAG, "内存水位：内部最小空闲 %" PRIu32 " B，PSRAM 最小空闲 %" PRIu32,
                     (uint32_t)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                     (uint32_t)heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM));
        }
        vTaskDelayUntil(&last_wake, period);
    }
}

/*────────────────────────────────────────────────────────────────────────────
 * 入口
 *──────────────────────────────────────────────────────────────────────────*/

void app_main(void) {
    ESP_LOGI(TAG, "DSH PET 启动（ESP32-S3 / %dx%d 横屏）",
             HAL_DISPLAY_WIDTH, HAL_DISPLAY_HEIGHT);

    /* **崩过之后第一件要知道的事**：这次是为什么重启的。
     * 用户报"长时间运行崩过一次"，只有这一行能把"崩溃重启"和"上电/USB 复位"
     * 区分开：PANIC/TASK_WDT/INT_WDT 属于软件问题，BROWNOUT/电源复位 属于供电问题
     * （音量拉高后功放电流尖峰最容易触发 brownout）。 */
    {
        const esp_reset_reason_t rr = esp_reset_reason();
        const char *why = "未知";
        switch (rr) {
            case ESP_RST_POWERON: why = "上电"; break;
            case ESP_RST_EXT: why = "外部复位脚"; break;
            case ESP_RST_SW: why = "软件复位（升级/重启）"; break;
            case ESP_RST_PANIC: why = "**软件 panic**（异常/assert，去看 coredump）"; break;
            case ESP_RST_INT_WDT: why = "**中断看门狗**"; break;
            case ESP_RST_TASK_WDT: why = "**任务看门狗**（某任务卡死）"; break;
            case ESP_RST_WDT: why = "**其它看门狗**"; break;
            case ESP_RST_DEEPSLEEP: why = "深睡眠唤醒"; break;
            case ESP_RST_BROWNOUT: why = "**欠压 brownout**（供电不足，多半是功放音量/线材）"; break;
            case ESP_RST_SDIO: why = "SDIO"; break;
            default: break;
        }
        ESP_LOGW(TAG, "本次启动复位原因：%s（esp_reset_reason=%d）", why, (int)rr);
    }

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    /* bring-up 便利：开机时按住 BOOT(KEY2 / GPIO0) 进入触摸诊断模式：
     *   - 串口打印每次按下的 raw 与 8 种候选映射（用于重新标定）
     *   - 屏幕显示触摸光标：圆圈 + 映射后的屏幕坐标
     * 触摸映射已实测标定为 SWAP_MIRROR_Y（见 bsp_touch.h），日常启动不开这些，
     * 免得日志被刷爆、屏幕上多一个圆圈。 */
    s_bringup_touch = boot_key_held();
    dsh_hal_esp32_set_touch_debug(s_bringup_touch);
    if (s_bringup_touch) {
        ESP_LOGW(TAG, "BOOT 键按住：触摸诊断模式（串口打印候选映射 + 屏幕触摸光标）");
    }

    if (dsh_hal_init() != 0) {
        ESP_LOGE(TAG, "HAL 初始化失败，无法继续");
        return;
    }

    static const ui_app_cbs_t cbs = {
        .on_ptt_press = on_ptt_press,
        .on_ptt_release = on_ptt_release,
        .on_menu_tap = on_menu_tap,
        .on_dock_item = on_dock_item,
        .on_pet_tap = on_pet_tap,
        .user = NULL,
    };
    ui_app_set_callbacks(&cbs);

    if (ui_app_init() != 0) {
        ESP_LOGE(TAG, "共享 UI 初始化失败");
        return;
    }

    /* bring-up 期间把触摸光标打开：屏幕上直接看到"手指按下 → UI 认为点在 (x,y)"。 */
    if (s_bringup_touch) {
        ui_debug_set_touch_cursor(true);
    }

    /* 时间未校准：共享 UI 会显示 "--:--" 而不是 1970 年。M2 接网络后校时。 */
    ESP_LOGI(TAG, "时间%s（M2 接 SNTP / bridge 校时后才会显示时钟）",
             dsh_hal_esp32_time_valid() ? "已校准" : "未校准");

    /* 网络链路（Core0）。没有凭据文件时只打警告，屏幕照常工作。 */
    /* 帧解码器先起：网络一到就能解，不用等第一帧 */
    const esp_err_t dec_err = frame_decode_init();
    if (dec_err != ESP_OK) {
        ESP_LOGE(TAG, "帧解码器初始化失败：%s（画面将停留在占位块）", esp_err_to_name(dec_err));
    }

    /* 本地资源包 + 本地播放器：热点动画从 flash 直读直解，不走网络。
     * 没有资源包（只烧了 app）时只警告，推流路径照常工作。 */
    /* 先挂 TF 卡（不阻塞：没插卡就回退 flash）。卡上是 140 宽全量动画，
     * flash 是 100 宽热点集，读取层对上层完全透明。 */
    sd_card_mount();

    const esp_err_t assets_err = local_assets_init();
    if (assets_err == ESP_OK) {
        const esp_err_t play_err = local_play_init();
        if (play_err != ESP_OK) {
            ESP_LOGE(TAG, "本地播放器初始化失败：%s（热点动画将退回推流）", esp_err_to_name(play_err));
        }
        /* **开机即动**：有资源包就先播待机动画，不等 WiFi/DSH。
         * 网络稍后连上时 bridge 会发 anim 指令，播放器会立即切过去（新命令抢占旧动画）。 */
        if (local_play_start("待机呼吸休闲", 24, true)) {
            ESP_LOGI(TAG, "开机本地播放：待机呼吸休闲（等网络时不至于黑屏站着）");
        }
    } else if (assets_err == ESP_ERR_NOT_FOUND || assets_err == ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "没有本地资源包：热点动画走推流（烧 assets.pack 可显著省带宽）");
    }

    /* 音频：ES8311 + I2S 喇叭，触摸反馈的小黄鸭音效。
     * 放在网络之前是因为它只依赖 I2C0/GPIO，初始化 ~50 ms；失败也不影响其他模块。 */
    const esp_err_t audio_err = audio_out_init();
    if (audio_err != ESP_OK) {
        ESP_LOGW(TAG, "音频不可用：%s（触摸将只有画面反馈）", esp_err_to_name(audio_err));
    } else {
        /* 记住用户上次的静音/音量：静音是"环境不允许出声"的偏好，
         * 重启后自动恢复有声会直接吓到人。 */
        dsh_hal_audio_restore();
        dsh_hal_audio_state_t as = {.muted = false, .volume = 80};
        dsh_hal_audio_get_state(&as);
        ESP_LOGI(TAG, "音频状态：%s，音量 %d", as.muted ? "静音" : "有声", as.volume);
        /* UI 已经创建好了，把胶囊上的默认值刷成 NVS 里的真实值。 */
        ui_stage_refresh_audio();
    }

    const esp_err_t net_err = net_link_start();
    if (net_err != ESP_OK && net_err != ESP_ERR_NOT_FOUND) {
        ESP_LOGE(TAG, "网络启动失败：%s（界面继续运行）", esp_err_to_name(net_err));
    }

    xTaskCreatePinnedToCore(lvgl_task, "lvgl", LVGL_TASK_STACK, NULL,
                            LVGL_TASK_PRIO, NULL, LVGL_TASK_CORE);

#if DSH_STRESS_TAP_MS > 0
    xTaskCreatePinnedToCore(stress_task, "stress", 4096, NULL, 4, NULL, 0);
#endif

    ESP_LOGI(TAG, "启动完成：LVGL 任务在 Core%d，周期 %dms", LVGL_TASK_CORE, LVGL_TASK_PERIOD_MS);
}