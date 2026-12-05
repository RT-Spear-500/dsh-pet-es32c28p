# =============================================================================
# ESP32-S3 桌宠固件工程
#
# 【第三方组件为什么不走 idf_component.yml 在线拉】
#   lvgl / esp_jpeg / esp_codec_dev / led_strip / littlefs 全部 vendor 在
#   ../third_party/ 下（由 ../scripts/fetch-third-party.ps1 从本机离线组件仓解出，
#   版本在脚本里写死）。这样：离线可重复构建，且**PC 模拟器与固件用同一份 LVGL 源码**。
#
# 【LVGL 的配置从哪来】
#   LVGL 的 IDF 集成（env_support/cmake/esp.cmake）把 ${LVGL_ROOT_DIR}/../ 加进了
#   include 路径，而 src/lv_conf_internal.h 会用 __has_include("lv_conf.h") 自动探测。
#   所以只要把 lv_conf.h 放在 third_party/lv_conf.h，固件和 PC 模拟器就会**各自**
#   自动吃到它 —— 配置天然一致，不用两处维护。
# =============================================================================
cmake_minimum_required(VERSION 3.16)

set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/../third_party")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(dsh_pet_esp32)
