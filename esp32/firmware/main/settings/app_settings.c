/**
 * @file app_settings.c
 * @brief 板载设置持久化（NVS）：默认值、夹紧、读写。
 */

#include "app_settings.h"

#include <stddef.h>
#include <string.h>

#include "esp_log.h"
#include "nvs.h"

static const char *TAG = "cfg";

#define CFG_NS "pet_cfg"
#define CFG_KEY_AWAKE "awake"
#define CFG_KEY_DIM "dim_s"
#define CFG_KEY_OFF "off_s"
#define CFG_KEY_LED "led"        /* 旧键（bool 开关）：只用于迁移到 CFG_KEY_LEDLVL */
#define CFG_KEY_LEDLVL "ledlvl" /* 新键：状态灯亮度档位 0..3 */
#define CFG_KEY_WIPS "wips"
#define CFG_KEY_BDIV "bdiv"
#define CFG_KEY_IDLEAN "idlean" /* 待机小动作开关（第 18 批） */
#define CFG_KEY_SLEEP "slp_s"   /* 息屏后自动进时钟待机的秒数（0 = 关，第 32 批；第 37 批起为时钟待机） */
#define CFG_KEY_FPS "fps"       /* 舞台 FPS 显示开关 */
#define CFG_KEY_VALID "ok"

/** 默认值：100% / 45 s 暗 / 90 s 灭 / 灯中档 / 省电关 / 分压比 2:1（实测）/ 深睡 15 min。 */
static const app_settings_t kDefaults = {
    .awake_pct = 100,
    .dim_after_s = 45,
    .off_after_s = 90,
    .led_level = 2,
    .wifi_ps = 0,
    .batt_div = 2000,
    .idle_anim = 1,
    .sleep_after_s = 900,
    .show_fps = 0,
};

static const char *const kLedLevelNames[] = {"关", "低", "中", "高"};

/** 息屏档位：{dim_s, off_s}；0 = 该级不生效。90 s 全灭是默认（够看完一屏气泡）。 */
static const int kDimSteps[APP_DIM_STEPS][2] = {
    {0, 0},   /* 常亮 */
    {15, 30}, /* 快速省电 */
    {30, 60}, /* 比默认略快 */
    {45, 90}, /* 默认 */
    {60, 180},
    {120, 300},
};

static app_settings_t s_cfg;
static bool s_loaded;

static uint8_t clamp_u8(int v, int lo, int hi)
{
    if (v < lo) {
        v = lo;
    }
    if (v > hi) {
        v = hi;
    }
    return (uint8_t)v;
}

static uint16_t clamp_u16(int v, int lo, int hi)
{
    if (v < lo) {
        v = lo;
    }
    if (v > hi) {
        v = hi;
    }
    return (uint16_t)v;
}

/** dim/off 成对夹紧：off 为 0 表示不熄屏；否则 off 必须不小于 dim（允许 dim=0 + off>0 = 直接熄屏）。 */
static void normalize(void)
{
    s_cfg.awake_pct = clamp_u8(s_cfg.awake_pct, 20, 100);
    s_cfg.dim_after_s = clamp_u16(s_cfg.dim_after_s, 0, 3600);
    s_cfg.off_after_s = clamp_u16(s_cfg.off_after_s, 0, 7200);
    if (s_cfg.off_after_s != 0 && s_cfg.dim_after_s != 0 &&
        s_cfg.off_after_s < s_cfg.dim_after_s) {
        s_cfg.off_after_s = s_cfg.dim_after_s;
    }
    if (s_cfg.led_level > 3) {
        s_cfg.led_level = 3;
    }
    s_cfg.wifi_ps = (s_cfg.wifi_ps != 0) ? 1 : 0;
    s_cfg.batt_div = clamp_u16(s_cfg.batt_div, 1000, 20000);
    s_cfg.idle_anim = (s_cfg.idle_anim != 0) ? 1 : 0;
    s_cfg.sleep_after_s = clamp_u16(s_cfg.sleep_after_s, 0, 7200);
    s_cfg.show_fps = (s_cfg.show_fps != 0) ? 1 : 0;
    if (s_cfg.sleep_after_s != 0 && s_cfg.off_after_s != 0 &&
        s_cfg.sleep_after_s < s_cfg.off_after_s) {
        s_cfg.sleep_after_s = s_cfg.off_after_s;
    }
}

