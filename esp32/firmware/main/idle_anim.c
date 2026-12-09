/**
 * @file idle_anim.c
 * @brief 待机小动作调度：见 idle_anim.h 的设计说明。
 *
 * 实现取舍：
 *   - **不做资源包外的事情**：候选全部来自 `local_assets_*`（flash 15 个热点集 /
 *     TF 卡 115 个全量集），没资源包时模块直接休眠，不弹气泡不报错。
 *   - **按名字前缀排除语义动画**：资源包索引只有名字/帧数，没有"情绪标签"，所以
 *     用前缀黑名单把 工作状态-/点击回应-/碰撞回应-/睡觉-/余额-/待机 这些
 *     属于其它状态机的动画排除掉，剩下的都当彩蛋。前缀是 __assets 目录的命名约定
 *     （见 bake 脚本），新增动画沿用前缀即可自动生效。
 *   - **随机但不重复**：最近 3 个播过的不会再抽到（候选很少时退化为允许重复）。
 *   - **计时基准用外部传入的 now_ms**：和 main 的 app_now_ms 同一时钟，方便日志对齐；
 *     本模块不建任务/定时器。
 */

#include "idle_anim.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_random.h"

#include "assets/local_assets.h"
#include "assets/local_play.h"

static const char *const TAG = "idle";

/** 进入空闲后第一次小动作的等待区间（毫秒）：别刚待机就动，也别让人等太久。
 *  3~8 s 是照着 PC 桌宠的节奏定的 —— 它几乎一直在随机播小动作。 */
#define IDLE_FIRST_MIN_MS 3000u
#define IDLE_FIRST_MAX_MS 8000u
/** 两段小动作之间的"呼吸空档"区间：1.5~6 s。
 *  PC 桌宠是"播完立刻掷骰下一次"，板子留一点待机呼吸（也顺便避免 24 h 连续解码），
 *  但整体看起来必须是一条**连续的小动作链**，而不是第 20 批那种 35~90 s 才动一次
 *  （用户反馈："待机动画只有一个，不像桌面上的有很多组"）。 */
#define IDLE_GAP_MIN_MS 1500u
#define IDLE_GAP_MAX_MS 6000u
/** 启动失败/候选抽不到时的重试间隔。 */
#define IDLE_RETRY_MS 8000u
/** 最近播过的动画名保留几个（用于避免连续重复）。 */
#define IDLE_HISTORY 3
/** 挑候选时最多试几次（避免死循环；候选很少时退化允许重复）。 */
#define IDLE_PICK_TRIES 24

/** 没有 TF 卡时的兜底候选前缀：flash 热点集里只有这几个一次性动画适合当小动作。 */
#define IDLE_FALLBACK_PREFIX "点击回应"

/** 动画名黑名单前缀：这些属于其它状态机，待机时不该随机冒出来。 */
static const char *const kDenyPrefix[] = {
    "工作状态", /* 干活表情，由 work 状态驱动 */
    "点击回应", /* 戳宠物的回应，由点击/ambient 驱动 */
    "碰撞回应", /* 拖拽/碰撞回应 */
    "睡觉",     /* 睡觉流程（开始/循环/起来） */
    "余额",     /* 余额状态表情 */
    "待机",     /* 待机循环本身（loop 也会被下面的 loop 判断排除） */
    "被鼠标",   /* 鼠标拖拽相关反馈，板上没有鼠标 */
};

static struct {
    bool ready;          /**< 候选 >= 2 才启用 */
    bool enabled;        /**< 设置页开关 */
    uint32_t next_ms;    /**< 下一次触发的时刻；0 = 还没排期 */
    bool playing;        /**< 本模块发起的小动作是否还在播 */
    bool seen;           /**< 播放器是否真的切到了这个动画（区分"已排队"和"已在播"） */
    uint32_t start_ms;   /**< 发起时刻（判断"迟迟没开播"的兜底） */
    char playing_name[48];
    char history[IDLE_HISTORY][48]; /**< 最近播过的名字（环形） */
    int history_count;
    int history_next;
    uint32_t rng;
    uint32_t started;    /**< 累计触发次数（日志用） */
    int candidates;      /**< 候选数量（init 时统计） */
    bool fallback;       /**< 没有彩蛋候选时，退化成"点击回应"当小动作 */
} s_idle = {.enabled = true};

static uint32_t rnd_next(void)
{
    /* xorshift32：够用且不依赖 libc 的 rand 状态 */
    s_idle.rng ^= s_idle.rng << 13;
    s_idle.rng ^= s_idle.rng >> 17;
    s_idle.rng ^= s_idle.rng << 5;
    return s_idle.rng;
}

