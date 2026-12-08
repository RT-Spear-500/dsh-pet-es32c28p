/**
 * @file bsp_battery.c
 * @brief 电池电压/电量实现：ADC1_CH8(GPIO9) oneshot + eFuse 校准 + 分段线性百分比。
 *
 * 【标定（上板做一次，约 2 分钟）】
 * 板上没有电量计，只有一颗电阻分压；分压比在原理图上**没有可靠数值**
 * （docs/hardware.md §2 明确写了"必须上板实测标定"）。本文件把它收敛成两个整数常量：
 *
 *     电池 mV = ADC 引脚 mV × BSP_BAT_DIVIDER_DEN / BSP_BAT_DIVIDER_NUM
 *
 * 步骤：
 *   1) 装好电池、开串口（115200）。开机第一段日志会打出基线，例如：
 *        `电池：ADC 771 mV → 电池 3855 mV → 51%（开机基线，可用万用表核对）`
 *      其中 ADC 771 mV 就是分压后落到 GPIO9 的电压（已用 IDF 的 eFuse 校准换算）。
 *   2) 万用表量 BAT+ 与 GND 之间的实际电压，假设 3850 mV。
 *   3) 算比值：3850 / 771 = 4.99，即 DEN = 4990（NUM 保持 1000）。
 *   4) 把下面 BSP_BAT_DIVIDER_DEN 改成 4990，重烧。之后开机日志里的"电池 xxx mV"
 *      应与万用表一致（差 ±10 mV 内）。
 *
 * 【还没买电池时怎么先粗标】插着 USB、不装电池，TP4054 会把 BAT+ 维持在一个直流电平上；
 * 此时万用表与 ADC 量的是**同一个节点**，比值仍然成立，可以先把 DEN 粗标出来。
 * 但如果日志报"读数抖动异常"（充电器在反复充/停，节点在跳），那次读数不可用于标定 ——
 * 等装上电池后在"不插 USB、带载"状态下复核一次最准。
 *
 * 为什么默认 5000/1000（5:1）：原理图上 R14/R15 各 200K 串在 BAT+ 与分压节点之间、
 * R11 100K 落地，即 400K:100K ≈ 5:1（4.2 V → 0.84 V，在 12 dB 量程 ~3.1 V 里余量充足）。
 * **这只是按阻值估的，没有实测**，所以开机日志必须把原始 mV 和换算结果都打出来 ——
 * 用户手上只要有一块万用表就能自己标定，不需要示波器/原理图。
 * ⚠️ 电压准了但百分比不准时改 kBatCurve（那是电芯特性）；**不要**为了凑百分比去改分压比。
 *
 * 【为什么百分比用分段线性】单节锂电的放电曲线不是直线：4.1 V 以上和 3.5 V 以下各有一段
 * 陡降，中间 3.6~3.9 V 是长长的平台。用一条直线（3.3→4.15 均分）会在平台区少报 15~20%，
 * 用户看到"还有 40%"突然关机。这里按典型静置 OCV 曲线取 9 个点（8 段），
 * 误差主要来自负载：带载时端电压被拉低，同一电量会显示得更低 —— 偏保守，会**更早**提醒。
 *
 * 【为什么 8 次采样、5 s 一次】电量是分钟级慢变量，不需要连续采；单次 ADC 读数有
 * 几 mV 噪声，一轮取 8 个点平均即可压到 ±1% 以内（约 1 ms）。5 s 一次对 10 ms 的
 * LVGL 循环完全无感，也不会让 ADC 单元长期占着。连续读之间不插延时：oneshot 每次
 * 调用都重新起一次转换，连续调用本身就是多点采样。
 *
 * 【为什么"无电池"只能粗略判断】没有 CHRG 状态脚（TP4054 的 CHRG 开漏没接 GPIO），
 * 固件无法区分"正在充电"和"没装电池"。未装电池 + 插着 USB 时，TP4054 会试图给 BAT
 * 脚的外围电容充电，BAT+ 可能被顶到 ~4.2 V，读数看起来像"满电" —— 这是硬件决定的，
 * 软件无法解决。本模块能可靠识别的是：
 *   - 分压节点电压过低（ADC < 150 mV）或换算后低于 3.0 V → 无电池/过放；
 *   - 一轮采样内峰峰值过大（>250 mV）→ 分压节点浮空/接触不良；
 *   - 换算后高于 4.5 V → 分压比常量填错（或接的不是单节电池）。
 * 出厂不带电池，本模块在没电池的板子上返回 false（UI 不显示电量）是预期行为。
 *
 * 【调用约定】不建任务/定时器；tick 与 read 建议在同一个任务（现在是 LVGL 循环）里调用。
 * 缓存是两个 int，跨任务并发调不保证读到"同一轮"的组合值（ADC 驱动本身是线程安全的）。
 */
