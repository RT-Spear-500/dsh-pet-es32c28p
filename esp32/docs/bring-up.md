# 上板记录（bring-up log）

> 每批上板的操作、现象、结论都记在这里。格式固定，便于日后回查。
> 检查项的意义见 `verify.md` §2。

---

## 环境基线

| 项 | 值 |
|---|---|
| 板子 | 2.8" IPS ESP32-S3（ES3C28P / ES3N28P V1.0） |
| 主控 | ESP32-S3R8，16 MB Flash + 8 MB Octal PSRAM |
| ESP-IDF | v6.1（`D:\SDK\esp\.espressif\v6.1\esp-idf`，EIM 安装） |
| 串口驱动 | CH343/CH340（视板载 USB 芯片而定，`设备管理器 → 端口`里看 COM 号） |
| 供电 | USB Type-C 5V。**未装电池**，所以电量相关项暂缓 |

烧录：

```powershell
. .\esp32\scripts\idf-env.ps1
cd .\esp32\firmware
idf.py -p COM3 flash monitor       # COM 号按实际改
```

> 进下载模式：按住 **KEY2(BOOT)** 再按一下 **KEY1(RESET)** 然后松开。
> 若 `esptool` 报 `Failed to connect`，先确认 COM 号，再试手动进下载模式。

---

## 第 1 批 · 点亮 + 触摸

**状态：✅ 通过（2026-12-05 21:19，实板 ES3C28P）**

> M1 起固件跑的不再是自制的 M0 开机画面，而是 `esp32/shared/ui` ——
> **和 PC 模拟器同一份界面代码**。这一批实测确认：屏幕显示的就是
> `esp32/pc-sim/docs/idle.png` 那张图。

**这一批抓出并修掉的两个真 bug（都是"不实测绝对发现不了"的那类）**

1. **RGB565 字节序没交换**（`hal_display_flush`）：LVGL 像素是小端、ILI9341 要求
   高字节在前。表现极有欺骗性——几何全对、只有颜色错，且抗锯齿边缘最先变脏
   （灰 `0x8410` → `0x1084` 偏蓝）。纯黑/纯白反了还是自己，所以"看起来像有画面"。
   修法：flush 里就地 `p[i] = (p[i]>>8)|(p[i]<<8)`。
2. **触摸方向猜反了 180°**：初值猜 `SWAP_MIRROR_X`，实测应为 `SWAP_MIRROR_Y`。
   表现是"能点出一些东西"（靠试），但点不准。标定数据见 §1.2。

### 1.1 点亮（先看得到，再谈别的）

| 检查项 | 预期 | 实测 | 结论 |
|---|---|---|---|
| 串口出现 `DSH PET 启动（ESP32-S3 / 320x240 横屏）` | 有 | 有 | ✅ |
| `bsp.touch: FT6336G 就绪` | 有 | `addr=0x38 240x320 原始坐标，变换=5` | ✅ |
| `hal: HAL 就绪：esp32s3 320x240，触摸=OK` | 是 | 是 | ✅ |
| `app: 启动完成：LVGL 任务在 Core1，周期 30ms` | 有 | 有 | ✅ |
| PSRAM 认出 8MB + 80MHz | 是 | `Found 8MB PSRAM device` / `Speed: 80MHz` | ✅ |
| 屏幕出现深色背景 + 顶部气泡 + 中间状态环 | 有 | 有 | ✅ |
| 底栏可见：圆形麦克风按钮 + 时钟 + MENU | 有 | 有 | ✅ |
| 时钟显示 `--:--`（未校时）而不是 1970 | 是 | 是 | ✅ |
| 颜色正常（深色底，不是白底/负片） | 正常 | 修字节序后正常（深蓝底 + 青色） | ✅ |
| 方向横屏正立（气泡在上、底栏在下） | 是 | 是（MADCTL 0x28 与 BGR 位均正确） | ✅ |
| 心跳日志每 30s 一条 | 是 | `tick=1000`@31.4s、`tick=2000`@61.4s，**零漂移** | ✅ |
| 内部 RAM 余量 | >250K | ≈313 KB；PSRAM 余 ≈8.0 MB | ✅ |

### 1.2 触摸方向标定（**必做，且只能上板做**）

