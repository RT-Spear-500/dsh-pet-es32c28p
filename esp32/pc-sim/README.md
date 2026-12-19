# dsh-pet PC 模拟器（LVGL 9.3 + SDL2）

ESP32-S3 桌宠固件的 **PC 开发回路**。为什么需要它：目标板是 320×240 ILI9341 + FT6336G，
QEMU 里没有可用的显示模型（跑不出真机画面），所以 UI 的日常迭代、布局调整、截图验收全部
在 PC 上做，固件阶段只替换 HAL 实现。

关键约束：**UI 代码只有一份**。`esp32/shared/**` 同时被模拟器和 ESP-IDF 固件编译，
不允许出现任何 `esp_*` / `freertos/*` / `driver/*`；所有平台能力只能走
`esp32/shared/hal/hal.h`（模拟器实现 `hal_sdl.c`，固件实现 ILI9341/FT6336G 版本）。

![idle](docs/idle.png)

## 快速开始

前置（本机已验证）：

| 组件 | 位置 / 版本 |
| --- | --- |
| MSYS2 UCRT64 gcc | `D:\SDK\msys64\ucrt64\bin\gcc.exe`（16.2.0） |
| SDL2 | MSYS2 UCRT64 包（`mingw-w64-ucrt-x86_64-SDL2`，2.32.10） |
| CMake | `C:\Program Files\CMake\bin\cmake.exe`（4.1）或 PATH 里的 cmake |
| LVGL 9.3 | `esp32/third_party/lvgl/`（不入库，脚本解出） |

```powershell
# 一次性：解出 vendored LVGL 9.3（如果还没解）
pwsh -File esp32/scripts/fetch-third-party.ps1

# 构建（Release；产物在 esp32/pc-sim/build/）
pwsh -File esp32/pc-sim/build.ps1

# 干净重建
pwsh -File esp32/pc-sim/build.ps1 -Clean
```

`build.ps1` 会自己探测 MSYS2/CMake、用 `-G "MinGW Makefiles"` 配置、构建，
并把 `SDL2.dll` 拷到 exe 旁边（所以直接双击 `dsh_pet_pcsim.exe` 也能跑）。

## 运行

```powershell
cd esp32\pc-sim

# 窗口模式：640×480（2x），Esc/Q 关闭
.\build\dsh_pet_pcsim.exe

# 冒烟测试：跑 3 秒自动退出（脚本/CI 用）
.\build\dsh_pet_pcsim.exe --seconds 3

# 1x / 3x 窗口
.\build\dsh_pet_pcsim.exe --scale 1
```

### 鼠标 / 触摸

模拟器把鼠标映射成面板坐标（窗口坐标 ÷ scale），链路与真机触摸完全一致
（`SDL event → sim_display_pointer → hal_pointer_read → LVGL indev`）：

| 操作 | 效果 |
| --- | --- |
| 点宠物 | 演示层循环切换情绪（IDLE/HAPPY/THINKING/WORKING/SLEEPING） |
| 按住左下角 PTT | 按下态高亮 + `on_ptt_press` 回调；松开发 `on_ptt_release` |
| 点右下角 MENU | 打开互动菜单 Dock（`on_menu_tap`；固件里由 `on_open_menu` 返回 false 触发） |
| 点 Dock 条目 | 回调 `on_dock_item(index)` 并关闭 Dock |
| **从屏幕底部边缘上滑** | 打开 Dock（模拟「底部上滑」手势） |
| Dock 打开后下滑 / 点暗色遮罩 | 关闭 Dock |
| Esc / Q / 关窗口 | 退出 |

## 截图（无头模式）

截图模式**不创建窗口**，LVGL 正常渲染，`hal_display_flush` 把局部矩形贴进
320×240 RGB565 的 CPU framebuffer，最后编码成 PNG（或 PPM）——因此截图就是
面板真实内容，可以直接用看图工具 / `read_image` 检查。

