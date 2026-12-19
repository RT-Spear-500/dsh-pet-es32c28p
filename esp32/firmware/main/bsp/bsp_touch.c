/**
 * @file bsp_touch.c
 * @brief FT6336G 触摸驱动实现（I2C0 新版 master 驱动）。
 *
 * 寄存器（FT6336G 数据手册 §5）：
 *   0x00 DEVICE_MODE   0x00=正常  0x01=调试
 *   0x02 TD_STATUS     [3:0] 触点数
 *   0x03 P1_XH         [7:6]=事件 0=按下 1=抬起 2=接触 3=无事件；[3:0]=X[11:8]
 *   0x04 P1_XL         X[7:0]
 *   0x05 P1_YH         [7:4]=触点 ID；[3:0]=Y[11:8]
 *   0x06 P1_YL         Y[7:0]
 *
 * 所以一次读 0x02 开始的 5 字节，恰好是「状态 + 第 1 个触点」。
 */

#include "bsp_touch.h"

#include <string.h>

#include "bsp_pins.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "bsp.touch";

#define TP_REG_TD_STATUS 0x02
/** 中断模式：0x00 轮询（INT 保持低直到读走），0x01 触发（默认，短脉冲）。 */
#define TP_REG_G_MODE 0xA4
/** 状态字节 + 1 个触点的 4 字节坐标 */
#define TP_READ_LEN 5
#define TP_I2C_TIMEOUT_MS 50

static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_dev;
static bool s_ready;
static bsp_touch_transform_t s_transform = BSP_TOUCH_DEFAULT_TRANSFORM;

/** I2C0 总线只建一次：以后 ES8311（音频 codec）也要挂上来，重复建会冲突。 */
esp_err_t bsp_touch_bus_get(i2c_master_bus_handle_t *out_bus) {
    if (s_bus != NULL) {
        *out_bus = s_bus;
        return ESP_OK;
    }
    const i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = BSP_I2C_SDA,
        .scl_io_num = BSP_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        /* 板上有外部上拉（原理图 R 系列），这里再开内部上拉做冗余：
         * 400kHz 下内部上拉偏弱，但只在读触摸的瞬间用，不够时以外部为准。 */
        .flags.enable_internal_pullup = 1,
    };
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&bus_cfg, &s_bus), TAG, "i2c_new_master_bus 失败");
    *out_bus = s_bus;
    return ESP_OK;
}

/** 硬件复位：TP_RST(GPIO18) 独立于 LCD 复位（LCD RESET 接 CHIP_PU）。 */
static esp_err_t tp_hardware_reset(void) {
    const gpio_config_t cfg = {
        .pin_bit_mask = 1ULL << BSP_TP_RST,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&cfg), TAG, "TP_RST gpio_config 失败");

    /* 数据手册：RST 拉低 ≥10ms，松开后 ≥300ms 等内部初始化完成。 */
    gpio_set_level(BSP_TP_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(12));
    gpio_set_level(BSP_TP_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(320));
    return ESP_OK;
}

esp_err_t bsp_touch_init(void) {
    if (s_ready) {
        return ESP_OK;
    }

    /* INT 引脚：低有效。只作快速判断，不配中断（轮询更简单，60Hz 足够）。 */
    const gpio_config_t int_cfg = {
        .pin_bit_mask = 1ULL << BSP_TP_INT,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&int_cfg), TAG, "TP_INT gpio_config 失败");

    ESP_RETURN_ON_ERROR(tp_hardware_reset(), TAG, "触摸硬复位失败");

    i2c_master_bus_handle_t bus = NULL;
    ESP_RETURN_ON_ERROR(bsp_touch_bus_get(&bus), TAG, "I2C 总线初始化失败");

    const i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = BSP_TP_I2C_ADDR,
        .scl_speed_hz = BSP_I2C_FREQ_HZ,
    };
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(bus, &dev_cfg, &s_dev), TAG, "挂载 FT6336G 失败");

    /* 探一下：读 TD_STATUS。读不到不致命（可能是接线/上拉问题），但要说清楚，
     * 否则上板时表现是"界面正常但完全点不动"，很难定位。 */
    uint8_t reg = TP_REG_TD_STATUS;
    uint8_t probe[TP_READ_LEN] = {0};
    esp_err_t err = i2c_master_transmit_receive(s_dev, &reg, 1, probe, TP_READ_LEN, TP_I2C_TIMEOUT_MS);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "读不到 FT6336G（I2C 地址 0x%02X, SDA=%d SCL=%d）：%s。"
                      "界面会正常显示但触摸无效 —— 先查排线/上拉/供电。",
                 BSP_TP_I2C_ADDR, BSP_I2C_SDA, BSP_I2C_SCL, esp_err_to_name(err));
        return err;
    }

    s_ready = true;
    ESP_LOGI(TAG, "FT6336G 就绪：addr=0x%02X %dx%d 原始坐标，变换=%d",
             BSP_TP_I2C_ADDR, BSP_LCD_V_RES, BSP_LCD_H_RES, (int)s_transform);
    return ESP_OK;
}