触摸面板和 LCD 是两块玻璃，FT6336G 报的是**触摸自己**的坐标（原始竖屏 240×320），
而屏按 320×240 横屏用。该用哪种旋转/镜像只能实测。

**操作**：按住 BOOT 键（KEY2 / GPIO0）再上电/复位 → 触摸诊断模式
（串口打印候选映射 **+ 屏幕显示触摸光标**，圆圈跟手走并显示映射后坐标）。

实测三点（2026-12-05）：

| 物理位置 | raw | `SWAP_MIRROR_Y` 给出 | 应为 | 误差 |
|---|---|---|---|---|
| 左上角 | `(237,0)` | `(0,2)` | `(0,0)` | 2 px |
| 右下角 | `(4,319)` | `(319,235)` | `(319,239)` | 4 px |
| 宠物圆心 | `(108,159)` | `(159,131)` | `(160,133)` | 2 px |
| 宠物圆心（重按） | `(91,162)` | `(162,148)` | `(160,133)` | 15 px |

**结论**：8 种候选里只有 `SWAP_MIRROR_Y`（编号 6）让两个角同时落位，其余都差一整条边。
已把 `BSP_TOUCH_DEFAULT_TRANSFORM` 固化为该值。最后两行是同一位置的两次按压，
差 15px —— 说明**映射已正确，残余误差来自手指落点与这块廉价电容屏的线性度**，
不是标定问题。用仿射反解验证：x 轴解得 `sx = raw_y`（a=0,b=1），无任何缩放误差。

| 检查项 | 预期 | 实测（记下编号） | 结论 |
|---|---|---|---|
| 左上角按下时，**有某一行**给出接近 `(0,0)` | 有 | 第 6 行给出 `(0,2)` | ✅ |
| 该行在右下角给出接近 `(319,239)` | 是 | `(319,235)` | ✅ |
| 中间按下时坐标大致在屏幕中部 | 是 | `(159,131)` vs 圆心 `(160,133)` | ✅ |

**若换屏/改 MADCTL，必须重做本节。** 改完只需改 `bsp_touch.h` 里
`BSP_TOUCH_DEFAULT_TRANSFORM` 一个常量，不要动引脚表。

### 1.3 触摸交互（方向对了之后再看）

实测（2026-12-05）全部通过，日志证据：`[menu] open (11 items)`、
`[dock] 第 0 项被点击`、`[ptt] 按下/松开`、`[pet] 点到宠物本体`。

| 检查项 | 预期 | 实测 | 结论 |
|---|---|---|---|
| 点底部圆形按钮 | 按钮高亮 + PTT 回调 | `[ptt] 按下/松开` 各 3 次 | ✅ |
| 点 MENU 按钮 | Dock 从底部滑出，11 项 | `open (11 items)` | ✅ |
| 点 Dock 某一项 | 串口打印 `[dock] 第 N 项被点击` | `第 0 项`（点最上一项，索引 0） | ✅ |
| 点宠物本体 | 串口打印 `[pet] 点到宠物本体` | 多次命中 | ✅ |
| 在 Dock 上往下滑 | Dock 收起 | 出现过 `close` | ✅ |
| 在屏幕底部往上滑 | Dock 打开 | 未单独验证（MENU 已覆盖主要路径） | ⬜ |
| 点宠物后有无画面反馈 | M1 无（只有回调） | 无——**符合预期**，M2/M3 接动画 | ✅ |

> ⚠️ **已知手感问题**：这块 2.8" 电容屏的触摸线性度一般，同一位置重按会漂
> 10–15px（见 §1.2 最后两行）。小控件（Dock 条目 66×38）需要点得比较准。
> 后续对策：把命中区域做成比视觉区域大一圈（LVGL `ext_click_area`），
> 而不是去修面板。

**若出问题，先查这五处**

1. **白底黑字/负片** → `bsp_display.c` 的 `BSP_LCD_INVERT_COLOR` 从 1 改 0。
2. **颜色错乱（几何对、颜色不对、边缘脏）** → 十有八九是 RGB565 **字节序**没交换。
   必须 `p[i] = (p[i]>>8)|(p[i]<<8)`（小端缓冲 → ILI9341 要大端）。纯黑/纯白
   反了还是自己，所以这个 bug 会伪装成"看起来有画面，只是颜色怪"。
