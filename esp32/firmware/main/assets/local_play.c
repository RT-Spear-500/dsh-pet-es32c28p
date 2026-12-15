/**
 * @file local_play.c
 * @brief 本地播放引擎：flash 资源包 → tjpgd 解码 → LVGL 上屏，全程不走网络。
 *
 * 帧节奏用**绝对时间**推进（deadline += 1/fps），而不是 vTaskDelay(interval)：
 * 解码耗时抖动（21~30 ms）会逐帧累积成漂移，用绝对时间可以自动补偿——某一帧慢了
 * 下一帧就少睡一点，长期帧率仍然准确。这也是所有播放器/渲染循环的标准做法。
 */

#include "local_play.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "assets/local_assets.h"
#include "frame/frame_decode.h"

static const char *TAG = "local_play";

/* ── 自适应帧率 ─────────────────────────────────────────────────────────────
 * 为什么需要：24 fps 的预算是 41.7 ms，而单帧成本 = 读卡 + 软件 JPEG 解码
 * （彩色 + 半分辨率遮罩 + 遮罩双线性放大）≈ 1.3~1.6 µs/像素。整屏特效
 * （放烟花 254×152 = 38.6k px、吹气球 250×138）单帧要 50~60 ms，24 fps 根本
 * 追不上 —— 结果不是"慢一点"，而是**按绝对时间丢帧**：画面一跳一跳。
 *
 * 对策：先按请求/原生 fps 播；量到实际单帧成本持续超出预算，就把**这一段**的
 * 目标帧率降到能跑满的值（241 帧 @19 fps ≈ 12.7 s，而不是 10 s）。
 *   - 只降不升：贴着临界值来回升降会变成帧率抖动，比稳定慢放更难看；
 *   - 观测窗 24 帧（≈1 s）：太短会被 WiFi 抢占的偶发长帧带偏，太长又要卡一秒；
 *   - 余量 1.15：按"平均成本 × 1.15"算目标周期，给网络任务抢占留空间；
 *   - 下限 8 fps：再低就不像动画了，宁可丢帧。
 * 一帧正常的动画（≤26k 像素）永远不会触发，行为与之前完全一致。 */
#define LOCAL_PLAY_ADAPT_WINDOW 24    /**< 观测窗（帧） */
#define LOCAL_PLAY_ADAPT_BUDGET_PCT 95 /**< 单帧均耗时超过预算这么多 % 就降 */
#define LOCAL_PLAY_ADAPT_MARGIN 1.15  /**< 目标周期 = 均耗时 × 该倍数 */
#define LOCAL_PLAY_MIN_FPS 8          /**< 自适应下限 */

/* ── 读盘失败熔断（第 27 批）───────────────────────────────────────────────
 * 用户反馈"TF 卡有时候会掉，宠物动作突然停顿"。原实现在读帧失败时只是"下一拍
 * 再读同一帧"：坏块/接触不良会让它**永远卡在同一帧**，而且日志只打前 3 条，
 * 看起来就是"突然不动了"。
 *
 * 现在：连续失败 8 帧（≈330 ms）→ 判定本段读不下去 → 停播 + 置 stall 标志，
 * 主循环下一拍立即探活并重启待机动画。把"永久冻结"降级成"一次短暂停顿"。
 * 为什么是 8：单次 CRC/超时通常 1~2 帧内重试就恢复；8 帧足够确认不是瞬抖，
 * 又不会让用户盯着静止画面超过 0.4 s。 */
#define LOCAL_PLAY_READ_FAIL_LIMIT 8

/** 播放任务读盘熔断时填的动画名（主循环取走用于日志） */
static volatile bool s_stall_pending;
static char s_stall_name[48];

/** 播放命令（任务与调用方之间传递） */
typedef struct {
    const local_anim_t *anim;
    uint8_t fps;
    bool loop;
    bool stop;
} play_cmd_t;

static SemaphoreHandle_t s_lock;
static SemaphoreHandle_t s_signal;
static TaskHandle_t s_task;
static bool s_ready;

static play_cmd_t s_cmd;           /**< 待处理命令（s_lock 保护） */
static bool s_pending;
static bool s_active;
static bool s_paused;
/** 说话表情等"舞台持有者"：置位时外部换动画请求一律忽略（见 local_play_set_hold） */
static volatile bool s_hold;

