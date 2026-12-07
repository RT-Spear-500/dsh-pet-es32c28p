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

### 4.4 推流只有 5~7 fps 的真相：WiFi 省电模式 + 发射功率上限

**症状**：宠物能动，但明显一顿一顿（bridge 日志 `动画推流播完 frames=241 dropped=223`，
约 7 fps）。而板子这边一切正常：`组装=9~12 ms`、`ack 写 2 ms`、`解码 26 ms` ——
按 15 fps 的 66 ms 预算绰绰有余。**看起来像板子算力不够，其实不是。**

排查三步，每一步都排除了一个常见误判：

1. **不是 bridge 的锅**：给探针加 `--ack`（像真设备一样逐帧回 ack）再点播，同样的
   泵能跑 **13 fps / 77 KB/s**。所以泵和磁盘读取都没问题。
2. **不是解码的锅**：串口数据已经证明解码 26 ms，且 `drop=0`（没有因来不及被覆盖的帧）。
3. **不是"服务端慢"**：bridge 侧埋点量 `帧 ack 往返`，得到 **84~150 ms**；而同一时刻
   `ping` 板子只要 **4~8 ms**。小包快、大包慢 → 问题在链路吞吐，不在任何一端的上层逻辑。

**根因一：默认 WiFi 省电模式（`WIFI_PS_MIN_MODEM`）**。
站点每个 beacon 周期（~100 ms）才醒一次看有没有缓存的下行帧，于是 ping RTT 直接变成
17~247 ms（实测均值 105 ms；对照网关只有 2~13 ms）。修法是 `esp_wifi_set_ps(WIFI_PS_NONE)`，
**必须在 `esp_wifi_connect()` 之前**设置（首次关联就在 `STA_START` 事件里发起）。
修完 ping 立刻回到 **4~8 ms**。
> 更阴的一点：这个设置我曾经写过一版，但脚本替换静默失败没落盘，于是"看起来改了却没效果"，
> 白绕了一圈。现在启动日志会**回读** `esp_wifi_get_ps()` 并打印，心跳里也带 `ps=N`。

**根因二：发射功率被硬件卡在 8.5 dBm**。
关掉省电后 ack 往返仍有 53~217 ms（6 KB 一帧 ≈ 500 kbps），与 ping 的 5 ms 反差极大
—— 小包对 ACK/速率不敏感，大包才暴露链路质量。逐个试功率：

| 设置 | 结果 |
|---|---|
| 21 dBm（84） | ❌ 拿不到 IP（`net=wifi ip=-`，始终不 GOT_IP） |
| 13 dBm（52） | ❌ 同样拿不到 IP |
| 8.5 dBm（34，默认值） | ✅ 稳定可连，但 6 KB 帧 ~100 ms → 推流 ~7 fps |

所以这块板子在这套供电下**关联上限就在 8.5 dBm 附近**（板子挂在 USB 分线器后面，
满功率发射时轨压降 → PA 输出失真 → AP 收不到认证帧）。这也解释了先前"WiFi 认证间歇
失败（reason=2）"的反复：不是密码、不是 WPA3、也不全是重连风暴，**是发射功率贴着上限**。
固件把功率做成可调宏 `DSH_WIFI_MAX_TX_DBM4`（默认 34），换独立供电的 USB 口后可以直接往
上调，再对比 bridge 日志的「帧 ack 往返」。

**这条不是靠改固件能绕过的**，所以架构上早有对策：**热点动画走本地播放**（M3.5，
烘焙产物 17.67 MiB 已装得下 3~5 个动画到内置分区），推流只服务长尾动画。
7 fps 的推流对长尾足够用，热点必须靠本地。

顺带留下的联网侧资产（都有实测价值）：

- **配网自诊断**：连续失败 3 次后自动扫描目标 SSID 并打印 `authmode/信道/RSSI`
  （`wifi_diag_scan()`）。扫一次就能排除"SSID 拼错/AP 没开/模式不匹配"。
- **指数退避**（3→6→12→24→48 s，连上归零）：固定 3 s 重连会形成重连风暴，
  便宜 AP 会限流，表现同样是 `auth expire`。
- **判断 AP 认证模式要用设备自己的扫描结果**，不要用 PC 的 `netsh` 协商结果：
  PC 显示 WPA3-Personal，板子扫出来其实是 `WPA2/WPA3 过渡(7)`，按 WPA3-only 去调阈值
  只会让情况更糟。

### 4.5 重启 bridge 后画面定格：seq 水位没跨会话重置

**症状**：bridge 重启（或板子重连到新会话）后，`rx_frames` 一直在涨、`net: 动画帧 #N`
日志正常打，但 `解码：ok=` **一动不动**，`drop=` 飞涨（实测 ok 卡在 387、drop 涨到 2294），
屏幕定格在最后一帧。网络看起来完全正常，极难怀疑到解码器。

**原因**：解码器用 `seq` 单调递增来判断"过期帧"（UI 已显示更新的，就丢掉别再浪费 CPU）。
但 bridge 重启后 `seq` **从 1 重新计数**，而板子还记着上一会话的 `last_seq=5423`，
于是每一帧都满足 `seq <= last_seq`，全被判成过期帧丢掉。

**解决**：两层防护
1. `frame_decode_reset()`：在收到 `welcome`（新协议会话建立）时清空 seq 水位；
2. 解码端兜底：`seq` 比当前水位**回退超过 128** 时视为对端换了会话，自动重置
   （正常推流只单调增，128 的余量足够区分"正常乱序"和"换会话"）。

教训：**所有"跨连接/跨进程"的序号、水位、游标，都必须显式定义新会话时的语义**。
这类 bug 的伪装性极强——传输层、解码器单独看都"正常工作"，只有把两边的状态放在一起才对得上。


---

## 第 5 批 · 本地播放与压缩（M3.5）

**状态：✅ 已完成并实测（2026-12-06）**

目标：热点动画不再受 WiFi 链路限制。结论先行 —— **7 fps → 23.2 fps**，且断网/开机都能播。

| 验收项 | 实测 |
|---|---|
| 本地播放帧率 | **23.2 fps**（目标 24，241 帧循环动画，"待机呼吸休闲"） |
| 单帧耗时 | **16~17 ms**（彩色 10 + 遮罩 5；对比推流时 26 ms） |
| 资源包体积 | **10.80 MiB / 15 个动画 / 3591 帧**（12 MB 分区，占 90%） |
| 网络依赖 | 播放期间**零下行流量**，bridge 日志只有 `动画走本地` |
| 解码正确性 | 遮罩覆盖 54~56%，与主机参考 57% 一致（半分辨率遮罩放大后） |
| 亮度/画面 | 开机 1.7 s 即开始播待机动画，不等网络 |