3. **方向不对** → 初始化表 `{0x36, {0x28}}`，横屏档位候选 `0x28 / 0xE8 / 0x48 / 0x88`；
   注意改 MADCTL 后**触摸变换也要跟着改**（见 1.2）。
4. **整屏花屏/斜切** → 检查 SPI 频率（先降到 30 MHz）、`max_transfer_sz` 是否够一整屏、
   以及 `esp_lcd_panel_io_tx_param` 是否被误用成"命令和参数分两次发"。
5. **屏正常但完全点不动** → 串口里应当已经有 `读不到 FT6336G（I2C 地址 0x38…）` 的明确报错；
   若没有，说明 I2C 通了但坐标不对 → 回到 1.2 标定。
6. **触摸点下去但坐标乱跳/贴边** → `bsp_touch.c` 里 `raw_x/raw_y` 的位掩码：
   FT6336G 是 `((XH & 0x0F) << 8) | XL`，别把事件位（高 2 位）或触点 ID（YH 高 4 位）算进去。

---

## 第 2 批 · 灯 + 音频

**状态：⬜ 未执行**

| 检查项 | 预期 | 实测 |
|---|---|---|
| WS2812 能亮，颜色顺序正确（GRB） | 是 | |
| `AUDIO_EN` 低电平时功放工作 | 是 | |
| I2C 上 0x18(ES8311) 有回应 | 是 | |
| 喇叭出声、无明显底噪 | 是 | |
| 麦克风能录到声音 | 是 | |

---

## 第 3 批 · WiFi + 连接（M2）

**状态：🟢 连接链路 ✅ + 帧解码显示 ✅（M2 + M3 全部通过）**

| 检查项 | 预期 | 实测 |
|---|---|---|
| 连上 WLAN（2.4GHz，SSID `RMi-1600`，802.11ax 路由器 WPA2/WPA3 过渡模式） | 能连 | ✅ 可连（长时间静置后会掉，见 §4.4） |
| RSSI | > -65 dBm | ✅ **-24 ~ -40 dBm**（同一房间） |
| 拿到 IP | 是 | ✅ `10.217.235.153` |
| 与 bridge 建 WS（带 token 鉴权） | 是 | ✅ token 通过，bridge 未回 401 |
| `hello` 被 bridge 接受 | 是 | ✅ 收到 `welcome srv=0.1.0 maxfps=15` |
| `welcome.state` 冷启动快照解析 | 是 | ✅ `pet=Claude anim=待机呼吸休闲 work=0 sleep=0 net.ok=1` |
| 重连稳定性（> 30 s） | 不重连 | 🟡 网络好时 `reconnect=0`；WiFi 掉线会重连（见 §4.4） |
| 动画帧流入 | 持续 | ✅ **5.0 KB/帧**（100 宽），15 fps 下行 ≈ 76 KB/s |
| **JPEG 解码** | 无错误 | ✅ `ok=387 drop=143 err=0`，**21 ms/帧（彩 12 + 罩 8）** |
| **帧显示（宠物真身）** | 屏幕上是宠物 | ✅ 100×112 上屏，位置居中 |
| **解码正确性**（主机侧对照） | 覆盖率/中心色吻合 | ✅ 覆盖 57% vs 参考 57%；中心色 `0xEEFA` vs 参考 `0xEEFA` |
| 中文上屏 | 无方框 | ✅ 自建字库，串口零 `glyph not found` |

原因见下一节的实测结论；M2 当初"帧在流但还没显示"的那部分已在 M3 补完。

### 3.1 踩坑一：WebSocket **文本帧必须用 TEXT opcode**（最隐蔽的一个）

现象极具误导性：

```
板子：连接 bridge → 已发 hello
bridge：hello_timeout/连接后 2 秒内没有 hello → 对端 close 握手
```

握手成功、token 通过、`hello` 显示"已发送"、甚至 `esp_transport_write()` 返回的
字节数与长度完全一致 —— 但 bridge 就是收不到。

根因在 IDF 的 `tcp_transport/transport_ws.c`：

