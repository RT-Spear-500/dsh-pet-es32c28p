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
#include "bsp/bsp_battery.h"
#include "bsp/bsp_display.h"
#include "driver/gpio.h"
#include "driver/rtc_io.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_sleep.h"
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
#include "voice/wake_word.h"
#include "led_status.h"
#include "idle_anim.h"
#include "power/power_mgr.h"
#include "power/deep_sleep.h"
#include "assets/local_play.h"
#include "pet_menu.h"
#include "app_debug.h"
#include "assets/demo_picture.h"
#include "frame/frame_decode.h"
#include "net/net_link.h"
#include "net/provisioning.h"
#include "net/serial_config.h"
#include "settings/net_config.h"
#include "nvs_flash.h"
#include "ui/ui_app.h"
#include "ui/ui_bubble.h"
#include "settings/app_settings.h"
#include "ui/ui_settings.h"
#include "ui/ui_stage.h"

static const char *TAG = "app";


/** 资源包版本不符等启动期问题：UI 就绪后弹一条气泡告诉用户怎么修。 */
static char s_assets_note[96];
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

#define VOICE_CHUNK_SAMPLES 320 /**< 20 ms @ 16 kHz */
#define VOICE_MAX_MS 10000      /**< 一句话最长 10 s，防止误按占满录音缓冲 */

/* 唤醒后自动录音（第 29 批）：不用按按钮，靠能量断句。
 * - 听到人声后，静音 800 ms 视为说完；
 * - 一直没听到人声（6 s）就放弃，别白占一次 ASR；
 * - 硬上限 12 s（比按住说话的 10 s 长一点，给"想一下再说"留余量）。 */
#define VOICE_AUTO_MAX_MS 12000
#define VOICE_AUTO_SILENCE_MS 800  /**< 说完后静音这么久收尾 */
#define VOICE_AUTO_NO_SPEECH_MS 6000 /**< 唤醒后最多等这么久开口（用户可停顿 2~3 s） */
#define VOICE_AUTO_SPEECH_PEAK 10 /**< 峰值阈值（‰）：底噪实测 4~8、正常说话 30~150，原来 20 对小声偏高，降到 10 */
#define VOICE_AUTO_PROMPT_GUARD_MS 250 /**< 唤醒提示音（release 108 ms + 房间混响/任务延迟）窗口不参与 VAD */
#define VOICE_AUTO_MIN_MS 600      /**< 短于这个就当成噪声，不送 ASR */
/** 唤醒自动录音的预录：听到人声前先留最近 500 ms，确认人声后连同预录一起上送。
 *  除了覆盖 VAD 200 ms 判定窗，还要盖住 250 ms 的提示音保护窗，这样用户一唤醒
 *  就开口、提示音还没播完时说的第一个字也不会丢。预录在 PSRAM（25×320 采样=16 KB），
 *  上行环 128 KB 一次补发留有很大余量。 */
#define VOICE_PREROLL_CHUNKS 25

static volatile bool s_rec_active; /**< 录音进行中（LVGL 任务读，用来画进度） */
static volatile bool s_rec_auto;
/** 唤醒后一直没人说话：voice_task 只置位，LVGL 任务负责上屏（LVGL 非线程安全）。 */
static volatile uint8_t s_voice_no_speech; /**< 唤醒后没人说话：voice_task 置位，LVGL 上屏 */

/** 互动菜单「睡觉」点出来的循环姿势：此时摸一下宠物 = 叫醒，而不是播点击回应。 */
static bool s_sleep_pose;
/** 进入睡觉姿势的时刻：local_play_current() 要等播放任务取走命令才更新，
 *  刚点完的头一拍读到的还是上一个动画（实测 22 ms 后守卫误判"被顶掉"）。 */
static uint32_t s_sleep_pose_ms;

/**
 * 互动菜单正在占用舞台（本地动作/睡姿）直到它播完回到待机循环。
 *
 * 为什么需要它：菜单动作是"用户主动点的"，必须完整播完 —— 但有三条路会来抢舞台：
 *   1) bridge 周期性下发 anim（local_play_start，非 force）→ 用 local_play_set_hold()
 *      挡住，播完再放开；
 *   2) 说话表情（气泡打字也算"在说话"）：菜单自己会弹一句提示气泡，打字期间会触发
 *      表情接管，把动作顶成"思考冒泡"（实测睡觉动作 20 ms 后就被顶掉）；
 *   3) 待机小动作：一次性动作期间本来就让位（one_shot_busy），睡姿另有 s_sleep_pose。
 */
static bool s_menu_stage;
/** 占用开始的时刻：作为兜底超时（防某段动画一直不结束把舞台永久占住）。 */
static uint32_t s_menu_stage_ms;
#define MENU_STAGE_TIMEOUT_MS 30000u


static volatile bool s_rec_stop;   /**< 松开：录音任务看到就收尾 */
static volatile int s_rec_level;   /**< 0..1000 峰值，给状态环 */
static volatile uint32_t s_rec_ms;
static TaskHandle_t s_voice_task;
static char s_pending_asr[112]; /**< 已识别、等待确认的文本 */

/*────────────────────────────────────────────────────────────────────────────
 * 气泡归属与自动收起
 *
 * 【为什么需要这一层】bridge 的 `state.pet.say` 叶子只是"最近说过什么"，
 * 它**不会自己清空**（web 端靠前端计时把气泡藏起来，叶子里的文本还在）。
 * 设备如果把每条台词都当永久内容，最后一句就会一直挂在气泡上 ——
 * 用户看到的就是"空闲时对话框一直被占用"。
 *
 * 规则：
 *   - **网络台词**（bridge 的 say）：寿命由 bridge 决定（它按 `duration` 把 say 置空），
 *     设备收到空台词就收起；若这一句还在打字/翻页，先记下，等放完再收
 *     （否则用户会看到半句话突然消失）。
 *   - **本地提示**（录音/识别/派活进度）：固定 BUBBLE_LOCAL_HOLD_MS 后收起，
 *     但录音中或确认闸开着时不动 —— 那是用户正在操作的界面。
 *──────────────────────────────────────────────────────────────────────────*/
typedef enum { BUBBLE_SRC_NONE = 0, BUBBLE_SRC_NET, BUBBLE_SRC_LOCAL } bubble_src_t;

#define BUBBLE_LOCAL_HOLD_MS 15000 /**< 本地提示停留时长；够读完成长文本（分页约 9 s） */
/**
 * 网络台词的**兜底**停留时长：bridge 没给 duration（toast）、或收起信号在链路
 * 上丢了（WS 重连/丢包）时，到点自动收起。
 *
 * 为什么不是"绝不超时"：say 叶子的到期由 bridge 收敛，但那是**链路正常**的前提；
 * 一旦那句 null 没送到（重连丢帧、老 bridge 不发 sayDurMs），气泡就永远停在最后
 * 一句 —— 用户看到的就是"接收到的消息不会自动过期"。
 * 为什么 12 s 不会截断长回复：到期时如果还在打字/翻页，`bubble_request_clear()`
 * 会把它标成 pending，等**整段放完**才真正收起（见 bubble_tick）。
 */
#define BUBBLE_NET_HOLD_MS 12000

static bubble_src_t s_bubble_src;
static bool s_bubble_clear_pending; /**< 网络说了"收"，但这一句还没播完 */
static uint32_t s_bubble_until_ms;  /**< 本地提示/网络台词到期时刻（0 = 不收） */

/* bridge 最近一次下发的分页停留策略（0 = 还没收到有效值，气泡保持默认 10 s/页 + 500 ms/字）。
 * 用它做"值没变就不重复调 API"的去重，避免每 15 拍都刷一行日志。 */
static uint32_t s_page_hold_ms;
static uint32_t s_page_per_char_ms;

static uint32_t app_now_ms(void) { return (uint32_t)(esp_timer_get_time() / 1000); }

/** 菜单动作开始时接管舞台（重复调用无副作用）。 */
static void menu_take_stage(void) {
    s_menu_stage = true;
    s_menu_stage_ms = app_now_ms();
    local_play_set_hold(true); /* 挡住 bridge 的 anim 轮换，让用户点的动作播完 */
}

/** 上屏一条气泡并**指定停留时长**（0 = 按来源规则：本地 15 s / 网络 12 s 兜底）。 */
static void bubble_show_hold(const char *text, bubble_src_t src, uint32_t hold_ms) {
    if (text == NULL || text[0] == '\0') {
        return;
    }
    s_bubble_src = src;
    s_bubble_clear_pending = false;
    uint32_t ms = hold_ms;
    if (ms == 0) {
        ms = (src == BUBBLE_SRC_LOCAL) ? BUBBLE_LOCAL_HOLD_MS : BUBBLE_NET_HOLD_MS;
    }
    s_bubble_until_ms = (ms != 0) ? (app_now_ms() + ms) : 0;
    ui_set_bubble_text(text);
    /* 一行一条：上板后能直接看出"气泡是被谁占用/什么时候收的"，比截图快。 */
    ESP_LOGI(TAG, "[bubble] %s %u B（停 %u ms）", (src == BUBBLE_SRC_NET) ? "net" : "local",
             (unsigned)strlen(text), (unsigned)ms);
}

/** 上屏一条气泡（停留时长按来源规则）。 */
static void bubble_show(const char *text, bubble_src_t src) { bubble_show_hold(text, src, 0); }

/** 真正收起气泡（调用方保证不是打字中）。 */
static void bubble_clear_now(void) {
    s_bubble_clear_pending = false;
    s_bubble_until_ms = 0;
    s_bubble_src = BUBBLE_SRC_NONE;
    ui_set_bubble_text("");
    ESP_LOGI(TAG, "[bubble] 收起");
}

/** 请求收起：打字/翻页中就等这一句放完再收。 */
static void bubble_request_clear(void) {
    if (s_bubble_src == BUBBLE_SRC_NONE) {
        return;
    }
    if (ui_bubble_is_typing()) {
        s_bubble_clear_pending = true;
        return;
    }
    bubble_clear_now();
}

/** LVGL 每拍调用：处理"等放完再收"和本地提示到期。 */
static void bubble_tick(void) {
    if (s_bubble_src == BUBBLE_SRC_NONE) {
        return;
    }
    if (s_bubble_clear_pending) {
        if (!ui_bubble_is_typing()) {
            bubble_clear_now();
        }
        return;
    }
    if (s_bubble_until_ms != 0 && (int32_t)(app_now_ms() - s_bubble_until_ms) >= 0) {
        /* 录音/确认期间不收：那是用户正在操作的画面。 */
        if (!s_rec_active && !ui_stage_confirm_visible()) {
            bubble_request_clear();
        }
    }
}

/*────────────────────────────────────────────────────────────────────────────
 * M7：板载设置页（声音、息屏、亮度、状态灯、WiFi 省电、电池分压比、系统）
 *
 * 设置值持久化在 app_settings（NVS "pet_cfg"）；音量/静音仍由 HAL 持久化。
 * 设置页本身在共享 UI 里（ui_settings.c），这里只负责"值从哪来、改完怎么应用"。
 *──────────────────────────────────────────────────────────────────────────*/

/** 设置页显示状态：把"当前真值"投影成 UI 要的字段（打开时 + 可见期间定时刷新）。 */
static void settings_fill_state(ui_settings_state_t *st)
{
    memset(st, 0, sizeof(*st));
    const app_settings_t *cfg = app_settings_get();

    dsh_hal_audio_state_t aud = {0};
    dsh_hal_audio_get_state(&aud);
    st->volume = aud.volume;
    st->muted = aud.muted;

    st->dim_s = (int)cfg->dim_after_s;
    st->bright = (int)cfg->awake_pct;
    st->led_level = (int)cfg->led_level;
    st->wifi_ps = cfg->wifi_ps != 0;
    st->batt_div = (int)cfg->batt_div;

    /* 电池信息：无电池时也把 ADC 原始电压给出来，方便用户按万用表标定分压比。 */
    int adc_mv = 0;
    int bat_mv_raw = 0;
    const bool have_raw = bsp_battery_read_raw(&adc_mv, &bat_mv_raw);
    int mv = 0;
    int pct = 0;
    const bool valid = bsp_battery_read(&mv, &pct);
    st->batt_valid = valid;
    st->batt_adc_mv = have_raw ? adc_mv : 0;
    st->batt_mv = valid ? mv : (have_raw ? bat_mv_raw : 0);
    st->batt_percent = valid ? pct : 0;
    st->idle_anim = cfg->idle_anim != 0;
    st->sleep_after_s = (int)cfg->sleep_after_s;
    st->show_fps = cfg->show_fps != 0;
    const net_config_t *nc = net_config_get();
    snprintf(st->ssid, sizeof(st->ssid), "%s", nc->ssid);

    net_link_status_t ns = {0};
    net_link_get_status(&ns);
    snprintf(st->info, sizeof(st->info), "固件 M7 | %s | IP %s | RSSI %d dBm | ps=%d",
             net_link_state_name(ns.state), ns.ip[0] != '\0' ? ns.ip : "-", (int)ns.rssi,
             (int)ns.ps_mode);
}

static void settings_refresh_ui(void)
{
    ui_settings_state_t st;
    settings_fill_state(&st);
    ui_settings_set_state(&st);
}