#include "bsp/bsp_battery.h"

#include <stddef.h> /* NULL */
#include <stdint.h>

#include "bsp/bsp_pins.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "bat";

/* ═══════════════ 标定常量（改这里，别改下面的换算代码）═══════════════ */

/** 分压比分子：电池 mV = ADC 引脚 mV × BSP_BAT_DIVIDER_DEN / BSP_BAT_DIVIDER_NUM。 */
#define BSP_BAT_DIVIDER_NUM 1000

/**
 * 分压比分母。**默认值是按原理图阻值估的，必须上板实测标定**：
 * 原理图 R14/R15(各 200K) 串在 BAT+ 与分压节点之间、R11(100K) 落地，
 * 即 400K:100K ≈ 5:1。实测后改成"实测比值 × 1000"（例如实测 4.99:1 → 4990）。
 */
#define BSP_BAT_DIVIDER_DEN 5000

/** 空电定义：单节锂电 3.30 V 记为 0%。 */
#define BSP_BAT_EMPTY_MV 3300

/** 满电定义：单节锂电 4.15 V 记为 100%（TP4054 恒压段会到 4.2 V，按 100% 封顶）。 */
#define BSP_BAT_FULL_MV 4150

/** 有效下限：低于 3.0 V 视为"无电池 / 过放 / 异常"，read 返回 false。 */
#define BSP_BAT_VALID_MIN_MV 3000

/** 有效上限：高于 4.5 V 不可能是单节电池，说明分压比常量不对（或接的不是 1S 电池）。 */
#define BSP_BAT_VALID_MAX_MV 4500

/** ADC 侧"没电压"阈值：BAT+ 节点基本贴地（默认分压比下约等于电池 < 0.75 V）。 */
#define BSP_BAT_ADC_ABSENT_MV 150

/** ADC 侧一轮采样内的峰峰值上限：真电池不可能在 1 ms 内跳 250 mV，跳了就是浮空/接触不良。 */
#define BSP_BAT_ADC_NOISE_MAX_MV 250

/** ADC 满量程（12 bit）。 */
#define BSP_BAT_RAW_MAX 4095

/**
 * 12 dB 衰减下 ADC 引脚的可测满量程电压（mV，ESP32-S3 数据手册典型值）。
 * 两个用途：校准方案不可用时作线性换算的满量程；判断"引脚电压已贴满量程"。
 */
#define BSP_BAT_ADC_RANGE_MV 3100

/** ADC 单元/通道：GPIO9 在 ESP32-S3 上固定是 ADC1_CH8（见 bsp_pins.h 与 IO 资源表）。 */
#define BSP_BAT_ADC_UNIT ADC_UNIT_1
#define BSP_BAT_ADC_CHAN ADC_CHANNEL_8

/** 每次采样连续读 8 次求平均；采样周期 5 s（电量是分钟级慢变量）。 */
#define BSP_BAT_SAMPLE_COUNT 8
#define BSP_BAT_SAMPLE_PERIOD_MS 5000

/** 无效读数持续时每 N 轮（N × 5 s ≈ 5 分钟）提醒一次，避免每拍刷屏。 */
#define BSP_BAT_BAD_LOG_EVERY 60

/* ═══════════════ 电压 → 百分比：分段线性 ═══════════════ */

/** 曲线上的一个点：电池电压（mV）与该电压对应的电量（%）。 */
typedef struct {
    int mv;
    int pct;
} bat_curve_point_t;