static uint32_t rnd_range(uint32_t lo_ms, uint32_t hi_ms)
{
    if (hi_ms <= lo_ms) {
        return lo_ms;
    }
    return lo_ms + rnd_next() % (hi_ms - lo_ms);
}

static bool candidate_ok(const local_anim_t *anim, bool fallback)
{
    if (anim == NULL || anim->loop) {
        return false; /* 循环动画是待机/睡觉那类常驻状态，不做小动作 */
    }
    if (fallback) {
        /* 热点集（15 个）里没有彩蛋动画，只有 5 个点击回应 —— 拿它们当小动作总比不动好 */
        return strncmp(anim->name, IDLE_FALLBACK_PREFIX, strlen(IDLE_FALLBACK_PREFIX)) == 0;
    }
    for (size_t i = 0; i < sizeof(kDenyPrefix) / sizeof(kDenyPrefix[0]); i++) {
        const size_t n = strlen(kDenyPrefix[i]);
        if (strncmp(anim->name, kDenyPrefix[i], n) == 0) {
            return false;
        }
    }
    return true;
}

/** 当前资源包里的候选数量（只数一遍，init 时缓存）。 */
static int count_candidates(bool fallback)
{
    int n = 0;
    const int total = local_assets_count();
    for (int i = 0; i < total; i++) {
        if (candidate_ok(local_assets_get(i), fallback)) {
            n++;
        }
    }
    return n;
}

static bool in_history(const char *name)
{
    for (int i = 0; i < s_idle.history_count; i++) {
        if (strcmp(s_idle.history[i], name) == 0) {
            return true;
        }
    }
    return false;
}

static void remember(const char *name)
{
    snprintf(s_idle.history[s_idle.history_next], sizeof(s_idle.history[0]), "%s", name);
    s_idle.history_next = (s_idle.history_next + 1) % IDLE_HISTORY;
    if (s_idle.history_count < IDLE_HISTORY) {
        s_idle.history_count++;
    }
}

/** 随机挑一个候选（跳过最近播过的；试满次数则允许重复）。 */
static const local_anim_t *pick_candidate(void)
{
    const int total = local_assets_count();
    for (int attempt = 0; attempt < IDLE_PICK_TRIES; attempt++) {
        const int idx = (int)(rnd_next() % (uint32_t)total);
        const local_anim_t *anim = local_assets_get(idx);
        if (!candidate_ok(anim, s_idle.fallback)) {
            continue;
        }
        if (in_history(anim->name)) {
            continue;
        }
        return anim;
    }
    /* 候选很少/运气太差：从全部候选里挑第一个没在 history 的，再不行就随便一个 */
    for (int i = 0; i < total; i++) {
        const local_anim_t *anim = local_assets_get(i);
        if (candidate_ok(anim, s_idle.fallback) && !in_history(anim->name)) {
            return anim;
        }
    }
    for (int i = 0; i < total; i++) {
        const local_anim_t *anim = local_assets_get(i);
        if (candidate_ok(anim, s_idle.fallback)) {
            return anim;
        }
    }
    return NULL;
}

void idle_anim_init(void)
{
    s_idle.rng = esp_random();
    if (s_idle.rng == 0) {
        s_idle.rng = 0x9e3779b9u;
    }
    s_idle.candidates = count_candidates(false);
    s_idle.fallback = false;
    if (s_idle.candidates < 2) {
        /* 没插卡时 flash 热点集只有 15 个动画，全是状态/回应类；退而用"点击回应"当小动作。 */
        s_idle.candidates = count_candidates(true);
        s_idle.fallback = (s_idle.candidates >= 2);
    }
    s_idle.ready = (s_idle.candidates >= 2);
    s_idle.next_ms = 0;
    s_idle.playing = false;
    if (s_idle.ready) {
        ESP_LOGI(TAG, "待机小动作就绪：候选 %d 个（资源来自 %s%s，开关 %s）", s_idle.candidates,
                 local_assets_source(), s_idle.fallback ? "，热点集回退为点击回应" : "",
                 s_idle.enabled ? "开" : "关");
    } else {
        ESP_LOGW(TAG, "待机小动作关闭：资源包里只有 %d 个可用候选（需要 >= 2）", s_idle.candidates);
    }
}

void idle_anim_set_enabled(bool on)
{
    if (s_idle.enabled == on) {
        return;
    }
    s_idle.enabled = on;
    if (!on && !s_idle.playing) {
        s_idle.next_ms = 0;
    }
    ESP_LOGI(TAG, "待机小动作：%s", on ? "开" : "关");
}