### 5.1 压缩：先砍遮罩分辨率，再谈 JPEG 质量

完整曲线与格式见 `docs/assets-pack.md`。两个反直觉的实测结论：

1. **降 alpha 遮罩分辨率比降任何 JPEG 质量都划算**：遮罩存半分辨率（100×112 → 50×56），
   体积直接降到约 1/4，而 alpha 是软边 + 大面积透明，2× 双线性放大在 2.8" 屏上几乎无感。
   相比之下彩色从 q85 降到 q75 只省 14%。
2. **彩色质量到 q65 才明显掉体积**（59%），q75 只有 86% —— 所以要么留在 q75+，
   要么干脆 q65 换来 40%。最终选 q70：PSNR ≈ 35 dB，体积 72%。

顺带拿到一个"免费"提升：**单帧解码从 26 ms 降到 16 ms**（数据量小了，遮罩也小了），
这让 24 fps（41.6 ms/帧）有了 2.5 倍的余量。

### 5.2 架构：一条渲染路径，两个数据源

`frame_decode.c` 里抽出 `render_pair()`：网络推流与本地播放**共用同一条解码/上屏路径**，
区别只在数据来自 PSRAM 负载缓冲还是 flash 资源包。好处是永远不会出现"本地播的和推流的
看起来不一样"这种难查的问题，而且本地播放直接复用了 `frame_decode_take()` 的双缓冲槽
与 LVGL 描述符生命周期管理。

分区与资源包都是**裸分区 + 自定义格式**（不是 LittleFS）：资源只读、构建期生成，
顺序读 + 帧表偏移即可，省掉文件系统的簇浪费和挂载代码。写入 11.3 MB 实测 56 s（带校验）。

### 5.3 坑一：手机热点会把设备 MAC「拉黑」

擦片重烧后 WiFi 突然连不上：扫描一切正常（RSSI −23、`authmode=WPA2/WPA3 过渡(7)`），
但每次都是 `auth -> init (0x200)`（reason=2 AUTH_EXPIRE）。排查过程：

- 换 13/21 dBm 发射功率 → 无效（不是功率问题）；
- 换一个 STA MAC → **立刻连上**。

所以不是板子射频坏，是**手机热点把反复认证失败的 MAC 临时拉黑了**。这类热点
（`RMi-1600` 是 Redmi 热点）在家用场景很常见。固件对策（都已落地，都在 `net_link.c`）：

1. **认证类失败（reason 2/15/205）自动降发射功率**（当前值 → 13 → 8.5 dBm）；
2. 连续失败 4 次**自动轮换 STA MAC**：生成"本地管理地址"（第一字节置 `0x02`、后 3 字节随机），
   写进 NVS，之后一直用它；再失败再换。这样设备在 AP 侧永远是"新设备"。
   隐私角度这也正是手机/笔记本的默认做法。
3. 扫描诊断（第 3 次失败触发）+ 指数退避，避免"重连风暴"把 AP 的限流触发出来。

> 知识盲点记录：一开始怀疑 `phy_init` 分区被擦空，但 `CONFIG_ESP_PHY_INIT_DATA_IN_PARTITION`
> 未开（PHY 初始化数据编在 app 里），分区为空是**正常**的 —— 读分区确认一下就排除了。

### 5.4 坑二：改分区表必须全片擦除

分区表从"app 4MB ×2 + assets 4MB + storage 3.9MB"改成"app 3MB + assets 12MB + storage 832KB
+ coredump 64KB"后，只做 `idf.py flash` 是不行的：**偏移变了，旧数据全部错位**，症状是
设备静默不启动（连 bootloader 日志都出不来，但烧写过程一切正常）。
正确做法：`idf.py -p COM3 erase-flash flash`，再 `scripts/flash-assets.ps1` 烧资源包。

### 5.5 坑三：抓串口日志的两个假象

- **心跳每 1000 tick（≈30 s）才打一次**：抓 15 s 没有心跳是正常的，别误判死机；
- **不主动复位则一切静默**：`serial-capture.ps1` 只被动读；设备处于稳态时确实没有新日志。
  用 CDC 的 RTS(→EN) 拉低再放开可以强制硬复位，从而拿到完整启动日志。
  另外日志是 UTF-8，用 `Get-Content` 直读中文会变 `????`，要按 UTF-8 解码。

---

### 5.6 已知问题（下一批处理）

- **bridge 侧约每 15 s 判一次"设备心跳超时"**：设备侧心跳显示 `net=ready`、`rx` 持续增长
  （说明 bridge→设备方向正常），`reconnect=0`（设备认为自己没重连），但 bridge 那边
  15 s 收不到上行即断开重连。目前影响有限：本地播放不依赖链路，长尾推流会因此被打断。
  下批先量"设备是否真的发了 ping / 是否卡在写"（在 ws 循环里埋点：每次 ping 的
  返回值与耗时、以及 `esp_transport_write` 的失败计数）。
- **本地播放目前只覆盖 15 个热点动画**：更长尾的动画仍走推流（~7 fps）。
  后续可用 `storage` 分区做"设备端按需下载缓存"，或把热点集扩大到 20~25 个
  （q65 + 遮罩 1/3 分辨率还能再省 ~30%）。

---## 第 6 批 · 手感（主观）

**状态：⬜ 未执行**

---

---

## 第 6 批 · 手感 + 音效 + TF 卡（M4 提前）

**状态：✅ 已上板验证（2026-12-06）**

插卡后把「本地播放」升级成**全量、更高清、有声音**，同时修掉用户肉眼看到的
「播放动画时角色随机偏移 / 缩小」。