```powershell
# 默认等 90 帧（约 1.5s，让打字机/呼吸动画/滑入动画跑到稳定状态）
.\build\dsh_pet_pcsim.exe --shot docs\idle.png
.\build\dsh_pet_pcsim.exe --dock --bubble "What should I do?" --shot docs\dock.png

# 用合成事件跑通「上滑打开 Dock」整条手势链路（无窗口也能验证）
.\build\dsh_pet_pcsim.exe --demo-swipe --shot build\swipe.png

# M7.15：图片浮层（合成 220×220 RGB565A8 测试图，验证全屏浮层布局/点击层）
.\build\dsh_pet_pcsim.exe --picture --shot docs\picture.png

# 其它状态
.\build\dsh_pet_pcsim.exe --mood thinking --ring 350 --bubble "Hmm..." --shot build\thinking.png
.\build\dsh_pet_pcsim.exe --ptt --bubble "Listening..." --ring 0 --shot build\ptt.png
```

| 参数 | 说明 |
| --- | --- |
| `--shot <path>` | 截图并退出；扩展名 `.png`（推荐）或 `.ppm` |
| `--frames N` | 截图前渲染帧数，默认 90，每帧 16ms |
| `--dock` | 截图前打开 Dock |
| `--bubble <text>` | 初始气泡文本（M0 仅 ASCII）；传空串可看气泡位置的状态栏 |
| `--mood <name>` | `idle` / `happy` / `thinking` / `working` / `sleeping` |
| `--ring <0..1000>` | 状态环千分比，默认 720 |
| `--fps` | 打开 FPS 显示（验证状态栏里的 `FPS nn` 排布） |
| `--clock` | 显示时钟待机遮罩（深色大字 `HH:MM` + 日期/星期 + 唤醒提示，验证时钟睡眠排版） |
| `--ptt` | 启动即按住 PTT（视觉验证） |
| `--demo-swipe` | 注入一次「底部上滑」合成事件 |
| `--picture` | 弹出图片浮层（合成 220×220 测试图；真机图来自 JPEG 解码，模拟器无 tjpgd） |
| `--scale N` | 窗口放大倍数 1..4，默认 2 |
| `--seconds N` | 窗口模式 N 秒后自动退出 |
| `--help` | 用法 |

PNG 由内置的最小编码器写出（zlib stored 块，不压缩，无第三方依赖；320×240 约
230 KB），不需要 zlib/libpng。

### 当前文档截图

| 文件 | 内容 |
| --- | --- |
| [`docs/idle.png`](docs/idle.png) | 默认 IDLE：气泡 + 状态环 72% + 宠物占位 + 底部栏 |
| [`docs/dock.png`](docs/dock.png) | 互动菜单展开：**13 项**中文（睡觉/醒来/吃饭/玩耍/工作/余额/回应/节日/特效/日常/碎碎念/图片/设置）、**5×3** 网格、标题行、遮罩 |
| [`docs/confirm.png`](docs/confirm.png) | 语音确认条（M7.16 三个按钮：**派活 / 对话 / 算了**），与真机共用 `ui_stage.c` |
| [`docs/picture.png`](docs/picture.png) | 图片浮层（M7.15）：全屏 scrim + 居中 220×220 图片 + 底部「点一下继续」；与真机共用同一份 `ui_stage.c` |
| [`docs/clock-sleep.png`](docs/clock-sleep.png) | 时钟待机（M7.25）：深色底 + 80 px `HH:MM` + 日期/星期 + 底部唤醒提示；与真机共用 `ui_clock.c` 与 `dsh_pet_font_clock_80` |

![dock](docs/dock.png)

![picture](docs/picture.png)

## 目录与职责

