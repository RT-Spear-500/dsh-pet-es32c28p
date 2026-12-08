/**
 * @file hal.h
 * @brief 平台抽象层（HAL）契约 —— dsh-pet ESP32-S3 桌宠。
 *
 * 这是 `esp32/shared/` 下的共享源码（UI + 状态机，PC 模拟器与 ESP-IDF 固件
 * **编译同一份**）与具体平台之间唯一的门。因此：
 *
 *   - 本头文件**不得**包含任何 `esp_*`、`freertos/...`、`driver/...` 头文件；
 *   - `esp32/shared/` 下的代码也只能通过这里声明的函数访问硬件；
 *   - 本文件只依赖 C11 标准库（stdint / stdbool / stddef）。
 *
 * 两份实现：
 *   - PC 模拟器：`esp32/pc-sim/src/hal_sdl.c`（SDL2，鼠标/窗口）
 *   - 真机固件：`esp32/firmware/main/hal/`（ILI9341 SPI + FT6336G + FreeRTOS，M1 实现）
 *
 * 坐标系：面板像素，左上角原点，x ∈ [0, HAL_DISPLAY_WIDTH)，y ∈ [0, HAL_DISPLAY_HEIGHT)。
 * 像素格式：RGB565，`uint16_t` 本机字节序（ESP32-S3 与 PC 均为小端）。
 *
 * ⚠️ **为什么所有符号都带 `dsh_` 前缀**
 *
 * 这不是风格偏好，是被链接器逼出来的。最初接口叫 `hal_init()` / `hal_log()`，
 * 加 WiFi 后固件链接直接失败：
 *
 *     libpp.a(hal_mac.o): in function `hal_init':
 *     multiple definition of `hal_init';
 *     esp-idf/main/libmain.a(hal_esp32.c.obj): first defined here
 *
 * `esp_wifi` 的 PHY 预编译库（`libpp.a`）里本来就有个全局 `hal_init`（PHY 硬件
 * 初始化）。ESP-IDF 大量底层库是**预编译二进制**（WiFi PHY/BLE/蓝牙控制器等），
 * 它们内部的 `hal_*` 命名我们既看不见也改不了。今天 11 个符号里只撞了 1 个是运气，
 * 明天加个 BLE 可能再撞一个。所以整个接口统一加 `dsh_` 前缀，一次性消灭这类冲突。
 *
 * 推论：**新增 HAL 接口必须沿用 `dsh_hal_*`**；宏（`HAL_DISPLAY_WIDTH` 等）不会
 * 参与链接、无冲突风险，保持原样。
 */

#ifndef DSH_PET_SHARED_HAL_HAL_H
#define DSH_PET_SHARED_HAL_HAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*────────────────────────────────────────────────────────────────────────────
 * 面板常量
 *
 * 屏幕是硬件事实：ILI9341 2.8" IPS，原生 240x320，本工程按横屏 320x240 使用。
 * shared/ 下的 UI 一律用这两个宏布局，不得再写死 320/240。
 *──────────────────────────────────────────────────────────────────────────*/

#define HAL_DISPLAY_WIDTH  320
#define HAL_DISPLAY_HEIGHT 240

/*────────────────────────────────────────────────────────────────────────────
 * 生命周期
 *──────────────────────────────────────────────────────────────────────────*/

/**
 * 平台一次性初始化：面板、背光、输入设备、时钟等。
 *
 * 必须在 `ui_app_init()` 之前调用。成功返回 0，失败返回负数（失败即不可继续）。
 */
int dsh_hal_init(void);

/** 与 dsh_hal_init() 对称的收尾；固件通常不需要，模拟器退出时调用。 */
void dsh_hal_shutdown(void);

/** 平台名，仅用于日志（例如 "sdl" / "esp32s3"）。 */
const char *dsh_hal_platform_name(void);

/*────────────────────────────────────────────────────────────────────────────
 * 显示：把 LVGL 渲染好的 RGB565 矩形提交到面板
 *
 * 共享层（esp32/shared/ui/ui_app.c）里的 flush_cb 只做两件事：
 *   1. 把 lv_area_t 翻译成 dsh_hal_rect_t；
 *   2. 调 dsh_hal_display_flush()，然后 lv_display_flush_ready()。
 * 所以「像素怎么上屏」完全由平台决定，这正是模拟器与真机共用 UI 代码的关键。
 *──────────────────────────────────────────────────────────────────────────*/