/**
 * 单节锂电典型静置 OCV 放电曲线（低倍率经验值，不是某颗电芯的实测数据）。
 *
 * 表必须按 mv **严格降序**排列（percent_from_bat_mv 依赖这个前提）。
 * 两端点由 BSP_BAT_FULL_MV / BSP_BAT_EMPTY_MV 定义，中间 7 个是插值锚点：
 * 4.05 V 之后掉得很快（恒压段刚结束），3.6~3.9 V 是平台，3.45 V 以下陡降。
 * 想按自己电芯微调就改这张表 —— 它是"电芯特性"，和分压比（电路特性）是两回事。
 *
 * 注意：**这里不做平滑/滞回**。带载（WiFi 突发、喇叭响）时端电压本来就会瞬间下陷，
 * 平滑会把"正在大电流"这个真实信息抹掉，还让低电判断变慢。UI 若嫌数字跳，
 * 由 UI 自己取整到 5% 或加滞回（这是显示策略，不是测量策略）。
 */
static const bat_curve_point_t kBatCurve[] = {
    {BSP_BAT_FULL_MV, 100}, /* 4.15 V：满电 */
    {4050, 88},             /* 4.05 V：刚离开恒压段，掉得最快 */
    {3950, 72},
    {3850, 52},             /* 3.85 V：平台中段，约剩一半 */
    {3750, 32},
    {3650, 18},
    {3550, 9},
    {3450, 3},              /* 3.45 V：平台尽头，很快到底 */
    {BSP_BAT_EMPTY_MV, 0},  /* 3.30 V：定义为 0% */
};

_Static_assert(sizeof(kBatCurve) / sizeof(kBatCurve[0]) >= 4,
               "分段线性至少 4 个点（3 段）—— 锂电放电曲线不是一条直线");
_Static_assert(BSP_BAT_FULL_MV > BSP_BAT_EMPTY_MV, "满电电压必须高于空电电压");
_Static_assert(BSP_BAT_VALID_MIN_MV <= BSP_BAT_EMPTY_MV, "有效下限不能高于空电定义（否则 0% 永远不可达）");
_Static_assert(BSP_BAT_VALID_MAX_MV > BSP_BAT_FULL_MV, "有效上限必须高于满电定义");
_Static_assert(BSP_BAT_SAMPLE_COUNT >= 2, "至少两点才能算抖动/平均");

/** 采样/缓存状态。 */
typedef enum {
    BAT_STATE_UNKNOWN = 0, /**< 还没采过（初始化后立刻采一次，正常运行见不到） */
    BAT_STATE_OK,          /**< 电池在位、读数可信 */
    BAT_STATE_ABSENT,      /**< ADC 电压过低或换算后 < 3.0 V：无电池/已拔掉/过放 */
    BAT_STATE_UNSTABLE,    /**< 一轮采样内抖动过大：分压节点浮空/接触不良 */
    BAT_STATE_OVER_RANGE,  /**< 换算后 > 4.5 V：分压比常量不对/不是单节电池 */
    BAT_STATE_ADC_ERROR,   /**< ADC 连续读取失败 */
} bat_state_t;

/* ─────────────────────── 模块状态 ─────────────────────── */

static adc_oneshot_unit_handle_t s_adc; /**< ADC1 单元句柄；NULL = 未初始化/已释放 */
static adc_cali_handle_t s_cali;        /**< eFuse 校准句柄；NULL = 退化到线性换算 */
static bool s_ready;                    /**< ADC 配置完成（校准失败也算 ready，只是精度差些） */

static bat_state_t s_state = BAT_STATE_UNKNOWN;
static int64_t s_last_sample_us;    /**< 上一次采样时刻（0 = 还没采过） */
static int s_last_bat_mv;           /**< 最近一次有效采样的电池电压（mV）；无效时为 0 */
static int s_last_adc_mv;           /**< 最近一次采样的 ADC 引脚电压（mV）；0 = 还没采过 */
/** 运行期分压比分母（默认 = BSP_BAT_DIVIDER_DEN；设置页可改，不用重烧）。 */
static int s_div_den = BSP_BAT_DIVIDER_DEN;
static int s_last_percent;          /**< 最近一次有效采样的电量（0..100）；无效时为 0 */
static uint32_t s_bad_streak;       /**< 连续无效采样轮数（节流日志用） */
static uint32_t s_read_errors;      /**< ADC 读取失败累计次数（节流日志用） */

/** 状态的中文短名（节流日志用）。 */
static const char *state_word(bat_state_t st)
{
    switch (st) {
        case BAT_STATE_OK:
            return "有效";
        case BAT_STATE_ABSENT:
            return "无电池或电压过低";
        case BAT_STATE_UNSTABLE:
            return "读数抖动异常";
        case BAT_STATE_OVER_RANGE:
            return "电压越界";
        case BAT_STATE_ADC_ERROR:
            return "ADC 读取失败";
        case BAT_STATE_UNKNOWN:
        default:
            return "未采样";
    }
}

