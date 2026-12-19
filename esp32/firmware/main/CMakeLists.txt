# 固件主组件：入口 + BSP（屏/触摸）+ HAL 实现 + **共享 UI 源码**。
#
# 关于 shared/：那 6 个 ui_*.c 与 hal.h 是 PC 模拟器**同一份**文件，直接在这里
# 以相对路径编进来，而不是复制到 firmware 下。这样"模拟器上看到的就是真机上的"
# 由构建系统保证，不靠人肉同步。
#
# 配网通道：
#   - 默认：USB 串口（net/serial_config.c）+ TF 卡 wifi.conf（settings/net_config.c）；
#   - 可选网页：-DDSH_WEB_PROVISION=ON 才编 net/provisioning_web.c（+~40 KB flash）；
#     默认关闭，省 HTTP 服务器和 WiFi AP 相关代码。
set(DSH_WEB_PROVISION OFF CACHE BOOL "构建 SoftAP 网页配网（+~40KB flash；默认关，用串口/TF 卡）")

set(dsh_srcs
    "main.c"
    "assets/local_assets.c"
    "assets/local_play.c"
    "bsp/bsp_display.c"
    "bsp/bsp_touch.c"
    "bsp/bsp_battery.c"
    "hal/hal_esp32.c"
    "idle_anim.c"
    "led_status.c"
    "pet_menu.c"
    "frame/frame_decode.c"
    "net/net_link.c"
    "net/provisioning.c"
    "net/serial_config.c"
    "voice/wake_word.c"
    "storage/sd_card.c"
    "power/power_mgr.c"
    "power/deep_sleep.c"
    "power/clock_sleep.c"
    "settings/app_settings.c"
    "settings/net_config.c"
    "audio/audio_out.c"
    # ── 共享 UI（与 esp32/pc-sim 编译同一份源码）──────────────────────────
    "../../shared/ui/ui_app.c"
    "../../shared/ui/ui_bar.c"
    "../../shared/ui/ui_bubble.c"
    "../../shared/ui/ui_dock.c"
    "../../shared/ui/ui_stage.c"
    "../../shared/ui/ui_settings.c"
    "../../shared/ui/ui_clock.c"
    "../../shared/ui/ui_theme.c"
    # 自建中文字库（tools/fontgen/gen-fonts.ps1 生成，勿手改）
    "../../shared/ui/fonts/dsh_pet_font_16.c"
    "../../shared/ui/fonts/dsh_pet_font_14.c"
    "../../shared/ui/fonts/dsh_pet_font_clock_80.c"
)

set(dsh_requires
    esp_codec_dev
    led_strip
    esp_lcd
    esp_driver_spi
    esp_driver_gpio
    esp_driver_i2c
    esp_driver_i2s
    esp_driver_ledc
    esp_driver_uart
    esp_driver_usb_serial_jtag
    esp_adc
    esp_timer
    esp_wifi
    esp_netif
    esp_event
    esp_http_server
    tcp_transport
    cjson
    espressif__esp-sr
    heap
    nvs_flash
    lvgl
    # TF 卡：SDMMC 主机驱动 + FATFS（本地动画优先从卡上读 / 读 wifi.conf）
    sdmmc
    fatfs
)

# 网页配网源码只在开关打开时编；esp_http_server 依赖始终保留（不引用则不链接，不增 flash）
if(DSH_WEB_PROVISION)
    list(APPEND dsh_srcs "net/provisioning_web.c")
endif()

idf_component_register(
    SRCS ${dsh_srcs}
    INCLUDE_DIRS
        "."
        "bsp"
        "hal"
        # 共享层是 `#include "ui/ui_app.h"` / `#include "hal/hal.h"` 的写法，
        # 所以 include 根是 esp32/shared，而不是 esp32/shared/ui。
        "../../shared"
    REQUIRES ${dsh_requires}
)

# 编译期开关（放在 register 之后：IDF 的组件作用域里没有 add_compile_definitions）
if(DSH_WEB_PROVISION)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE DSH_WEB_PROVISION=1)
else()
    target_compile_definitions(${COMPONENT_LIB} PRIVATE DSH_WEB_PROVISION=0)
endif()