esp_err_t bsp_touch_read_raw(bsp_touch_raw_t *out) {
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t reg = TP_REG_TD_STATUS;
    uint8_t buf[TP_READ_LEN] = {0};
    esp_err_t err = i2c_master_transmit_receive(s_dev, &reg, 1, buf, TP_READ_LEN, TP_I2C_TIMEOUT_MS);
    if (err != ESP_OK) {
        return err;
    }

    out->points = (uint8_t)(buf[0] & 0x0F);
    out->event = (uint8_t)((buf[1] >> 6) & 0x03);
    out->raw_x = (uint16_t)(((buf[1] & 0x0F) << 8) | buf[2]);
    out->raw_y = (uint16_t)(((buf[3] & 0x0F) << 8) | buf[4]);
    /* event: 0=按下 1=抬起 2=接触中 3=无事件。points>0 且 event!=1 视为按下。 */
    out->pressed = (out->points > 0) && (out->event != 0x01);
    return ESP_OK;
}

bool bsp_touch_irq_active(void) {
    return gpio_get_level(BSP_TP_INT) == 0;
}

esp_err_t bsp_touch_set_irq_polling(bool polling)
{
    if (s_dev == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    const uint8_t buf[2] = {TP_REG_G_MODE, (uint8_t)(polling ? 0x00 : 0x01)};
    const esp_err_t err = i2c_master_transmit(s_dev, buf, sizeof(buf), TP_I2C_TIMEOUT_MS);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "设置触摸中断模式（0xA4=%s）失败：%s", polling ? "轮询" : "触发",
                 esp_err_to_name(err));
    }
    return err;
}

esp_err_t bsp_touch_set_transform(bsp_touch_transform_t mode) {
    if ((int)mode < 0 || mode >= BSP_TP_TRANSFORM_COUNT) {
        return ESP_ERR_INVALID_ARG;
    }
    s_transform = mode;
    return ESP_OK;
}

bsp_touch_transform_t bsp_touch_get_transform(void) {
    return s_transform;
}

void bsp_touch_apply_transform(uint16_t raw_x, uint16_t raw_y, bsp_touch_transform_t mode,
                               int16_t *out_x, int16_t *out_y) {
    /* 触摸面板原始分辨率是竖屏的 240(RX) x 320(RY)，而屏幕是横屏 320x240。
     * 所以"交换类"变换要先交换再按 (W,H) 取镜像，W/H 用屏幕尺寸。 */
    const int32_t W = BSP_LCD_H_RES; /* 320 */
    const int32_t H = BSP_LCD_V_RES; /* 240 */
    int32_t x = raw_x;
    int32_t y = raw_y;

    switch (mode) {
        case BSP_TP_ROT_0:
            break;
        case BSP_TP_ROT_180:
            x = W - 1 - x;
            y = H - 1 - y;
            break;
        case BSP_TP_MIRROR_X:
            x = W - 1 - x;
            break;
        case BSP_TP_MIRROR_Y:
            y = H - 1 - y;
            break;
        case BSP_TP_SWAP: {
            const int32_t t = x;
            x = y;
            y = t;
            break;
        }
        case BSP_TP_SWAP_MIRROR_X: {
            const int32_t t = x;
            x = W - 1 - y;
            y = t;
            break;
        }
        case BSP_TP_SWAP_MIRROR_Y: {
            const int32_t t = x;
            x = y;
            y = H - 1 - t;
            break;
        }
        case BSP_TP_SWAP_BOTH: {
            const int32_t nx = W - 1 - y;
            const int32_t ny = H - 1 - x;
            x = nx;
            y = ny;
            break;
        }
        default:
            break;
    }

    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x > W - 1) x = W - 1;
    if (y > H - 1) y = H - 1;
    if (out_x) *out_x = (int16_t)x;
    if (out_y) *out_y = (int16_t)y;
}

/**
 * 调试输出：一次按下打印 raw 与全部 8 种候选映射。
 *
 * 上板时手指按住**屏幕左上角**，8 行里给出 (0,0) 的那一行就是正确答案；
 * 然后再按住右下角确认给出 (319,239)。停机后再把这个恒定值写进
 * `BSP_TOUCH_DEFAULT_TRANSFORM`。
 */
void bsp_touch_debug_dump(const bsp_touch_raw_t *raw) {
    if (raw == NULL) {
        return;
    }
    static const char *const names[BSP_TP_TRANSFORM_COUNT] = {
        "ROT_0", "ROT_180", "MIRROR_X", "MIRROR_Y",
        "SWAP", "SWAP_MIRROR_X", "SWAP_MIRROR_Y", "SWAP_BOTH",
    };
    ESP_LOGI(TAG, "raw=(%u,%u) points=%u event=%u  ── 左上角应是 (0,0)，右下角应是 (319,239)",
             raw->raw_x, raw->raw_y, raw->points, raw->event);
    for (int i = 0; i < BSP_TP_TRANSFORM_COUNT; i++) {
        int16_t x = 0;
        int16_t y = 0;
        bsp_touch_apply_transform(raw->raw_x, raw->raw_y, (bsp_touch_transform_t)i, &x, &y);
        ESP_LOGI(TAG, "   [%d] %-14s (%4d,%4d)%s", i, names[i], x, y,
                 (i == (int)bsp_touch_get_transform()) ? "  <= 当前" : "");
    }
}