| 检查项 | 预期 | 实测 |
|---|---|---|
| TF 卡挂载（SDMMC 4-bit） | 能挂上 | ✅ `TF 卡已挂载：SD 58.2 GB（4-bit 20MHz，扇区 512 B）` |
| 从卡读资源包 | 115 个动画 | ✅ `115 个动画 / 149.06 MiB（TF 卡 /sdcard/assets.pack）` |
| 角色大小/位置一致 | 切动画不跳、不缩 | ✅ 统一缩放 + v3 锚点（§6.1） |
| 帧率 | 24 fps | ✅ **24.0~24.1 fps**，单帧 23~25 ms（§6.4） |
| 触摸音效（按下/松手分开） | 两段小黄鸭 | ✅ `音频就绪：16000 Hz / 立体声 / 音量 70`，音效从卡读 |
| 全量本地化 | bridge 不再推流 | ✅ `localAnims:115`，每次都是「动画走本地」 |
| 心跳稳定 | 无 15 s 超时 churn | ✅ ping 5 s / pong ~100 ms，`reconnect=0`（§6.6） |

### 6.1 「角色忽大忽小 / 随机偏移」的根因：烘焙把角色缩成 0.22~0.63 倍

用户描述是「播放动画的时候角色会随机偏移原先位置或者缩小」。看代码会怀疑 LVGL 的
`lv_image_set_scale` 或位置计算，实际根因在**烘焙端**：

- 旧做法是「所有动画统一缩放到固定宽度 140」；
- 但各动画源裁切框宽度差 **2.85 倍**（`222 px` 的清点归档 ↔ `632 px` 的蝴蝶蜜蜂环绕）；
- 于是**角色本身**被缩成 0.22~0.63 倍：宽特效动画里的角色只有窄动画一半大小；
- 画布高度还从 74 变到 187，配合底部对齐 → 看起来"跳一下"。

> 教训：**"所有动画同宽"不等于"角色同大"**。裁切框跟着特效走，固定宽度
> 等于让特效决定角色大小。

修法两层：

1. **统一缩放系数** `--k`：所有动画乘同一比例（SD 0.42 / flash 0.40），角色在源坐标系
   里大小天然一致；画布宽高随内容变化（宽特效画布更宽，角色不变形）。
2. **资源包 v3 锚点**：每动画存 `anchor_x/anchor_y` = 源画布参考点（水平中心、底边）
   落在本动画画布中的像素位置；固件把该点钉在屏幕固定位置（`PET_GROUND_X/Y`），
   于是所有动画站同一处。

体积反而更小（宽动画不再保留大片空白）：

| 集合 | 旧（固定宽） | 新（统一 k） |
|---|---|---|
| SD 115 个 | 184 MiB（140 宽） | **149.06 MiB**（k=0.42，角色约 104 px 宽） |
| flash 15 个 | 10.80 MiB（100 宽） | 10.80 MiB（k=0.40，保留旧宽做兜底） |

### 6.2 TF 卡：4-bit 20 MHz 能稳，不必照厂商 demo 用 1-bit

厂商 Arduino demo 是 `SD_MMC.setPins(4 根数据线)` + `SD_MMC.begin("/sdcard", true)`
（第二参数 `mode1bit=true`），容易让人以为只能用 1-bit。实测 **4-bit / 20 MHz 直接
挂载成功**（一次就过）：24 fps × ~7 KB/帧 = 168 KB/s，远低于总线带宽。

刻意的选择：

- `format_if_mount_failed = false`：**绝不自动格式化**。卡上放的是动画数据，比"能挂上"
  重要得多；挂不上就回退 flash，只打一条 INFO。
- 20 MHz 而非 40 MHz：这 6 个引脚不是 IO_MUX 默认 SD 脚，走 GPIO matrix，40 MHz 余量不够。
- **断电插拔**：运行中热插拔 SD 有损坏风险，文档已提示用户。

### 6.3 音效：ES8311 只做 DAC，音效卡上优先 / 内嵌兜底

- I2S0 主模式 16 kHz / 立体声 / 16 bit，MCLK = 256 × fs；ES8311 从模式只开 DAC；
- `AUDIO_EN`(GPIO1) 低有效，交给 `esp_codec_dev` 的 `pa_pin` + `pa_reverted` 管；
- **空闲静音**：不开声时 `set_out_mute(true)`，否则功放底噪一直"沙沙"；
- **按下/松手分开**：从插件 `click-duck.wav` 派生 `press.wav`（0~190 ms，起音"嘎"）与
  `release.wav`（130~345 ms，收尾），两个听觉事件分开比单声"啪"更有手感；
- 音效优先读 `/sdcard/sound/*.wav`，没卡用**内嵌兜底**（`audio/duck_sound.h`，由
  `bake/tools/gen-sound-header.mjs` 生成，13 KB）；
- 播放走 Core 0 独立任务，触摸回调只 `xTaskNotify`；新音效打断旧音效（按下→松手常
  <100 ms，叠音会像卡带）。

**I2S 数据脚修正**：厂商三个示例（music / echo / ai_chat）一致是 `DOUT=GPIO8`、
`DIN=GPIO6`，而本仓库早期 `hardware.md` 记成 `DOUT=6 / DIN=8`（互换）。已按厂商示例改到
`audio_out.c`（`AUDIO_I2S_DOUT_GPIO 8`），硬件文档同步修正。

### 6.4 帧率 22.9 → 24.0：三个瓶颈都不是"解码慢"

1. **解码槽上限还是 100×134**。统一缩放后画布随内容变（最大 266×152），超限直接丢帧：
   `帧尺寸 138x116 超出缓冲上限（100x134）`。上限提到 **280×168**。
2. **SD 读帧串在渲染关键路径上**。flash 时代读一帧几乎免费；SD（FATFS + SDMMC）每帧多
   3~8 ms。改成**双缓冲预读**：渲染当前帧 → 预读下一帧 → 再等到下一帧时刻。
3. **LVGL 任务 30 ms 一拍把帧节奏量化了**。24 fps = 41.7 ms/帧，而换源指针要等这个循环
   里的 `lv_timer_handler` 才上屏，41.7 ms 被量化成 50/60 ms → 卡在 23.6 且不匀。
   周期改 **10 ms** → 稳定 24.0。

> 排查顺序值得记住：**先看丢帧统计 → 再看关键路径 → 最后才怀疑解码性能**。
> 这次解码一直是 19~25 ms，从未超 41.6 ms 预算。

### 6.5 坑一：资源包格式改了，卡上的包也要换

v3 与 v2 **不兼容**（v2 没有锚点字段）。只烧固件不换卡上的包，设备会因版本不符拒绝
卡上包并回退 flash（行为安全，但看到的是旧 15 个动画）。改包格式后的清单：