const app_settings_t *app_settings_load(void)
{
    if (s_loaded) {
        return &s_cfg;
    }
    s_cfg = kDefaults;
    s_loaded = true;

    bool need_save = false;
    nvs_handle_t h;
    if (nvs_open(CFG_NS, NVS_READONLY, &h) != ESP_OK) {
        ESP_LOGI(TAG, "没有已保存的设置，使用默认值（亮度 %u%%，息屏 %u/%u s，分压比 %u/1000）",
                 (unsigned)s_cfg.awake_pct, (unsigned)s_cfg.dim_after_s,
                 (unsigned)s_cfg.off_after_s, (unsigned)s_cfg.batt_div);
        return &s_cfg;
    }

    uint8_t valid = 0;
    const bool have_valid = (nvs_get_u8(h, CFG_KEY_VALID, &valid) == ESP_OK && valid == 1);
    if (have_valid) {
        uint8_t u8v = 0;
        uint16_t u16v = 0;
        if (nvs_get_u8(h, CFG_KEY_AWAKE, &u8v) == ESP_OK) s_cfg.awake_pct = u8v;
        if (nvs_get_u16(h, CFG_KEY_DIM, &u16v) == ESP_OK) s_cfg.dim_after_s = u16v;
        if (nvs_get_u16(h, CFG_KEY_OFF, &u16v) == ESP_OK) s_cfg.off_after_s = u16v;
        if (nvs_get_u8(h, CFG_KEY_LEDLVL, &u8v) == ESP_OK) {
            s_cfg.led_level = u8v;
        } else if (nvs_get_u8(h, CFG_KEY_LED, &u8v) == ESP_OK) {
            /* 兼容第 15 批的 bool 键：以前"开"=满亮度，迁移成"高"；关仍是关。 */
            s_cfg.led_level = (u8v != 0) ? 3 : 0;
        }
        if (nvs_get_u8(h, CFG_KEY_WIPS, &u8v) == ESP_OK) s_cfg.wifi_ps = u8v;
        if (nvs_get_u16(h, CFG_KEY_BDIV, &u16v) == ESP_OK) s_cfg.batt_div = u16v;
        if (nvs_get_u8(h, CFG_KEY_IDLEAN, &u8v) == ESP_OK) s_cfg.idle_anim = u8v;
        if (nvs_get_u16(h, CFG_KEY_SLEEP, &u16v) == ESP_OK) s_cfg.sleep_after_s = u16v;
        if (nvs_get_u8(h, CFG_KEY_FPS, &u8v) == ESP_OK) s_cfg.show_fps = u8v;
    }
    nvs_close(h);
    /* 一次性迁移：旧固件按原理图"估"的 5:1 让 4.16 V 读成 10.4 V（越界 → 显示无电池）。
     * 实装电池后实测是 2:1；把 4.5~6.0 区间的旧分压比改回 2000，省得用户手动改设置
     * （用户之前可能还在设置页把它微调到 5300，同样落在该区间）。 */
    if (s_cfg.batt_div >= 4500 && s_cfg.batt_div <= 6000) {
        ESP_LOGW(TAG, "电池分压比 %u/1000 是旧的 5:1 估算 → 实测为 2:1，自动改为 2000/1000",
                 (unsigned)s_cfg.batt_div);
        s_cfg.batt_div = 2000;
        need_save = true;
    }
    const uint16_t loaded_off_s = s_cfg.off_after_s;
    const uint16_t loaded_sleep_s = s_cfg.sleep_after_s;
    const uint8_t loaded_show_fps = s_cfg.show_fps;
    normalize();
    if (loaded_off_s != s_cfg.off_after_s || loaded_sleep_s != s_cfg.sleep_after_s ||
        loaded_show_fps != s_cfg.show_fps) {
        need_save = true;
    }
    ESP_LOGI(TAG, "设置已载入（%s）：亮度 %u%%，息屏 %u/%u s，灯 %s，WiFi 省电 %s，分压比 %u/1000，待机小动作 %s，深睡 %u s",
             have_valid ? "已保存" : "默认", (unsigned)s_cfg.awake_pct, (unsigned)s_cfg.dim_after_s,
             (unsigned)s_cfg.off_after_s, kLedLevelNames[s_cfg.led_level], s_cfg.wifi_ps ? "开" : "关",
             (unsigned)s_cfg.batt_div, s_cfg.idle_anim ? "开" : "关", (unsigned)s_cfg.sleep_after_s);
    if (need_save) {
        app_settings_save();
    }
    return &s_cfg;
}

const app_settings_t *app_settings_get(void) { return &s_cfg; }

void app_settings_save(void)
{
    nvs_handle_t h;
    if (nvs_open(CFG_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGW(TAG, "打开 NVS 失败，设置只在本轮生效");
        return;
    }
    nvs_set_u8(h, CFG_KEY_VALID, 1);
    nvs_set_u8(h, CFG_KEY_AWAKE, s_cfg.awake_pct);
    nvs_set_u16(h, CFG_KEY_DIM, s_cfg.dim_after_s);
    nvs_set_u16(h, CFG_KEY_OFF, s_cfg.off_after_s);
    nvs_set_u8(h, CFG_KEY_LEDLVL, s_cfg.led_level);
    nvs_set_u8(h, CFG_KEY_LED, s_cfg.led_level != 0 ? 1 : 0); /* 旧固件回滚时仍能读 */
    nvs_set_u8(h, CFG_KEY_WIPS, s_cfg.wifi_ps);
    nvs_set_u16(h, CFG_KEY_BDIV, s_cfg.batt_div);
    nvs_set_u8(h, CFG_KEY_IDLEAN, s_cfg.idle_anim);
    nvs_set_u16(h, CFG_KEY_SLEEP, s_cfg.sleep_after_s);
    nvs_set_u8(h, CFG_KEY_FPS, s_cfg.show_fps);
    const esp_err_t err = nvs_commit(h);
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "保存设置失败：%s", esp_err_to_name(err));
    }
}

