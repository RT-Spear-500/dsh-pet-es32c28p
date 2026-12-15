/**
 * @file ui_settings.h
 * @brief 板载设置页：全屏浮层 + 可滚动条目（声音/息屏/亮度/灯/WiFi/电池/系统）。
 *
 * 设计取舍：
 *   - **纯控件，不懂业务**：每个条目的增/减/切换都只回调 `(action, delta)`，
 *     真正的取值、夹紧、持久化、应用由固件负责（PC 模拟器里由演示 main 负责）。
 *   - 320x240 放不下所有条目 → 内容区可上下滑；标题栏 + 右上角关闭固定。
 *   - 打开期间页面铺满全屏并吃掉触摸，避免误戳到下面的宠物/底盘。
 *
 * 用法（共享 UI 内部由 ui_app.c 创建并管理显隐）：
 * @code
 *   ui_settings_create(lv_screen_active());
 *   ui_settings_set_action_cb(on_action, NULL);
 *   ui_settings_set_state(&st);   // 应用层把当前值/文案填进来
 *   ui_settings_show();
 * @endcode
 */

#ifndef DSH_PET_SHARED_UI_SETTINGS_H
#define DSH_PET_SHARED_UI_SETTINGS_H

#include <stdbool.h>
#include <stdint.h>

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 设置条目动作（回调里 delta 的含义见各枚举注释）。 */
typedef enum ui_set_action {
    UI_SET_VOLUME = 0, /**< delta = 目标音量绝对值 0..100（滑块；0 = 应用层自动静音） */
    UI_SET_MUTE,       /**< delta 无意义（切换） */
    UI_SET_DIM,        /**< delta = +1 / -1（息屏档位轮换） */
    UI_SET_BRIGHT,     /**< delta = +10 / -10（常亮亮度百分比） */
    UI_SET_LED,        /**< delta = 目标档位 0..3（关/低/中/高，点按轮换） */
    UI_SET_WIFI_PS,    /**< delta 无意义（切换 WiFi 省电） */
    UI_SET_BATT_DIV,   /**< delta = ±1（应用层按 ±0.10 调分压比，5000 = 5.00:1） */
    UI_SET_IDLE_ANIM,  /**< delta 无意义（切换待机小动作：闲时随机播资源包里的彩蛋动画） */
    UI_SET_SLEEP,      /**< delta 无意义（轮换"息屏后自动深睡"档位：关/5/15/30/60 min） */
    UI_SET_PROVISION,  /**< delta 无意义（重启进入 SoftAP 配网模式，填 WiFi/bridge） */
    UI_SET_REBOOT,     /**< delta 无意义（立即重启） */
    UI_SET_RESET,      /**< delta 无意义（恢复默认设置） */
    UI_SET_SHOW_FPS,   /**< delta 无意义（切换舞台上的刷新帧率显示） */
    UI_SET_COUNT
} ui_set_action_t;

/** 设置页显示状态：应用层每次值变化后整体回填（控件只负责画，不做状态）。 */
typedef struct ui_settings_state {
    int volume;          /**< 0..100 */
    bool muted;
    int dim_s;           /**< 息屏秒数：0 = 常亮（不降亮度也不熄屏） */
    int bright;          /**< 常亮亮度百分比 10..100 */
    int led_level;       /**< 状态灯亮度档位 0..3（关/低/中/高） */
    bool wifi_ps;
    int batt_div;        /**< 分压比分母（分子固定 1000：5000 = 5.00:1） */
    bool batt_valid;     /**< 电池读数是否有效（决定第二行显示什么） */
    int batt_adc_mv;     /**< ADC 引脚电压（标定用） */
    int batt_mv;         /**< 换算后的电池电压 */
    int batt_percent;    /**< 估算电量 */
    bool idle_anim;      /**< 待机小动作开关（闲时随机彩蛋动画） */
    int sleep_after_s;   /**< 息屏后自动深睡的秒数（0 = 关） */
    bool show_fps;       /**< 是否显示舞台刷新帧率 */
    char ssid[33];       /**< 当前 WiFi 名称（"WiFi 配网"行的值；空 = 未配置） */
    char info[80];       /**< "关于"行：版本 / IP / RSSI 等，应用层拼好 */
} ui_settings_state_t;

/** 条目回调：action 见 ui_set_action_t；delta 由条目类型决定（见枚举注释）。 */
typedef void (*ui_settings_action_cb)(ui_set_action_t action, int delta, void *user);

/** 创建设置页（创建后默认隐藏）。parent 一般是根屏幕。 */
void ui_settings_create(lv_obj_t *parent);

/** 注册条目回调（NULL 取消）。 */
void ui_settings_set_action_cb(ui_settings_action_cb cb, void *user);

/** 回填显示状态（可在任意时刻调用；未显示时只是更新缓存，显示时立即重绘）。 */
void ui_settings_set_state(const ui_settings_state_t *st);

/** 显示 / 隐藏（显示时置顶、滚动回顶部）。 */
void ui_settings_show(void);
void ui_settings_hide(void);

/** 设置页是否可见。 */
bool ui_settings_visible(void);

#ifdef __cplusplus
}
#endif

#endif /* DSH_PET_SHARED_UI_SETTINGS_H */