1. `bake.mjs --k <系数>` 重烤；
2. `pack-assets.mjs` 打包；
3. 卡上覆盖 `assets.pack`；
4. 重启（**不用擦片、不用重烧 app**）。

### 6.6 坑二：残留 bridge 进程会让心跳"假超时"

症状：设备端 `ping：已发` + `下行 pong` 每 5 s 一次、`reconnect=0`，但 bridge 反复
`设备心跳超时，断开 silentMs≈15000`，随后设备重连。

原因：**旧 bridge 进程没退**。`job_kill` 只杀外层 shell，`node index.mjs` 子进程还占着
8790，新 bridge 起不来（`EADDRINUSE`）或两实例状态不一致。排查：

```powershell
Get-NetTCPConnection -LocalPort 8790 -State Listen | Select-Object OwningProcess
Stop-Process -Id <PID> -Force
```

诊断手段（已留在代码里，成本很低）：设备端 `net: ping：已发，距上次下行 N ms` +
`net: 下行 <t>`；bridge 端 `收到设备消息 {t}`。两边时间线一对，就能区分"没发出去"、
"没收到"还是"收到了没计入"。

### 6.7 坑三：全双工 I2S 常开 RX 通道 → 中断看门狗（长时间运行崩一次）

**现象**：用户报"长时间运行崩过一次"。上板复现手段：写一个压测固件，按真实触摸路径
（切本地动画 + 放两段音效 + 通知 bridge）每 200 ms 循环一次 —— **26 秒就打中**：

```
Guru Meditation Error: Core 0 panic'ed (Interrupt wdt timeout on CPU0).
rst:0xc (RTC_SW_CPU_RST)   ...
I esp_core_dump_flash: Save core dump to flash...   ← 已开 coredump，现场留下了
```

**为什么这个 bug 值得单独记**：它的现场极具误导性。
`addr2line` 反解出来是 CPU0 在 `prvIdleTask → esp_cpu_wait_for_intr`、
CPU1 在 `_xtint1 → xTaskIncrementTick`（来自 lvgl_task）—— 两个核看着都"很正常"，
但中断看门狗只会因为**某个核连续 300 ms 没能跑 tick 中断**而触发，说明某处把中断
关了没开（或某任务在临界区里卡住）。这类问题没有 coredump 只能靠猜。

**必须先开 coredump**（第一批做的话，这次能省一整轮）：

```
CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH=y   # 分区表里 coredump 64 KB 早就留好了
CONFIG_ESP_COREDUMP_MAX_TASKS_NUM=16
```

读现场（**注意 ELF 必须和崩溃时那版一致**）：

```powershell
idf.py -p COM3 coredump-info        # 会校验 coredump 里记的 ELF SHA256 和 build/ 里的对比
# 不匹配（报 "coredump SHA256(x) != app SHA256(y)"）时，先把崩溃那版 ELF 存好再解析：
Copy-Item build/dsh_pet_esp32.elf ..\..\crash-elf.elf -Force
```

**根因**：为 M5（语音入口）把 I2S0 改成全双工后，`i2s_init()` 里
`i2s_channel_enable(s_rx)` 是**开机就开、却从来没人读**——RX DMA 缓冲填满后一直停在
溢出状态。全双工共享同一个控制器/中断上下文，反复"溢出处理"把中断路径拖进长临界区，
最终 CPU0 的 tick 被饿死 300 ms → INT WDT。

**修法**：RX 按需开关。`audio_in_start()` 里 `i2s_channel_enable(s_rx)`，
`audio_in_stop()` 里 `i2s_channel_disable(s_rx)`；不录音时那条 DMA 通道根本不存在。

**验证结果**：修复后同一压测固件连跑 **11 分钟 / 2700 轮点击**（每 200 ms 一轮，含动画切换 +
两段音效 + bridge 通知）：`Guru`/`Interrupt wdt` 命中 **0 次**，内部最小空闲堆稳定在
52904 B、PSRAM 最小空闲 7.4 MB 全程不动（无泄漏）。修复前同样条件 **26 秒**必崩。

**通用的两条经验**：

1. **没人消费的 DMA 通道不要常开**（RX/TX 同理）。"先开着，以后有人读"是崩溃种子。
2. 压测是复现"偶发崩溃"的最低成本手段：把用户操作路径（触摸→动画→音效）做成定时循环，
   跑通一次就能稳定复现；配合"音量压到 1"的静默模式，可以在用户旁边跑而不吵人。

### 6.8 静音 / 音量：为什么做成"点击胶囊 + 长按宠物"

用户需求原话是"先修掉狂响（其实是压测固件），**或者添加静音模式/音量调节**"。

- **静音是真需求**：桌宠摆在桌上，会议室/深夜要能一键闭嘴；且必须**掉电保持**
  （NVS 存 `pet_audio/muted`、`pet_audio/volume`），否则每次重启都"复活"成有声，很吓人。
- 交互落点两个，覆盖大小手指/触屏误差：
  - 右上角 **声音胶囊**（`🔊80` / `🔇`）：**点击**切换静音；**长按 400 ms** 轮换音量
    30→60→80→100。胶囊只有 20 px 高，电容屏边角坐标误差容易点不中，所以还有第二个入口：
  - **长按宠物身体** = 静音/恢复（宠物是屏幕上最大的触摸目标，"按住活物让它闭嘴"也最直觉）。
- 两者都弹**气泡反馈**（"已静音（长按宠物可恢复）" / "音量 100"）：只改 10 px 图标用户看不出来。
- 实现分层：`dsh_hal_audio_get_state/set_muted/set_volume`（HAL，固件写 NVS + 关 codec）+
  `ui_stage` 只管画胶囊和手势，`ui_app` 把 `ui_stage_set_notice_cb` 接到气泡 —— PC 模拟器
  同一份 UI 代码，用 `--tap x,y,hold_ms` 注入合成事件即可验证（见 §6.9）。

### 6.9 模拟器新开关：`--tap x,y[,holdMs]`

静音胶囊这类小控件上板验证一次半分钟，而"点中了没有 / 手势有没有被宠物抢走"完全可以
在 PC 侧确认：注入一次按下→抬起，再截图看图标/气泡变化。

```powershell
& .\build\dsh_pet_pcsim.exe --frames 90 --tap 160,140,700 --shot docs\mute.png   # 长按宠物=静音
& .\build\dsh_pet_pcsim.exe --frames 90 --tap 281,78,700  --shot docs\vol.png    # 长按胶囊=音量
& .\build\dsh_pet_pcsim.exe --frames 40 --tap 160,140     --shot docs\tap.png    # 普通点按=回应
```