/** 把设置应用到底层模块：启动时一次；恢复默认/重启前也会用到。 */
static void settings_apply(void)
{
    const app_settings_t *cfg = app_settings_get();
    power_mgr_set_profile(cfg->awake_pct, (uint32_t)cfg->dim_after_s * 1000u,
                          (uint32_t)cfg->off_after_s * 1000u);
    led_status_set_level(cfg->led_level);
    bsp_battery_set_divider((int)cfg->batt_div);
    net_link_set_wifi_ps(cfg->wifi_ps != 0);
    idle_anim_set_enabled(cfg->idle_anim != 0); /* 闲时随机彩蛋动画开关 */
    ui_app_set_fps_enabled(cfg->show_fps != 0);
    ui_stage_refresh_audio(); /* 音量可能刚从 NVS 恢复：同步右上角声音胶囊 */
}

/**
 * 设置页条目回调。
 *
 * **所有范围夹紧/持久化都在这里**：UI 只发"加/减/切换"的意图，不持有真值。
 * delta 的含义按动作定义（见 ui_settings.h），这里再乘上各自的步长。
 */
static void on_settings_action(ui_set_action_t action, int delta, void *user)
{
    (void)user;
    const app_settings_t *cfg = app_settings_get();
    bool changed = false;

    switch (action) {
        case UI_SET_VOLUME: {
            /* 滑块给的是**绝对值**（0..100）：0 = 自动静音，拖出 0 = 自动解除静音。 */
            int v = delta;
            if (v < 0) {
                v = 0;
            } else if (v > 100) {
                v = 100;
            }
            dsh_hal_audio_set_volume(v);
            if (v == 0) {
                dsh_hal_audio_set_muted(true);
            } else {
                dsh_hal_audio_set_muted(false);
            }
            ui_stage_refresh_audio();
            break;
        }
        case UI_SET_MUTE: {
            dsh_hal_audio_state_t aud = {0};
            dsh_hal_audio_get_state(&aud);
            dsh_hal_audio_set_muted(!aud.muted);
            ui_stage_refresh_audio();
            break;
        }
        case UI_SET_DIM: {
            int idx = app_settings_dim_step_find() + delta;
            if (idx < 0) {
                idx = 0;
            } else if (idx >= app_settings_dim_step_count()) {
                idx = app_settings_dim_step_count() - 1;
            }
            int dim_s = 0;
            int off_s = 0;
            app_settings_dim_step(idx, &dim_s, &off_s);
            changed |= app_settings_set_dim_s(dim_s);
            changed |= app_settings_set_off_s(off_s);
            power_mgr_set_profile(cfg->awake_pct, (uint32_t)dim_s * 1000u, (uint32_t)off_s * 1000u);
            break;
        }
        case UI_SET_BRIGHT: {
            if (app_settings_set_awake_pct(cfg->awake_pct + delta * 10)) {
                changed = true;
                power_mgr_set_profile(cfg->awake_pct, (uint32_t)cfg->dim_after_s * 1000u,
                                      (uint32_t)cfg->off_after_s * 1000u);
            }
            break;
        }
        case UI_SET_LED: {
            static const char *const names[] = {"关", "低", "中", "高"};
            if (app_settings_set_led_level(delta)) {
                changed = true;
                led_status_set_level(cfg->led_level);
                char note[24];
                snprintf(note, sizeof(note), "状态灯：%s", names[cfg->led_level]);
                bubble_show(note, BUBBLE_SRC_LOCAL);
            }
            break;
        }
        case UI_SET_WIFI_PS:
            if (app_settings_set_wifi_ps(!cfg->wifi_ps)) {
                changed = true;
                net_link_set_wifi_ps(cfg->wifi_ps != 0);
                bubble_show(cfg->wifi_ps ? "WiFi 省电已打开（推流可能变慢）" : "WiFi 省电已关闭",
                            BUBBLE_SRC_LOCAL);
            }
            break;
        case UI_SET_BATT_DIV:
            if (app_settings_set_batt_div((int)cfg->batt_div + delta * 100)) {
                changed = true;
                bsp_battery_set_divider((int)cfg->batt_div);
            }
            break;
        case UI_SET_IDLE_ANIM:
            if (app_settings_set_idle_anim(!cfg->idle_anim)) {
                changed = true;
                idle_anim_set_enabled(cfg->idle_anim != 0);
                bubble_show(cfg->idle_anim ? "待机小动作：开（闲着会自己玩）" : "待机小动作：关",
                            BUBBLE_SRC_LOCAL);
            }
            break;
        case UI_SET_SLEEP: {
            /* 轮换当前息屏档位允许的自动关机时间（候选不短于息屏时间）。 */
            const int n = app_settings_sleep_step_count();
            int idx = 0;
            for (int i = 0; i < n; i++) {
                if ((int)cfg->sleep_after_s == app_settings_sleep_step(i)) {
                    idx = i;
                    break;
                }
            }
            const int next = app_settings_sleep_step((idx + 1) % n);
            if (app_settings_set_sleep_after(next)) {
                changed = true;
                char note[64];
                if (next == 0) {
                    snprintf(note, sizeof(note), "自动关机：关");
                } else if (next < 3600) {
                    snprintf(note, sizeof(note), "自动关机：息屏 %d 分钟后", next / 60);
                } else {
                    snprintf(note, sizeof(note), "自动关机：息屏 %d 小时后", next / 3600);
                }
                bubble_show(note, BUBBLE_SRC_LOCAL);
            }
            break;
        }
        case UI_SET_SHOW_FPS:
            if (app_settings_set_show_fps(!cfg->show_fps)) {
                changed = true;
                ui_app_set_fps_enabled(cfg->show_fps != 0);
            }
            break;
        case UI_SET_PROVISION:
            /* 重启进配网模式：不在运行期热切 WiFi（STA 断开风暴 + net_task 重入不值得）。
             * 配网方式：USB 串口（provision.ps1）/ TF 卡 wifi.conf /（可选）SoftAP 网页。 */
            net_config_request_provision();
            bubble_show("正在进入配网模式：USB 连电脑或用 TF 卡", BUBBLE_SRC_LOCAL);
            ESP_LOGI(TAG, "[settings] 请求配网：重启进入配网模式（串口 / TF 卡）");
            vTaskDelay(pdMS_TO_TICKS(400));
            esp_restart();
            break;
        case UI_SET_REBOOT:
            app_settings_save();
            bubble_show("正在重启…", BUBBLE_SRC_LOCAL);
            ESP_LOGW(TAG, "[cfg] 用户从设置页重启");
            vTaskDelay(pdMS_TO_TICKS(200));
            esp_restart();
            break;
        case UI_SET_RESET:
            app_settings_reset();
            settings_apply();
            ui_stage_refresh_audio();
            bubble_show("已恢复默认设置", BUBBLE_SRC_LOCAL);
            changed = true;
            break;
        default:
            break;
    }

    if (changed) {
        app_settings_save();
        settings_refresh_ui();
    }
    static const char *const kLedNames[] = {"关", "低", "中", "高"};
    ESP_LOGI(TAG, "[settings] 动作=%d delta=%d → 音量 %d%%（%s），息屏 %u/%u s，亮度 %u%%，灯 %s，"
                  "WiFi 省电 %s，分压比 %u/1000，待机小动作 %s，FPS %s%s",
             (int)action, delta, audio_out_get_volume(), audio_out_is_muted() ? "静音" : "有声",
             (unsigned)cfg->dim_after_s, (unsigned)cfg->off_after_s, (unsigned)cfg->awake_pct,
             kLedNames[cfg->led_level], cfg->wifi_ps ? "开" : "关", (unsigned)cfg->batt_div,
             cfg->idle_anim ? "开" : "关", cfg->show_fps ? "开" : "关",
             changed ? "，已保存" : "");
}

/** MENU 按钮 / 底部上滑：弹出「互动菜单」（Dock）。返回 false = 让 UI 自己滑出 Dock。 */
static bool on_open_menu(void *user)
{
    (void)user;
    if (s_rec_active) {
        bubble_show("先松开说话，再开菜单", BUBBLE_SRC_LOCAL);
        return true;
    }
    if (ui_settings_visible()) {
        ui_settings_hide(); /* 设置页开着时再按 MENU = 收起（和 Dock 的开关语义一致） */
        return true;
    }
    if (ui_stage_confirm_visible()) {
        ui_stage_hide_confirm();
    }
    power_mgr_note_activity(); /* 暗屏时按 MENU 先点亮 */
    ESP_LOGI(TAG, "[menu] 打开互动菜单（MENU 按钮 / 底部上滑）");
    return false; /* 交给 ui_app 弹 Dock（它才是 UI 的唯一 owner） */
}
/** 舞台提示（静音/音量切换等）转发到统一气泡：走 bubble_show 才有寿命/归属。
 *
 * 不注册这个回调时，`ui_app.c` 的默认实现直接调 `ui_set_bubble_text()` —— 绕过了
 * main 的气泡所有权，于是"已静音（…）"这类提示会一直挂在屏幕上不消失（用户反馈的 bug）。 */
static void on_stage_notice(const char *text, void *user) {
    (void)user;
    bubble_show(text, BUBBLE_SRC_LOCAL);
}

static void on_ptt_press(void *user) {
    (void)user;
    /* M5：按住说话。前置条件在**LVGL 上下文**里检查（这里能直接更新 UI），
     * 录音本身交给 voice_task —— 它要 20 ms 一拍地读 I2S，不能占着 LVGL 任务。 */
    net_link_status_t st = {0};
    net_link_get_status(&st);
    if (st.state != NET_LINK_READY) {
        bubble_show("还没连上电脑，先等等", BUBBLE_SRC_LOCAL);
        return;
    }
    if (!audio_in_ready()) {
        bubble_show("麦克风不可用", BUBBLE_SRC_LOCAL);
        return;
    }
    if (s_rec_active) {
        return;
    }
    /* 正在等确认时又按住说话 = 放弃这次确认，重新说一句。 */
    if (ui_stage_confirm_visible()) {
        ui_stage_hide_confirm();
    }
    s_rec_stop = false;
    s_rec_level = 0;
    s_rec_ms = 0;
    s_rec_active = true;
    /* 新一句开始：上一句迟到的识别结果作废（见 net_link_audio_begin 注释）。 */
    net_link_audio_begin();
    audio_out_stream_reset(); /* 按住说话同样先打断正在播的 TTS */
    bubble_show("我在听…松开结束", BUBBLE_SRC_LOCAL);
    ui_set_mood(UI_MOOD_THINKING);
    /* 让唤醒监听先停下：两边不能同时读同一个 I2S DMA。voice_task 开录前还会
     * 再 park_wait 确认一次，这里只是尽早发暂停请求、少抢几帧。 */
    wake_word_pause();
    xTaskNotifyGive(s_voice_task);
}

static void on_ptt_release(void *user) {
    (void)user;
    if (!s_rec_active) {
        return;
    }
    s_rec_stop = true;
    bubble_show("识别中…", BUBBLE_SRC_LOCAL);
}

/** 唤醒命中后自动开录（不用按住）；失败时把麦克风还给监听。 */
static void voice_start_auto(void) {
    if (s_rec_active || s_voice_task == NULL) {
        wake_word_resume();
        return;
    }
    s_rec_auto = true;
    s_rec_stop = false;
    s_rec_level = 0;
    s_rec_ms = 0;
    s_rec_active = true;
    /* 新一句开始：上一句迟到的识别结果作废。 */
    net_link_audio_begin();
    /* 开始录音先停掉正在播的 TTS（bridge 收到 asr_begin 也会取消朗读）：
     * 不打断的话喇叭声会盖住提示音和用户的话，自动录音的 6 s 无人声窗口
     * 也会在 TTS 播放期间白白流逝（实测播 13.5 s 回答时喊唤醒，6 s 后放弃）。 */
    audio_out_stream_reset();
    xTaskNotifyGive(s_voice_task);
}

/** 处理一次唤醒命中（LVGL 上下文）：提示音 + 气泡 + 自动录音。 */
static void handle_wake_event(int32_t cmd, int32_t prob) {
    power_mgr_note_activity(); /* 用户喊了一声 = 交互，屏幕先亮 */
    net_link_status_t st = {0};
    net_link_get_status(&st);
    if (st.state != NET_LINK_READY) {
        ESP_LOGW(TAG, "[wake] 命中（cmd=%d）但网络没连上，跳过", (int)cmd);
        wake_word_resume();
        return;
    }
    if (s_rec_active || s_voice_task == NULL) {
        ESP_LOGW(TAG, "[wake] 命中但正在录音/录音任务不可用，跳过");
        wake_word_resume();
        return;
    }
    if (ui_settings_visible()) {
        ESP_LOGI(TAG, "[wake] 设置页打开中，忽略命中");
        wake_word_resume();
        return;
    }
    if (ui_stage_confirm_visible()) {
        ui_stage_hide_confirm(); /* 新说的一句覆盖还没确认的旧结果 */
    }
    ESP_LOGI(TAG, "[wake] 唤醒命中（cmd=%d prob=%d.%03d）：提示音 + 自动录音%s", (int)cmd,
             (int)prob / 1000, (int)prob % 1000,
             audio_out_stream_busy() ? "（打断正在播放的 TTS）" : "");
    dsh_hal_audio_play(DSH_HAL_SOUND_RELEASE);
    bubble_show("我在听…说完停一下", BUBBLE_SRC_LOCAL);
    ui_set_mood(UI_MOOD_THINKING);
    voice_start_auto();
}

static void on_menu_tap(void *user) {
    (void)user;
    ESP_LOGI(TAG, "[menu] 点菜单 —— Dock 由 UI 自己滑出，这里只做通知");
}