/**
 * @brief ADC 原始码 → ADC 引脚电压（mV）。
 *
 * 优先用 IDF 的 eFuse 曲线拟合校准（每颗芯片出厂烧过，12 dB 量程内误差 ~1%）；
 * 校准句柄创建失败时退化为"12 bit 满量程 ≈ 3100 mV"的直线 —— 判断"有没有电池"够用，
 * 但**别拿这个精度去标定分压比**（标定时应先确认日志里没有"校准不可用"的警告）。
 */
static int raw_to_mv(int raw)
{
    if (raw < 0) {
        raw = 0;
    } else if (raw > BSP_BAT_RAW_MAX) {
        raw = BSP_BAT_RAW_MAX;
    }
    int mv = 0;
    if (s_cali != NULL && adc_cali_raw_to_voltage(s_cali, raw, &mv) == ESP_OK) {
        return mv;
    }
    return (raw * BSP_BAT_ADC_RANGE_MV + BSP_BAT_RAW_MAX / 2) / BSP_BAT_RAW_MAX;
}

/**
 * @brief ADC 引脚电压 → 电池端电压（mV）。定点运算，四舍五入。
 *
 * 数值范围：ADC ≤ 3100 mV、DEN ≤ 20000 时乘积 ≤ 6.2e7，int32 不会溢出。
 */
static int bat_mv_from_adc_mv(int adc_mv)
{
    const int32_t scaled = (int32_t)adc_mv * s_div_den + BSP_BAT_DIVIDER_NUM / 2;
    return (int)(scaled / BSP_BAT_DIVIDER_NUM);
}

/** @brief 电池电压（mV）→ 电量百分比（0..100），按 kBatCurve 分段线性插值。 */
static int percent_from_bat_mv(int mv)
{
    const int n = (int)(sizeof(kBatCurve) / sizeof(kBatCurve[0]));
    if (mv <= kBatCurve[n - 1].mv) {
        return 0;
    }
    if (mv >= kBatCurve[0].mv) {
        return 100;
    }
    for (int i = 0; i + 1 < n; i++) {
        const bat_curve_point_t *hi = &kBatCurve[i];
        const bat_curve_point_t *lo = &kBatCurve[i + 1];
        if (mv >= lo->mv) {
            const int span_mv = hi->mv - lo->mv;
            const int span_pct = hi->pct - lo->pct;
            return lo->pct + ((mv - lo->mv) * span_pct + span_mv / 2) / span_mv;
        }
    }
    return 0; /* 表乱序时兜底；_Static_assert 拦不住顺序问题，改表时注意降序 */
}

/**
 * @brief 记录一轮采样结果，并**节流**打日志。
 *
 * 只在"状态变化"或"开机基线"(verbose) 时打详细原因；状态没变就不打。
 * 无效状态持续时每 BSP_BAT_BAD_LOG_EVERY 轮（≈5 分钟）打一行"仍然无效"，
 * 因为 LVGL 循环每拍都会调 tick —— 不节流的话 UART 115200 下每行日志几毫秒，
 * 会把 24 fps 的渲染拖出可见卡顿（见 roadmap 技术债"日志与帧率耦合"）。
 */