void app_settings_reset(void)
{
    s_cfg = kDefaults;
    normalize();
    app_settings_save();
    ESP_LOGI(TAG, "设置已恢复默认");
}

bool app_settings_set_awake_pct(int pct)
{
    const uint8_t v = clamp_u8(pct, 20, 100);
    if (v == s_cfg.awake_pct) {
        return false;
    }
    s_cfg.awake_pct = v;
    return true;
}

bool app_settings_set_dim_s(int seconds)
{
    const uint16_t v = clamp_u16(seconds, 0, 3600);
    if (v == s_cfg.dim_after_s) {
        return false;
    }
    s_cfg.dim_after_s = v;
    normalize();
    return true;
}

bool app_settings_set_off_s(int seconds)
{
    const uint16_t v = clamp_u16(seconds, 0, 7200);
    if (v == s_cfg.off_after_s) {
        return false;
    }
    s_cfg.off_after_s = v;
    normalize();
    return true;
}

bool app_settings_set_led_level(int level)
{
    uint8_t v = (uint8_t)level;
    if (v > 3) {
        v = 3;
    }
    if (v == s_cfg.led_level) {
        return false;
    }
    s_cfg.led_level = v;
    return true;
}

bool app_settings_set_wifi_ps(bool on)
{
    const uint8_t v = on ? 1 : 0;
    if (v == s_cfg.wifi_ps) {
        return false;
    }
    s_cfg.wifi_ps = v;
    return true;
}

bool app_settings_set_batt_div(int divider)
{
    const uint16_t v = clamp_u16(divider, 1000, 20000);
    if (v == s_cfg.batt_div) {
        return false;
    }
    s_cfg.batt_div = v;
    return true;
}

bool app_settings_set_idle_anim(bool on)
{
    const uint8_t v = on ? 1 : 0;
    if (v == s_cfg.idle_anim) {
        return false;
    }
    s_cfg.idle_anim = v;
    return true;
}

bool app_settings_set_sleep_after(int seconds)
{
    uint16_t v = clamp_u16(seconds, 0, 7200);
    if (v != 0 && s_cfg.off_after_s != 0 && v < s_cfg.off_after_s) {
        v = s_cfg.off_after_s;
    }
    if (v == s_cfg.sleep_after_s) {
        return false;
    }
    s_cfg.sleep_after_s = v;
    return true;
}

bool app_settings_set_show_fps(bool on)
{
    const uint8_t v = on ? 1 : 0;
    if (v == s_cfg.show_fps) {
        return false;
    }
    s_cfg.show_fps = v;
    return true;
}

/** 深睡档位：关 / 5 / 15 / 30 / 60 / 120 min，隐藏短于息屏档位的选项。 */
int app_settings_sleep_step_count(void)
{
    static const int kSeconds[] = {0, 300, 900, 1800, 3600, 7200};
    int count = 1;
    for (size_t i = 1; i < sizeof(kSeconds) / sizeof(kSeconds[0]); i++) {
        if (s_cfg.off_after_s == 0 || kSeconds[i] >= s_cfg.off_after_s) {
            count++;
        }
    }
    return count;
}

int app_settings_sleep_step(int index)
{
    if (index < 0) {
        index = 0;
    }
    if (index == 0) {
        return 0;
    }

    static const int kSeconds[] = {300, 900, 1800, 3600, 7200};
    int visible_index = 0;
    int last = 0;
    for (size_t i = 0; i < sizeof(kSeconds) / sizeof(kSeconds[0]); i++) {
        if (s_cfg.off_after_s != 0 && kSeconds[i] < s_cfg.off_after_s) {
            continue;
        }
        last = kSeconds[i];
        if (++visible_index == index) {
            return last;
        }
    }
    return last;
}

int app_settings_dim_step_count(void) { return APP_DIM_STEPS; }

void app_settings_dim_step(int index, int *out_dim_s, int *out_off_s)
{
    const int n = APP_DIM_STEPS;
    if (index < 0) {
        index = 0;
    }
    if (index >= n) {
        index = n - 1;
    }
    if (out_dim_s != NULL) {
        *out_dim_s = kDimSteps[index][0];
    }
    if (out_off_s != NULL) {
        *out_off_s = kDimSteps[index][1];
    }
}

int app_settings_dim_step_find(void)
{
    for (int i = 0; i < APP_DIM_STEPS; i++) {
        if (s_cfg.dim_after_s == (uint16_t)kDimSteps[i][0] &&
            s_cfg.off_after_s == (uint16_t)kDimSteps[i][1]) {
            return i;
        }
    }
    return 0;
}