/** 面板上的一个矩形区域（像素坐标，含左上、不含右下）。 */
typedef struct hal_rect {
    int16_t x;
    int16_t y;
    int16_t w;
    int16_t h;
} dsh_hal_rect_t;

/**
 * 把一个 RGB565 矩形提交到面板。
 *
 * @param area   目标区域（面板坐标）
 * @param pixels `area->w * area->h` 个 `uint16_t`，行距 = `area->w`（紧凑排列）
 *
 * **同步语义**：调用者（共享层）在函数返回后立刻 `lv_display_flush_ready()`，
 * 因此实现必须在返回前完成数据拷贝或等待 DMA 完成；返回后调用者即可复用缓冲。
 *
 * 真机实现提示：SPI DMA 发送 + 等待 transfer done（40MHz 下 320x24 约 3.8ms）。
 * 若将来要做异步 flush，需要给 HAL 增加完成回调，那属于 M2 的性能优化，
 * 届时 UI 侧同步语义不变（dsh_hal_display_flush 内部等待）。
 */
void dsh_hal_display_flush(const dsh_hal_rect_t *area, const uint16_t *pixels);

/**
 * 背光开关。板载 LCD_BL(GPIO45) 只有 MOSFET 开关，不支持 PWM 调光，
 * 所以这里只有开/关，没有亮度百分比。
 */
void dsh_hal_display_backlight(bool on);

/*────────────────────────────────────────────────────────────────────────────
 * 时间
 *──────────────────────────────────────────────────────────────────────────*/

/**
 * 单调递增毫秒计数（自启动起）。允许回绕（uint32_t 语义，LVGL 自己处理回绕）。
 * LVGL 的 tick 源：`lv_tick_set_cb(dsh_hal_ticks_ms)`。
 */
uint32_t dsh_hal_ticks_ms(void);

/** 阻塞延时。 */
void dsh_hal_delay_ms(uint32_t ms);

/** 本地墙钟时间（气泡/底盘显示用）。weekday: 0=周日 … 6=周六。 */
typedef struct hal_datetime {
    uint16_t year;
    uint8_t month;
    uint8_t day;
    uint8_t hour;
    uint8_t minute;
    uint8_t second;
    uint8_t weekday;
} dsh_hal_datetime_t;

/**
 * 读取本地墙钟。
 *
 * @return true  = 时间可信（PC 模拟器恒为 true；真机在 SNTP 对时/桥接下发时间后为 true）
 *         false = 设备从未校准过时间，UI 必须显示 "--:--" 而不是 1970 年
 */
bool dsh_hal_time_local(dsh_hal_datetime_t *out);

/**
 * Unix 毫秒时间戳（UTC），0 = 未校准。
 * 供状态上报 / 帧序号时间戳使用（M1 的 bridge 协议），UI 不用它。
 */
int64_t dsh_hal_time_unix_ms(void);

/*────────────────────────────────────────────────────────────────────────────
 * 指针 / 触摸输入
 *
 * 真机是 FT6336G 单点电容触摸；PC 是鼠标。
 * LVGL 的 indev read_cb（shared/ui/ui_app.c）周期调用 dsh_hal_pointer_read()，
 * 并把「按下/松开」的边沿交给共享层的滑动手势识别。
 *──────────────────────────────────────────────────────────────────────────*/

typedef struct hal_pointer {
    /** 当前是否按下（触摸/左键）。 */
    bool pressed;
    /**
     * 指针位置（面板坐标，已 clamp 到屏幕内）。
     * 即使 pressed == false，也保留最后一次已知位置：共享层用它判断滑动结束点。
     */
    int16_t x;
    int16_t y;
} dsh_hal_pointer_t;

/**
 * 非阻塞读取当前指针状态。
 *
 * @return true  = 平台有指针设备，out 已填好
 *         false = 没有输入设备（例如未来某个无触摸的板子），UI 视指针为常松
 */
bool dsh_hal_pointer_read(dsh_hal_pointer_t *out);

/*────────────────────────────────────────────────────────────────────────────
 * 日志
 *
 * 共享层只通过这里打日志；ESP-IDF 实现应转发到 ESP_LOGI/ESP_LOGW/ESP_LOGE，
 * 这样 PC 与真机的日志格式、级别过滤行为一致。
 *──────────────────────────────────────────────────────────────────────────*/

typedef enum hal_log_level {
    DSH_HAL_LOG_DEBUG = 0,
    DSH_HAL_LOG_INFO  = 1,
    DSH_HAL_LOG_WARN  = 2,
    DSH_HAL_LOG_ERROR = 3
} dsh_hal_log_level_t;