```c
static int ws_write(esp_transport_handle_t t, const char *b, int len, int timeout_ms) {
    if (len == 0) { ... PING ... }
    return _ws_write(t, WS_OPCODE_BINARY | WS_FIN, WS_MASK, b, len, timeout_ms);
}
```

`esp_transport_write()` 在 WS 层**固定按 BINARY 帧发送**，不管内容是 JSON。
而 bridge 侧（Node `ws`）只把**文本帧**当协议消息解析，二进制帧走的是另一条路
（帧数据），于是 JSON 被当成帧负载丢掉，bridge 自然认为没收到 hello。

正确做法是用 `esp_transport_ws_send_raw()` 显式指定 opcode：

```c
esp_transport_ws_send_raw(ws, WS_TRANSPORT_OPCODES_TEXT | WS_TRANSPORT_OPCODES_FIN,
                          json, len, 1000);
```

⚠️ 两个细节：
1. `send_raw()` **不会自动补 FIN 位**，必须自己 `| WS_TRANSPORT_OPCODES_FIN`；
2. 它不会替你加掩码 —— 但 `_ws_write` 内部固定传 `WS_MASK`，客户端方向是对的。

**教训**：`esp_transport_write()` 是为"发送二进制数据"设计的；只要协议里有文本帧
语义（本项目的统一信封就是这么定的），就必须走 `send_raw`。

### 3.2 踩坑二：LVGL 自带的 "CJK 字体" 是**假的中文字库**

`lv_conf.h` 里有四个看着很诱人的选项：

```
LV_FONT_SIMSUN_16_CJK               /**< 1000 most common CJK radicals */
LV_FONT_SOURCE_HAN_SANS_SC_16_CJK   /**< 1338 most common CJK radicals */
```

打开后 app 体积涨了 1 MB，中文**依然是方框**。实测查 `cmap`：

| 字 | 码点 | 在 LVGL "CJK 字库"里？ |
|---|---|---|
| 中 | U+4E2D | ❌ |
| 文 | U+6587 | ❌ |
| 连 | U+8FDE | ❌ |
| 已 | U+5DF2 | ❌ |

注释里的 **"radicals"（部首/偏旁）** 是字面意思：这些字库只有 1000–1338 个
**部首字形**，不是常用汉字。所以必须自己切字库：

- 源字体：`C:\Windows\Fonts\simhei.ttf`（单文件 TTF，黑体无衬线，小字号清晰）
- 字符集：GB2312 **一级汉字 3755** + ASCII + 全角标点 = 3873 字
- 工具：`lv_font_conv` 1.5.2（`esp32/tools/fontgen/`，可复现）
- 产物：`shared/ui/fonts/dsh_pet_font_{16,14}.c`（固件与模拟器共用同一份）
- 体积：16px ≈ 530 KB + 14px ≈ 400 KB，**常驻 flash 只读，不占 RAM**
- 缺字行为：显示方框，不崩；补字只需改 `tools/fontgen/charset.txt` 重新生成

> ⚠️ `lv_font_conv 1.5.2` 没有 `--symbols-file` / `--lv-font-name`；C 变量名由
> **输出文件名**决定。而且字符集有 3873 个汉字，通过 `lv_font_conv.cmd` 垫片调用
> 会走 `cmd.exe` 撞上命令行长度限制，必须 `node node_modules/lv_font_conv/lv_font_conv.js`
> 直调。

### 3.3 踩坑三：Windows 上 `argv` 是 GBK 的（差点冤枉字库）

用 PC 模拟器做视觉验证时：

```
.\dsh_pet_pcsim.exe --bubble "中文测试" --shot docs\x.png
```

屏幕上出现方框，串口刷：

```
lv_draw_letter: glyph dsc. not found for U+132 / U+FF / U+270
```

`U+0132`、`U+00FF`、`U+0270` **根本不是汉字** —— 这是 GBK 字节被当成 UTF-8 解码
的典型产物。Windows 上 `main(int argc, char**)` 拿到的参数是**系统 ANSI 代码页**
（中文 Windows = GBK），不是 UTF-8。

