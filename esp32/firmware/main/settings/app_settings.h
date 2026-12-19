/**
 * @file app_settings.h
 * @brief 板载设置（跨重启保存）：亮度/息屏档位、状态灯、WiFi 省电、电池分压比、待机小动作。
 *
 * 为什么单独一个模块：这些值既要**持久化**（NVS），又要能被**多个消费者**读
 * （power_mgr / led_status / net_link / bsp_battery）。放在 main.c 里会变成
 * 一堆散落的 NVS 读写；独立出来后，main 只在启动时 load + apply 一次，
 * 设置页改动时 set + save 一次。
 *
 * 音量/静音不在这里：它们的历史持久化在 HAL（`dsh_hal_audio_restore/save`），
 * 统一走 HAL 避免两套 NVS 打架。
 *
 * 所有 setter 都会夹紧到安全范围并返回是否真正变化 —— 调用方据此决定要不要
 * save + 重新 apply（避免每点一下都写 flash）。
 */

#ifndef DSH_PET_APP_SETTINGS_H
#define DSH_PET_APP_SETTINGS_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 息屏档位（秒，0 = 常亮）。dim/off 成对使用，off 是"全灭"时刻。 */
#define APP_DIM_STEPS 6

typedef struct app_settings {
    uint8_t awake_pct;   /**< 常亮亮度 20..100（默认 100） */
    uint16_t dim_after_s; /**< 无操作多久降亮度（秒；0 = 不降） */
    uint16_t off_after_s; /**< 无操作多久全灭（秒；0 = 不灭；必须 >= dim_after_s） */
    uint8_t led_level;   /**< 板载 RGB 状态灯亮度档位：0=关 1=低 2=中 3=高（默认 2） */
    uint8_t wifi_ps;     /**< WiFi 省电（1 = WIFI_PS_MIN_MODEM，0 = NONE） */
    uint16_t batt_div;   /**< 电池分压比分母（NUM=1000：2000 = 2.00:1，本板实测） */
    uint8_t idle_anim;   /**< 待机小动作（随机播放资源包里的彩蛋动画）：1=开 0=关（默认开） */
    uint16_t sleep_after_s; /**< 息屏后多久进时钟待机（原深度睡眠档位；秒；0 = 关；默认 900） */
    uint8_t show_fps;    /**< 舞台 FPS 显示开关（默认关） */
} app_settings_t;

/** 载入设置（NVS 缺省/损坏时用默认值并补写一次）。返回最终生效值（只读指针）。 */
const app_settings_t *app_settings_load(void);

/** 当前设置（app_settings_load 之后有效）。 */
const app_settings_t *app_settings_get(void);

/** 写回 NVS（只在值真的变了时调用，减少 flash 磨损）。 */
void app_settings_save(void);

/** 恢复默认并保存。 */
void app_settings_reset(void);

/* ── 单项 setter：夹紧 + 返回是否有变化（不改 NVS，调用方按需 save） ── */

bool app_settings_set_awake_pct(int pct);
bool app_settings_set_dim_s(int seconds);
bool app_settings_set_off_s(int seconds);
bool app_settings_set_led_level(int level);
bool app_settings_set_wifi_ps(bool on);
bool app_settings_set_batt_div(int divider);
bool app_settings_set_idle_anim(bool on);
bool app_settings_set_sleep_after(int seconds);
bool app_settings_set_show_fps(bool on);

/** 深度睡眠（时钟待机）档位表（供设置页轮换）：0 = 关，其余为秒数。 */
int app_settings_sleep_step_count(void);
int app_settings_sleep_step(int index); /**< 返回秒数（0 = 关） */

/** 息屏档位表（供设置页轮换）：dim 与 off 成对。 */
int app_settings_dim_step_count(void);
void app_settings_dim_step(int index, int *out_dim_s, int *out_off_s);
/** 根据当前 dim/off 找到最近的档位索引（找不到返回 0）。 */
int app_settings_dim_step_find(void);

#ifdef __cplusplus
}
#endif

#endif /* DSH_PET_APP_SETTINGS_H */