bool idle_anim_enabled(void) { return s_idle.enabled; }

bool idle_anim_is_active(void) { return s_idle.playing; }

void idle_anim_tick(uint32_t now_ms, const idle_anim_ctx_t *ctx)
{
    if (!s_idle.ready) {
        return;
    }

    /* 1) 收尾：本模块发起的小动作播完/被接管后，播放器会切回待机循环或别的动画 ——
     *    当前动画名一变就说明这一段结束了，重新排下一次。
     *
     * 注意 `start_ambient` 只是**把命令交给播放任务**，下一拍 `local_play_current()`
     * 可能还是旧动画（播放任务还没切）—— 所以先等"看到自己"再判断结束，
     * 否则会在发起后 10 ms 就误判成"播完了"。 */
    if (s_idle.playing) {
        const char *cur = local_play_current();
        if (!s_idle.seen) {
            if (cur != NULL && strcmp(cur, s_idle.playing_name) == 0) {
                s_idle.seen = true;
            } else if ((uint32_t)(now_ms - s_idle.start_ms) > 3000u) {
                ESP_LOGW(TAG, "待机小动作未开播：%s（3 s 内没切过去，跳过）", s_idle.playing_name);
                s_idle.playing = false;
                s_idle.playing_name[0] = '\0';
                s_idle.next_ms = now_ms + IDLE_RETRY_MS;
            }
        } else if (cur == NULL || cur[0] == '\0' || strcmp(cur, s_idle.playing_name) != 0) {
            ESP_LOGI(TAG, "待机小动作结束：%s", s_idle.playing_name);
            s_idle.playing = false;
            s_idle.seen = false;
            s_idle.playing_name[0] = '\0';
            s_idle.next_ms = now_ms + rnd_range(IDLE_GAP_MIN_MS, IDLE_GAP_MAX_MS);
        }
    }

    if (!s_idle.enabled) {
        return;
    }

    /* 2) 现在能自己玩吗：任何一项"忙"都重新计时（避免刚忙完立刻冒动作）。 */
    const bool idle_ok = (ctx != NULL) && !ctx->sleeping && !ctx->working && !ctx->speaking &&
                         !ctx->speech_face_active && !ctx->recording && !ctx->settings_visible &&
                         ctx->screen_on && !ctx->one_shot_busy && !ctx->hold && !s_idle.playing;
    if (!idle_ok) {
        if (!s_idle.playing) {
            s_idle.next_ms = now_ms + rnd_range(IDLE_FIRST_MIN_MS, IDLE_FIRST_MAX_MS);
        }
        return;
    }

    /* 3) 到点：挑一个候选播一次（ambient：bridge 的状态动画随时可以顶掉它）。 */
    if (s_idle.next_ms == 0) {
        s_idle.next_ms = now_ms + rnd_range(IDLE_FIRST_MIN_MS, IDLE_FIRST_MAX_MS);
        return;
    }
    if ((int32_t)(now_ms - s_idle.next_ms) < 0) {
        return;
    }

    const local_anim_t *anim = pick_candidate();
    if (anim == NULL) {
        s_idle.next_ms = now_ms + IDLE_RETRY_MS;
        return;
    }
    /* 24 fps 对 SD 卡上的 140 宽动画偏紧（单帧解码 ~45 ms）；20 fps 更稳，观感差别不大。 */
    /* fps 传 0 = 用资源包里的原始帧率（烘焙自 24 fps 源）。原来硬编码 20 fps，
         * 比源慢 20%，看起来像"慢动作"，也是用户反馈"帧率低"的直接来源之一。 */
    if (!local_play_start_ambient(anim->name, 0, false)) {
        ESP_LOGW(TAG, "待机小动作启动失败：%s", anim->name);
        s_idle.next_ms = now_ms + IDLE_RETRY_MS;
        return;
    }

    snprintf(s_idle.playing_name, sizeof(s_idle.playing_name), "%s", anim->name);
    remember(anim->name);
    s_idle.playing = true;
    s_idle.seen = false;
    s_idle.start_ms = now_ms;
    s_idle.started++;
    s_idle.next_ms = now_ms + 4u * IDLE_GAP_MAX_MS; /* 兜底：收尾检测漏了也不会重复触发 */
    ESP_LOGI(TAG, "待机小动作：%s（第 %" PRIu32 " 次，候选 %d 个%s）", anim->name, s_idle.started,
             s_idle.candidates, s_idle.fallback ? "，回退" : "");
}
