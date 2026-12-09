/**
 * @file pet_menu.h
 * @brief 互动菜单的"动作库"：按分类从资源包里随机挑动画，外加睡觉/醒来固定段。
 *
 * 为什么需要它：资源包里有 115 个动画，但大部分**只能被主动触发** ——
 * `idle_anim` 会把 工作状态-/点击回应-/碰撞回应-/睡觉-/余额-/待机 这些语义动画
 * 用前缀黑名单排除掉（它们属于别的状态机），bridge 又只会在"干活/说话/点击"时
 * 下发对应动画。结果就是用户永远看不到 睡觉、吃饭、玩耍、余额 这些动作。
 *
 * 本模块只做**选片**（不碰 UI/播放）：菜单点一下 → 在这里按分类随机取一个存在
 * 于资源包里的动画名 → 由调用方 `local_play_start()`。选前缀而不是写死名单，
 * 是因为资源包会随烘焙更新（新增动画只要沿用命名约定就自动进对应分类）。
 *
 * 不适用条件：
 *   - 「吃白饭」暂缓：桌面版这段还叠了一层独立的白饭精灵（随机落下），设备端
 *     没有这套多图合成，播出来只有角色在动，容易看成"吃东西却没东西掉"，故排除；
 *   - 没有 TF 卡/资源包时整类为空（`pet_menu_pick()` 返回 NULL，菜单提示"资源包
 *     里没有"，不会崩）。
 */
#pragma once

#include <stdbool.h>

#include "assets/local_assets.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * 互动菜单条目。
 *
 * **顺序是 UI 契约**：与 `shared/ui/ui_dock.c` 的 13 个条目一一对应（main.c 的
 * `on_dock_item(index)` 直接拿 index 当枚举用），改这里必须同步改 Dock 标签。
 *
 * 注意：「对话（不干活）」不在菜单里（M7.16 起）：它属于"识别结果出来之后"的
 * 选择，放在确认条（派活 / 对话 / 算了）里，见 `ui_stage.h` 的
 * `ui_confirm_action_t`。
 */
typedef enum pet_menu_item {
    PET_MENU_SLEEP = 0, /**< 睡觉：睡觉-开始 → 睡觉-循环（链式），点宠物醒来 */
    PET_MENU_WAKE,      /**< 醒来：睡觉-起来 */
    PET_MENU_FOOD,      /**< 吃饭：随机「吃」类 */
    PET_MENU_PLAY,      /**< 玩耍：随机运动/玩具类 */
    PET_MENU_WORK,      /**< 工作：随机 工作状态-* */
    PET_MENU_BALANCE,   /**< 余额：随机 余额-* */
    PET_MENU_REACT,     /**< 回应：随机 点击回应-* / 碰撞回应-* */
    PET_MENU_FESTIVAL,  /**< 节日：随机 时节/节日类 */
    PET_MENU_EFFECT,    /**< 特效：随机 变身/特效类 */
    PET_MENU_DAILY,     /**< 日常：随机 生活琐事类 */
    PET_MENU_WHISPER,   /**< 碎碎念：让电脑端 POST /whisper（台词 + 配图） */
    PET_MENU_IMAGE,     /**< 图片：先展示内置演示图，同时向 bridge 要一张桌面配图 */
    PET_MENU_SETTINGS,  /**< 设置页（不是动画，由 main 处理） */
    PET_MENU_COUNT
} pet_menu_item_t;

/**
 * 在该分类里随机挑一个**资源包里真实存在**的动画。
 *
 * @param item 仅 FOOD..DAILY 有效（其它返回 NULL）
 * @return 指向资源包索引的只读元信息（生命周期到 `local_assets_reload()`）；
 *         分类为空/没资源包返回 NULL
 */
const local_anim_t *pet_menu_pick(pet_menu_item_t item);

/** 该分类的气泡提示语（如"吃点什么好呢…"）；无提示返回 NULL。 */
const char *pet_menu_hint(pet_menu_item_t item);

/** 分类短名（日志用，如"吃饭"）。 */
const char *pet_menu_name(pet_menu_item_t item);

/** 睡觉三段式里按名字查（资源包缺哪个就返回 NULL，调用方自行降级）。 */
const local_anim_t *pet_menu_sleep_start(void);

/** 睡觉循环段（必须有：没有它就不进睡觉姿势）。 */
const local_anim_t *pet_menu_sleep_loop(void);

/** 醒来段（没有就直接回待机）。 */
const local_anim_t *pet_menu_sleep_wake(void);

/** 这个动画名是否属于"睡觉三段式"（main 用来判断睡觉姿势是否被 bridge 顶掉）。 */
bool pet_menu_is_sleep_name(const char *name);

/**
 * 找一个"待机循环"动画（跳过 睡觉-循环 这类语义循环）。
 *
 * 为什么不用 local_play 自己的回落：它取索引里第一个 loop 动画，资源包顺序一变
 * 可能取到 睡觉-循环（醒来后继续睡）。菜单的「醒来」需要一个明确的待机姿势。
 *
 * @return 资源包索引里的只读元信息；没资源包返回 NULL
 */
const local_anim_t *pet_menu_idle_anim(void);

/**
 * 非 LVGL 任务请求执行一项互动（串口调试命令 {"cmd":"menu","item":N} 用）。
 *
 * 为什么只记一个待执行值：LVGL 不是线程安全的，串口任务不能直接改 UI/气泡；
 * 生产端只写一个 volatile int，LVGL 任务下一拍取走执行。
 */
void pet_menu_request(int item);

/**
 * 取走待执行请求（取完即清空）。
 * @return 条目下标；没有请求返回 -1。**只能在 LVGL 任务里调用**。
 */
int pet_menu_take_request(void);

#ifdef __cplusplus
}
#endif