/**
 * 一次性动作的"排队位"：bridge 推来的环境动画（PC 桌宠的点击回应等）在当前一次性动作播完前
 * 不立刻切换，只留最新一条。用户自己的点击走 override（force），不受这里影响。
 */
static char s_deferred_name[48];
static uint8_t s_deferred_fps;
static bool s_deferred_loop;
static bool s_deferred;

/** 链式下一段（互动菜单的 睡觉-开始 → 睡觉-循环）：一次性动作播完直接接上，不回落待机。 */
static char s_next_name[48];
static uint8_t s_next_fps;
static bool s_next_loop;
static bool s_has_next;
static char s_current[48];

/* 帧数据**双缓冲**：一帧正在解码上屏，下一帧已经在读了。
 * 为什么：SD 卡读一帧要 3~8 ms，如果和渲染串在关键路径上，24 fps 的 41.6 ms 预算
 * 会被吃掉一截（实测 22.9 fps）。提前读能把这段延迟藏进"等下一帧"的空闲里。 */
static uint8_t *s_col_buf[2];  /**< 彩色 JPEG 缓冲 × 2（PSRAM） */
static uint8_t *s_mask_buf[2]; /**< 遮罩 JPEG 缓冲 × 2（PSRAM） */

static uint32_t s_played;
static uint32_t s_errors;
static uint32_t s_avg_ms;
/* 120 帧窗口内的分项累计：读卡 vs 解码+上屏。
 * 为什么要分开：用户反馈"随机动画帧率低"时，第一件事是分清**卡慢**还是**算力慢** ——
 * 两者的对策完全不同（前者换高倍速卡/减小帧体积，后者降分辨率/降 fps）。 */
static uint32_t s_read_ms_sum;
static uint32_t s_render_ms_sum;
static uint32_t s_win_frames; /**< 当前统计窗口里已处理完的帧数（窗口 = 120 帧） */

/**
 * 找一个"待机循环"动画：资源包里带 loop 标志的那个（打包时按 待机/呼吸/循环 判定）。
 *
 * 为什么需要它：DSH 只在**动画名变化**时下发 anim 指令，所以一次性动作（挥手、生气…）
 * 播完之后不会再有新命令，屏幕就会定格在最后一帧 —— 看起来像死机，其实是"停在姿势上"。
 * 正确做法是本地自己回落到待机循环，让宠物继续呼吸。
 */
static const local_anim_t *find_idle_anim(void)
{
    const uint32_t n = local_assets_count();
    for (uint32_t i = 0; i < n; i++) {
        const local_anim_t *a = local_assets_get((int)i);
        if (a != NULL && a->loop) {
            return a;
        }
    }
    return NULL;
}