### 6.10 已知问题

- 触摸缩放的按压/回弹与音效是独立通道，快速连点时以最后一次请求为准。
- 144 px 以上画布没有继续放大（解码余量不足）；若要更大，先把解码与 LVGL 彻底分核。
- 压测固件（`DSH_STRESS_TAP_MS > 0`）只在排障时临时开，**别留在正式固件里**：
  一次忘关就表现为"板子连上电脑后高频自动点击、狂响"（本次就踩了这个乌龙）。

## 第 7 批 · 一句话派活（M5）

**状态：✅ 主链路已上板验证**（按住说话 → ASR → 确认闸 → 派活；bridge 侧 dry-run 时如实报错）

一条链路四拍，每拍都在串口留了行，出问题能一眼看出卡在哪：

```
[voice] 开始录音            ← 按住 HOLD
音频：录音通路已开（增益 +30 dB）
[voice] 录音结束：2820 ms，上送 90.2 KB
net：上行 asr_commit：dur=2820 ms
net：asr_text：明天下午提醒我开会。        ← bridge 调 /voice/hear 回来
[voice] 识别结果：…（等待确认）            ← 文字上屏 + 底部「派活 / 算了」
[voice] 用户确认，已派活：…                ← 点「派活」
net：上行 dispatch：confirm=1 task=…
net：下行 task：started / done / error
```

### 7.1 确认闸不是可选项

语音识别错一个字的代价可能很大（"把杯子洗了" vs "把杯子扔了"）。所以设备端**永远不自动派活**：
`asr_text` 到了只上屏 + 弹两个大按钮（88×30，肉眼看是屏幕上最大的一组按钮），
点「派活」才发 `{t:"dispatch", confirm:true}`；点「算了」直接丢弃并 `<bubble>好，那就不派了</bubble>`。
按住说话时如果确认条还没消失，视为"重新说一句"，自动收起旧确认条。

### 7.2 四个坑（都是波形/协议层面的，不是"再调调参数"能解决的）

**坑一：`esp_codec_dev_open()` 会替你把 RX 通道一起打开**

`dev_type = IN|OUT` 初始化时，codec 组件内部已经把 I2S RX `enable` 了。之后再
`i2s_channel_enable(s_rx)` 会返回 `ESP_ERR_INVALID_STATE`（0x103）——我一开始把它当失败，
现象是"按住 HOLD 没反应，串口一直报 `[voice] 启动录音失败`"。

修法：**(a)** `ESP_ERR_INVALID_STATE` 视为"已经是开的"，不算错；**(b)** 开机
`audio_out_init()` 末尾主动 `i2s_channel_disable(s_rx)`，录音时再开回来 ——
既符合"没人消费的 DMA 通道不要常开"，也让 `audio_in_stop()` 之后的通道状态可预期。

**坑二：上行带宽跟不上 32 KB/s**

语音是 16 kHz × 2 B = 32 KB/s 的**连续流**，而 WS 会话循环原本 `esp_transport_read`
的超时是 250 ms —— 一轮最多发 1 KB（32 ms 音频），2.8 s 的录音就把 8 KB 上行环塞满、
开始丢采样（日志 `上行环满，采样被丢弃`，识别质量随之下降）。

修法：**录音/待提交期间把读超时降到 20 ms** + 每次 flush 最多发 4 片（4 KB），
理论吞吐 100 KB/s 以上；空闲时仍是 250 ms，不多费 CPU。

**坑三：`/state` 每 2 s 把同一句台词重复推下来**

bridge 的长轮询每轮都带 `pet.say`，设备端照着 `push_say` → 气泡的打字机动画
每 2 秒从头重播一次，看起来像"界面一直在刷新"。修法：push 前按文本去重
（`s_last_say`），明确的新台词（`t:"say"`）不受影响。

**坑四：字库里没有「」**

字库是 GB2312 一级汉字 3755 + ASCII + 常用全角标点（`tools/fontgen/charset.txt`）。
我原来把识别结果包成 `「%s」` 上屏，结果 U+300C/U+300D 不在字库里 → 两个方框 +
每秒几十行 `glyph dsc. not found`。修法：**识别文本原样上屏**，语义由底部按钮表达。
（要加字就改 charset.txt 再跑 `gen-fonts.ps1`；中文识别结果里的生僻字同理。）

### 7.3 真派活：关掉 dry-run 之后还剩"凭据"这一关

`dispatch.dryRun` 关掉后，点「派活」会真的 spawn `dsh --profile headless` 子进程。
实测**第一次就失败**，但失败得很清楚：

```
task{phase:"error", text:"桥接缺少 DEEPSEEK_API_KEY：请在本机环境变量里配置后重启 bridge"}
```

原因：`dsh headless` 是**独立子进程**，拿不到桌面应用存在凭据服务里的 API Key，
只能读环境变量。而 bridge 通常是从某个终端/IDE 启动的，那个进程的 env 是
**启动那一刻**的快照 —— Key 后来才配的话，已经开着的终端（及其子进程 bridge）看不到它。

做法（不把 Key 写进任何文件）：

```powershell
cd esp32\bridge
.\start-bridge.ps1 -Kill     # 从用户级环境变量读 DEEPSEEK_API_KEY → 注入 → 重启 bridge
```

`start-bridge.ps1` 只在缺失时提示怎么配（`SetEnvironmentVariable(..., "User")`），
不会打印 Key。**之后重启 bridge 都用它**，否则又回到 `no_credential`。

验证方式（不需要手指）：`node esp32/bridge/tools/test-dispatch.mjs "任务文本"`
会以设备身份连上 bridge、发 `dispatch{confirm:true}`，把 `task{phase}` 全流程打出来。
实测一个无副作用任务：

```
task phase=started text=读一下 esp32/README.md 的前 20 行…
task phase=working text=干活中…
task phase=done    text=一句话总结：这是一个把桌面插件里的桌宠复刻到 ESP32-S3 + 2.8 英寸触摸屏上的独立硬件项目…
```

> 这条 `done` 的文本有 150 多字 —— 正好是"气泡放不下"的极端例子（见第 9 批长文本排版）。

### 7.4 触控地图：哪里能点、点了会发生什么