一度因此误判"字库坏了"，而 `--font-check` 显示 9 个探针全命中。修法：用
`GetCommandLineW()` + `CommandLineToArgvW()` 取 UTF-16 原始命令行再转 UTF-8
（`pc-sim/src/main.c` 的 `utf8_argv()`）。

**固件不受影响**：设备侧文本来自 WebSocket JSON（UTF-8），不经过 argv。

### 3.4 顺带的收获：符号撞车与诊断工具

- **`hal_init` 与 esp_wifi 的 PHY 库撞名**：加 WiFi 后链接直接失败
  （`libpp.a(hal_mac.o): multiple definition of 'hal_init'`）。`esp_wifi` 的 PHY/
  BLE 都是预编译库，内部符号看不见也改不了 → 整个 HAL 接口统一加 `dsh_` 前缀
  （161 处替换，理由写在 `shared/hal/hal.h` 头部，别改回去）。
- **`scan/dsh_pet_pcsim.exe --font-check`**：中文字库自检。直接查 `cmap`，
  打印 `box_w/box_h/adv_w`，并核对 `ui_fonts.body` 是否真指向中文字库。
  比"截图看有没有方框"快得多，也不受上面那个 argv 编码问题干扰。


---

## 第 4 批 · 帧解码 + 显示（M3）

**状态：🟢 通过（真机上能看到宠物动画，解码 21 ms/帧）**

链路：`bridge` 推 JPEG 帧 → `net_link` 整帧累积到 PSRAM → `frame_decode` 用 **ROM tjpgd**
解成 RGB565A8 → LVGL `lv_image` 贴到舞台上（`ui_stage_set_pet_frame`）。

| 检查项 | 预期 | 实测 |
|---|---|---|
| 整帧重组（WS 分片跨多次 read） | 不丢不错 | ✅ 单帧 5 KB 分 2~3 次读完，`kind/seq/w/h/两段长度` 全对 |
| 彩色 JPEG 解码 | 无错 | ✅ 100×112 RGB565 |
| 遮罩 JPEG 解码 | 无错 | ✅ 100×112 A8（取 R 通道） |
| 单帧总耗时（15 fps 预算 66 ms） | < 66 ms | ✅ **21 ms**（彩 12 / 罩 8） |
| 解码正确性 | 与主机参考一致 | ✅ 覆盖率 57%（参考 57%）；中心色 `0xEEFA`（参考 `0xEEFA`） |
| 丢帧策略 | 只掉不积压 | ✅ `drop` 计时序过期，`err=0`；LVGL 每 tick 取最新帧 |
| 上屏 | 宠物真身可见 | ✅ 居中，阴影/光环/气泡层不受影响 |

**为什么"帧在流但没显示"曾经存在**：M2 只做到连接 + 协议会话 + 状态同步，二进制帧只统计
长度；M3 才补上解码与贴图。反过来说，M2 的统计（15,000 B/帧、15 fps）正是 M3 的输入依据。

### 4.1 踩坑一：ROM tjpgd **不支持单分量灰度 JPEG**

最具欺骗性的一个坑：彩色帧解得动，遮罩全挂，日志是

```
frame: jd_prepare 失败: 8（数据格式错误）长度=3684 开头=FF D8 FF E0 00 10 4A 46
```

- `8` = `JDR_FMT3`（Not supported JPEG standard）；
- 开头 `FF D8 FF E0` 是**合法 JPEG**，主机上 Pillow/ffmpeg 都能正常解 —— 所以"码流有问题"
  这个方向完全错了，是**解码器不支持**：ESP32-S3 的 ROM tjpgd 只接受 3 分量 baseline。
- 定位手段：在失败处回显前 8 字节 + 长度。长度 ≈3.7 KB（遮罩尺寸）而彩色 11 KB，
  一眼就能看出"挂的是遮罩"，再结合帧头解析确认偏移无误。

**解决**：遮罩改成 3 分量 `yuvj420p`（R=G=B=alpha，色度恒 128），固件取 R 通道当 A8。
主机的 PIL 能解灰度反而掩盖了问题 —— **判断"码流是否合法"不能只看 PC 解码器**。

### 4.2 踩坑二：解 200 宽再降采样，一半算力丢垃圾桶

