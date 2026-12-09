/**
 * @file pet_menu.c
 * @brief 互动菜单动作库的实现：前缀分类 + 随机选片 + 睡觉三段式查询。
 *
 * 设计取舍：
 *   - **前缀而不是名单**：资源包会随烘焙更新（115 个动画还会长），写死名单每加
 *     一个动画就要改固件；命名约定（口味前缀）是烘焙脚本的一部分，跟着它走即可。
 *   - **两次遍历、零分配**：先数候选再随机取第 k 个，不在热路径 malloc，也不会
 *     因为"抓到的名字资源包里没有"而空播。
 *   - 随机源用 `esp_random()`（硬件 RNG），连续点两次不会播同一段（除非分类只有一个）。
 *
 * 依赖：local_assets 的只读索引（已在无资源包时返回 0 个动画）。
 */

#include "pet_menu.h"

#include <stddef.h>
#include <string.h>

#include "esp_log.h"
#include "esp_random.h"

static const char *TAG = "pet_menu";

/** 一个分类 = 提示语 + 一组名字前缀。 */
typedef struct {
    const char *name;  /**< 日志用短名 */
    const char *hint;  /**< 气泡提示（2 个字以上的口语话术） */
    const char *const *prefix;
    size_t prefix_count;
} menu_cat_t;

/* ── 分类前缀表 ─────────────────────────────────────────────────────────────
 * 前缀只写"名字开头"，允许一个动画同时属于多个分类（例如 放烟花 既在节日也在特效）。
 * 这里**不包含** 睡觉/待机/吃白饭：睡觉是固定三段式，吃白饭暂缓（见头文件说明）。 */
static const char *const kFoodPrefix[] = {"吃", "期待开饭", "大口吃零食", "偷吃零食"};
static const char *const kPlayPrefix[] = {
    "踢毽子", "荡秋千", "放风筝", "抽陀螺", "骑木马", "三球抛接", "玩水枪",
    "原地蹲下玩玩具汽车", "原地专心玩魔方", "下五子棋", "堆雪人", "撸猫", "照镜子",
    "原地敲击桌面互动", "原地跳跃抓碎头顶物品", "小幅度原地360度旋转展示",
    "原地漂浮踏步", "原地重力下蹲压缩", "开心小跑", "侧身急躁跑", "螃蟹走路",
    "玩游戏气急败坏", "被吓一跳", "原地左转奔跑",
};
static const char *const kWorkPrefix[] = {"工作状态"};
static const char *const kBalancePrefix[] = {"余额"};
static const char *const kReactPrefix[] = {"点击回应", "碰撞回应"};
static const char *const kFestivalPrefix[] = {
    "中秋赏月吃月饼", "装点圣诞树", "吃粽子", "吃青团", "插茱萸赏菊", "吃重阳糕",
    "吃腊八粥", "吃汤圆", "吃饺子", "吃年糕", "吃长寿面", "吃西瓜", "收红包",
    "讨糖南瓜灯", "放河灯", "放孔明灯", "写福字", "舞狮头", "放烟花",
};
static const char *const kEffectPrefix[] = {
    "变鸽子", "蓝鲸现世", "萌化小幽灵", "鲸鱼吐泡泡特效", "用鲸鱼尾巴拍打地面",
    "蝴蝶蜜蜂环绕头顶开花", "凭空生花", "扑克魔术", "女仆屈膝礼仪", "优雅女仆舞",
    "整体换装试色", "动物环绕", "吹气球", "原地漂浮踏步",
};
static const char *const kDailyPrefix[] = {
    "晨间刷牙", "写代码", "轻快记录", "拆礼物", "摇扇纳凉", "碎碎念", "原地小憩沉眠",
    "超大伸懒腰", "打瞌睡被惊醒", "哈欠连天", "深度思考碎碎念", "轻快摇摆舞",
    "可爱宅舞", "悠闲哼歌", "东张西望", "被鼠标拖拽悬空反馈",
};

#define CAT_ENTRY(nm, hp, arr) [PET_MENU_##nm] = {#nm, hp, arr, sizeof(arr) / sizeof(arr[0])}

static const menu_cat_t kCats[PET_MENU_COUNT] = {
    CAT_ENTRY(FOOD, "吃点什么好呢…", kFoodPrefix),
    CAT_ENTRY(PLAY, "出去玩咯！", kPlayPrefix),
    CAT_ENTRY(WORK, "开工！", kWorkPrefix),
    CAT_ENTRY(BALANCE, "数数家底…", kBalancePrefix),
    CAT_ENTRY(REACT, "戳我干嘛～", kReactPrefix),
    CAT_ENTRY(FESTIVAL, "过节啦！", kFestivalPrefix),
    CAT_ENTRY(EFFECT, "变个魔术～", kEffectPrefix),
    CAT_ENTRY(DAILY, "日常营业中…", kDailyPrefix),
};

/** 明确暂缓的动作（多图合成，设备端没有那层精灵）。 */
static const char *const kDenyPrefix[] = {
    "吃白饭", /* 桌面版另有独立白饭精灵随机落下，设备端暂缓（用户已确认） */
};

static const menu_cat_t *cat_of(pet_menu_item_t item)
{
    if (item < PET_MENU_FOOD || item > PET_MENU_DAILY) {
        return NULL;
    }
    return &kCats[item];
}