M0 时宠物是占位块、屏幕上没别的东西，最省事的做法是**整块舞台**当命中区 —— 于是
"点屏幕任何地方都算戳宠物"。有了真动画和更多控件后这不合理了，中途改成"点必须落在宠物身上，
长按整块舞台有效（静音）"——结果又出现一个自相矛盾：**点空白没反应、长按空白却会静音**，
用户自然会问"是不是整个背景都是触控区"。

现在的规则统一成"**宠物身体才是热区**"，一句话：**只有角色身上有反应，空白处连声音都不给**。

![触控热区](touch-map.png)

> 黄色虚线 = 宠物可点区（当前精灵矩形外扩 **14 px**，每帧跟着动画走）。
> 图来自模拟器：`cd esp32\pc-sim; .\build\dsh_pet_pcsim.exe --show-hit --shot ..\docs\touch-map.png`（固件不开这个框，零开销）。

| 区域 | 点击（tap） | 长按（≥600 ms） | 滑动 |
|---|---|---|---|
| **宠物身体**（≈116×120 px，屏幕中央） | ✅ 按下"嘎"、缩小；松手"哒"、回弹 + 本地"点击回应"动画 + 上报 DSH | ✅ 静音/取消静音（气泡提示） | — |
| **舞台空白**（舞台 = 屏幕 y 62~204 其余部分） | ⛔ 完全无反应（不响、不缩、不动画、不上报） | ⛔ 无反应 | 从屏幕底部 36 px 内上滑 → 打开 Dock |
| **右上角声音胶囊** | ✅ 静音开关 | ✅ 音量档位轮换（30/60/80/100） | — |
| **气泡**（顶部 y 8~54） | ⛔ 无反应（纯显示，文字不会被点掉） | ⛔ | — |
| **底栏**（y 204~240） | HOLD=按住说话（PTT）、MENU=开 Dock，其余空白无反应 | HOLD 按住 = 录音 | Dock 打开时下滑 = 收起 |
| **确认条**（HOLD 上方两个按钮） | 「派活」/「算了」 | — | — |

**为什么不做全屏点击**：① 明明没碰到角色却有反应，像坏了的触摸屏；② 以后要在舞台上加
滑动手势（摸头、拖动、多指）时，全屏命中会把事件全抢走；③ 静音这种"全局操作"放在
可见的声音胶囊和"按住宠物"上，比"点任何地方"更好发现。

**实现**：舞台上层是一张透明的命中层（`s_hit`，覆盖整块舞台，只收事件不显示），
它的 PRESSED 回调记下"这次触摸是从哪开始的"（`s_press_on_pet`），之后的 RELEASED /
CLICKED / LONG_PRESSED 全部以这个起点为准 —— 这样空白处按下再松开不会漏出一个"松手音"。

## 第 8 批 · 语音播报（TTS 下行）

**状态：✅ 已上板验证**（bridge 合成 13.6 s 长句 → 设备分片播放并逐片 ack，`朗读完成 outcome:"ok"`）

M5 让设备会"听"，这一批让它会"说"。链路完全是 M5 的反向：

```
DSH 的 say 文本 → bridge /voice/speak（Edge TTS，mp3）→ ffmpeg 转 16 kHz 单声道 PCM
  → 分片 kind=0x02（3200 B = 100 ms）→ 设备 PCM 环 → audio_task 写 I2S → 每片播完回 audio_ack
```

### 8.1 线上布局（以 `bridge/audio.mjs#buildPcmChunk` 为准，全小端，头 13 B）

| 偏移 | 类型 | 字段 |
|---|---|---|
| +0 | u8 | kind = 0x02 |
| +1 | u32 LE | seq（ack 原样回报） |
| +5 | u16 LE | rate（bridge 固定 16000） |
| +7 | u8 | channels（bridge 发 1；设备也接受 2） |
| +8 | u8 | bits（16） |
| +9 | u32 LE | len = PCM 字节数（**不含头**） |
| +13 | int16 LE × len/2 | PCM 负载 |

> `protocol.md` §5 只写了字段顺序，**没写字节序和 len 的含义** —— 设备实现按 bridge 代码走（小端、len 不含头）。
> 这是文档要补的债，已记在 roadmap。

### 8.2 三个设计决定（都是"不这么做就会难听/断音"的那种）

1. **ack 放在"播到片尾"而不是"收下就 ack"。** bridge 的流控是"窗口 3 片 + 每片 ack 重置 5 s 超时"。
   如果收下就 ack，网速远快于实时播放，几秒的句子会被瞬间灌进来，512 ms 的环装不下只能丢（听起来就是"说到一半断了"）。
   按播放进度 ack 才是真背压：实测 13.6 s 的长句稳态下环里只有 2~3 片，全程无丢弃。
2. **没进环的片要立刻 ack。** 静音/环满/格式不支持都明确不播，卡着不放行只会让 bridge 等满 5 s 把**整段**作废。
3. **和短音效是插播，不混音。** 触摸音效（~200 ms）优先播完，TTS 数据留在环里，播完继续刚才的位置。
   不混音是因为音效已经归一化到峰值 24000，叠加必削顶失真。功放 mute 统一由音频任务在"整轮没活"时管 ——
   早期 `play_one` 自己关功放，会把正在说的句子掐成静音。

### 8.3 参数与降级

- 环：**8192 帧立体声 = 32 KB PSRAM = 512 ms**（bridge 稳态 3×100 ms + 吸收音效插播/调度抖动）。
  分配失败则降级"TTS 没声音、短音效照常"，不影响开机。
- 溢出：丢**新**片、绝不阻塞 net_task，并立刻 ack 放行（否则整段作废）。
- 静音（NVS 掉电保持）：入口直接丢弃 + 立刻 ack；不会"先攒着，解除静音后一起炸出来"。
- 心跳日志新增 `pcm=<片数>/<KB>`，一眼看出 TTS 到底有没有下来。

### 8.4 怎么验证（不需要说话，也不需要碰板子）

用 DSH 插件自己的 broadcast 端点让桌宠"说一句"（它会写 `pets.<id>.say`，bridge 轮询到就合成并下发）：

```powershell
$base = 'http://127.0.0.1:51283/dsh-pet-7340'
$body = @{ text = '你好，我是小蓝。这是一次语音播报测试。'; duration = 20000; speak = $true } | ConvertTo-Json -Compress
Invoke-RestMethod -Uri "$base/broadcast?pet=pet-2&surface=web" -Method Post `
  -ContentType 'application/json; charset=utf-8' -Body ([Text.Encoding]::UTF8.GetBytes($body))