static void report(bat_state_t st, bool verbose, int adc_mv, int bat_mv, int ripple_mv)
{
    const bool changed = (st != s_state);
    s_state = st;

    if (st == BAT_STATE_OK) {
        s_bad_streak = 0;
        if (changed || verbose) {
            ESP_LOGI(TAG, "电池：ADC %d mV → 电池 %d mV → %d%%%s", adc_mv, bat_mv, s_last_percent,
                     verbose ? "（开机基线，可用万用表核对）" : "（读数恢复）");
        }
        return;
    }

    s_bad_streak++;
    if (!changed && !verbose) {
        if ((s_bad_streak % BSP_BAT_BAD_LOG_EVERY) == 0) {
            ESP_LOGW(TAG, "电池读数仍无效：%s（累计 %u 轮 / 约 %u min），ADC %d mV", state_word(st),
                     (unsigned)s_bad_streak, (unsigned)((s_bad_streak * BSP_BAT_SAMPLE_PERIOD_MS) / 60000), adc_mv);
        }
        return;
    }

    switch (st) {
        case BAT_STATE_ABSENT:
            ESP_LOGW(TAG, "无有效电池：ADC %d mV → 电池 %d mV，低于有效下限 %d mV —— 未装电池/已拔掉/过放",
                     adc_mv, bat_mv, BSP_BAT_VALID_MIN_MV);
            break;
        case BAT_STATE_UNSTABLE:
            ESP_LOGW(TAG, "电池读数抖动异常：ADC %d mV（→ 电池 %d mV），%d 次采样峰峰值 %d mV（上限 %d mV）"
                          " —— 分压节点浮空或接触不良，按无电池处理",
                     adc_mv, bat_mv, BSP_BAT_SAMPLE_COUNT, ripple_mv, BSP_BAT_ADC_NOISE_MAX_MV);
            break;
        case BAT_STATE_OVER_RANGE:
            ESP_LOGW(TAG, "电池读数越界：ADC %d mV → %d mV，高于单节上限 %d mV —— 分压比常量（当前 %d/%d）未标定，或未装电池时 ADC 悬空；装电池后用万用表标定%s",
                     adc_mv, bat_mv, BSP_BAT_VALID_MAX_MV, s_div_den, BSP_BAT_DIVIDER_NUM,
                     adc_mv >= BSP_BAT_ADC_RANGE_MV ? "，且 ADC 已贴近满量程" : "");
            break;
        case BAT_STATE_ADC_ERROR:
        default:
            ESP_LOGW(TAG, "ADC 连续读取失败（%d 次里成功不足一半）—— 电量功能暂停，其它功能不受影响",
                     BSP_BAT_SAMPLE_COUNT);
            break;
    }
}

/**
 * @brief 真正做一轮采样：8 次 oneshot 读取 → 平均 → 越界/抖动判定 → 缓存 + 日志。
 *
 * @param verbose true 时无论状态是否变化都打印基线（只在 bsp_battery_init 里用）。
 */
static void do_sample(bool verbose)
{
    int mv_sum = 0;
    int mv_min = 0;
    int mv_max = 0;
    int mv_n = 0;

    for (int i = 0; i < BSP_BAT_SAMPLE_COUNT; i++) {
        int raw = 0;
        const esp_err_t err = adc_oneshot_read(s_adc, BSP_BAT_ADC_CHAN, &raw);
        if (err != ESP_OK) {
            s_read_errors++;
            if (s_read_errors <= 3 || (s_read_errors % 100) == 0) {
                ESP_LOGW(TAG, "ADC 读取失败：%s（累计 %u 次）", esp_err_to_name(err), (unsigned)s_read_errors);
            }
            continue;
        }
        const int mv = raw_to_mv(raw);
        if (mv_n == 0) {
            mv_min = mv;
            mv_max = mv;
        } else {
            if (mv < mv_min) {
                mv_min = mv;
            }
            if (mv > mv_max) {
                mv_max = mv;
            }
        }
        mv_sum += mv;
        mv_n++;
    }

    bat_state_t st;
    int adc_mv = 0;
    int bat_mv = 0;
    int ripple_mv = 0;

    if (mv_n < BSP_BAT_SAMPLE_COUNT / 2) {
        /* 一半以上读不到：先当作 ADC 故障，不要把 0 mV 当成"没电池" */
        st = BAT_STATE_ADC_ERROR;
    } else {
        adc_mv = (mv_sum + mv_n / 2) / mv_n;
        s_last_adc_mv = adc_mv;
        ripple_mv = mv_max - mv_min;
        bat_mv = bat_mv_from_adc_mv(adc_mv);

        /* 判定顺序 = 从"最确定的硬件事实"到"最可能是配置问题"：
         * 1) 电压太低：BAT+ 没接电池/过放（过放单节锂电 < 3.0 V 也不该继续用）；
         * 2) 抖动：节点浮空（没装电池时 BAT+ 就是悬空的），均值再对也没意义；
         * 3) 越界：只可能是分压比常量填错（或接的不是 1S 电池）。 */
        if (adc_mv < BSP_BAT_ADC_ABSENT_MV || bat_mv < BSP_BAT_VALID_MIN_MV) {
            st = BAT_STATE_ABSENT;
        } else if (ripple_mv > BSP_BAT_ADC_NOISE_MAX_MV) {
            st = BAT_STATE_UNSTABLE;
        } else if (bat_mv > BSP_BAT_VALID_MAX_MV) {
            st = BAT_STATE_OVER_RANGE;
        } else {
            st = BAT_STATE_OK;
        }
    }

    if (st == BAT_STATE_OK) {
        s_last_bat_mv = bat_mv;
        s_last_percent = percent_from_bat_mv(bat_mv);
    } else {
        /* 无效时一律报 0：调用方已经拿到 false，不能再看到"上一次的好值"，
         * 否则 UI 上会残留一个几秒前的电量，比没有更糟。 */
        s_last_bat_mv = 0;
        s_last_percent = 0;
    }
    report(st, verbose, adc_mv, bat_mv, ripple_mv);

    if (verbose && st != BAT_STATE_ADC_ERROR) {
        /* 开机只打这一行"怎么做标定"，用户有万用表就能自己算，不需要看源码注释。 */
        ESP_LOGI(TAG, "标定：万用表量 BAT+ 实测电压 Vbat_mV，则 分压比分母 DEN = Vbat_mV × %d / %d（当前 %d/%d）",
                 BSP_BAT_DIVIDER_NUM, adc_mv, s_div_den, BSP_BAT_DIVIDER_NUM);
        if (st == BAT_STATE_ABSENT) {
            ESP_LOGI(TAG, "提示：本板出厂不配电池；未装电池时这次读数无意义（docs/hardware.md §2）");
        }
    }
}

