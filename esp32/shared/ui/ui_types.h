/**
 * @file ui_types.h
 * @brief 共享 UI 的公共类型：情绪枚举 + 事件回调约定。
 *
 * 只依赖 C 标准库；不包含 lvgl.h，方便固件侧的非 UI 模块（bridge/状态机）
 * 引用这些类型而不被 LVGL 头文件污染。
 */

#ifndef DSH_PET_SHARED_UI_TYPES_H
#define DSH_PET_SHARED_UI_TYPES_H

#ifdef __cplusplus
extern "C" {
#endif

/**
 * 宠物情绪 / 舞台状态。
 *
 * M0 只影响：舞台左侧状态点颜色 + 状态文字 + 状态环颜色。
 * 后续接动画时，每个情绪对应 dsh-pet 的一组动画名（见 assets/config.jsonc 的 animations），
 * 由状态机映射，不在 UI 层写死。
 */
typedef enum ui_mood {
    UI_MOOD_IDLE = 0,   /**< 待机（呼吸/休闲） */
    UI_MOOD_HAPPY,      /**< 开心（点击回应） */
    UI_MOOD_THINKING,   /**< 思考（工作状态-思考冒泡） */
    UI_MOOD_WORKING,    /**< 忙碌（工作状态） */
    UI_MOOD_SLEEPING,   /**< 睡觉 */
    UI_MOOD_COUNT
} ui_mood_t;

/** 情绪 → 大写 ASCII 短名（"IDLE" / "HAPPY" / …），供状态标签使用。 */
const char *ui_mood_name(ui_mood_t mood);

/**
 * UI → 应用层的事件回调。
 *
 * UI 自己不实现业务：按住说话要不要开麦克风、点菜单项要执行什么、
 * 点宠物要播哪个动画，全部回调给上层（固件是状态机，模拟器是 main.c 里的演示实现）。
 * 不需要的回调传 NULL。
 */
typedef struct ui_app_cbs {
    /** 「按住说话」按下（真机：启动录音；模拟器：视觉演示）。 */
    void (*on_ptt_press)(void *user);
    /** 「按住说话」松开（真机：结束录音并上送）。 */
    void (*on_ptt_release)(void *user);
    /**
     * 菜单入口（点底盘 MENU 按钮 / 从底部上滑）被请求。
     *
     * @return true = 上层已经处理（例如打开设置页），UI 不再弹 Dock；
     *         false = UI 走旧行为（弹 Dock）。
     *
     * 为 NULL 时永远走 Dock —— PC 模拟器就是这样保留 Dock 演示的。
     */
    bool (*on_open_menu)(void *user);
    /** 菜单按钮点击通知（Dock 仍会打开时用；只在 UI 没被 on_open_menu 接管时触发）。 */
    void (*on_menu_tap)(void *user);
    /** Dock 第 index 项被点击（0-based，顺序见 ui_dock.c 的条目表）；点击后 UI 自动收起 Dock。 */
    void (*on_dock_item)(int index, void *user);
    /** 点宠物本体。 */
    void (*on_pet_tap)(void *user);
    /** 透传给所有回调的上下文指针。 */
    void *user;
} ui_app_cbs_t;

#ifdef __cplusplus
}
#endif

#endif /* DSH_PET_SHARED_UI_TYPES_H */