/*────────────────────────────────────────────────────────────────────────────
 * 互动菜单：让"只能主动触发"的动作也能在板子上看到
 *
 * 资源包里有 115 个动画，但 睡觉 / 吃饭 / 玩耍 / 工作 / 余额 / 点击回应 这些是
 * "状态/回应"类：idle_anim 用前缀黑名单把它们排除（它们属于别的状态机，随机播会
 * 显得错乱），bridge 也只会在干活/说话/摸头时下发对应动画 —— 结果用户永远点不到。
 * 所以 Dock 里每一项都是「让它做点什么」：点一下本地直接播，不等网络。
 * 选片逻辑在 pet_menu.c（按前缀分类 + 随机），这里只负责播放/气泡/状态。
 *──────────────────────────────────────────────────────────────────────────*/

/** 录音期间先别播动作：会和"按住说话"抢舞台，用户也听不清。 */
static bool menu_blocked(const char *what) {
    if (s_rec_active) {
        bubble_show("先松开说话，再玩", BUBBLE_SRC_LOCAL);
        ESP_LOGW(TAG, "[menu] %s：录音中，忽略", what);
        return true;
    }
    return false;
}

/** 播一个菜单动作（用户主动点的，绕开说话表情的 hold）。 */
static void menu_play(const local_anim_t *anim, bool loop, const char *hint) {
    if (anim == NULL) {
        bubble_show("资源包里没有这个动画", BUBBLE_SRC_LOCAL);
        return;
    }
    menu_take_stage();
    if (!local_play_start_override(anim->name, 0, loop)) {
        bubble_show("播放失败：资源包没准备好", BUBBLE_SRC_LOCAL);
        return;
    }
    s_sleep_pose = false;
    if (hint != NULL && hint[0] != '\0') {
        bubble_show(hint, BUBBLE_SRC_LOCAL);
    }
    ESP_LOGI(TAG, "[menu] 播 %s（%s）", anim->name, loop ? "循环" : "一次");
}

/** 睡觉：睡觉-开始（若在）→ 睡觉-循环（链式）；摸一下宠物醒来。 */
static void menu_sleep(void) {
    if (menu_blocked("睡觉")) {
        return;
    }
    const local_anim_t *cycle = pet_menu_sleep_loop();
    if (cycle == NULL) {
        bubble_show("资源包里没有睡觉动画", BUBBLE_SRC_LOCAL);
        return;
    }
    const local_anim_t *start = pet_menu_sleep_start();
    menu_take_stage();
    s_sleep_pose = true;
    s_sleep_pose_ms = app_now_ms();
    ui_set_mood(UI_MOOD_SLEEPING); /* 状态灯也跟着变成 SLEEPING（全黑，见 led_status） */
    if (start != NULL) {
        /* 先躺下，播完直接接循环 —— 中间不回落待机（否则会先站起来再躺下）。 */
        local_play_start_override(start->name, 0, false);
        local_play_queue_next(cycle->name, 0, true);
        ESP_LOGI(TAG, "[menu] 睡觉：%s → %s（循环，点宠物叫醒）", start->name, cycle->name);
    } else {
        local_play_start_override(cycle->name, 0, true);
        ESP_LOGI(TAG, "[menu] 睡觉：%s（循环，点宠物叫醒）", cycle->name);
    }
    bubble_show("睡着了…点一下叫醒", BUBBLE_SRC_LOCAL);
}

/** 醒来：睡觉-起来（若在）→ 待机循环。 */
static void menu_wake(void) {
    const local_anim_t *wake = pet_menu_sleep_wake();
    s_sleep_pose = false;
    s_sleep_pose_ms = 0;
    menu_take_stage(); /* 起来这段也要完整播完，别被 bridge 的 anim 半路顶掉 */
    ui_set_mood(UI_MOOD_IDLE);
    if (wake != NULL) {
        local_play_start_override(wake->name, 0, false);
        ESP_LOGI(TAG, "[menu] 醒来：%s", wake->name);
        bubble_show("睡醒啦！", BUBBLE_SRC_LOCAL);
        return;
    }
    const local_anim_t *idle = pet_menu_idle_anim();
    if (idle != NULL) {
        local_play_start_override(idle->name, 0, true);
        ESP_LOGI(TAG, "[menu] 醒来（无 睡觉-起来）：回 %s", idle->name);
    } else {
        local_play_stop();
        ESP_LOGI(TAG, "[menu] 醒来（无 睡觉-起来/待机动画）：停播");
    }
    bubble_show("睡醒啦！", BUBBLE_SRC_LOCAL);
}

/** 分类随机：吃饭/玩耍/工作/余额/回应/节日/特效/日常。 */
static void menu_random(pet_menu_item_t item) {
    if (menu_blocked(pet_menu_name(item))) {
        return;
    }
    /* 工作/余额是"语义状态"类：随机播一段更自然的是同样带工作状态的动画。 */
    if (item == PET_MENU_WORK) {
        ui_set_mood(UI_MOOD_WORKING);
    }
    const local_anim_t *anim = pet_menu_pick(item);
    menu_play(anim, false, pet_menu_hint(item));
    ESP_LOGI(TAG, "[menu] %s 分类命中 %s", pet_menu_name(item), anim != NULL ? anim->name : "(空)");
}

static bool s_picture_pending;
static bool s_picture_network_owned;
static uint32_t s_picture_hold_ms;

/** 提交静帧图片后台解码，并保留其输入缓冲直到结果取回。 */
static bool picture_show(const uint8_t *jpeg, size_t len, uint32_t show_ms, bool network_owned) {
    if (s_picture_pending) {
        if (network_owned) {
            net_link_image_release();
        }
        return false;
    }
    /* 旧图仍指向同一个常驻缓冲，必须先收起再允许后台任务写入。 */
    ui_stage_hide_picture();
    if (!frame_decode_image(jpeg, len)) {
        if (network_owned) {
            net_link_image_release();
        }
        bubble_show("图片解不开", BUBBLE_SRC_LOCAL);
        ESP_LOGW(TAG, "[pic] 图片未能提交解码（%u 字节）", (unsigned)len);
        return false;
    }
    s_picture_pending = true;
    s_picture_network_owned = network_owned;
    s_picture_hold_ms = show_ms == 0 ? 6000u : show_ms;
    return true;
}

/** 在 LVGL 任务中取回后台解码结果并更新图片浮层。 */
static void picture_take_result(void) {
    bool success = false;
    const lv_image_dsc_t *dsc = NULL;
    uint16_t w = 0;
    uint16_t h = 0;
    if (!frame_decode_image_take(&success, &dsc, &w, &h)) {
        return;
    }
    const bool network_owned = s_picture_network_owned;
    s_picture_pending = false;
    s_picture_network_owned = false;
    if (network_owned) {
        net_link_image_release();
    }
    if (!success) {
        bubble_show("图片解不开", BUBBLE_SRC_LOCAL);
        ESP_LOGW(TAG, "[pic] 后台解码失败");
        return;
    }
    ui_stage_show_picture(dsc, s_picture_hold_ms);
    power_mgr_note_activity();
    ESP_LOGI(TAG, "[pic] 展示图片 %ux%u，%u ms 后自动收起（点一下立刻收起）", (unsigned)w, (unsigned)h,
             (unsigned)s_picture_hold_ms);
}

static void on_dock_item(int index, void *user) {
    (void)user;
    power_mgr_note_activity(); /* 暗屏时点菜单先点亮 */
    const pet_menu_item_t item = (pet_menu_item_t)index;

    if (item == PET_MENU_SETTINGS) {
        settings_refresh_ui();
        ui_settings_show();
        ESP_LOGI(TAG, "[settings] 从互动菜单进入设置页");
        return;
    }
    if (item == PET_MENU_SLEEP) {
        menu_sleep();
        return;
    }
    if (item == PET_MENU_WAKE) {
        menu_wake();
        return;
    }
    if (item == PET_MENU_WHISPER) {
        if (menu_blocked("碎碎念")) {
            return;
        }
        ui_set_mood(UI_MOOD_THINKING);
        if (net_link_send_cmd("whisper")) {
            bubble_show("让我碎碎念一下…", BUBBLE_SRC_LOCAL);
            ESP_LOGI(TAG, "[menu] 碎碎念：已请求 bridge whisper（台词/配图随 say 回来）");
        } else {
            ui_set_mood(UI_MOOD_IDLE);
            bubble_show("网络断开：碎碎念要连上电脑端", BUBBLE_SRC_LOCAL);
            ESP_LOGW(TAG, "[menu] 碎碎念：未连接，请求未发出");
        }
        return;
    }
    if (item == PET_MENU_IMAGE) {
        if (menu_blocked("图片")) {
            return;
        }
        /* 双保险：内置演示图立刻上屏（离线也能看），同时向 bridge 要一张桌面配图；
         * 配图到达后（kind=0x04）会覆盖演示图 —— 这就是"回复附带宠物显示的图片"。 */
        picture_show(demo_picture_jpeg, demo_picture_jpeg_len, 8000, false);
        if (net_link_send_cmd_image(NULL)) {
            bubble_show("给你看张图（桌面配图稍后到）", BUBBLE_SRC_LOCAL);
            ESP_LOGI(TAG, "[menu] 图片：内置演示图 + 请求 bridge 随机配图");
        } else {
            bubble_show("先看内置图（电脑端没连上）", BUBBLE_SRC_LOCAL);
            ESP_LOGW(TAG, "[menu] 图片：bridge 未连接，只展示内置演示图");
        }
        return;
    }
    if (item >= PET_MENU_FOOD && item < PET_MENU_COUNT) {
        menu_random(item);
        return;
    }
    ESP_LOGW(TAG, "[menu] 未知菜单条目 %d", index);
}

/*────────────────────────────────────────────────────────────────────────────
 * M5：语音入口 —— 录音任务 + 识别结果 + 确认闸
 *
 * 三拍：
 *   1) 按住「HOLD」→ voice_task 从 ES8311 ADC 读 16 kHz PCM，随手丢进
 *      net_link 的上行环（net_task 分片发给 bridge）；
 *   2) 松开 → asr_commit → bridge 调 ASR，回 `asr_text`；
 *   3) 文字上屏 + 底部「派活 / 对话 / 算了」三个大按钮 —— **识别结果必须经人
 *      确认**才发给 DSH（错一个字的代价可能很大）；「对话」只走 /chat，不派活
 *      （M7.16 从 Dock 菜单移到这里：识别完再决定"这句是活儿还是一句话"）。
 *──────────────────────────────────────────────────────────────────────────*/

/** 把一块 PCM 塞进上行环（满了只提示一次，不阻塞录音）。 */
static void voice_upload_pcm(const int16_t *pcm, size_t count)
{
    if (!net_link_audio_push(pcm, count)) {
        static bool warned;
        if (!warned) {
            warned = true;
            ESP_LOGW(TAG, "[voice] 上行环满，采样被丢弃（网络跟不上）");
        }
    }
}