/**
 * 打印一行日志。
 *
 * @param level 级别
 * @param tag   模块名（"ui" / "ui.dock" / "sim" …），实现方负责对齐/截断
 * @param fmt   printf 格式串
 */
void dsh_hal_log(dsh_hal_log_level_t level, const char *tag, const char *fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 3, 4)))
#endif
    ;

/*────────────────────────────────────────────────────────────────────────────
 * 音频反馈
 *
 * 为什么放在 HAL 而不是 UI 里直接调固件：共享 UI 层要能同时在 PC 模拟器上跑，
 * 不能依赖 ESP-IDF。UI 只表达"按下/松手该有个声音"，具体怎么响由平台实现。
 * 模拟器实现为「什么都不做」。
 *──────────────────────────────────────────────────────────────────────────*/

/** 触摸音效种类（按钮反馈）。 */
typedef enum {
    DSH_HAL_SOUND_PRESS = 0,   /**< 按下 */
    DSH_HAL_SOUND_RELEASE = 1, /**< 松手 */
} dsh_hal_sound_t;

/**
 * @brief 播放一个界面音效（异步，立即返回）。
 *
 * 实现方必须**不阻塞**：调用点在 LVGL 事件回调里，阻塞会直接掉手感。
 * 静音状态下实现方**直接返回**（不占音频任务、不出声）。
 */
void dsh_hal_audio_play(dsh_hal_sound_t which);

/**
 * @brief 音频输出的用户可控状态：静音 + 音量。
 *
 * 为什么这属于 HAL 而不是 UI：UI 只负责"画一个喇叭图标并接受点击"，
 * "静音到底是关功放还是丢弃播放、音量怎么落到编解码器、要不要存 NVS"
 * 全是平台事。PC 模拟器实现为内存变量（不发声）。
 */
typedef struct dsh_hal_audio_state {
    bool muted;   /**< 是否静音 */
    int volume;   /**< 音量 0~100（静音时仍保留原值） */
} dsh_hal_audio_state_t;

/** 读取当前音频状态（UI 初始化/每次切换后同步显示用）。 */
void dsh_hal_audio_get_state(dsh_hal_audio_state_t *out);

/**
 * @brief 设置静音。实现在返回前完成落地（关功放 / 存 NVS）。
 *
 * 建议实现为幂等：重复设置同一值不产生副作用。
 */
void dsh_hal_audio_set_muted(bool muted);

/** 设置音量 0~100（越界实现方自行夹紧）；0 等价静音但保留音量值。 */
void dsh_hal_audio_set_volume(int volume);

/**
 * @brief 设置板载 RGB 指示灯（单颗 WS2812B，GRB 顺序，GPIO42）。
 *
 * 语义：**环境状态灯** —— 屏幕关掉/没点亮时也能一眼看出设备在干嘛：
 * 待机暖白呼吸、连网中琥珀、录音红、干活蓝、说话青、出错闪红。
 * 具体动画在应用层（`led_status.c`），HAL 只负责"现在亮这个颜色"。
 *
 * @param r,g,b 0~255；`(0,0,0)` = 熄灭。实现方应自行限流（别对着脸照），
 *              并且**必须允许高频调用**（25 Hz 呼吸动画会一直刷）。
 *              失败（无灯/初始化失败）时静默降级，不影响任何其它功能。
 */
void dsh_hal_led_set(uint8_t r, uint8_t g, uint8_t b);

/*────────────────────────────────────────────────────────────────────────────
 * 后续里程碑会扩展的 HAL（此处只记录契约走向，M0 不实现）：
 *
 *   - 音频：`hal_mic_start()/hal_mic_read()/hal_mic_stop()` + `hal_speaker_*`
 *     （ES8311 + I2S 全双工，AUDIO_EN 低有效），供「按住说话」用；
 *   - 电量：`hal_battery_read(&volts, &percent)`（GPIO9 分压，无电量计 IC）；
 *   - 存储：TF 卡（SDIO）文件读取，供烘焙帧序列使用；
 *   - 连接：`hal_net_*` 或由 bridge 模块自己封装 Wi-Fi。
 * 这些都等 UI/协议定型后再加，避免现在猜错接口形状。
 *──────────────────────────────────────────────────────────────────────────*/

#ifdef __cplusplus
}
#endif

#endif /* DSH_PET_SHARED_HAL_HAL_H */