/** 实际播放任务：按绝对时间节奏推进帧号，解码上屏。 */
static void play_task(void *arg)
{
    (void)arg;
    for (;;) {
        xSemaphoreTake(s_signal, portMAX_DELAY);

        for (;;) {
            play_cmd_t cmd;
            xSemaphoreTake(s_lock, portMAX_DELAY);
            cmd = s_cmd;
            s_pending = false;
            xSemaphoreGive(s_lock);

            if (cmd.stop || cmd.anim == NULL) {
                s_active = false;
                s_current[0] = '\0';
                break;
            }

            const local_anim_t *anim = cmd.anim;
            const uint8_t fps = (cmd.fps > 0 && cmd.fps <= 60) ? cmd.fps : (anim->fps ? anim->fps : 24);
            /* fps_eff / frame_us 会被自适应下调（见 LOCAL_PLAY_ADAPT_*） */
            uint8_t fps_eff = fps;
            uint32_t frame_us = 1000000u / fps_eff;
            bool fps_adapted = false;  /**< 本段已经降过帧，不再动（避免抖动） */
            uint32_t adapt_sum_us = 0; /**< 观测窗内单帧总耗时 */
            uint32_t adapt_n = 0;      /**< 观测窗内已累计帧数 */
            snprintf(s_current, sizeof(s_current), "%s", anim->name);

            if (local_assets_prepare(anim) != ESP_OK) {
                ESP_LOGE(TAG, "帧表读取失败：%s", anim->name);
                /* 修（第 27 批）：这里原来只置 s_active=false，却把 s_current 留成
                 * 刚设的动画名 —— idle_anim 看到"当前动画 == 自己发起的动作"就以为
                 * 它在播，再也不会重试，画面**永久定格**。现在清名 + 上报熔断，
                 * 交给主循环立即探活并重启待机动画。 */
                s_active = false;
                s_current[0] = '\0';
                snprintf(s_stall_name, sizeof(s_stall_name), "%s", anim->name);
                s_stall_pending = true;
                /* 顺带清掉旧命令，避免信号量残留导致同一段坏动画再试一次。 */
                xSemaphoreTake(s_lock, portMAX_DELAY);
                if (!s_pending) {
                    s_cmd.anim = NULL;
                    s_cmd.stop = true;
                }
                xSemaphoreGive(s_lock);
                break;
            }

            ESP_LOGI(TAG, "本地播放开始：%s %u 帧 @%u fps%s（%ux%u，遮罩 %ux%u）", anim->name,
                     (unsigned)anim->frames, (unsigned)fps, cmd.loop ? " 循环" : "", (unsigned)anim->width,
                     (unsigned)anim->height, (unsigned)anim->mask_w, (unsigned)anim->mask_h);
            s_active = true;
            /* 统计窗口跟着动画走：新动画从 0 开始，否则第一份 120 帧报告会带上
             * 上一段动画（甚至上一段解码失败）的累计值，看起来像"解码 54 ms"。 */
            s_read_ms_sum = 0;
            s_render_ms_sum = 0;
            s_win_frames = 0;

            int64_t next_us = esp_timer_get_time();
            const int64_t run_start_us = next_us;
            int64_t paused_total_us = 0;
            int64_t pause_started_us = 0;
            uint32_t decoded = 0;
            uint32_t read_fail_streak = 0; /**< 连续读帧失败次数（熔断用） */
            bool interrupted = false;
            bool stalled = false; /**< 熔断停播（区别于"被新命令打断"） */

            /* 每帧都先读当前帧，再预读下一帧；暂停时不再读卡或解码。 */
            int cur = 0;
            bool have[2] = {false, false};
            size_t col_len[2] = {0, 0};
            size_t mask_len[2] = {0, 0};

            for (;;) {
                /* 息屏时等唤醒或新命令；不保留过期帧时钟，避免唤醒后追帧。 */
                xSemaphoreTake(s_lock, portMAX_DELAY);
                const bool has_new = s_pending;
                const bool paused = s_paused;
                xSemaphoreGive(s_lock);
                if (has_new) {
                    interrupted = true;
                    break;
                }
                if (paused) {
                    if (pause_started_us == 0) {
                        pause_started_us = esp_timer_get_time();
                    }
                    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
                    continue;
                }
                if (pause_started_us != 0) {
                    const int64_t resumed_us = esp_timer_get_time();
                    paused_total_us += resumed_us - pause_started_us;
                    pause_started_us = 0;
                    next_us = resumed_us;
                }

                const int frame = (int)(decoded % anim->frames);
                const int64_t t0 = esp_timer_get_time();

                /* 当前帧没预读到（首帧读失败 / 单帧动画来回换槽）就现场补读一次 */
                if (!have[cur]) {
                    const int64_t tread = esp_timer_get_time();
                    have[cur] = (local_assets_read_frame(anim, frame, s_col_buf[cur], LOCAL_PLAY_FRAME_BYTES,
                                                        &col_len[cur], s_mask_buf[cur], LOCAL_PLAY_FRAME_BYTES,
                                                        &mask_len[cur]) == ESP_OK);
                    s_read_ms_sum += (uint32_t)((esp_timer_get_time() - tread) / 1000);
                }
                if (!have[cur]) {
                    s_errors++;
                    read_fail_streak++;
                    if (read_fail_streak == 1 || read_fail_streak >= LOCAL_PLAY_READ_FAIL_LIMIT) {
                        ESP_LOGE(TAG, "读帧失败（%s 帧 %d，连续 %" PRIu32 " 次）", anim->name, frame,
                                 read_fail_streak);
                    }
                    if (read_fail_streak >= LOCAL_PLAY_READ_FAIL_LIMIT) {
                        /* 熔断：这一段读不下去了。停播并交给主循环"立即探活 + 重启待机动画"，
                         * 不再无限重试同一帧（那正是"动作突然停顿"的直接原因）。 */
                        snprintf(s_stall_name, sizeof(s_stall_name), "%s", anim->name);
                        s_stall_pending = true;
                        s_errors++;
                        interrupted = true;
                        stalled = true;
                        break;
                    }
                    vTaskDelay(pdMS_TO_TICKS(5)); /* 读失败别满速空转抢 CPU/WiFi */
                } else {
                    read_fail_streak = 0;
                    const int64_t trend = esp_timer_get_time();
                    const bool rendered =
                        frame_decode_render_owned(s_col_buf[cur], col_len[cur], s_mask_buf[cur], mask_len[cur], anim);
                    s_render_ms_sum += (uint32_t)((esp_timer_get_time() - trend) / 1000);
                    s_win_frames++;
                    if (!rendered) {
                        s_errors++;
                    } else {
                        decoded++;
                        s_played++;
                    }
                }
                have[cur] = false;

                /* 预读下一帧到另一个缓冲（帧数 > 1 才有意义） */
                if (anim->frames > 1) {
                    const int next_frame = (int)(decoded % anim->frames);
                    const int other = 1 - cur;
                    const int64_t tread = esp_timer_get_time();
                    have[other] = (local_assets_read_frame(anim, next_frame, s_col_buf[other], LOCAL_PLAY_FRAME_BYTES,
                                                          &col_len[other], s_mask_buf[other],
                                                          LOCAL_PLAY_FRAME_BYTES, &mask_len[other]) == ESP_OK);
                    s_read_ms_sum += (uint32_t)((esp_timer_get_time() - tread) / 1000);
                    cur = other;
                }

                s_avg_ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);

                /* 自适应帧率：一帧的真实成本 = 读卡 + 解码 + 遮罩放大（含 WiFi 抢占）。
                 * 连续 24 帧平均都超出预算的 95% → 把这一段降到能跑满的帧率。 */
                adapt_sum_us += (uint32_t)(esp_timer_get_time() - t0);
                adapt_n++;
                if (!fps_adapted && adapt_n >= LOCAL_PLAY_ADAPT_WINDOW) {
                    const uint32_t avg_us = adapt_sum_us / adapt_n;
                    if (avg_us * 100u > frame_us * LOCAL_PLAY_ADAPT_BUDGET_PCT) {
                        uint32_t want = (uint32_t)(1000000.0 / ((double)avg_us * LOCAL_PLAY_ADAPT_MARGIN));
                        if (want < LOCAL_PLAY_MIN_FPS) {
                            want = LOCAL_PLAY_MIN_FPS;
                        }
                        if (want < fps_eff) {
                            ESP_LOGW(TAG,
                                     "自适应帧率：%s %u → %u fps（单帧实测 %" PRIu32 ".%" PRIu32
                                     " ms 超出 %u fps 的 %u ms 预算，降帧保顺滑）",
                                     anim->name, (unsigned)fps_eff, (unsigned)want, avg_us / 1000,
                                     (avg_us % 1000) / 100, (unsigned)fps_eff, (unsigned)(frame_us / 1000));
                            fps_eff = (uint8_t)want;
                            frame_us = 1000000u / fps_eff;
                        }
                        fps_adapted = true;
                    }
                    adapt_sum_us = 0;
                    adapt_n = 0;
                }

                /* 每 120 帧报一次**实测**帧率：这是判断"流畅不流畅"的唯一硬指标。
                 * 单帧耗时只说明解码够快，真实帧率还要看节奏/调度有没有被打断
                 * （例如网络任务抢核、flash 读缓存抖动）。 */
                if (decoded > 0 && decoded % 120 == 0) {
                    const int64_t span_us = esp_timer_get_time() - run_start_us - paused_total_us;
                    const double fps_real = span_us > 0 ? (double)decoded * 1000000.0 / (double)span_us : 0.0;
                    /* 分项：读卡 vs 解码（含遮罩重采样）。预算 = 1000/fps ms。
                     * 窗口内帧数单独计数：解码失败不增 decoded，用 decoded 做分母会偏大。 */
                    const uint32_t win = s_win_frames ? s_win_frames : 1;
                    const uint32_t read_ms = s_read_ms_sum / win;
                    const uint32_t render_ms = s_render_ms_sum / win;
                    s_read_ms_sum = 0;
                    s_render_ms_sum = 0;
                    s_win_frames = 0;
                    ESP_LOGI(TAG,
                             "%s：已播 %" PRIu32 " 帧，实测 %.1f fps（目标 %u），单帧均 %" PRIu32
                             " ms（读卡 %" PRIu32 " / 解码 %" PRIu32 "）",
                             anim->name, decoded, fps_real, (unsigned)fps_eff, s_avg_ms, read_ms, render_ms);
                }

                next_us += frame_us;
                const int64_t now = esp_timer_get_time();
                if (next_us > now) {
                    /* 睡到下一帧的绝对时刻；按 ms 向上取整避免提前醒 */
                    const int64_t wait_us = next_us - now;
                    TickType_t ticks = (TickType_t)((wait_us + 999) / (1000000 / configTICK_RATE_HZ));
                    if (ticks == 0) {
                        ticks = 1;
                    }
                    vTaskDelay(ticks);
                } else if (now - next_us > (int64_t)frame_us * 3) {
                    /* 落后超过 3 帧：重置基准，避免"追赶式快放" */
                    next_us = now;
                    /* 重置后仍要睡 1 tick：否则"解码比帧预算慢"时会满速空转，
                     * 把 IDLE0 饿死 → task_wdt 报 IDLE0（第 29 批加唤醒监听后
                     * CPU0 变紧，实测 8.9 s/17.6 s 两次触发）。 */
                    vTaskDelay(1);
                } else if (next_us <= now) {
                    /* 落后但不足 3 帧：至少让出 1 tick，给 IDLE0/低优先级任务活路 */
                    vTaskDelay(1);
                }

                if (!cmd.loop && decoded >= anim->frames) {
                    break;
                }
            }

            if (!interrupted) {
                ESP_LOGI(TAG, "本地播放结束：%s 共 %" PRIu32 " 帧（单帧均 %" PRIu32 " ms）", anim->name, decoded,
                         s_avg_ms);
            }
            s_active = false;
            s_current[0] = '\0';
            if (stalled) {
                /* 熔断收尾：绝不能让外层命令循环"原地重播"同一段坏动画（实测会连撞）。
                 * 清掉旧命令（若有新命令待处理则保留），回外层等主循环下发的待机动画。 */
                xSemaphoreTake(s_lock, portMAX_DELAY);
                if (!s_pending) {
                    s_cmd.anim = NULL;
                    s_cmd.stop = true;
                }
                xSemaphoreGive(s_lock);
                break;
            }
            if (!interrupted) {
                /* 链式下一段最优先：菜单「睡觉」= 睡觉-开始 → 睡觉-循环。
                 * 中间绝不能插一帧待机（角色会先站起来再躺下，一眼穿帮），所以
                 * 这条分支必须排在"排队环境动画"和"回落待机"之前。 */
                char chained[48] = {0};
                uint8_t chained_fps = 0;
                bool chained_loop = false;
                bool have_chain = false;
                xSemaphoreTake(s_lock, portMAX_DELAY);
                if (s_has_next) {
                    snprintf(chained, sizeof(chained), "%s", s_next_name);
                    chained_fps = s_next_fps;
                    chained_loop = s_next_loop;
                    have_chain = true;
                    s_has_next = false;
                }
                xSemaphoreGive(s_lock);
                if (have_chain) {
                    const local_anim_t *na = local_assets_find(chained);
                    if (na != NULL) {
                        xSemaphoreTake(s_lock, portMAX_DELAY);
                        s_cmd.anim = na;
                        s_cmd.fps = chained_fps ? chained_fps : na->fps;
                        s_cmd.loop = chained_loop;
                        s_cmd.stop = false;
                        xSemaphoreGive(s_lock);
                        ESP_LOGI(TAG, "链式接上：%s（%s）", na->name, chained_loop ? "循环" : "一次");
                        continue;
                    }
                    ESP_LOGW(TAG, "链式下一段不存在：%s（回落待机）", chained);
                }
                /* 有排队的环境动画：先接上它（PC 桌宠的一次性动作），不回落待机 */
                if (s_deferred) {
                    const local_anim_t *queued = local_assets_find(s_deferred_name);
                    const uint8_t queued_fps = s_deferred_fps;
                    const bool queued_loop = s_deferred_loop;
                    s_deferred = false;
                    if (queued != NULL) {
                        xSemaphoreTake(s_lock, portMAX_DELAY);
                        s_cmd.anim = queued;
                        s_cmd.fps = queued_fps;
                        s_cmd.loop = queued_loop;
                        xSemaphoreGive(s_lock);
                        ESP_LOGI(TAG, "排队动画接上：%s", queued->name);
                        continue;
                    }
                }
                /* 一次性动作播完：停 350 ms 让动作"落地"，然后自动回落到待机循环。
                 * 期间如果来了新命令（用户又点了），就让位给新命令。 */
                const local_anim_t *idle = find_idle_anim();
                if (idle == NULL) {
                    break;
                }
                /* 动作落地停顿：350 ms 在 20 fps 时代是"喘口气"，但和待机小动作连播在
                 * 一起就变成一眼能看出来的卡顿（每段末尾定格 1/3 秒）。120 ms 够让上一段
                 * 的最后一帧"停一下"，又不至于看起来像掉帧。 */
                vTaskDelay(pdMS_TO_TICKS(120));
                bool has_new = false;
                xSemaphoreTake(s_lock, portMAX_DELAY);
                has_new = s_pending;
                if (!has_new) {
                    s_cmd.anim = idle;
                    s_cmd.fps = 0;
                    s_cmd.loop = true;
                }
                xSemaphoreGive(s_lock);
                if (has_new) {
                    break; /* 外层等信号后取新命令 */
                }
                ESP_LOGI(TAG, "回落待机：%s（一次性动作播完不停格）", idle->name);
                continue;
            }
        }
    }
}