/** 录音任务：等通知 → 开 RX → 读 20 ms 一块 → 松手收尾 → asr_commit。 */
static void voice_task(void *arg) {
    (void)arg;
    static int16_t chunk[VOICE_CHUNK_SAMPLES];
    /* 预录缓冲放 PSRAM（10×320 采样 = 6.4 KB）：内部 RAM 太紧，不能占 .bss。 */
    int16_t *pre_roll = heap_caps_malloc(VOICE_PREROLL_CHUNKS * VOICE_CHUNK_SAMPLES * sizeof(int16_t),
                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (pre_roll == NULL) {
        ESP_LOGW(TAG, "[voice] 预录缓冲分配失败，退回边录边传");
    }
    uint16_t pre_len[VOICE_PREROLL_CHUNKS];
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        const bool auto_mode = s_rec_auto;
        /* 唤醒监听常开着 RX：录音不再自己开关 I2S，而是从唤醒模块的共享环取 PCM
         * （同一条 I2S 通路，电平与监听一致；切换 RX 会导致录音电平异常小）。
         * 唤醒不可用时退回原来的"自己开 RX"路径。 */
        const bool use_wake = wake_word_is_ready();
        if (use_wake) {
            wake_word_capture_begin();
        } else {
            wake_word_park_wait(300);
        }
        if (!use_wake && !audio_in_start()) {
            ESP_LOGE(TAG, "[voice] 启动录音失败");
            net_link_audio_abort();
            s_rec_active = false;
            s_rec_auto = false;
            wake_word_resume();
            continue;
        }
        s_rec_ms = 0;
        s_rec_stop = false;
        ESP_LOGI(TAG, "[voice] 开始录音（%s）", auto_mode ? "唤醒自动，靠静音断句" : "按住说话");
        int timeouts = 0;
        uint32_t silence_ms = 0; /* 自动模式：说完后的静音累计 */
        uint32_t speech_ms = 0;  /* 自动模式：连续超过阈值的语音累计（防提示音误触发） */
        bool heard = false;      /* 自动模式：是否听到过人声 */
        int peak_max = 0;        /* 本次录音最大电平（诊断用） */
        uint32_t peak_at_ms = 0; /* 峰值出现的时刻（诊断用） */
        uint32_t loud_frames = 0; /* 高于阈值的帧数（诊断用） */
        uint32_t loud_run_ms = 0; /* 当前连续高于阈值的时长 */
        uint32_t loud_run_max = 0;/* 最长连续高于阈值（查音频是否被切成碎片） */
        uint32_t loud_first_ms = 0;
        uint32_t loud_last_ms = 0;
        uint32_t guard_peak_max = 0; /* 提示音保护窗里的最大电平（诊断用） */
        uint32_t frames_ge8 = 0;     /* 阈值分布（诊断用，只统计保护窗之后） */
        uint32_t frames_ge12 = 0;
        uint32_t frames_ge16 = 0;
        uint32_t frames_ge20 = 0;
        uint32_t frames_ge30 = 0;
        size_t pre_head = 0;
        size_t pre_count = 0;
        const uint32_t max_ms = auto_mode ? VOICE_AUTO_MAX_MS : VOICE_MAX_MS;
        while (!s_rec_stop && s_rec_ms < max_ms) {
            const int got = use_wake ? wake_word_capture_read(chunk, VOICE_CHUNK_SAMPLES, 200)
                                     : audio_in_read(chunk, VOICE_CHUNK_SAMPLES);
            if (got <= 0) {
                if (++timeouts > 100) { /* 2 s 读不到数据 → 放弃（别卡死在这） */
                    ESP_LOGW(TAG, "[voice] 录音读超时，提前收尾");
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(20));
                continue;
            }
            timeouts = 0;
            int peak = 0;
            for (int i = 0; i < got; i++) {
                const int v = chunk[i] < 0 ? -chunk[i] : chunk[i];
                if (v > peak) {
                    peak = v;
                }
            }
            s_rec_level = (peak * 1000) / 32768;
            if (s_rec_level > 1000) {
                s_rec_level = 1000;
            }
            const bool was_heard = heard;
            /* 自动模式还没听到人声：先放进本地预录环，不往 bridge 送。 */
            if (auto_mode && !was_heard && pre_roll != NULL) {
                if (pre_count == VOICE_PREROLL_CHUNKS) {
                    pre_head = (pre_head + 1) % VOICE_PREROLL_CHUNKS;
                    pre_count--;
                }
                const size_t slot = (pre_head + pre_count) % VOICE_PREROLL_CHUNKS;
                memcpy(pre_roll + slot * VOICE_CHUNK_SAMPLES, chunk, (size_t)got * sizeof(int16_t));
                pre_len[slot] = (uint16_t)got;
                pre_count++;
            }
            const uint32_t frame_ms = (uint32_t)((got * 1000) / 16000);
            const uint32_t frame_start_ms = s_rec_ms;
            s_rec_ms += frame_ms;
            const bool vad_guard = auto_mode && frame_start_ms < VOICE_AUTO_PROMPT_GUARD_MS;
            if (s_rec_level > peak_max) {
                peak_max = s_rec_level;
                peak_at_ms = s_rec_ms;
            }
            if (vad_guard) {
                if (s_rec_level > guard_peak_max) {
                    guard_peak_max = s_rec_level;
                }
            } else if (auto_mode) {
                if (s_rec_level >= 8) frames_ge8++;
                if (s_rec_level >= 12) frames_ge12++;
                if (s_rec_level >= 16) frames_ge16++;
                if (s_rec_level >= 20) frames_ge20++;
                if (s_rec_level >= 30) frames_ge30++;
                if (s_rec_level >= VOICE_AUTO_SPEECH_PEAK) {
                    loud_frames++;
                    loud_run_ms += frame_ms;
                    if (loud_run_ms > loud_run_max) {
                        loud_run_max = loud_run_ms;
                    }
                    if (loud_first_ms == 0) {
                        loud_first_ms = s_rec_ms;
                    }
                    loud_last_ms = s_rec_ms;
                } else {
                    loud_run_ms = 0;
                }
            }
            /* 唤醒自动录音：听不到人声就早点放弃；听到后静音 800 ms 收尾。 */
            if (auto_mode) {
                if (!vad_guard) {
                    if (s_rec_level >= VOICE_AUTO_SPEECH_PEAK) {
                        if (!heard) {
                            speech_ms += frame_ms;
                            if (speech_ms >= 200) {
                                heard = true;
                                silence_ms = 0;
                            }
                        } else {
                            silence_ms = 0;
                        }
                    } else if (heard) {
                        silence_ms += frame_ms;
                        if (silence_ms >= VOICE_AUTO_SILENCE_MS) {
                            ESP_LOGI(TAG, "[voice] 静音 %u ms，自动收尾", (unsigned)silence_ms);
                            break;
                        }
                    } else {
                        /* 没超过阈值时按同等时长衰减：稀疏噪声不会越积越多；说话中间的
                         * 正常换气不会被当成"没人说"。提示音窗口已经由 vad_guard 整段跳过。 */
                        speech_ms = (speech_ms > frame_ms) ? (speech_ms - frame_ms) : 0;
                    }
                }
                if (s_rec_ms >= VOICE_AUTO_MAX_MS) {
                    ESP_LOGI(TAG, "[voice] 到达自动录音上限 %d ms，收尾", VOICE_AUTO_MAX_MS);
                    break;
                }
            if (!heard && s_rec_ms >= VOICE_AUTO_NO_SPEECH_MS) {
                    ESP_LOGW(TAG, "[voice] 唤醒后 %d s 没听到人声，放弃",
                             VOICE_AUTO_NO_SPEECH_MS / 1000);
                    break;
                }
            }
            /* 什么时候把这 20 ms 交给 bridge：
             * - 按住说话：一直传；
             * - 自动模式：听到人声那一拍把预录（含本帧）按顺序补发，之后一直传。 */
            const bool just_heard = auto_mode && !was_heard && heard;
            if (just_heard) {
                ESP_LOGI(TAG, "[voice] 听到人声：第 %u ms，开始上行（预录 %u 块）",
                         (unsigned)s_rec_ms, (unsigned)pre_count);
            }
            if (!auto_mode || pre_roll == NULL || was_heard) {
                voice_upload_pcm(chunk, (size_t)got);
            } else if (just_heard) {
                for (size_t i = 0; i < pre_count; i++) {
                    const size_t slot = (pre_head + i) % VOICE_PREROLL_CHUNKS;
                    voice_upload_pcm(pre_roll + slot * VOICE_CHUNK_SAMPLES, pre_len[slot]);
                }
                pre_count = 0;
                pre_head = 0;
            }
        }
        if (use_wake) {
            wake_word_capture_end();
        } else {
            audio_in_stop();
        }
        s_rec_active = false;
        s_rec_level = 0;
        const uint32_t rec_ms = s_rec_ms;
        ESP_LOGI(TAG, "[voice] 录音结束：%u ms，上送 %.1f KB，峰值电平 %d（%s）", (unsigned)rec_ms,
                 (double)(rec_ms * 32) / 1000.0, peak_max, use_wake ? "共享环" : "自开 RX");
        if (auto_mode) {
            /* 排查"说话了却没听到"：看高于阈值的帧数、最长连续时长、首末时刻与峰值位置。
             * 峰值 154 但最长连续 <200 ms 说明声音被切碎/只是瞬时噪声；首末都在末尾
             * 说明说话时间不在录音窗口内。 */
            ESP_LOGI(TAG,
                     "[voice] VAD：阈值 %d‰；提示音窗 %u ms 峰值 %u；≥阈值帧 %u（最长连续 %u ms）；"
                     "首/末 %u/%u ms；峰值 %d @ %u ms；≥8/12/16/20/30 帧 %u/%u/%u/%u/%u",
                     VOICE_AUTO_SPEECH_PEAK, (unsigned)VOICE_AUTO_PROMPT_GUARD_MS,
                     (unsigned)guard_peak_max, (unsigned)loud_frames, (unsigned)loud_run_max,
                     (unsigned)loud_first_ms, (unsigned)loud_last_ms, peak_max,
                     (unsigned)peak_at_ms, (unsigned)frames_ge8, (unsigned)frames_ge12,
                     (unsigned)frames_ge16, (unsigned)frames_ge20, (unsigned)frames_ge30);
        }
        if (auto_mode && rec_ms < VOICE_AUTO_MIN_MS) {
            ESP_LOGW(TAG, "[voice] 自动录音太短（%u ms），不送 ASR", (unsigned)rec_ms);
            net_link_audio_abort();
        } else if (auto_mode && !heard) {
            /* 一直没听到人声：别把 6 s 静音送给 ASR（实测会认出上一次的话）。 */
            ESP_LOGW(TAG, "[voice] 唤醒后没听到人声，不送 ASR（避免静音被瞎猜）");
            s_voice_no_speech = 1;
            net_link_audio_abort();
        } else {
            net_link_audio_commit(rec_ms);
        }
        s_rec_auto = false;
        /* 录音结束：麦克风交还给唤醒监听。 */
        wake_word_resume();
    }
}

/** 处理一条语音事件（LVGL 上下文）。 */
static void handle_voice_event(const net_voice_event_t *ev) {
    power_mgr_note_activity(); /* 语音事件=用户在操作，屏幕不该正巧变暗 */
    /* 已经开始录下一句：上一句的结果/失败都过期了，别再上屏（用户反馈的
     * "识别显示出上一次的识别内容"就是这里漏掉的时序）。utt 正常时
     * net_link 已经按序号挡过一次，这里是没带 utt / 更早版本的第二道闸。 */
    if (s_rec_active && (ev->type == NET_VOICE_ASR_TEXT || ev->type == NET_VOICE_ASR_FAIL)) {
        ESP_LOGW(TAG, "[voice] 正在录下一句，忽略上一句的识别%s：%s",
                 ev->type == NET_VOICE_ASR_TEXT ? "结果" : "失败", ev->text);
        return;
    }
    if (ev->type == NET_VOICE_ASR_TEXT) {
        if (ev->text[0] == '\0') {
            /* 旧 bridge 对静音可能回空串；不弹空气泡/空确认条。 */
            ESP_LOGW(TAG, "[voice] 收到空识别结果，忽略");
            return;
        }
        strncpy(s_pending_asr, ev->text, sizeof(s_pending_asr) - 1);
        s_pending_asr[sizeof(s_pending_asr) - 1] = '\0';
        /* 直接把识别文本原样上屏：**不要加「」括号** —— 字库只覆盖 GB2312
         * 一级汉字 + ASCII + 常用全角标点，而「」不在里面，会渲染成方框。
         * 确认与否交给底部三个按钮表达，气泡不需要再加装饰。 */
        bubble_show(s_pending_asr, BUBBLE_SRC_LOCAL);
        ui_set_mood(UI_MOOD_THINKING);
        ui_stage_show_confirm(s_pending_asr);
        ESP_LOGI(TAG, "[voice] 识别结果：%s（等待确认：派活/对话/算了）", s_pending_asr);
    } else if (ev->type == NET_VOICE_ASR_FAIL) {
        /* 事件文本上限已提到 416 B（见 net_voice_event_t.text）：这里显式限长，
         * 失败原因本身很短，超过 96 B 一定是脏数据，不必整段塞进气泡。 */
        char line[160];
        snprintf(line, sizeof(line), "没听清：%.96s", ev->text[0] ? ev->text : "再说一次？");
        /* 这次没识别出来 = 上一次的确认条已经作废：收掉它，否则屏幕停着上一句，
         * 看起来就像"识别显示了上一次的内容"。 */
        if (ui_stage_confirm_visible()) {
            ui_stage_hide_confirm();
        }
        s_pending_asr[0] = '\0';
        bubble_show(line, BUBBLE_SRC_LOCAL);
        ui_set_mood(UI_MOOD_IDLE);
        ESP_LOGW(TAG, "[voice] 识别失败：%s", ev->text);
    } else if (ev->type == NET_VOICE_TASK) {
        switch (ev->phase) {
            case NET_TASK_STARTED:
                ui_set_mood(UI_MOOD_WORKING);
                bubble_show("派活了，我盯着", BUBBLE_SRC_LOCAL);
                break;
            case NET_TASK_WORKING:
                ui_set_mood(UI_MOOD_WORKING);
                bubble_show("干活中…", BUBBLE_SRC_LOCAL);
                break;
            case NET_TASK_DONE:
                ui_set_mood(UI_MOOD_HAPPY);
                bubble_show(ev->text[0] ? ev->text : "做完了", BUBBLE_SRC_LOCAL);
                dsh_hal_audio_play(DSH_HAL_SOUND_RELEASE);
                break;
            case NET_TASK_NEED_CONFIRM:
                /* 理论上不会走到（我们带 confirm=true 发起），保险起见提示一下 */
                bubble_show("bridge 要求确认（协议异常）", BUBBLE_SRC_LOCAL);
                break;
            case NET_TASK_ERROR:
            default:
                ui_set_mood(UI_MOOD_IDLE);
                bubble_show(ev->text[0] ? ev->text : "派活失败", BUBBLE_SRC_LOCAL);
                ESP_LOGW(TAG, "[voice] 派活失败：%s", ev->text);
                break;
        }
    }
}

/** 确认闸回调（LVGL 上下文）：派活 / 对话 / 算了。 */
static void on_confirm(ui_confirm_action_t action, void *user) {
    (void)user;
    if (action == UI_CONFIRM_DISPATCH) {
        if (net_link_send_dispatch(s_pending_asr, true)) {
            char line[128];
            snprintf(line, sizeof(line), "已派活：%s", s_pending_asr);
            bubble_show(line, BUBBLE_SRC_LOCAL);
            ui_set_mood(UI_MOOD_WORKING);
            ESP_LOGI(TAG, "[voice] 用户确认，已派活：%s", s_pending_asr);
        } else {
            bubble_show("派活失败：网络断开", BUBBLE_SRC_LOCAL);
            ESP_LOGW(TAG, "[voice] 派活失败：未连接");
        }
    } else if (action == UI_CONFIRM_CHAT) {
        /* 只聊天不派活：把识别文本原样发给 DSH /chat（M7.16 从 Dock 菜单移到确认条）。
         * 聊天词错一个字没有代价，所以不需要先行开关，结果出来再选即可。 */
        if (net_link_send_chat(s_pending_asr)) {
            bubble_show("发去聊天了…", BUBBLE_SRC_LOCAL);
            ui_set_mood(UI_MOOD_THINKING);
            ESP_LOGI(TAG, "[chat] 确认条「对话」：只聊天不派活：%s", s_pending_asr);
        } else {
            ui_set_mood(UI_MOOD_IDLE);
            bubble_show("网络断开，聊天发不出去", BUBBLE_SRC_LOCAL);
            ESP_LOGW(TAG, "[chat] 发送失败：未连接 %s", s_pending_asr);
        }
        s_pending_asr[0] = '\0';
    } else {
        bubble_show("好，那就不派了", BUBBLE_SRC_LOCAL);
        ui_set_mood(UI_MOOD_IDLE);
        ESP_LOGI(TAG, "[voice] 用户取消（算了）：%s", s_pending_asr);
        s_pending_asr[0] = '\0';
    }
}

