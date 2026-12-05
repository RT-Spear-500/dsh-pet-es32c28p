# 固件主组件：入口 + BSP（屏/触摸）+ HAL 实现 + **共享 UI 源码**。
#
# 关于 shared/：那 6 个 ui_*.c 与 hal.h 是 PC 模拟器**同一份**文件，直接在这里
# 以相对路径编进来，而不是复制到 firmware 下。这样"模拟器上看到的就是真机上的"
# 由构建系统保证，不靠人肉同步。
idf_component_register(
    SRCS
        "main.c"
        "bsp/bsp_display.c"
        "bsp/bsp_touch.c"
        "hal/hal_esp32.c"
        # ── 共享 UI（与 esp32/pc-sim 编译同一份源码）──────────────────────────
        "../../shared/ui/ui_app.c"
        "../../shared/ui/ui_bar.c"
        "../../shared/ui/ui_bubble.c"
        "../../shared/ui/ui_dock.c"
        "../../shared/ui/ui_stage.c"
        "../../shared/ui/ui_theme.c"
    INCLUDE_DIRS
        "."
        "bsp"
        "hal"
        # 共享层是 `#include "ui/ui_app.h"` / `#include "hal/hal.h"` 的写法，
        # 所以 include 根是 esp32/shared，而不是 esp32/shared/ui。
        "../../shared"
    REQUIRES
        esp_lcd
        esp_driver_spi
        esp_driver_gpio
        esp_driver_i2c
        esp_timer
        heap
        nvs_flash
        lvgl
)
