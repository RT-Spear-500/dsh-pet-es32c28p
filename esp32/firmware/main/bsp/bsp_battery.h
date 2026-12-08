/**
 * @file bsp_battery.h
 * @brief 电池电压 / 电量估算（GPIO9 = ADC1_CH8，BAT+ 电阻分压；板上无电量计 IC）。
 *
 * 【一句话】它测的是**电池端电压**，再用单节锂电的放电曲线换算成百分比，
 * 所以是"估算"而不是"计量"：误差主要来自电芯个体差异、负载电流和充电状态，
 * 典型 ±10% —— 本项目的目标是"能看出快没电了"，不是精确库仑计。
 *
 * 【硬件事实】（详见 docs/hardware.md §2）
 *   - BAT+ 经 R14/R15(200K)、R11(100K) 分压到 GPIO9（ADC1_CH8），**分压比未实测**；
 *   - 充电是 TP4054 线性充电，CHRG 开漏**没有**接到 GPIO —— 固件不知道"在不在充电"；
 *   - 出厂**不配电池**。未装电池时 BAT+ 浮空（或被充电器顶到 4.2 V），读数无意义。
 *
 * 【标定】分压比必须用万用表实测一次，完整步骤见 bsp_battery.c 文件头；一句话：
 *   用开机日志里的 ADC 原始 mV 去除万用表量到的 BAT+ mV 得到比值，
 *   改 bsp_battery.c 顶部的 BSP_BAT_DIVIDER_DEN 后重烧。
 *
 * 【无电池/异常】模块内部有阈值与抖动检测：电压过低、一次采样内抖动过大、
 * 换算结果超出单节电池范围，都返回 false。此时调用方按"没有电量可显示"处理即可
 * （UI 隐藏电量，不是错误，也不要反复重试）。
 *
 * 用法（init 一次 + tick 每拍 + read 取缓存，全部在 LVGL 任务里调用）：
 * @code
 *   bsp_battery_init();                    // app_main 里一次，失败只影响本模块
 *   bsp_battery_tick();                    // LVGL 循环每拍，内部 5 s 节流
 *   int mv, pct;
 *   if (bsp_battery_read(&mv, &pct)) { ... }  // 通常只读缓存，不碰 ADC
 * @endcode
 */
#pragma once

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 初始化电池检测 ADC（ADC1 单元 / 通道 8 / GPIO9，12 dB 衰减 + eFuse 校准）。
 *
 * 失败**不致命**：打印日志后返回错误，之后的 bsp_battery_read() 恒为 false，
 * 固件其它功能完全不受影响（外设缺一个不能拖垮整机）。
 * 可重复调用：已经初始化成功时直接返回 ESP_OK；失败后重试会先清理占用的 ADC 单元句柄。
 *
 * @return ESP_OK 成功；其它为 adc_oneshot / adc_cali 的错误码。
 */
esp_err_t bsp_battery_init(void);

/**
 * @brief 读取最近一次采样结果（非阻塞，通常只是读缓存）。
 *
 * 采样由 bsp_battery_tick() 驱动，5 s 一次；若从未采样过（只调 read 不调 tick），
 * 本函数会按同样的节流规则补采一次。**没到采样点就不会碰 ADC。**
 *
 * @param[out] out_mv      换算后的**电池端电压**（mV，已按分压比放大，不是 ADC 脚电压）；
 *                         电池不在位 / 读数无效时为 0。允许传 NULL。
 * @param[out] out_percent 估算电量 0..100；电池不在位 / 读数无效时为 0。允许传 NULL。
 *
 * @return true = 电池在位且读数可信；false = 未初始化 / 无电池 / ADC 失败 / 读数越界。
 */
bool bsp_battery_read(int *out_mv, int *out_percent);

/**
 * @brief 周期采样入口：内部 5 s 节流，可以放在 LVGL 循环里每拍调用（没到点立即返回）。
 *
 * 不创建任务/定时器 —— 和 led_status 一样挂在既有主循环里最省资源。
 * 真正采样是 8 次 oneshot 读取（合计约 1 ms），不会在渲染关键时刻连跑第二次。
 */
void bsp_battery_tick(void);

/**
 * @brief 运行期设置分压比分母（分子固定 1000）。
 *
 * 板子的 R14/R15(200K)、R11(100K) 分压比没有实测过，默认按 5.00:1（DEN=5000）。
 * 用设置页的"电池分压比"一边调一边看"电池 xxx mV"是否与万用表一致即可，
 * 不用改常量重烧。夹紧到 1000..20000，下一次采样生效。
 */
void bsp_battery_set_divider(int den);

/** 当前分压比分母（1000 = 1:1，5000 = 5:1）。 */
int bsp_battery_get_divider(void);

/**
 * @brief 读最近一次采样的**原始 ADC 引脚电压**与换算后的电池电压。
 *
 * 与 bsp_battery_read() 的区别：即使读数无效（无电池/浮空），也会返回最后一次
 * 采到的 ADC mV（0 表示还没采过）—— 设置页标定分压比时正需要这个数。
 *
 * @return true = 至少采过一次（adc_mv 有意义）；false = 还没采样/未初始化。
 */
bool bsp_battery_read_raw(int *adc_mv, int *bat_mv);

#ifdef __cplusplus
}
#endif