/*────────────────────────────────────────────────────────────────────────────
 * 串口调试注入（app_debug.h）：转发到真实链路的入口，不另写分支。
 *──────────────────────────────────────────────────────────────────────────*/

/** 0 = 没有待处理；1..3 = action+1（LVGL 任务下一拍消费）。 */
static volatile int s_debug_confirm;
static volatile int s_debug_deep_sleep; /* 0 = 无请求；否则为验收定时唤醒秒数（可 0） */
static volatile bool s_debug_save_settings;
static volatile int8_t s_debug_fps = -1; /* -1 = 无请求；0/1 = 关闭/打开 FPS 显示 */

bool app_debug_inject_asr(const char *text) { return net_link_debug_asr_text(text); }

void app_debug_inject_confirm(int action)
{
    if (action < 0 || action > 2) {
        return;
    }
    s_debug_confirm = action + 1;
}

void app_debug_request_deep_sleep(int timer_s) { s_debug_deep_sleep = (timer_s > 0) ? timer_s : -1; }

bool app_debug_take_deep_sleep(int *out_timer_s)
{
    if (s_debug_deep_sleep == 0) {
        return false;
    }
    if (out_timer_s != NULL) {
        *out_timer_s = (s_debug_deep_sleep > 0) ? s_debug_deep_sleep : 0;
    }
    s_debug_deep_sleep = false;
    return true;
}

void app_debug_request_settings_save(void) { s_debug_save_settings = true; }

bool app_debug_take_settings_save(void)
{
    if (!s_debug_save_settings) {
        return false;
    }
    s_debug_save_settings = false;
    return true;
}

void app_debug_request_fps(bool on) { s_debug_fps = on ? 1 : 0; }