/** @brief 5 s 节流后采样。tick 与 read 共用它，保证任何调用方式都不会把 ADC 跑爆。 */
static void battery_poll(bool force)
{
    if (!s_ready || s_adc == NULL) {
        return;
    }
    const int64_t now = esp_timer_get_time();
    if (!force && s_last_sample_us != 0 &&
        (now - s_last_sample_us) < (int64_t)BSP_BAT_SAMPLE_PERIOD_MS * 1000) {
        return;
    }
    s_last_sample_us = now;
    do_sample(force);
}

esp_err_t bsp_battery_init(void)
{
    if (s_ready) {
        return ESP_OK;
    }
    s_cali = NULL;

    /* 0) 引脚自检：让驱动自己回答"GPIO9 是哪个 ADC 单元/通道"。
     *    正常答案就是 ADC1_CH8；不一致说明 bsp_pins.h 改过而这里的常量没跟上
     *    （现象是读数恒定/无意义）。只告警不改正：板子已经焊死，以 bsp_pins.h 为准。 */
    {
        adc_unit_t io_unit = BSP_BAT_ADC_UNIT;
        adc_channel_t io_chan = BSP_BAT_ADC_CHAN;
        if (adc_oneshot_io_to_channel(BSP_BAT_ADC, &io_unit, &io_chan) == ESP_OK &&
            (io_unit != BSP_BAT_ADC_UNIT || io_chan != BSP_BAT_ADC_CHAN)) {
            ESP_LOGW(TAG, "引脚自检不一致：GPIO%d 实际是 ADC%d_CH%d，而本文件按 ADC%d_CH%d 配置",
                     BSP_BAT_ADC, (int)io_unit + 1, (int)io_chan, (int)BSP_BAT_ADC_UNIT + 1, (int)BSP_BAT_ADC_CHAN);
        }
    }

    /* 1) ADC1 单元。clk_src 留 0 = 驱动默认时钟（ADC_RTC_CLK_SRC_DEFAULT）；
     *    ulp_mode 显式关掉：电池测量不需要 ULP 参与。 */
    const adc_oneshot_unit_init_cfg_t unit_cfg = {
        .unit_id = BSP_BAT_ADC_UNIT,
        .ulp_mode = ADC_ULP_MODE_DISABLE,
    };
    esp_err_t err = adc_oneshot_new_unit(&unit_cfg, &s_adc);
    if (err != ESP_OK) {
        s_adc = NULL;
        ESP_LOGE(TAG, "电池 ADC 初始化失败（adc_oneshot_new_unit：%s），电量功能不可用，其它功能不受影响",
                 esp_err_to_name(err));
        return err;
    }

    /* 2) 通道配置。12 dB 衰减：量程约 0~3.1 V；分压后电池最高约 4.2/5 ≈ 0.84 V，
     *    余量充足（线性度与噪声都最好）。别改成 0 dB —— 0 dB 量程上限只有约 0.95 V，
     *    0.84 V 已经贴着上限，充满电时会顶到饱和、读数被削平。 */
    const adc_oneshot_chan_cfg_t chan_cfg = {
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    err = adc_oneshot_config_channel(s_adc, BSP_BAT_ADC_CHAN, &chan_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "电池 ADC 通道配置失败（adc_oneshot_config_channel：%s），电量功能不可用", esp_err_to_name(err));
        adc_oneshot_del_unit(s_adc);
        s_adc = NULL;
        return err;
    }

    /* 3) eFuse 校准（曲线拟合）。创建失败不致命：退化为线性换算并明确告警，
     *    否则用户看到电压偏差会去怀疑分压比，反而更难排查。 */
#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    {
        const adc_cali_curve_fitting_config_t cali_cfg = {
            .unit_id = BSP_BAT_ADC_UNIT,
            .chan = BSP_BAT_ADC_CHAN,
            .atten = ADC_ATTEN_DB_12,
            .bitwidth = ADC_BITWIDTH_DEFAULT,
        };
        err = adc_cali_create_scheme_curve_fitting(&cali_cfg, &s_cali);
        if (err != ESP_OK) {
            s_cali = NULL;
        }
    }