```text
esp32/
  shared/                    ← 固件与模拟器编译同一份（不允许 esp_* 依赖）
    hal/hal.h                ← 唯一平台接口
    ui/ui_app.{h,c}          ← LVGL 初始化、显示/输入驱动注册、tick、手势
    ui/ui_theme.{h,c}        ← 调色板、14 个样式、字体表
    ui/ui_layout.h           ← 320×240 分区常量（气泡/舞台/底栏/Dock）
    ui/ui_bubble.{h,c}       ← 顶部气泡：头像点、尾巴、UTF-8 安全打字机
    ui/ui_stage.{h,c}        ← 中部舞台：圆形状态环 + 宠物占位 + 情绪标签
    ui/ui_bar.{h,c}          ← 底栏：PTT（麦克风图形）+ 时钟 + MENU
    ui/ui_dock.{h,c}         ← 13 项 Dock（5×3）：滑入动画、scrim、点击回调
  pc-sim/                    ← 只在 PC 上编译
    CMakeLists.txt           ← 手工编 LVGL 静态库 + 共享 UI + 本机 HAL
    build.ps1                ← 一键 configure/build（探测 MSYS2/CMake/SDL2）
    lv_conf.h                ← 模拟器 LVGL 配置（16bit 色深、2 个 24 行缓冲）
    src/main.c               ← 演示应用层（相当于固件的 app_main）+ CLI
    src/hal_sdl.c            ← HAL 的 SDL 实现 ← 固件要替换的就是这类文件
    src/sim_display.{h,c}    ← SDL 窗口/纹理/CPU framebuffer/鼠标
    src/img_write.{h,c}      ← 无依赖 PNG/PPM 编码器
    docs/*.png               ← 验收截图（入库）
```

固件阶段需要新写的文件：`esp32/firmware/main/hal/*`（实现全部 `hal_*`）、
`esp32/firmware/main/lv_conf.h`（设备版 LVGL 配置）、`app_main` 组装。
`esp32/shared/**` 一行都不用改。

## 渲染链路（为什么可信）

```text
LVGL 9.3
  ├─ 2 × 320×24 RGB565 partial draw buffer（≈30 KB，贴近真机内存预算）
  └─ flush_cb (ui_app.c)
       └─ hal_display_flush(hal_rect_t, pixels)
            ├─ PC 模拟器: sim_display_blit() → 320×240 framebuffer + SDL texture → 窗口
            └─ ESP-IDF : SPI2 40MHz → ILI9341 设置局部窗口 → 写 RGB565（DMA 后等完成）
输入（同构）：
  SDL 鼠标 → sim_display_pointer → hal_pointer_read ┐
  FT6336G I2C 0x38 → hal_pointer_read ──────────────┴→ LVGL indev → 控件事件
```

注意：**没有使用 LVGL 自带的 SDL 驱动**。LVGL 只负责把局部矩形交给
`hal_display_flush`，模拟器再用自己的窗口/纹理显示；这样模拟器里看到的就是
"面板内容"，和固件走的是同一条 partial-refresh 路径。

## HAL 契约（固件逐项实现）

接口定义见 [`esp32/shared/hal/hal.h`](../shared/hal/hal.h)。

| 函数 | 模拟器行为 | 固件行为 |
| --- | --- | --- |
| `hal_init()` / `hal_shutdown()` | 记录起点、打印日志 | 初始化面板/触摸/背光/时间源 |
| `hal_platform_name()` | `"sdl-sim"` | `"esp32s3"` |
| `hal_display_flush(area, px)` | 贴 CPU framebuffer + 更新纹理 | ILI9341 局部窗口 + SPI2 DMA，**返回前完成** |
| `hal_display_backlight(bool)` | 只打日志 | 背光 GPIO（本板高电平点亮） |
| `hal_ticks_ms()` | `SDL_GetTicks64()` | `esp_timer_get_time()/1000`（上电毫秒） |
| `hal_delay_ms(ms)` | `SDL_Delay` | `vTaskDelay` |
| `hal_time_local(dt)` | 本机时区时间，恒返回 true | SNTP / 桥接下发的本地时间；**没对时返回 false**（UI 显示 `--:--`） |
| `hal_time_unix_ms()` | `timespec_get` | `gettimeofday` 毫秒 |
| `hal_pointer_read(p)` | SDL 鼠标（面板坐标） | FT6336G 单点触摸（注意 XY 交换/翻转） |
| `hal_log(level, tag, fmt, ...)` | 格式化到 stderr | `ESP_LOGI/W/E` |

两个重要语义：