bool app_debug_take_fps(bool *on)
{
    if (s_debug_fps < 0) {
        return false;
    }
    if (on != NULL) {
        *on = s_debug_fps != 0;
    }
    s_debug_fps = -1;
    return true;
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
    power_mgr_note_activity();
    if (s_sleep_pose) {
        /* 睡觉姿势下摸宠物 = 叫醒：不播"点击回应"（否则会在被窝里挥手）。 */
        menu_wake();
        return;
    }
    const char *name = pick_local_click_anim();
    if (name != NULL && local_play_start_override(name, 0, false)) {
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

/*────────────────────────────────────────────────────────────────────────────
 * P0 · 说话时做表情
 *
 * TTS 朗读时如果表情还是"待机呼吸"，看起来就是一块在放录音的屏幕。做法：
 * 说话期间把动画切成"思考冒泡"并循环、情绪切 THINKING；说完恢复原动画与情绪。
 *
 * 只在"当前是待机/点击回应这类可被覆盖的动画"时接管 —— 干活/睡觉有明确语义的
 * 动画不抢（用户更关心它在干嘛，而不是它嘴在动）。
 *──────────────────────────────────────────────────────────────────────────*/
/** 说话表情用的两个动画：默认"思考冒泡"；高兴时用"开心跃动"（任务刚做完的朗读）。 */
static const char *const SPEECH_FACE_ANIM_THINK = "工作状态-思考冒泡";
static const char *const SPEECH_FACE_ANIM_HAPPY = "点击回应-开心跃动";
/** 说话结束后多久才收表情：覆盖 TTS 分片/气泡分页之间的空档（毫秒） */
/* 说完之后表情再撑一会儿：TTS 是从 state 到达后才开始合成/下发的（实测桥接侧
 * 合成+首片约 1.7~2 s），1200 ms 会在"气泡先打完字、语音还没开口"的缝里把表情
 * 收掉又重启 —— 用户看到的就是动作被重置。2600 ms 覆盖这段流水线延迟。 */
#define SPEECH_FACE_GRACE_MS 2600u
/** 最近一次"正在说话"的时刻（app_now_ms） */
static uint32_t s_speech_last_ms;
static bool s_speech_face_active;
static char s_speech_restore_anim[48];
/** 说话前的动画是不是循环：一次性动作恢复时就别按循环播（会变成永不落地） */
static bool s_speech_restore_loop;
static ui_mood_t s_speech_restore_mood;

/** 当前动画是否"可以被说话表情临时覆盖"（待机/呼吸/点击回应 或 没在播）。 */
static bool anim_takeoverable(const char *name) {
    if (name == NULL || name[0] == '\0') {
        return true;
    }
    return strstr(name, "待机") != NULL || strstr(name, "呼吸") != NULL ||
           strstr(name, "点击回应") != NULL || idle_anim_is_active();
}

/** LVGL 每拍调用：说话开始/结束时切换表情（边沿触发，稳定期零开销）。 */
static void speech_face_tick(void) {
    /* 互动菜单/睡姿占用舞台时，说话表情不参与：菜单自己的提示气泡也在"打字"，
     * 不拦的话会在 20 ms 内把用户点的动作顶成思考冒泡（实测睡觉被顶掉）。 */
    if (s_menu_stage || s_sleep_pose) {
        s_speech_face_active = false;
        return;
    }
    const bool speaking = audio_out_stream_busy() || ui_bubble_is_typing();
    const uint32_t now = app_now_ms();
    if (speaking) {
        s_speech_last_ms = now;
    }
    if (speaking && !s_speech_face_active) {
        const char *cur = local_play_current();
        if (!anim_takeoverable(cur)) {
            return;
        }
        s_speech_face_active = true;
        s_speech_restore_mood = ui_get_mood();
        snprintf(s_speech_restore_anim, sizeof(s_speech_restore_anim), "%s", (cur != NULL) ? cur : "");
        s_speech_restore_loop = local_play_is_looping();
        const bool happy = (s_speech_restore_mood == UI_MOOD_HAPPY);
        const char *face = happy ? SPEECH_FACE_ANIM_HAPPY : SPEECH_FACE_ANIM_THINK;
        /* 说话表情优先于环境动画（PC 点击回应）：用 override 立刻切过来，再由 hold 守住舞台 */
        if (!local_play_start_override(face, 24, true)) {
            s_speech_face_active = false;
            return;
        }
        /* 表情已经起来了，再持有舞台：bridge 周期性轮换 anim 时不能把表情顶掉/重启 */
        local_play_set_hold(true);
        if (!happy) {
            ui_set_mood(UI_MOOD_THINKING);
        }
        ESP_LOGI(TAG, "[face] 说话表情：%s（循环，%s）", face, happy ? "开心" : "思考");
    } else if (!speaking && s_speech_face_active && (uint32_t)(now - s_speech_last_ms) >= SPEECH_FACE_GRACE_MS) {
        /* 留 1.2 s 宽限：TTS 分片/气泡分页之间常有几百毫秒空档，
         * 空档一来就收表情会让动画反复从头开始（用户看到的"定时重置"）。 */
        s_speech_face_active = false;
        if (ui_get_mood() == UI_MOOD_THINKING) {
            ui_set_mood(s_speech_restore_mood);
        }
        local_play_set_hold(false);
        /* 恢复也走 override：别被排队的旧环境动画拖延（过期的点击回应已经没意义）。
         * 说话前若是一次性动作，它现在已经过期了 —— 回待机循环，别把它当循环重播。 */
        const char *restore = (s_speech_restore_anim[0] != '\0' && s_speech_restore_loop)
                                   ? s_speech_restore_anim
                                   : "待机呼吸休闲";
        local_play_start_override(restore, 24, true);
        ESP_LOGI(TAG, "[face] 说话结束，恢复：%s%s", restore,
                 (s_speech_restore_anim[0] != '\0' && !s_speech_restore_loop) ? "（原动作是一次性，已过期→回待机）" : "");
    }
}

/*────────────────────────────────────────────────────────────────────────────
 * P1 · 电池电量（TP4054 + GPIO9 分压，无电量计 IC）
 *
 * 出厂没装电池：读数无效是正常状态（USB 供电），所以"读不到"不报警、只在日志里说一句；
 * 只有"读到了且低于 15%"才弹一次气泡（10 分钟冷却，别一直催）。
 *──────────────────────────────────────────────────────────────────────────*/
/* 采样节流在 bsp_battery 内部（5 s 一次）；这里只决定"多久看一眼结果"。
 * 60 s → 15 s：低电关机必须在几十秒内作出反应，等一分钟电池可能已经掉到 3.0 V 以下。 */
#define BATT_CHECK_MS (15 * 1000)
/** 电量日志间隔（15 s 检查、60 s 打一行，避免刷串口）。 */
#define BATT_LOG_MS (60 * 1000)
#define BATT_WARN_COOLDOWN_MS (10 * 60 * 1000)
#define BATT_LOW_PERCENT 15
/* 低电关机：单节锂电 3.25 V 以下、或曲线估算 ≤2%，连续 4 次（≈1 分钟）成立才动手 ——
 * 充电时的瞬时抬升/功放电流造成的尖峰不应该触发关机。 */
#define BATT_SHUTDOWN_MV 3250
#define BATT_SHUTDOWN_PERCENT 2
#define BATT_SHUTDOWN_STREAK 4

static uint32_t s_batt_next_ms;
static uint32_t s_batt_log_next_ms;
static uint32_t s_batt_warned_ms;
static uint8_t s_batt_low_streak;
static bool s_batt_valid;   /**< 最近一次电池读数是否有效（状态环电量显示用） */
static int s_batt_percent;  /**< 最近一次电量百分比 */
static bool s_power_off_started;

/**
 * 低电安全关机：**先落盘/释放资源，再深睡**。
 *
 * 为什么不是直接断背光/等它自己掉电：FATFS 还有脏数据、NVS 可能正在写，
 * 突然断电会留下损坏的文件系统（下次插卡要格式化）。这里按顺序做：
 *   停播放 → 释放资源包（关 FILE*）→ 卸载 FATFS → 保存设置 → 关背光/灯 → deep sleep。
 * 唤醒方式：按 EN 或 KEY1 复位键（深睡不保留唤醒源，这是"真正关机"而不是"息屏"）。
 */
static void power_off_graceful(void)
{
    if (s_power_off_started) {
        return;
    }
    s_power_off_started = true;
    ESP_LOGW(TAG, "[bat] 电量过低 → 安全关机（先落盘再深睡）");

    bubble_show_hold("电量过低，正在安全关机…", BUBBLE_SRC_LOCAL, 8000);
    audio_out_stream_reset();
    local_play_stop_wait(400);
    local_assets_reload(); /* 释放可能开着的 TF 卡 FILE*；失败就回退 flash */
    sd_card_unmount();     /* 卸载 FATFS，避免下次插卡时文件系统脏 */
    app_settings_save();   /* NVS 落盘 */

    vTaskDelay(pdMS_TO_TICKS(1200)); /* 让气泡至少显示出来（用户知道不是死机） */
    bsp_display_set_brightness(0);
    led_status_set_level(LED_LEVEL_OFF);
    dsh_hal_led_set(0, 0, 0);
    ESP_LOGW(TAG, "[bat] 关机完成 → deep sleep（按 EN/KEY1 复位重新开机）");
    esp_deep_sleep_start();
}
/*────────────────────────────────────────────────────────────────────────────
 * P1 · TF 卡热插拔（板子没有卡检测脚，只能软件轮询）
 *
 * 1) 没挂载：每 5 s 试挂一次，插上卡就能自己活过来；
 * 2) 已挂载：模块内部探活，连续失败 3 次才认为拔出（并且只在资源包不是来自卡时
 *    才敢卸载，否则会拆掉正在读的文件系统 —— 见 sd_card.c 里的安全约束）。
 * 这里只负责把状态变化翻译成一句气泡提示。
 *──────────────────────────────────────────────────────────────────────────*/
static bool s_sd_was_mounted;
/** 上一次看到的"卡可读"状态：用于发现"挂着但读不到"（用户实测无提示的那条路径） */
static bool s_sd_was_ok;

static void sd_hotplug_tick(void) {
    sd_card_poll_hotplug();
    const bool mounted = sd_card_mounted();
    const bool media_ok = sd_card_media_ok();

    /* 1) 挂载状态变化：插上/拔掉。 */
    if (mounted != s_sd_was_mounted) {
        s_sd_was_mounted = mounted;
        /* 拔插卡是用户的物理动作：点亮屏幕，让他能看到下面那句气泡（否则息屏时
         * 插卡看起来像"没反应"，这是用户反馈"热插拔识别不了"的一个来源）。 */
        power_mgr_note_activity();
        if (mounted) {
            /* 卡回来了：重扫资源包 → 卡上全量动画自动恢复，不用重启。
             * 必须先确认播放器真的停了：它可能正卡在死卡的 fread 里，这时释放
             * 帧表/关闭 FILE* 就是 use-after-free。没停下就保持"挂载状态未同步"，
             * 下一拍重试这条分支。 */
            if (!local_play_stop_wait(300)) {
                ESP_LOGW(TAG, "[sd] 播放任务未在 300 ms 内停下，本轮不重扫（下一拍重试）");
                s_sd_was_mounted = false;
                return;
            }
            const esp_err_t err = local_assets_reload();
            if (err == ESP_OK && local_play_start("待机呼吸休闲", 24, true)) {
                bubble_show("TF 卡接上了，已切回卡上动画", BUBBLE_SRC_LOCAL);
                ESP_LOGI(TAG, "[sd] 卡重新挂载 → 资源包已重扫（source=%s）", local_assets_source());
            } else {
                bubble_show("TF 卡接上了，但资源包不可用", BUBBLE_SRC_LOCAL);
                ESP_LOGW(TAG, "[sd] 卡重挂后资源包仍不可用：%s", esp_err_to_name(err));
            }
            s_sd_was_ok = true;
        } else {
            /* 拔出：如果之前已经提示过"读不到"，这里不重复打扰。 */
            if (s_sd_was_ok) {
                bubble_show("TF 卡拔出了，用内置动画", BUBBLE_SRC_LOCAL);
            }
            ESP_LOGI(TAG, "[sd] TF 卡已拔出");
            s_sd_was_ok = false;
        }
        return;
    }

    /* 2) 卡还"挂着"但已经读不到（资源包在卡上时按安全约束不卸载）：
     *    这是用户实测完全没有提示的那条路径。此时立刻回退到内置资源包，
     *    让点击回应/待机动画还能播，并明确告诉用户发生了什么。 */
    if (mounted && media_ok != s_sd_was_ok) {
        s_sd_was_ok = media_ok;
        if (!media_ok) {
            ESP_LOGW(TAG, "[sd] TF 卡读不到了 → 切到内置资源包");
            power_mgr_note_activity(); /* 点亮屏幕，让"卡没了"的提示看得见 */
            if (!local_play_stop_wait(300)) {
                ESP_LOGW(TAG, "[sd] 播放任务未在 300 ms 内停下，本轮不卸载（下一拍重试）");
                s_sd_was_ok = true;
                return;
            }
            /* 顺序很关键：先 release（关掉卡上的 FILE*），再卸载 FATFS，最后重扫。
             * 反过来先 reload 再卸载的话，万一探活是误报、卡其实还能读，reload 会重新
             * 打开 SD 上的 FILE*，卸载后就成了悬空句柄（fread 走已释放的 VFS）。
             * 必须真正卸载：卡拔掉后 SDMMC 的卡对象已失效，不重新走挂载/初始化的话，
             * 就算把卡插回去也读不了（用户反馈"热插拔识别不了"的另一半原因）。 */
            local_assets_release();
            (void)sd_card_unmount();
            const esp_err_t err = local_assets_reload(); /* 卡已卸载 → 自动回退 flash */
            s_sd_was_mounted = false;
            s_sd_was_ok = false;
            local_play_start("待机呼吸休闲", 24, true);
            bubble_show(err == ESP_OK ? "TF 卡读不到了，已切到内置动画（插回来自动恢复）"
                                      : "TF 卡读不到了，内置动画也不可用",
                       BUBBLE_SRC_LOCAL);
        } else {
            /* 卡从"读不到"恢复成"可读"：可能是同一张卡接触恢复，也可能是**换了一张卡**。
             * 必须重扫资源包，否则播放器还在用旧索引（甚至旧卡的文件表）。 */
            ESP_LOGI(TAG, "[sd] TF 卡恢复可读 → 重扫资源包（可能是换卡）");
            if (!local_play_stop_wait(300)) {
                ESP_LOGW(TAG, "[sd] 播放任务未在 300 ms 内停下，本轮不重扫（下一拍重试）");
                s_sd_was_ok = false;
                return;
            }
            const esp_err_t err = local_assets_reload();
            if (err == ESP_OK) {
                local_play_start("待机呼吸休闲", 24, true);
                bubble_show("TF 卡恢复可用，动画已重扫", BUBBLE_SRC_LOCAL);
            } else {
                ESP_LOGW(TAG, "[sd] 恢复可读后资源包仍不可用：%s", esp_err_to_name(err));
                bubble_show("TF 卡可用，但资源包读取失败", BUBBLE_SRC_LOCAL);
            }
        }
    }
}


static void battery_tick(void) {
    bsp_battery_tick(); /* 采样节流在模块内部（5 s 一次） */
    if (s_batt_next_ms != 0 && (int32_t)(app_now_ms() - s_batt_next_ms) < 0) {
        return;
    }
    s_batt_next_ms = app_now_ms() + BATT_CHECK_MS;
    int mv = 0;
    int percent = 0;
    const bool batt_valid = bsp_battery_read(&mv, &percent);
    s_batt_valid = batt_valid;
    s_batt_percent = percent;
    /* 状态栏里的电量胶囊：无电池（USB 供电）时隐藏，是正常态。 */
    ui_stage_set_battery(batt_valid, percent);
    if (!batt_valid) {
        s_batt_low_streak = 0;
        return; /* 未装电池/读数无效：模块自己会节流打日志 */
    }
    if (mv < BATT_SHUTDOWN_MV || percent <= BATT_SHUTDOWN_PERCENT) {
        if (s_batt_low_streak < UINT8_MAX) {
            s_batt_low_streak++;
        }
    } else {
        s_batt_low_streak = 0;
    }
    if (s_batt_low_streak >= BATT_SHUTDOWN_STREAK) {
        power_off_graceful();
        return;
    }
    if (s_batt_log_next_ms == 0 || (int32_t)(app_now_ms() - s_batt_log_next_ms) >= 0) {
        s_batt_log_next_ms = app_now_ms() + BATT_LOG_MS;
        ESP_LOGI(TAG, "[bat] 电池 %d mV / %d%%（低电计数 %u/%u）", mv, percent,
                 (unsigned)s_batt_low_streak, (unsigned)BATT_SHUTDOWN_STREAK);
    }
    if (percent <= BATT_LOW_PERCENT &&
        (s_batt_warned_ms == 0 || (uint32_t)(app_now_ms() - s_batt_warned_ms) >= BATT_WARN_COOLDOWN_MS)) {
        s_batt_warned_ms = app_now_ms();
        char line[64];
        snprintf(line, sizeof(line), "电量低（%d%%），该充电了", percent);
        bubble_show(line, BUBBLE_SRC_LOCAL);
        ESP_LOGW(TAG, "[bat] 电量低：%d%%（%d mV）", percent, mv);
    }
}

/** 状态环统一仲裁（LVGL 每拍调用，只在数值变化时真正写 LVGL）。
 *
 * 优先级：录音电平 > FPS 显示（设置开启时，30 fps 满弧）> 剩余电量 > 默认 2/3 弧。
 * 录音电平来自 16 bit PCM 峰值；正常说话峰值约 30~150‰，直接画环只会动一小格，
 * 所以 ×5 映射（正常说话 150~750‰，200‰ 以上满弧），让整圈都参与电平指示。 */
static int32_t s_ring_value = -1;
static void status_ring_update(void)
{
    int32_t v;
    if (s_rec_active) {
        const int32_t level = s_rec_level > 0 ? s_rec_level : 0;
        v = level * 5;
        if (v > 1000) {
            v = 1000;
        }
    } else {
        const int fps = ui_app_get_fps();
        if (fps >= 0) {
            v = (int32_t)fps * 1000 / 30;
            if (v > 1000) {
                v = 1000;
            }
        } else if (s_batt_valid) {
            v = s_batt_percent * 10;
        } else {
            v = 720;
        }
    }
    if (v != s_ring_value) {
        s_ring_value = v;
        ui_set_status_ring(v);
    }
}

void app_debug_ui_status(int32_t *ring, int *fps, int *bat_percent, bool *bat_valid)
{
    if (ring != NULL) {
        *ring = s_ring_value;
    }
    if (fps != NULL) {
        *fps = ui_app_get_fps();
    }
    if (bat_percent != NULL) {
        *bat_percent = s_batt_percent;
    }
    if (bat_valid != NULL) {
        *bat_valid = s_batt_valid;
    }
}

/*────────────────────────────────────────────────────────────────────────────
 * 第 32 批起 · 深度睡眠档位；第 38 批改成「自动关机」（真 deep sleep）
 *
 * 熄屏满 N 分钟（默认 15 分钟，设置页可关）且电池有效、不忙时进入关机：
 *   - 落盘、停播放、卸 TF、关音频/唤醒词/背光/状态灯；
 *   - 触摸 RST 拉低 hold（FT6336G 进复位省电）、PA 高 hold、BOOT(GPIO0) EXT1 低唤醒；
 *   - 真 deep sleep：CPU/WiFi/屏幕全停，只留 RTC 域走时（墙钟基准 RTC_NOINIT；
 *     唤醒后即使还没连上 bridge，UI 底部时钟也正确）；唤醒源只有 BOOT 键
 *     （串口 sleep 的 timer=N 验收定时器除外）。
 * 低电安全关机 `power_off_graceful()` 仍直接深睡、无唤醒源。
 *──────────────────────────────────────────────────────────────────────────*/
static uint32_t s_screen_off_since_ms;

/** 真正关机：清理 → 关外设 → 进 deep sleep（不返回）。 */
static void power_off_now(const char *why, uint32_t timer_s)
{
    ESP_LOGW(TAG, "[sleep] %s → 自动关机（深度睡眠，BOOT 唤醒）", why);
    app_settings_save();
    audio_out_stream_reset();
    local_play_stop_wait(400);
    (void)local_assets_reload(); /* 释放 TF 卡上可能开着的 FILE* */
    sd_card_unmount();           /* 卸载 FATFS，避免关机后文件系统脏 */
    wake_word_shutdown();        /* 停唤醒任务 + 关 RX（也避免音频任务抢 I2S） */
    audio_out_suspend();         /* 关功放/I2S/codec */
    led_status_set_level(LED_LEVEL_OFF);
    dsh_hal_led_set(0, 0, 0);
    bsp_display_set_brightness(0);
    deep_sleep_enter(why, timer_s);
}

static void deep_sleep_tick(void)
{
    /* 串口改设置只能在这里落盘（串口任务栈在 PSRAM，直接 nvs_commit 会 assert）。 */
    if (app_debug_take_settings_save()) {
        app_settings_save();
    }
    int test_timer_s = 0;
    if (app_debug_take_deep_sleep(&test_timer_s)) {
        power_off_now("串口调试请求", (uint32_t)test_timer_s);
    }
    const app_settings_t *cfg = app_settings_get();
    if (cfg->sleep_after_s == 0U) {
        s_screen_off_since_ms = 0;
        return;
    }
    if (!power_mgr_screen_off()) {
        s_screen_off_since_ms = 0;
        return;
    }
    /* 忙的时候不睡：录音/朗读/设置页/配网都必须让用户看得见、能操作。 */
    if (s_rec_active || audio_out_stream_busy() || ui_settings_visible() || provisioning_active()) {
        s_screen_off_since_ms = 0;
        return;
    }
    /* 只有电池读数有效才自动睡：USB 供电/没装电池时没必要用重启换电。 */
    int mv = 0;
    int pct = 0;
    if (!bsp_battery_read(&mv, &pct)) {
        s_screen_off_since_ms = 0;
        return;
    }
    const uint32_t now = app_now_ms();
    if (s_screen_off_since_ms == 0U) {
        s_screen_off_since_ms = (now != 0U) ? now : 1U;
        ESP_LOGI(TAG, "[sleep] 息屏计时开始（%u s 后自动关机）", (unsigned)cfg->sleep_after_s);
        return;
    }
    if ((uint32_t)(now - s_screen_off_since_ms) >= (uint32_t)cfg->sleep_after_s * 1000U) {
        power_off_now("息屏超时", 0);
    }
}

/* 点空白处的"在呢"回应：情绪高兴一小会儿再回待机（别把派活/录音的情绪盖掉）。 */
static uint32_t s_happy_until_ms;
static void happy_mood_tick(void) {
    if (s_happy_until_ms == 0) {
        return;
    }
    if ((int32_t)(app_now_ms() - s_happy_until_ms) < 0) {
        return;
    }
    s_happy_until_ms = 0;
    if (!s_speech_face_active && ui_get_mood() == UI_MOOD_HAPPY) {
        ui_set_mood(UI_MOOD_IDLE);
    }
}

/**
 * 点空白处（非宠物、非控件）：**不做任何回应**。
 *
 * 试过"在呢"+高兴情绪+动画，用户实测后认为"整个背景都能点"的旧问题又回来了，
 * 因此这里保持沉默 —— 息屏唤醒由 HAL 层单独处理（第一下触摸只点亮屏幕）。
 * 保留回调注册是为了以后想加低风险反馈时有挂点，而不是让空白区域变成按钮。
 */
static void on_blank_tap(void *user) {
    (void)user;
    /* 只记一次活动（暗屏时点亮），不弹气泡、不换动画、不发声。 */
    power_mgr_note_activity();
}
/** 配网模式的屏幕提示刷新时刻（LVGL 任务专用）。 */
static uint32_t s_prov_hint_ms;

static void lvgl_task(void *arg) {
    (void)arg;
    const TickType_t period = pdMS_TO_TICKS(LVGL_TASK_PERIOD_MS);
    TickType_t last_wake = xTaskGetTickCount();
    uint32_t ticks = 0;

    net_link_state_t last_state = NET_LINK_IDLE;

    for (;;) {
        bool fps_on = false;
        if (app_debug_take_fps(&fps_on)) {
            ui_app_set_fps_enabled(fps_on); /* 串口切 FPS 显示：只能在 LVGL 任务里动控件 */
        }
        ui_app_tick();

        /* 背光省电分级：无触摸 → 降亮度 → 关背光；触摸/语音自动唤醒（见 power_mgr）。
         * 放在状态灯之前：息屏那一拍状态灯就能跟着熄，不用等下一拍。 */
        power_mgr_tick();
        local_play_set_paused(power_mgr_screen_off());

        /* 板载指示灯：把"当前在干嘛"投影成颜色。屏亮时是环境反馈；
         * 屏幕全灭时一起熄（见 led_status_input_t.screen_off）。内部 25 Hz 节流。 */
        {
            net_link_status_t leds = {0};
            net_link_get_status(&leds);
            const led_status_input_t lin = {
                .net_ready = leds.state == NET_LINK_READY,
                .net_connecting = provisioning_active() || leds.state == NET_LINK_WIFI ||
                                    leds.state == NET_LINK_WS,
                .mood = ui_get_mood(),
                .recording = s_rec_active,
                .speaking = audio_out_stream_busy(),
                .screen_off = power_mgr_screen_off(),
            };
            led_status_tick(&lin);
        }
        /* 录音/朗读/看设置页期间保持常亮：用户正在操作，不该中途变暗。 */
        if (s_rec_active || audio_out_stream_busy() || ui_settings_visible()) {
            power_mgr_note_activity();
        }
        /* 配网模式：屏幕常亮 + 每 12 s 轮换"AP 名称/密码"和"配置页地址"。
         * 这两条都必须让用户站在设备前看得见，所以不进 idle/省电逻辑。 */
        if (provisioning_active()) {
            power_mgr_note_activity();
            if (s_prov_hint_ms == 0 || (int32_t)(app_now_ms() - s_prov_hint_ms) >= 0) {
                bubble_show_hold(provisioning_hint(), BUBBLE_SRC_LOCAL, 0);
                s_prov_hint_ms = app_now_ms() + 12000u;
            }
        }

        /* P0 说话表情：TTS/打字期间切"思考冒泡"，说完恢复。 */
        speech_face_tick();
        /* 待机小动作：完全空闲时随机播资源包里的彩蛋动画（设置页可关；暗屏也播、全灭才停）。 */
        {
            net_link_status_t nst = {0};
            net_link_get_status(&nst);
            const idle_anim_ctx_t idle_ctx = {
                .sleeping = nst.sleeping,
                .working = nst.work > 0,
                .speaking = audio_out_stream_busy() || ui_bubble_is_typing(),
                .speech_face_active = s_speech_face_active,
                .recording = s_rec_active,
                .settings_visible = ui_settings_visible(),
                .screen_on = !power_mgr_screen_off(), /* 暗屏也允许小动作；全灭才停 */
                /* 睡觉姿势是"用户让它睡的"：别再随机插彩蛋把它吵醒 */
                .one_shot_busy = (local_play_active() && !local_play_is_looping()) || s_sleep_pose,
            };
            idle_anim_tick(app_now_ms(), &idle_ctx);
        }

        /* 串口调试命令 {"cmd":"menu","item":N}：请求在别的任务里攒着，这里（LVGL 任务）
         * 才真正执行 —— LVGL 不是线程安全的，串口任务不能直接改 UI。 */
        {
            const int req = pet_menu_take_request();
            if (req >= 0) {
                ESP_LOGI(TAG, "[menu] 串口调试请求：条目 %d", req);
                on_dock_item(req, NULL);
            }
        }

        /* 睡觉姿势守卫：bridge 用别的动画（干活/说话表情/点击回应）顶掉睡觉循环时，
         * 及时退出"睡觉"状态，否则下一次摸头会被误当成"叫醒"。
         * 头 1 s 不看：刚点完睡觉时 local_play_current() 还是上一个动画名
         * （播放任务还没取走命令），实测会在 22 ms 后误判成"被顶掉"。 */
        if (s_sleep_pose && s_sleep_pose_ms != 0 &&
            (uint32_t)(app_now_ms() - s_sleep_pose_ms) >= 1000u) {
            const char *cur = local_play_current();
            if (cur != NULL && cur[0] != '\0' && !pet_menu_is_sleep_name(cur)) {
                s_sleep_pose = false;
                s_sleep_pose_ms = 0;
                ESP_LOGI(TAG, "[menu] 睡觉姿势被 %s 顶掉 → 退出睡觉状态", cur);
            }
        }

        /* 互动菜单舞台交还：动作播完回到待机循环（或兜底超时）后放开 hold，
         * 让 bridge 的 anim 轮换和说话表情恢复正常。 */
        if (s_menu_stage) {
            const char *cur = local_play_current();
            const bool settled = (cur != NULL && cur[0] != '\0' && local_play_is_looping() &&
                                  !pet_menu_is_sleep_name(cur));
            const bool timed_out = (uint32_t)(app_now_ms() - s_menu_stage_ms) >= MENU_STAGE_TIMEOUT_MS;
            if (!s_sleep_pose && (settled || timed_out)) {
                s_menu_stage = false;
                local_play_set_hold(false);
                ESP_LOGI(TAG, "[menu] 舞台交还（%s）",
                         (cur != NULL && cur[0] != '\0') ? cur : "超时，无动画");
            }
        }
        battery_tick(); /* 60 s 一次电量检查（读不到电池时静默） */
        deep_sleep_tick(); /* 息屏超时 → 深睡；串口 sleep 也在这里执行 */
        sd_hotplug_tick(); /* TF 卡热插拔轮询（内部 2 s 节流） */

        /* 播放读盘熔断（第 27 批）：连续多帧读不到数据 → 立即重探 + 重启待机动画。
         * 修的是"TF 卡偶尔掉 → 宠物动作突然停顿"里最难受的一环：原来播放器会永远
         * 重试同一帧（画面永久定格），现在 0.4 s 内自愈，卡真坏了再由上一行的
         * sd_hotplug_tick 降级到内置动画并弹提示。 */
        {
            char stalled[48] = {0};
            if (local_play_take_stall(stalled, sizeof(stalled))) {
                ESP_LOGE(TAG, "[sd] 播放读盘连续失败（%s）→ 请求立即探活", stalled);
                sd_card_request_recheck();
                power_mgr_note_activity(); /* 万一是息屏时出错，让用户看到恢复画面 */
                if (sd_card_media_ok()) {
                    /* 卡还读得到：多半是坏块/瞬断，换一段动画继续，不打扰用户。 */
                    local_play_start("待机呼吸休闲", 24, true);
                }
                /* 卡读不到 → sd_hotplug_tick 的降级路径下一拍触发（弹"已切内置动画"）。 */
            }
        }
        happy_mood_tick();
        /* 设置页可见时每 ~450 ms 刷新一次电池/网络信息（无电池时也能看到 ADC 原始电压）。 */
        if (ui_settings_visible() && (ticks % 45) == 0) {
            settings_refresh_ui();
        }

        /* 有解好的帧就立刻换图。**每个 tick 都查**（30ms < 15fps 的 66ms 帧间隔），
         * 否则会积压成"一帧显示两次"。换图只是换 LVGL 的源指针，实际绘制在
         * ui_app_tick 内部触发。 */
        {
            /* take 返回的是解码器槽里的**常驻**描述符：LVGL 只保存指针，
             * 所以不能拿栈上的临时结构去喂它。 */
            const lv_image_dsc_t *dsc = frame_decode_take();
            if (dsc != NULL) {
                /* 本地动画用**锚点**摆放（角色位置恒定）；推流帧走旧的中心/贴底逻辑。
                 * 锚点必须取自**这一帧的生成者**（渲染时写进 dsc.reserved），不能取
                 * "当前正在播的命令"：切动画那一两帧里，命令已是新动画、槽里还是旧帧，
                 * 锚点常差 1 px（宽高相同，尺寸校验拦不住）→ 偶发"一帧右移"。 */
                const local_anim_t *owner = (const local_anim_t *)dsc->reserved;
                if (owner != NULL) {
                    ui_set_pet_frame_ex(dsc, owner->anchor_x, owner->anchor_y);
                } else if (!s_sleep_pose) {
                    /* 睡觉姿势期间推流帧让位：bridge 不知道用户从菜单点了「睡觉」，
                     * 它的点击回应流还在推 —— 不拦的话睡姿会被推流帧一帧帧盖掉（撕裂）。 */
                    ui_set_pet_frame(dsc);
                }
            }
        }

        /* 静帧图片在后台解码；LVGL 任务取回结果后上屏并释放网络图片槽。 */
        picture_take_result();
        {
            const uint8_t *jpeg = NULL;
            size_t jpeg_len = 0;
            uint32_t show_ms = 0;
            if (!s_picture_pending && net_link_take_image(&jpeg, &jpeg_len, &show_ms)) {
                picture_show(jpeg, jpeg_len, show_ms, true);
            }
        }

        /* 每 15 拍（≈450ms）把网络状态投影到 UI：
         * 气泡显示链路进度，状态环颜色跟着状态走。这是 M2 唯一可见的产出。 */
        if ((ticks % 15) == 0) {
            net_link_status_t st = {0};
            net_link_get_status(&st);

            /* bridge 的 welcome.ui 下发了分页停留策略（page_hold_ms>0 才算有效）就切过去。
             * 只在"有效值且和上次不同"时调：0 是"bridge 没配"的哨兵，覆盖会把默认值冲掉；
             * 每 450 ms 重复调一次也没意义，所以带上去重。放在台词处理**前面**，保证
             * 同一拍到达的新台词第一页就用上新时长。 */
            if (st.page_hold_ms > 0 &&
                (st.page_hold_ms != s_page_hold_ms || st.page_hold_per_char_ms != s_page_per_char_ms)) {
                ui_bubble_set_page_timing(st.page_hold_ms, st.page_hold_per_char_ms);
                s_page_hold_ms = st.page_hold_ms;
                s_page_per_char_ms = st.page_hold_per_char_ms;
                ESP_LOGI(TAG, "[bubble] bridge 下发分页时长：%u ms/页，%u ms/字（0=不按字数）",
                         (unsigned)st.page_hold_ms, (unsigned)st.page_hold_per_char_ms);
            }

            /* 台词缓冲必须够大：bridge 侧上限 120 码点（≈360 B）。用 96 B 的话
             * 长句会被截成 ~30 个汉字，永远进不了"分页"档（用户看到的就是
             * "能分行但不会翻页"）。这里跟 net_link.h 的 NET_SAY_MAX 对齐。 */
            char say[NET_SAY_MAX];
            uint32_t say_hold_ms = 0; /* bridge 给的展示时长（0 = 没给，用兜底 12 s） */
            if (net_link_take_say(say, sizeof(say), &say_hold_ms)) {
                if (say[0] == '\0') {
                    /* bridge 说"这句的展示时长到了"：只收网络台词，
                     * 不要踩掉用户正在看的本地提示（录音/确认/派活进度）。 */
                    if (s_bubble_src == BUBBLE_SRC_NET) {
                        bubble_request_clear();
                    }
                } else {
            power_mgr_note_activity(); /* 有台词=它要说话，先点亮屏幕 */
                    bubble_show_hold(say, BUBBLE_SRC_NET, say_hold_ms);
                }
            } else if (st.state != last_state) {
                switch (st.state) {
                    case NET_LINK_WIFI:
                        bubble_show("正在连接 WiFi…", BUBBLE_SRC_LOCAL);
                        ui_set_mood(UI_MOOD_THINKING);
                        break;
                    case NET_LINK_WS:
                        bubble_show("正在连接电脑…", BUBBLE_SRC_LOCAL);
                        ui_set_mood(UI_MOOD_THINKING);
                        break;
                    case NET_LINK_READY: {
                        char line[96];
                        if (st.pet_name[0] != '\0') {
                            snprintf(line, sizeof(line), "已连上 %s（%s）", st.pet_name, st.ip);
                        } else {
                            snprintf(line, sizeof(line), "已连上电脑（%s）", st.ip);
                        }
                        bubble_show(line, BUBBLE_SRC_LOCAL);
                        ui_set_mood(UI_MOOD_HAPPY);
                        break;
                    }
                    default:
                        break;
                }
            }

            /* 连上之后，状态环/心情跟着 bridge 的投影走（休眠 > 干活 > 待机）。
             * 例外：用户从互动菜单点了「睡觉」时以本地 s_sleep_pose 为准 —— bridge 的
             * state 里 sleep=0（它不知道用户点了菜单），每 450 ms 投影一次会在 0.5 s 内
             * 把睡眠心情拉回 IDLE：状态灯闪回暖白、舞台标签也变成"待机"（实测发生）。 */
            if (st.state == NET_LINK_READY) {
                if (s_sleep_pose) {
                    ui_set_mood(UI_MOOD_SLEEPING);
                } else if (st.sleeping) {
                    ui_set_mood(UI_MOOD_SLEEPING);
                } else if (st.work > 0) {
                    ui_set_mood(UI_MOOD_WORKING);
                } else if (st.work == 0) {
                    ui_set_mood(UI_MOOD_IDLE);
                }
            }
            last_state = st.state;
        }

        /* 唤醒词命中（MultiNet 命令词，模型在 TF 卡）：命中后自动进入录音。
         * 放在语音事件前面：同一拍里先开录音，后面到 ASR 结果时状态已经是"录音中"。 */
        {
            int32_t wake_cmd = 0;
            int32_t wake_prob = 0;
            if (wake_word_take_event(&wake_cmd, &wake_prob)) {
                handle_wake_event(wake_cmd, wake_prob);
            }
        }

        /* M5：语音事件（识别结果 / 派活进度）由网络任务入队，这里在 LVGL 上下文消费。
         * 每拍都查：用户刚松手就等着看结果，慢一拍都会被感知成"卡"。 */
        {
            net_voice_event_t ev;
            while (net_link_take_voice_event(&ev)) {
                handle_voice_event(&ev);
            }
        }

        /* 调试注入的确认条点击（串口 confirm 命令）：刻意放在语音事件之后，
         * 保证同一拍里先消费刚注入的 ASR 文本，再执行按钮动作。 */
        const int debug_act = s_debug_confirm;
        if (debug_act != 0) {
            s_debug_confirm = 0;
            if (s_pending_asr[0] != '\0' || debug_act == UI_CONFIRM_CANCEL + 1) {
                on_confirm((ui_confirm_action_t)(debug_act - 1), NULL);
            } else {
                ESP_LOGW(TAG, "[debug] 没有待确认文本，忽略 confirm 注入");
            }
        }

        /* 录音中：气泡显示已录时长（每 15 拍≈450 ms 刷一次文字）。 */
        if (s_rec_active) {
            if ((ticks % 15) == 0) {
                char line[64];
                snprintf(line, sizeof(line), "我在听…%u.%us", (unsigned)(s_rec_ms / 1000),
                         (unsigned)((s_rec_ms % 1000) / 100));
                bubble_show(line, BUBBLE_SRC_LOCAL);
            }
        }
        status_ring_update();

        /* 唤醒后没人说话：voice_task 置位，这里在 LVGL 上下文里提示一次。 */
        if (s_voice_no_speech != 0) {
            s_voice_no_speech = 0;
            bubble_show("没听到，再说一次", BUBBLE_SRC_LOCAL);
        }
        /* 气泡收尾：网络台词到点（bridge 置空）、本地提示到期、或"等这一句放完再收"。 */
        bubble_tick();

        ticks++;
        /* 每 30 秒报一次心跳：上板时用它确认"任务没死、帧还在跑" */
        if ((ticks % 1000) == 0) {
            net_link_status_t st = {0};
            net_link_get_status(&st);
            frame_decode_stats_t fs = {0};
            frame_decode_get_stats(&fs);
            ESP_LOGI(TAG,
                     "心跳：tick=%" PRIu32 " heap=%" PRIu32 " psram=%" PRIu32
                     " net=%s ip=%s rssi=%d tx=%ddBm ps=%d rx=%" PRIu32 "/%" PRIu32 " ack=%" PRIu32
                     "ms reconnect=%" PRIu32 " pcm=%" PRIu32 "/%" PRIu32 "KB",
                     ticks, (uint32_t)esp_get_free_heap_size(),
                     (uint32_t)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                     net_link_state_name(st.state), st.ip[0] ? st.ip : "-", (int)st.rssi,
                     st.tx_dbm, st.ps_mode, st.rx_text, st.rx_frames, st.last_ack_ms, st.reconnects,
                     st.rx_pcm_chunks, st.rx_pcm_bytes / 1024);
            /* 解码侧：解成了几帧、丢了几帧、耗时多少 —— M3 的验收就看这一行 */
            ESP_LOGI(TAG, "解码：ok=%" PRIu32 " drop=%" PRIu32 " err=%" PRIu32 " skip=%" PRIu32
                          " %" PRIu32 "ms(avg %" PRIu32 "ms, 彩%" PRIu32 "/罩%" PRIu32 ") %ux%u seq=%" PRIu32,
                     fs.decoded, fs.dropped, fs.errors, fs.busy_skips, fs.last_ms, fs.avg_ms, fs.color_ms,
                     fs.mask_ms, (unsigned)fs.last_w, (unsigned)fs.last_h, fs.last_seq);
            /* **长时间运行的硬指标**：最小空闲堆/PSRAM 是"自开机以来的最低水位"，
             * 只要它还在往下掉就说明有泄漏；掉到接近 0 就是下一次 OOM 崩溃。 */
            ESP_LOGI(TAG, "内存水位：内部当前 %" PRIu32 " B / 最小 %" PRIu32
                          " B，PSRAM 最小 %" PRIu32,
                     (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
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

    /* 深睡前对触摸 RST/功放 EN 做了 gpio_hold_en；RTC 域的 hold 在唤醒后仍会保留，
     * 不释放的话功放永远停在"高=关断"，表现就是"唤醒后完全没声"。
     * 先按"功放关断、触摸不复位"的安全电平把脚配成输出，再释放 hold，
     * 避免释放瞬间浮空导致功放"啪"一声。 */
    gpio_set_direction(BSP_AUDIO_EN, GPIO_MODE_OUTPUT);
    gpio_set_level(BSP_AUDIO_EN, 1); /* 高 = 功放关断 */
    (void)gpio_hold_dis(BSP_AUDIO_EN);
    gpio_set_direction(BSP_TP_RST, GPIO_MODE_OUTPUT);
    gpio_set_level(BSP_TP_RST, 1);
    (void)gpio_hold_dis(BSP_TP_RST);
    gpio_deep_sleep_hold_dis();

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
    /* 关机唤醒：ESP_RST_DEEPSLEEP 只说明"从深睡回来"，具体是 BOOT 还是验收定时器
     * 要看 esp_sleep_get_wakeup_causes()/ext1 status。这里只读一次并缓存。 */
    const deep_sleep_wake_t wake_why = deep_sleep_wake_cause();
    ESP_LOGW(TAG, "关机唤醒原因：%s（累计 %u 次）",
             deep_sleep_wake_name(wake_why), (unsigned)deep_sleep_wake_count());

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
    /* 板载设置（NVS "pet_cfg"）：log 里会打印最终生效值，便于确认上次改的东西还在。 */
    (void)app_settings_load();
    /* 网络配置（NVS "pet_net" 优先，出厂头文件兜底）——必须在配网判断/联网前载入。 */
    (void)net_config_init();
    /* USB 串口配网常驻监听：插着电脑随时能用 scripts/provision.ps1 改配置（见 net/serial_config.h）。 */
    serial_config_start();

    /* bring-up 便利：开机时按住 BOOT(KEY2 / GPIO0) 进入触摸诊断模式：
     *   - 串口打印每次按下的 raw 与 8 种候选映射（用于重新标定）
     *   - 屏幕显示触摸光标：圆圈 + 映射后的屏幕坐标
     * 触摸映射已实测标定为 SWAP_MIRROR_Y（见 bsp_touch.h），日常启动不开这些，
     * 免得日志被刷爆、屏幕上多一个圆圈。 */
    /* 深睡唤醒的 GPIO0/GPIO17 会留在 RTC IO 配置；先还给数字域。BOOT 唤醒时
     * 按键可能还按着：不能把这次按住误当成"开机按住 BOOT 进触摸诊断"，否则会
     * 同时进调试模式并刷触摸日志。 */
    if (wake_why != DEEP_SLEEP_WAKE_NONE) {
        (void)rtc_gpio_deinit(BSP_KEY_BOOT);
        (void)rtc_gpio_deinit(BSP_TP_INT);
    }
    s_bringup_touch = (wake_why == DEEP_SLEEP_WAKE_NONE) && boot_key_held();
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
        .on_open_menu = on_open_menu,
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
    /* 设置页的条目回调：所有取值/夹紧/持久化在 on_settings_action 里做。 */
    ui_settings_set_action_cb(on_settings_action, NULL);

    /* 板载 RGB 指示灯：上电白闪 → 之后按"在连网/待机/听/干活/说话"变色。
     * 放在 ui_app_init 之后：它要读 ui_get_mood()。 */
    led_status_init();
    /* 屏幕省电：AWAKE 100% → DIM 12% → OFF；触摸/语音唤醒（P1 息屏省电）。 */
    /* 电池电量：读不到（未装电池）不算错误，只影响"低电提醒"。 */
    bsp_battery_init();
    power_mgr_init();
    /* 气泡分页停留时长：先按默认值（10 s/页、500 ms/字）定下来，bridge 的 welcome.ui
     * 稍后会下发真正的配置（在下面每 15 拍的状态投影里应用）；没下发就一直用默认值。 */
    ui_bubble_set_page_timing(10000, 500);

    /* bring-up 期间把触摸光标打开：屏幕上直接看到"手指按下 → UI 认为点在 (x,y)"。 */
    if (s_bringup_touch) {
        ui_debug_set_touch_cursor(true);
    }

    /* 时间未校准：共享 UI 会显示 "--:--" 而不是 1970 年。bridge 握手时下发 PC 时间后自动显示。 */
    ESP_LOGI(TAG, "时间%s（bridge 握手时下发 PC 时间；未校准时 UI 显示 --:--）",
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
    s_sd_was_mounted = sd_card_mounted();
    s_sd_was_ok = sd_card_media_ok();

    /* TF 卡配网（可选）：卡根目录 wifi.conf 存在且完整 → 覆盖 NVS，后面按新配置联网。
     * 放在配网判断之前：有卡就能直接正常启动，不必进配网模式。 */
    (void)net_config_try_sd();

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
    } else {
        /* 其它错误（典型：资源包版本跟固件不匹配）。能装包时上面已回退成功，
         * 走到这里说明最终没有可用资源包 —— 给用户一条能照做的提示。 */
        uint16_t got = 0;
        uint16_t expect = 0;
        if (local_assets_version_mismatch(&got, &expect)) {
            snprintf(s_assets_note, sizeof(s_assets_note), "资源包 v%u 与固件 v%u 不符，已跳过动画",
                     (unsigned)got, (unsigned)expect);
            ESP_LOGW(TAG, "%s（重新 bake 并烧写/拷贝 assets.pack）", s_assets_note);
        } else {
            ESP_LOGW(TAG, "本地资源包不可用：%s（热点动画走推流）", esp_err_to_name(assets_err));
        }
    }

    /* 待机小动作：资源包/播放器就绪后初始化（它自己统计候选；没资源包就休眠）。 */
    idle_anim_init();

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
    /* M5 确认闸：识别结果要先过用户这一关才派活。 */
    ui_stage_set_confirm_cb(on_confirm, NULL);
    /* 覆盖 ui_app_init 里注册的默认提示回调：默认实现直接改气泡，绕过了气泡寿命管理。 */
    ui_stage_set_notice_cb(on_stage_notice, NULL);
    /* 点空白处 → 宠物"在呢"（低风险反馈；息屏唤醒在 HAL 层，不会走到这里）。 */
    ui_stage_set_blank_tap_cb(on_blank_tap, NULL);
    /* 启动期发现的资源包问题，等 UI 就绪后再说（气泡此时才可用）。 */
    if (s_assets_note[0] != '\0') {
        bubble_show(s_assets_note, BUBBLE_SRC_LOCAL);
    }

    /* M5 录音任务：等 PTT 通知，读到 PCM 就塞上行环（Core0，和网络同核）。 */
    if (audio_in_ready()) {
        if (xTaskCreatePinnedToCore(voice_task, "voice", 4096, NULL, 4, &s_voice_task, 0) != pdPASS) {
            ESP_LOGW(TAG, "录音任务创建失败（语音入口不可用）");
            s_voice_task = NULL;
        }
    } else {
        ESP_LOGW(TAG, "麦克风不可用，语音入口关闭");
    }

    /* 唤醒词监听（第 29 批）：模型从 TF 卡加载，失败只降级成"按住说话"。
     * 放在 voice_task 之后：它要和录音任务协调 I2S RX。 */
    if (audio_in_ready()) {
        const esp_err_t wake_err = wake_word_init();
        if (wake_err == ESP_OK) {
            ESP_LOGI(TAG, "唤醒词监听启动（模型 /sdcard/srmodels，命令词「你好鲸鲸」）");
        } else {
            ESP_LOGW(TAG, "唤醒词监听未启动：%s（仍可用按住说话）", esp_err_to_name(wake_err));
        }
    }

    /* 设置先落地：配网模式/正常模式都要先有正确的亮度、灯、分压比。 */
    settings_apply();

    /* LVGL 先跑起来：配网提示气泡、状态灯、屏幕常亮都依赖它。 */
    xTaskCreatePinnedToCore(lvgl_task, "lvgl", LVGL_TASK_STACK, NULL,
                            LVGL_TASK_PRIO, NULL, LVGL_TASK_CORE);

    /* 运行时配网：首次启动没配置 / 设置页请求 / 开发期强制 → 进 SoftAP 配网页。
     * provisioning_start() 正常不返回（保存或超时后自己重启）。 */
    if (net_config_boot_needs_provision()) {
        provisioning_start(net_config_from_nvs() ? "设置页请求" : "首次启动");
    }

    const esp_err_t net_err = net_link_start();
    if (net_err != ESP_OK && net_err != ESP_ERR_NOT_FOUND) {
        ESP_LOGE(TAG, "网络启动失败：%s（界面继续运行）", esp_err_to_name(net_err));
    }

#if DSH_STRESS_TAP_MS > 0
    xTaskCreatePinnedToCore(stress_task, "stress", 4096, NULL, 4, NULL, 0);
#endif

    ESP_LOGI(TAG, "启动完成：LVGL 任务在 Core%d，周期 %dms", LVGL_TASK_CORE, LVGL_TASK_PERIOD_MS);
}