#endif
    if (s_cali == NULL) {
        ESP_LOGW(TAG, "ADC 校准不可用，按线性换算（3100 mV 满量程）：读数是估算值，标定分压比前先查这条");
    }

    s_ready = true;
    s_state = BAT_STATE_UNKNOWN;
    s_bad_streak = 0;
    s_last_sample_us = 0; /* 让下面的首次采样一定执行 */

    ESP_LOGI(TAG, "电池 ADC 就绪：GPIO%d = ADC1_CH8，12 dB 衰减，%d 次采样平均，%d s 节流", BSP_BAT_ADC,
             BSP_BAT_SAMPLE_COUNT, BSP_BAT_SAMPLE_PERIOD_MS / 1000);
    ESP_LOGI(TAG, "分压比：电池 mV = ADC mV × %d / %d（按原理图 400K:100K 估的 5:1，未实测）",
             s_div_den, BSP_BAT_DIVIDER_NUM);

    /* 4) 开机立刻采一轮：既是自检，也是用户标定分压比要看的基线日志。 */
    battery_poll(true);
    return ESP_OK;
}

void bsp_battery_set_divider(int den)
{
    if (den < 1000) {
        den = 1000;
    } else if (den > 20000) {
        den = 20000;
    }
    if (den == s_div_den) {
        return;
    }
    s_div_den = den;
    ESP_LOGI(TAG, "分压比 → %d/%d（%.2f:1），下次采样生效", s_div_den, BSP_BAT_DIVIDER_NUM,
             (double)s_div_den / (double)BSP_BAT_DIVIDER_NUM);
    /* 强制下一次 tick 立刻重采：设置页调一下就能看到"电池 mV"变化 */
    s_last_sample_us = 0;
}

int bsp_battery_get_divider(void) { return s_div_den; }

bool bsp_battery_read_raw(int *adc_mv, int *bat_mv)
{
    if (s_last_adc_mv <= 0) {
        if (adc_mv != NULL) {
            *adc_mv = 0;
        }
        if (bat_mv != NULL) {
            *bat_mv = 0;
        }
        return false;
    }
    if (adc_mv != NULL) {
        *adc_mv = s_last_adc_mv;
    }
    if (bat_mv != NULL) {
        *bat_mv = (s_state == BAT_STATE_OK) ? s_last_bat_mv : bat_mv_from_adc_mv(s_last_adc_mv);
    }
    return true;
}

bool bsp_battery_read(int *out_mv, int *out_percent)
{
    /* 冷启动兜底：调用方可能只调 read 不调 tick（或第一拍就读）。
     * 仍然走同一个 5 s 节流，不会因为 read 被高频调用而把 ADC 跑爆。 */
    battery_poll(false);

    const bool ok = s_ready && (s_state == BAT_STATE_OK);
    if (out_mv != NULL) {
        *out_mv = ok ? s_last_bat_mv : 0;
    }
    if (out_percent != NULL) {
        *out_percent = ok ? s_last_percent : 0;
    }
    return ok;
}

void bsp_battery_tick(void)
{
    battery_poll(false);
}