esp_err_t local_play_init(void)
{
    if (s_ready) {
        return ESP_OK;
    }
    s_lock = xSemaphoreCreateMutex();
    s_signal = xSemaphoreCreateBinary();
    if (s_lock == NULL || s_signal == NULL) {
        return ESP_ERR_NO_MEM;
    }
    for (int i = 0; i < 2; i++) {
        s_col_buf[i] = heap_caps_malloc(LOCAL_PLAY_FRAME_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        s_mask_buf[i] = heap_caps_malloc(LOCAL_PLAY_FRAME_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_col_buf[i] == NULL || s_mask_buf[i] == NULL) {
            ESP_LOGE(TAG, "帧缓冲分配失败");
            return ESP_ERR_NO_MEM;
        }
    }
    if (xTaskCreatePinnedToCore(play_task, "local_play", LOCAL_PLAY_TASK_STACK, NULL, LOCAL_PLAY_TASK_PRIO,
                                &s_task, LOCAL_PLAY_TASK_CORE) != pdPASS) {
        ESP_LOGE(TAG, "播放任务创建失败");
        return ESP_ERR_NO_MEM;
    }
    s_ready = true;
    ESP_LOGI(TAG, "本地播放就绪（单帧缓冲 %u KB × 2，核 %d）", LOCAL_PLAY_FRAME_BYTES / 1024,
             LOCAL_PLAY_TASK_CORE);
    return ESP_OK;
}

static bool start_ex(const char *name, uint8_t fps, bool loop, bool force, bool ambient)
{
    if (!s_ready || name == NULL) {
        return false;
    }
    if (s_hold && !force) {
        return true; /* 舞台被持有：假装成功，避免调用方误以为本地不可用而改推流 */
    }
    const local_anim_t *anim = local_assets_find(name);
    if (anim == NULL) {
        return false; /* 资源包里没有 → 调用方回退推流 */
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    /* 同一个循环动画再请求一次 = 继续播，不要从头开始（bridge 会周期性重发 anim） */
    const bool same_loop = loop && (s_cmd.anim == anim) && !s_cmd.stop;
    const bool one_shot_busy = s_active && !s_cmd.loop;
    xSemaphoreGive(s_lock);
    if (same_loop) {
        if (force) {
            s_deferred = false; /* 用户自己点了：丢掉过期的环境动画 */
        }
        return true;
    }

    if (!force && ambient && one_shot_busy) {
        /* 环境动画不打断正在进行的一次性动作（PC 桌宠点击回应常成串下发）：
         * 只记最新一条，等当前动作播完再接上。 */
        snprintf(s_deferred_name, sizeof(s_deferred_name), "%s", name);
        s_deferred_fps = fps;
        s_deferred_loop = loop;
        s_deferred = true;
        ESP_LOGI(TAG, "播放中：%s 排队（不打断 %s）", name, s_current);
        return true;
    }
    if (force) {
        s_deferred = false; /* 用户动作优先，过期的环境动画不再补播 */
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_cmd.anim = anim;
    s_cmd.fps = fps ? fps : anim->fps;
    s_cmd.loop = loop;
    s_cmd.stop = false;
    s_pending = true;
    s_has_next = false; /* 新命令优先：旧的链式下一段作废 */
    xSemaphoreGive(s_lock);
    xSemaphoreGive(s_signal);
    xTaskNotifyGive(s_task);
    return true;
}

void local_play_stop(void)
{
    if (!s_ready) {
        return;
    }
    s_deferred = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_cmd.anim = NULL;
    s_cmd.stop = true;
    s_pending = true;
    s_has_next = false;
    xSemaphoreGive(s_lock);
    xSemaphoreGive(s_signal);
    xTaskNotifyGive(s_task);
}

/** 语义状态动画（工作/睡觉/待机等）：可以立刻切，不等一次性动作播完。 */
bool local_play_start(const char *name, uint8_t fps, bool loop) { return start_ex(name, fps, loop, false, false); }

/** 环境动画（PC 桌宠的点击回应等）：当前一次性动作没播完时只排队，不打断。 */
bool local_play_start_ambient(const char *name, uint8_t fps, bool loop) { return start_ex(name, fps, loop, false, true); }

/** 用户在说话表情期间戳宠物：绕开 hold，保证点击回应不被表情占用吞掉。 */
bool local_play_start_override(const char *name, uint8_t fps, bool loop) { return start_ex(name, fps, loop, true, false); }

bool local_play_queue_next(const char *name, uint8_t fps, bool loop)
{
    if (!s_ready || name == NULL || name[0] == '\0') {
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    snprintf(s_next_name, sizeof(s_next_name), "%s", name);
    s_next_fps = fps;
    s_next_loop = loop;
    s_has_next = true;
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "排队下一段：%s（%s）", name, loop ? "循环" : "一次");
    return true;
}

void local_play_set_hold(bool hold)
{
    s_hold = hold;
    if (hold) {
        s_deferred = false; /* 说话表情接管舞台，排队的环境动画作废 */
        s_has_next = false; /* 链式下一段同理 */
    }
}

void local_play_set_paused(bool paused)
{
    if (!s_ready) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const bool changed = s_paused != paused;
    s_paused = paused;
    xSemaphoreGive(s_lock);
    if (changed) {
        xTaskNotifyGive(s_task);
    }
}

bool local_play_stop_wait(uint32_t timeout_ms)
{
    if (!s_ready) {
        return true;
    }
    local_play_stop();
    uint32_t waited = 0;
    while (s_active && waited < timeout_ms) {
        vTaskDelay(pdMS_TO_TICKS(5));
        waited += 5;
    }
    return !s_active;
}

bool local_play_active(void) { return s_active; }

bool local_play_is_looping(void)
{
    if (!s_ready) {
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const bool looping = s_cmd.loop;
    xSemaphoreGive(s_lock);
    return looping;
}

const local_anim_t *local_play_current_anim(void)
{
    if (!s_active) {
        return NULL;
    }
    return local_assets_find(s_current);
}

const char *local_play_current(void) { return s_current; }

void local_play_get_stats(uint32_t *played, uint32_t *errors, uint32_t *avg_ms)
{
    if (played != NULL) {
        *played = s_played;
    }
    if (errors != NULL) {
        *errors = s_errors;
    }
    if (avg_ms != NULL) {
        *avg_ms = s_avg_ms;
    }
}

bool local_play_take_stall(char *name, size_t name_cap)
{
    if (!s_stall_pending) {
        return false;
    }
    s_stall_pending = false;
    if (name != NULL && name_cap > 0) {
        snprintf(name, name_cap, "%s", s_stall_name);
    }
    return true;
}