static bool prefix_hit(const char *const *prefix, size_t count, const char *name)
{
    for (size_t i = 0; i < count; i++) {
        const size_t n = strlen(prefix[i]);
        if (n > 0 && strncmp(name, prefix[i], n) == 0) {
            return true;
        }
    }
    return false;
}

/** 候选判定：属于本分类、不是循环动画、不在暂缓名单里。 */
static bool is_candidate(const menu_cat_t *cat, const local_anim_t *anim)
{
    if (cat == NULL || anim == NULL || anim->loop) {
        return false;
    }
    for (size_t i = 0; i < sizeof(kDenyPrefix) / sizeof(kDenyPrefix[0]); i++) {
        if (strncmp(anim->name, kDenyPrefix[i], strlen(kDenyPrefix[i])) == 0) {
            return false;
        }
    }
    return prefix_hit(cat->prefix, cat->prefix_count, anim->name);
}

const local_anim_t *pet_menu_pick(pet_menu_item_t item)
{
    const menu_cat_t *cat = cat_of(item);
    if (cat == NULL) {
        return NULL;
    }
    const int total = local_assets_count();
    if (total <= 0) {
        ESP_LOGW(TAG, "没有资源包：%s 分类无动作可播", cat->name);
        return NULL;
    }

    /* 第一次遍历只计数：随机取第 k 个，要求分布均匀又不能先分配数组。 */
    int matches = 0;
    for (int i = 0; i < total; i++) {
        if (is_candidate(cat, local_assets_get(i))) {
            matches++;
        }
    }
    if (matches == 0) {
        ESP_LOGW(TAG, "%s 分类里没有可用动画（资源包可能只有热点集）", cat->name);
        return NULL;
    }
    int k = (int)(esp_random() % (uint32_t)matches);
    for (int i = 0; i < total; i++) {
        const local_anim_t *a = local_assets_get(i);
        if (!is_candidate(cat, a)) {
            continue;
        }
        if (k-- == 0) {
            ESP_LOGI(TAG, "%s → %s（%d/%d）", cat->name, a->name, matches, total);
            return a;
        }
    }
    return NULL;
}

const char *pet_menu_hint(pet_menu_item_t item)
{
    if (item == PET_MENU_CHAT) {
        return "这次只聊天，不派活";
    }
    if (item == PET_MENU_WHISPER) {
        return "让我碎碎念一下…";
    }
    if (item == PET_MENU_IMAGE) {
        return "给你看张图";
    }
    const menu_cat_t *cat = cat_of(item);
    return (cat != NULL) ? cat->hint : NULL;
}

const char *pet_menu_name(pet_menu_item_t item)
{
    /* 不是"动作分类"的条目：给日志/气泡一个可读名字 */
    switch (item) {
    case PET_MENU_SLEEP: return "睡觉";
    case PET_MENU_WAKE: return "醒来";
    case PET_MENU_CHAT: return "对话";
    case PET_MENU_WHISPER: return "碎碎念";
    case PET_MENU_IMAGE: return "图片";
    case PET_MENU_SETTINGS: return "设置";
    default: break;
    }
    const menu_cat_t *cat = cat_of(item);
    return (cat != NULL) ? cat->name : "";
}

/* ── 睡觉三段式：名字固定，缺失时由调用方降级 ────────────────────────────── */
const local_anim_t *pet_menu_sleep_start(void) { return local_assets_find("睡觉-开始"); }

const local_anim_t *pet_menu_sleep_loop(void) { return local_assets_find("睡觉-循环"); }

const local_anim_t *pet_menu_sleep_wake(void) { return local_assets_find("睡觉-起来"); }

bool pet_menu_is_sleep_name(const char *name)
{
    return name != NULL && strncmp(name, "睡觉", strlen("睡觉")) == 0;
}

const local_anim_t *pet_menu_idle_anim(void)
{
    /* 先按名字找"待机呼吸休闲"（打包时它就是主待机循环）；
     * 找不到再退而求其次：第一个**不是睡觉**的 loop 动画。 */
    const local_anim_t *by_name = local_assets_find("待机呼吸休闲");
    if (by_name != NULL && by_name->loop) {
        return by_name;
    }
    const int total = local_assets_count();
    for (int i = 0; i < total; i++) {
        const local_anim_t *a = local_assets_get(i);
        if (a != NULL && a->loop && !pet_menu_is_sleep_name(a->name)) {
            return a;
        }
    }
    return NULL;
}

/* ── 跨任务请求交接（串口调试命令）──────────────────────────────────────────
 * volatile int 足够：只有一个生产者（串口任务）和一个消费者（LVGL 任务），
 * 32 位对齐读写原子；race 最坏是"这一次请求被下一次覆盖"，对调试无影响。 */
static volatile int s_pending_item = -1;

void pet_menu_request(int item)
{
    if (item < 0 || item >= PET_MENU_COUNT) {
        ESP_LOGW(TAG, "忽略越界的菜单请求：%d", item);
        return;
    }
    s_pending_item = item;
}

int pet_menu_take_request(void)
{
    const int item = s_pending_item;
    s_pending_item = -1;
    return item;
}