第一版能显示但只有 **3 fps**：单帧 80 ms（彩 46 / 罩 33）> 15 fps 的 66 ms 预算，
bridge 的自适应 fps 自动降档。根因是"烘 200 宽、固件用 tjpgd 1/2 降采样显示成 100 宽" ——
Huffman 解码和 IDCT 都是按 200 宽做的，一半以上的结果直接被丢掉。

**解决**：把契约改成**烘焙产物 = 屏幕像素尺寸**（100 宽），于是

- 解码 80 → **21 ms**；单帧数据 14.2 → **5.0 KB**；hot 总量 48.58 → **17.67 MiB**；
- 迁移工具 `bake/tools/rescale-to-display.mjs`（同比缩放 + 改写 manifest，幂等）。
- 顺带把 `bake.mjs` 的 `DEFAULT_WIDTH` 改成 100，避免下次烘焙又回到 200。

### 4.3 踩坑三：`lv_image_dsc_t` 的生命周期 —— 栈上的描述符会变野指针

第一版把描述符放在 `lvgl_task` 的栈上再 `lv_image_set_src()`。LVGL **只保存指针**，
函数一返回栈就被复用，于是每帧重绘都在解引用垃圾内存：

```
lv_bin_decoder_info: Image color format is unknown
lv_draw_image: Couldn't get info about the image
```

屏幕上是空白（或偶尔花屏），而解码日志一切正常 —— 很容易误判成"格式填错了"。

**解决**：`frame_decode_take()` 直接返回**解码器槽里常驻的描述符指针**（双缓冲，
解码器永远不写正在显示的那个槽），UI 只保存这个指针。这条写进 `frame_decode.h` 的注释了。

### 4.4 WiFi 认证间歇失败（reason=2）：先怀疑供电/AP，别急着怪密码

现象：有时连得上，有时卡在 `auth -> init` 循环、`reason=2`（AUTH_EXPIRE），
而**扫描一切正常**（RSSI -32 ~ -40 dBm，AP 认证模式 `WPA2/WPA3 过渡(7)`）。

排查过程里踩了两条弯路，都值得记下来：

1. `netsh wlan show networks` 显示该 SSID 是 **WPA3-Personal**，于是把阈值改成
   `WPA2_WPA3_PSK` 并开 SAE —— 结果更糟（间歇失败）。真相是 **AP 是过渡模式**，PC 只是
   协商到了 WPA3；板子自己的扫描结果（`authmode=7`）才是准的。教训：**判断 AP 模式要用
   设备的扫描结果，不要用 PC 的协商结果**。
2. 降发射功率后曾"一次就连上"，容易误判成"功率过高导致 PA 失真"；但后来又失败，
   说明不是它。

最后固件里留下的是两件**确实有用**的东西：

- **配网自诊断**：连续失败 3 次后自动扫描目标 SSID 并打印 `authmode/信道/RSSI`
  （`wifi_diag_scan()`）。扫一次就能排除"SSID 拼错/AP 没开/模式不匹配"，比抓空口报文快。
- **指数退避**（3→6→12→24→48 s，连上归零）：固定 3 s 重连会形成重连风暴，便宜 AP 会限流，
  表现同样是 `auth expire`。
- 另设 `esp_wifi_set_max_tx_power(32)`（8 dBm）+ `WIFI_PS_NONE`（**必须在
  `esp_wifi_connect()` 之前**，首次关联就发生在 `STA_START` 事件里）。桌面 1 m 距离绰绰有余，
  同时降低对 USB 供电的要求。

**结论**：目前可连但长时间静置会掉（掉线后靠退避重连恢复）。已确认与板子固件无关的因素
需要硬件侧配合排查（USB 供电/分线器、路由器 2.4G 的 WPA3 与 11ax 设置），见 `README` 的
"待硬件确认"一条。


---

## 第 5 批 · 手感（主观）

**状态：⬜ 未执行**

---

## 第 6 批 · 电池

**状态：⏸ 阻塞 —— 用户尚未购买电池**

需要的东西：单节 3.7V 锂聚合物、**带保护板**、2 脚带线（接头形态以上板实测为准，可能要改焊盘）；
容量按外壳空间选 500–1000 mAh。板上已有 TP4054 充电（≈300 mA）与 `BAT_ADC` 分压检测。