1. **flush 是同步的**：`ui_app.c` 在 `hal_display_flush()` 返回后立刻调用
   `lv_display_flush_ready()`，即认为 LVGL 缓冲可复用。固件若改成异步 SPI DMA，
   必须在 DMA 完成回调里再 `flush_ready`，并相应调整 HAL 契约（hal.h 已留注释）。
2. **指针坐标是面板坐标**：`hal_pointer_read` 的 x/y 始终是 0..319 / 0..239，
   `pressed=false` 时也要给出最后一次位置。

固件侧还需要：设备版 `lv_conf.h`（`LV_OS_FREERTOS`、PSRAM 分配器、定时器周期）、
`app_main → hal_init → ui_app_init → ui_app_set_callbacks → 循环 ui_app_tick()`，
以及 ILI9341/FT6336G 的 ESP-IDF 驱动。内存预算：两个 draw buffer 共
`2 × 320 × 24 × 2 = 30,720 B`；LVGL 堆建议放 PSRAM。

## M0 边界 / 已知占位

- **宠物形象是纯 LVGL 占位**（渐变圆角块 + 眼睛 + 嘴 + 呼吸动画）。baker（task-1）
  产出 `frame-format.md` 定义的 RGB565A8 帧 + manifest 之后，只需替换
  `ui_stage.c` 内部为 `lv_image`/`lv_draw_buf`，对外 API 与布局不变。UI 目前不消费
  manifest，因此**没有合同变更**。
- 所有文案是 ASCII 占位（内置 Montserrat 10/12/14/16）。
- Dock 的 11 个条目对应 dsh-pet 菜单：CHAT/PING/MEME/BALANCE/WEATHER/TODO/WORK/
  SLEEP/ANIM/DISPLAY/SETTINGS，图标用 LVGL 内置符号占位。
- 中文字体替换点：`ui_fonts_override()` 必须在 `ui_app_init()` **之前**调用
  （样式在 init 时绑定 font 指针）；后续用 `lv_font_conv` 或 binfont 提供 CJK 字号。
- 无音频/电池/WS2812/网络：`hal.h` 底部留了扩展注释，M0 不实现。

## 排障

| 现象 | 处理 |
| --- | --- |
| configure 报 LVGL not found | 先跑 `pwsh -File esp32/scripts/fetch-third-party.ps1` |
| configure 报 SDL2 not found | `pacman -S mingw-w64-ucrt-x86_64-SDL2`，或显式 `-DSDL2_DIR=<msys2>/ucrt64/lib/cmake/SDL2` |
| 运行时报缺 `SDL2.dll` | `build.ps1` 会自动拷贝；手动 cmake 构建后请把 `ucrt64\bin\SDL2.dll` 放到 exe 旁 |
| 截图是全黑 | 至少让 LVGL 跑几帧：`--frames 30` 起；默认 90 已足够 |
| 窗口一闪而过 | 用 `--seconds 3` 冒烟；或检查是否没有桌面会话（无头环境请用 `--shot`） |
| 控制台中文/破折号乱码 | 源码 UTF-8；Windows 控制台代码页问题，不影响功能与截图 |

## 验收记录（本次交付）

- `pwsh -File esp32/pc-sim/build.ps1 -Clean`：全量重建 **0 warning 0 error**，
  产物 `dsh_pet_pcsim.exe` 约 1.25 MB（含静态 LVGL）。
- `--shot docs/idle.png` / `--dock ... --shot docs/dock.png`：320×240 PNG，分区/
  比例/颜色正确，无黑屏、无条纹（已用看图工具逐张检查）。
- 窗口模式 `--seconds 3`：窗口正常打开，约 120 次/秒的 tick 循环，日志汇报帧率，
  按时退出且 exit code 0。
- `--demo-swipe`：日志
  `swipe up detected (dy=-48) -> open dock` → `ui.dock open (11 items)`，
  截图确认 Dock 由手势打开（`build/swipe.png`）。
- 错误路径：未知参数 exit 1、缺参数 exit 1、截图路径不可写 exit 1。
