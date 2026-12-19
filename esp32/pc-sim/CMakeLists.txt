cmake_minimum_required(VERSION 3.20)
project(dsh_pet_pcsim LANGUAGES C)

# ─────────────────────────────────────────────────────────────────────────────
# dsh-pet ESP32-S3 桌宠 · PC 模拟器
#
# 编译内容 = 共享代码（esp32/shared/**，固件原样编译）+ 本机 HAL 实现 + SDL 后端
# + vendored LVGL 9.3（esp32/third_party/lvgl，由 esp32/scripts/fetch-third-party.ps1
#   解出，不入库）。
#
# 用法见 README.md；一般通过 build.ps1 调用。
# ─────────────────────────────────────────────────────────────────────────────

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

get_filename_component(ESP32_DIR "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)
set(ESP32_SHARED_DIR "${ESP32_DIR}/shared")
set(LVGL_DIR "${ESP32_DIR}/third_party/lvgl")

if(NOT EXISTS "${LVGL_DIR}/lvgl.h")
    message(FATAL_ERROR
        "LVGL not found at ${LVGL_DIR}\n"
        "Run: pwsh -File esp32/scripts/fetch-third-party.ps1")
endif()
if(NOT EXISTS "${ESP32_SHARED_DIR}/hal/hal.h")
    message(FATAL_ERROR "shared HAL not found at ${ESP32_SHARED_DIR}/hal/hal.h")
endif()

# ─────────────────────────────────────────────────────────────────────────────
# LVGL 9.3 —— 作为静态库编进模拟器
#
# 用官方源码树自己编（不用 LVGL 的 CMakeLists，避免它默认拉上 demos/examples/
# thorvg 等用不到的东西）。src/libs/ 下是 png/jpeg/gif/svg 等第三方解码器，
# M0 一个都用不到且各有外部依赖，整体排除；但 bin_decoder（LVGL 自带二进制
# 图片解码器，lv_init() 无条件调用）和它依赖的 rle 必须保留。
# ─────────────────────────────────────────────────────────────────────────────
file(GLOB_RECURSE LVGL_SOURCES "${LVGL_DIR}/src/*.c")
list(FILTER LVGL_SOURCES EXCLUDE REGEX "/src/libs/")
list(APPEND LVGL_SOURCES
    "${LVGL_DIR}/src/libs/bin_decoder/lv_bin_decoder.c"
    "${LVGL_DIR}/src/libs/rle/lv_rle.c")
list(LENGTH LVGL_SOURCES LVGL_SOURCE_COUNT)

add_library(lvgl STATIC ${LVGL_SOURCES})
target_include_directories(lvgl PUBLIC
    "${LVGL_DIR}"          # lvgl.h
    "${LVGL_DIR}/src"      # 内部相对 include（lvgl.h 里已经是相对路径，冗余但无害）
    # ⚠️ lv_conf.h 的**唯一真源**在 third_party/，与固件共用同一份。
    # 不要在本目录再放一份 —— 两份配置一旦漂移，"模拟器上对了、烧进去不对"
    # 这类 bug 极难查。平台差异写在 lv_conf.h 内部的 #if defined(ESP_PLATFORM) 里。
    "${ESP32_DIR}/third_party"
)
target_compile_definitions(lvgl PUBLIC LV_CONF_INCLUDE_SIMPLE)
# 第三方源码：不参与本工程的告警策略
target_compile_options(lvgl PRIVATE -w)

# ─────────────────────────────────────────────────────────────────────────────
# 共享 UI 源码 —— 这些文件固件会原样编译
# ─────────────────────────────────────────────────────────────────────────────
set(SHARED_UI_SOURCES
    "${ESP32_SHARED_DIR}/ui/ui_app.c"
    "${ESP32_SHARED_DIR}/ui/ui_theme.c"
    "${ESP32_SHARED_DIR}/ui/ui_bubble.c"
    "${ESP32_SHARED_DIR}/ui/ui_stage.c"
    "${ESP32_SHARED_DIR}/ui/ui_bar.c"
    "${ESP32_SHARED_DIR}/ui/ui_dock.c"
    "${ESP32_SHARED_DIR}/ui/ui_settings.c"
    "${ESP32_SHARED_DIR}/ui/ui_clock.c"
    # 自建中文字库（tools/fontgen/gen-fonts.ps1 生成）。固件和模拟器必须用同一份，
    # 否则中文排版/断行在两边会不一样。文件很大（3 MB 源码），编译慢是正常的。
    "${ESP32_SHARED_DIR}/ui/fonts/dsh_pet_font_16.c"
    "${ESP32_SHARED_DIR}/ui/fonts/dsh_pet_font_14.c"
    "${ESP32_SHARED_DIR}/ui/fonts/dsh_pet_font_clock_80.c"
)

add_executable(dsh_pet_pcsim
    src/main.c
    src/hal_sdl.c
    src/sim_display.c
    src/img_write.c
    ${SHARED_UI_SOURCES}
)

target_include_directories(dsh_pet_pcsim PRIVATE
    "${ESP32_SHARED_DIR}"   # #include "hal/hal.h" / "ui/ui_app.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
target_compile_definitions(dsh_pet_pcsim PRIVATE SDL_MAIN_HANDLED)
target_compile_options(dsh_pet_pcsim PRIVATE -Wall -Wextra -Wshadow -Wno-unused-parameter)
target_link_libraries(dsh_pet_pcsim PRIVATE lvgl)

# ─────────────────────────────────────────────────────────────────────────────
# SDL2
# ─────────────────────────────────────────────────────────────────────────────
find_package(SDL2 CONFIG QUIET)
if(NOT TARGET SDL2::SDL2)
    message(STATUS "SDL2Config.cmake not found, falling back to SDL2_ROOT hint")
    if(NOT SDL2_ROOT)
        set(SDL2_ROOT "" CACHE PATH "MSYS2 ucrt64 root (contains include/SDL2 and lib)")
    endif()
    find_path(SDL2_INCLUDE_HINT SDL.h HINTS "${SDL2_ROOT}/include/SDL2")
    find_library(SDL2_LIBRARY_HINT NAMES SDL2 HINTS "${SDL2_ROOT}/lib")
    if(NOT SDL2_INCLUDE_HINT OR NOT SDL2_LIBRARY_HINT)
        message(FATAL_ERROR
            "SDL2 not found.\n"
            "Pass -DSDL2_DIR=<msys2>/ucrt64/lib/cmake/SDL2 (preferred), or -DSDL2_ROOT=<msys2>/ucrt64")
    endif()
    add_library(SDL2::SDL2 UNKNOWN IMPORTED)
    set_target_properties(SDL2::SDL2 PROPERTIES
        IMPORTED_LOCATION "${SDL2_LIBRARY_HINT}"
        INTERFACE_INCLUDE_DIRECTORIES "${SDL2_INCLUDE_HINT}")
endif()
target_link_libraries(dsh_pet_pcsim PRIVATE SDL2::SDL2)

# Windows 下把 SDL2.dll 放到 exe 旁边，双击/直接运行都不用改 PATH。
if(WIN32 AND TARGET SDL2::SDL2)
    add_custom_command(TARGET dsh_pet_pcsim POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE:SDL2::SDL2>" "$<TARGET_FILE_DIR:dsh_pet_pcsim>"
        COMMENT "Copying SDL2.dll next to the executable")
endif()

if(NOT WIN32)
    target_link_libraries(dsh_pet_pcsim PRIVATE m)
endif()

message(STATUS "dsh-pet pc-sim: LVGL sources=${LVGL_SOURCE_COUNT}, build type=${CMAKE_BUILD_TYPE}")
message(STATUS "  shared UI : ${ESP32_SHARED_DIR}/ui")
message(STATUS "  output    : $<TARGET_FILE:dsh_pet_pcsim>")