```

串口应出现（节选）：

```
net: PCM 分片 #1 seq=1 3200 B/1600 帧 16000 Hz/1 ch/16 bit（累计 3200 B）
audio: 流式播放开始：seq=1 起（16000 Hz / 立体声 / 16 bit）
audio: 流式播放结束：24000 帧 / 1500 ms
app: 心跳：… pcm=48/147KB
```

bridge 侧对应一行 `朗读完成 {"durationMs":4704,"outcome":"ok"}`；若 `outcome:"timeout"` 说明 ack 没到（设备端没实现/掉线），
`outcome:"busy"` 是上一句还没播完（正常丢弃）。

> ⚠️ 静音状态下 TTS 会被有意丢弃（串口打 `静音中，丢弃流式 PCM`）。听不到声音先看右上角胶囊 / 长按一次是否解除静音。

## 第 9 批 · 长文本气泡

**状态：✅ 模拟器逐档验证 + 真机两行档已验证**

M5 之前气泡是"一行、192 B、超长省略"。而 bridge 的 `say` 上限是 120 字（`SAY_MAX_CHARS`），
派活结果动辄 150+ 字 —— 用户只能看到前半句，还以为桌宠话没说完。

### 9.1 46 px 里的三档（不改几何）

`UI_BUBBLE_H = 46` 是编译期常量（`UI_STAGE_Y` / 舞台 / 底栏都依赖它），所以**不动气泡高度**，只在里面换排版：

| 档 | 条件 | 排法 |
|---|---|---|
| 短 | body(16px) 一行放得下 | 单行、垂直居中（与旧版视觉一致） |
| 中 | 一行放不下 | 自动切 `small`(14px)，换行成两行（17×2=34 < 46） |
| 超长 | 14px 两行仍放不下 | **分页**：每页两行，打完停**可配时长**（默认 10 s/页）自动翻页，气泡内左下角 88×2 px 细进度条 |

配套：`TEXT_CAP` 192→512 B（160 汉字全放得下）；超 508 B 在 **UTF-8 码点边界**截断补 `…`；
分页切点用 `lv_text_get_size` 逐码点度量（英文退到词边界，汉字任意断）。

**为什么分页而不是连续滚动**：46 px 可视区不到两行，边滚边读很累；滚动还会和圆角/阴影裁剪打架。
分页每页都是完整两行，实现上只是"换一次标签内容"，不额外占 RAM。

### 9.2 容量换算（十进制直觉陷阱）

246 px 文本宽下，14 px 汉字每行 17 个 → **一页 2 行 = 34 汉字**。所以"40 个字"的纯中文已经要分页了 ——
这是字号/高度的物理上限，不是没实现两行档。两行档对应的是"17~34 字"。

### 9.3 模拟器验收（可复跑）

```powershell
cd esp32\pc-sim
.\build\dsh_pet_pcsim.exe --frames 100 --bubble-preset short --shot docs\bubble-short.png
.\build\dsh_pet_pcsim.exe --frames 120 --bubble-preset zh    --shot docs\bubble-zh.png      # 两行档
.\build\dsh_pet_pcsim.exe --frames 165 --bubble-preset long   --shot docs\bubble-long.png    # 第 2/5 页
.\build\dsh_pet_pcsim.exe --frames 700 --bubble-preset long   --shot docs\bubble-long-last.png
```

串口/模拟器日志会打印排版决策：`99 B, 38 cp -> small 14px/2 lines`、`478 B, 164 cp -> small 14px/paged`。


### 9.4 后续修复：两个把"长文本"废掉的 bug

第 9 批上线后用户反馈两点：**空闲时气泡一直被占用**、**能分行但不会自动翻页**。根因都很具体：

**bug 1：设备侧台词缓冲只有 96 B**

`main.c` 里 `char say[96]`、`net_link.c` 里 `s_say_buf[96]` —— bridge 侧上限是 120 码点
（≈360 B），到了设备被截成约 30 个汉字，于是永远只走"14px 两行"档，**分页档根本进不去**。
修法：`NET_SAY_MAX 512`，设备与 bridge 的上限对齐。

**bug 2：`say` 叶子永不过期，气泡就一直挂着**

dsh-pet 的 `say` 只记"最近说过什么"，web 端靠前端计时把气泡藏起来，**叶子里的文本不会清空**。
bridge 原样投影 → 设备收到一句就永久显示 → 空闲时对话框被占用。
修法分两层：

- **bridge**（`state-projector.mjs`）：记住每句台词第一次出现的时间与 `duration`（缺省 10 s，
  钳制 3~120 s），到点把投影里的 `say` 收敛成 `null`；
- **设备**（`main.c`）：把 `state.pet.say == null` 当"收起气泡"（不是"没有变化"），
  并给气泡加**归属**（网络台词 / 本地提示）：网络说收只收网络那类；本地提示 15 s 自动收；
  若这一句还在打字/翻页，先记下"待收"，等放完再收（避免半句话突然消失）。

上板日志（`[bubble]` 是这次新加的一行式生命周期日志）：

```
I (57193) ui.bubble: 196 B, 70 cp -> small 14px/paged
I (57193) ui.bubble: page 1 bytes 0..100 of 196
I (59900) ui.bubble: page 2 bytes 100..196 of 196
I (60917) ui.bubble: text done: 2 page(s) shown
I (57193) app: [bubble] net 196 B
I (74012) app: [bubble] net 27 B          ← 换了一句短的
I (79630) app: [bubble] 收起               ← 5 s 的 duration 到点，bridge 置空 → 设备收起
```

> 顺带把分页翻页日志从 DEBUG 提到 INFO（每页一行）：上板时看串口就知道"到底翻没翻"，
> 不用猜。普通两行档不打。（§9.5 之后这行末尾会多出 `hold <ms>`，见下。）

### 9.5 分页停留时长可配置

用户反馈 1.2 s/页翻得太快，长句还没读完就跳走了。现在停留时长由 bridge 在 `welcome` 里下发：

```jsonc
{ "t": "welcome", ..., "ui": { "pageHoldMs": 10000, "pageHoldPerCharMs": 500 } }
```

- `pageHoldMs`：固定停留（`pageHoldPerCharMs<=0` 时）或每页上限，默认 10000，钳制 1500..60000；
- `pageHoldPerCharMs`：每字毫秒，0 = 不按字数，默认 500，钳制 0..2000；
- 设备算法：`per_char>0` 时 `hold = clamp(本页码点数 × per_char, 1500, pageHoldMs)`，
  否则 `hold = clamp(pageHoldMs, 1500, 60000)`。bridge 没下发时设备就用默认 10 s/页、500 ms/字。

模拟器可以现场改（不需要 bridge 配合），三种模式对比：

```powershell
.\build\dsh_pet_pcsim.exe --frames 900 --bubble-preset long --shot build\hold-default.png   # 默认 10 s/页
.\build\dsh_pet_pcsim.exe --frames 900 --bubble-preset long --page-hold 3000 --shot build\hold-3s.png
.\build\dsh_pet_pcsim.exe --frames 900 --bubble-preset long --page-per-char 500 --page-hold 6000 --shot build\hold-6s.png
```

每页的 `ui.bubble` INFO 会带上实际算出来的时长（`page 2 bytes 102..202 of 478 hold 10000ms`）。
上板时看这行就能核对 bridge 下发的策略是否生效：`hold` 等于固定值 / 被上限截住 / 被 1.5 s 下限兜住。

## 第 10 批 · 派活回馈与记录面板

**状态：✅ 已上板（分页时长/气泡）+ bridge 端到端验证（进度/摘要/朗读/面板）**

到这一步"一句话派活"能跑通了，但**过程不透明**：设备上只有一句"干活中…"干等到结束，
最后拿到的是 160 字硬截断的半句话；干完就没了，事后想看"刚才那句到底干了啥"没有任何地方。
这一批专门解决"回馈"和"记录"。

### 10.1 派活过程的回馈（bridge → 设备）

| 时刻 | 设备气泡 | 说明 |
|---|---|---|
| 设备发 `dispatch` | `已派活：<原话>` | 本地提示，15 s 后自动收起 |
| 子进程起来 | `派活了，我盯着` → `干活中…` | 这是原有行为 |
| 运行中（每 ≥2 s） | `干活中… 12s` / `干活中… 12s·3步` | **新增**：秒数 + 工具步数，心跳式进度 |
| 成功 | `<摘要>`（≤100 码点）+ 本地音效 + TTS 念摘要 | **新增**：不再硬截断 |
| 失败 | `<错误摘要>` | 同样清理 markdown、按句读边界截断 |

摘要函数 `summarizeTaskText()`（`bridge/dispatch.mjs`）做了这些事：压空白 → 去 markdown
装饰（`#`、`**`、反引号、列表符号、引用、链接）→ 优先取第一段 → 按码点截断到 100，
截断点尽量落在 `。！？；，` 之后（不会出现"只剩一个字 + …"）。

> 实测一次 13.4 s / 3 步的任务，设备侧依次收到：
> `干活中…` → `2s` → `4s` → `6s` → `6s·1步` → `9s·1步` → `11s·2步` → `13s·3步` → `done`。

**为什么节流到 2 s**：设备 320×240 的气泡一次只显示一行进度，刷太快等于没信息；
而 2 s 的节奏刚好让人"知道还活着"，又不至于频繁重绘打字机动画。

### 10.2 记录与面板（在电脑上看）

bridge 现在是"同端口双表面"：WS 给设备，普通 HTTP 给人和脚本。

```
http://<电脑局域网IP>:8790/panel?t=<token>      # 人看：自包含 HTML，3 s 自动刷新
http://<电脑局域网IP>:8790/panel.json?t=<token> # 脚本看：JSON
```

- **token 在哪**：`esp32/bridge/config.local.json` 的 `token` 字段（和设备用的是同一把）。
- **局域网 IP 在哪**：启动日志里 `listening ws://10.x.x.x:8790` 那一行，或 `ipconfig` 的 WLAN IPv4。
![派活面板](panel.png)

- 面板内容：bridge 状态（DSH 可达 / RTT / 在线设备数 / 当前 say）+ 最近 **50 条**派活记录
  （时间、任务、成败、耗时、工具步数、字数，点「全文」能展开完整结果文本）。
- **落盘**：同时追加到 `esp32/bridge/dispatch-history.jsonl`（已 gitignore，一行一条 JSON），
  bridge 重启会回填最近 50 条 —— 所以"昨天派的那句话干了什么"也查得到。
- 鉴权复用现有 token（错 token → 401），面板只读、不提供任何写操作。

实测（真派活一条）：

```jsonc
{ "ok": true, "rev": 2, "bridge": { "dshOk": true, "devices": 1, "dispatch": { "dryRun": false } },
  "dispatches": [ { "ok": true, "task": "看一下 esp32/docs/roadmap.md 里的 P0 还剩哪几项…",
                    "durationMs": 13453, "toolCalls": 3, "textChars": 102,
                    "summary": "P0 只剩 1 项：第 4 项“说话时做表情”…" } ] }
```

### 10.3 分页停留时长：1.2 s → 默认 10 s（可配）

用户反馈 1.2 s/页翻得太快。现在默认 **10 s/页**，并且支持**按字数**：

```jsonc
// esp32/bridge/config.local.json
"ui": { "pageHoldMs": 10000, "pageHoldPerCharMs": 500 }
```

- `pageHoldPerCharMs = 0` → 固定 `pageHoldMs`（钳制 1.5~60 s）；
- `pageHoldPerCharMs > 0` → 每页停留 `本页字数 × 该值`，并用 `pageHoldMs` 当**上限**（下限 1.5 s）。

配置随 `welcome.ui` 下发（`pageHoldMs` / `pageHoldPerCharMs`），设备在下一帧生效，
串口会打 `welcome.ui：分页停留 pageHoldMs=... pageHoldPerCharMs=...` 和每页的 `hold 10000ms`。
模拟器可用 `--page-hold` / `--page-per-char` 直接预览。

> 为什么是"按本页字数"而不是"按整句字数"：一页只显示 34 个汉字，读者需要的时间只和
> **这一页**有关；按整句算会让只有两页的短句也等很久。

## 第 11 批 · 电池

**状态：⏸ 阻塞 —— 用户尚未购买电池**

需要的东西：单节 3.7V 锂聚合物、**带保护板**、2 脚带线（接头形态以上板实测为准，可能要改焊盘）；
容量按外壳空间选 500–1000 mAh。板上已有 TP4054 充电（≈300 mA）与 `BAT_ADC` 分压检测。