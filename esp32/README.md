# ESP32-S3 桌宠（dsh-pet on hardware）

把 [dsh-pet](../../README.md) 桌面插件里的桌宠，复刻进一块 **ESP32-S3 + 2.8" 触摸屏** 的独立硬件：
屏幕上养着同一只蓝毛小女仆，能摸、能说话、能用一句话给 DSH 派活。

> 本目录是**硬件工程**，与仓库根目录的插件源码互不影响。
> 插件源码（`dsh-pet/`）保持与官方上游一致，我们不修改它。

---

## 目录结构

```
esp32/
├─ docs/            # 先读这里
│  ├─ hardware.md       # 引脚全表、器件型号、已知坑（施工依据）
│  ├─ architecture.md   # 系统架构与双核划分
│  ├─ frame-format.md   # 动画帧格式契约（bake/bridge/firmware/sim 四方共用）
│  ├─ protocol.md       # 设备 ⇄ bridge 的 WebSocket 协议
│  ├─ roadmap.md        # 下一步计划（P0/P1/P2 + 技术债）
│  ├─ verify.md         # 验证梯队：什么能仿真、什么必须上板
│  └─ bring-up.md       # 上板检查清单
├─ firmware/        # ESP-IDF 工程（真机固件）
├─ shared/          # **固件与 PC 模拟器共同编译的源码**（UI / 宠物状态机 / 协议）
├─ pc-sim/          # LVGL + SDL2 桌面模拟器（主要开发回路）
├─ bridge/          # PC 侧 Node 桥接服务（WS ⇄ DSH）
├─ bake/            # 动画烘焙：WebM(VP9-alpha) → JPEG + 遮罩
├─ assets-out/      # 烘焙产物（不入库，再生即可）
├─ third_party/     # 第三方源码（不入库，脚本拉取）
└─ scripts/
   ├─ idf-env.ps1           # 激活 ESP-IDF v6.1
   └─ fetch-third-party.ps1 # 从本机离线组件仓解出依赖
```

---

## 为什么需要 PC 侧 bridge

DSH 只监听 `127.0.0.1`，并且**在 schema 层就拒绝 `0.0.0.0`**（通配绑定会把远程代码执行暴露到局域网）。
所以设备**不可能直连 DSH**。bridge 是唯一入口，同时负责：

- 把 dsh-pet 的状态投影成设备能消化的小 JSON；
- 把长尾动画在 PC 上转码成 JPEG 帧推给设备（设备没有 VP9 解码器）；
- 代理语音识别与 TTS（复用 DSH 已配置的凭据）；
- 用 `dsh headless --json` 真正执行"一句话派活"。

安全边界：DSH 始终只在 loopback；bridge 只绑 WLAN 网卡的具体 IP + token 鉴权。

---

## 快速开始

```powershell
# 0) 一次性准备（离线，不联网）
pwsh -File .\esp32\scripts\fetch-third-party.ps1

# 1) 激活 ESP-IDF（注意：是 dot-source，不是执行）
. .\esp32\scripts\idf-env.ps1

# 2) 构建固件
cd .\esp32\firmware
idf.py build

# 3) 烧录（接上 USB 后）
idf.py -p COM<N> flash monitor
```

PC 模拟器与烘焙管线见各自的 README。

---

## 验证梯队

**QEMU 在这块板子上显示不了屏幕**（`esp32s3` 机器只模拟 SPI1 Flash/PSRAM，没有 GPSPI2/I2C/I2S/RMT/WiFi），
所以界面开发靠 PC 模拟器，QEMU 只用来验启动/分区/网络。

| 层 | 手段 | 管什么 |
|---|---|---|
| L1 | **PC 模拟器**（LVGL 9.3 + SDL2，320×240，复用 `shared/` 源码） | 全部界面、交互、动画、状态机 |
| L2 | **host 单测**（Unity / pytest-embedded） | 协议编解码、状态机、边界条件 |
| L3 | **`idf.py qemu`** | 启动顺序、分区/NVS/文件系统、panic 回溯、socket 客户端 |
| L4 | **真实硬件** | 屏幕时序与色彩、触摸、WiFi 射频、音频、ADC、灯 |

只有 L4 必须接板子；清单见 `docs/verify.md` §上板清单。

---

## 触控速查（哪里能点）

**只有角色身体是热区**，空白处完全无反应（连音效都不给）：

| 位置 | 点一下 | 长按 |
|---|---|---|
| 宠物身体（屏幕中央，热区 = 精灵外扩 14 px） | 摸头：按下"嘎"、松手"哒" + 点击回应动画 | 静音 / 取消静音 |
| 右上角声音胶囊 | 静音开关 | 音量档位（30/60/80/100） |
| 底部 HOLD | — | 按住说话（松手出识别结果） |
| 底部 MENU / 底部上滑 | 打开 Dock | — |
| 气泡、舞台空白、底栏空白 | 无反应 | 无反应 |

热区图与逐格说明见 [`docs/bring-up.md` §7.4](docs/bring-up.md)。
## 当前进度

| 里程碑 | 内容 | 状态 |
|---|---|---|
| M0 | 工程骨架、工具链跑通、PC 模拟器、烘焙管线、固件能编译 | ✅ 完成 |
| M1 | 共享 UI 成型、HAL 冻结、**固件编进同一份 UI + 真实 BSP/触摸驱动** | ✅ **已上板验证**：点亮 + 触摸四点全中（详见 `docs/bring-up.md` 第 1 批） |
| M2 | bridge + 真实 DSH 联机（bridge 已完成）；固件侧 WiFi/WS | ✅ **已上板验证**：WiFi → WS(token) → hello/welcome → state 同步 → 帧持续流入（第 3 批） |
| M3 | 帧解码 + 真宠物上屏（ROM tjpgd → RGB565A8 → LVGL） | ✅ **已上板验证**：**21 ms/帧**（彩 12 + 罩 8），覆盖率/中心色与主机参考逐值吻合（第 4 批） |
| M3.5 | 本地播放（flash 资源包）+ 压缩调优 | ✅ **已上板验证**：24 fps、零网络流量；15 个热点动画 10.80 MiB（第 4~5 批） |
| M4 | 全量动画 + TF 卡 + 触摸音效 | ✅ **已上板验证**：TF 卡 115 个动画 149.06 MiB 本地播放、**24.0 fps**、按下/松手两段小黄鸭音效、角色位置大小恒定、**静音/音量（掉电保持）**（第 6 批） |
| M4.5 | 稳定性（长时间运行） | ✅ 中断看门狗（全双工 I2S RX 常开未消费）已定位并修复，coredump 已开、压测可复现（第 6 批 §6.7） |
| M5 | 一句话任务（按住说话 → ASR → 派活）+ 确认闸 | ✅ **已上板验证（含真派活）**：按住 HOLD 录音（16 kHz 上行）→ bridge `/voice/hear` → 识别文本上屏 → 底部「派活/算了」确认闸 → `dispatch` 真跑 `dsh headless` 并回 progress（第 7 批；dry-run 已关，启动用 `bridge/start-bridge.ps1`） |
| M5.5 | 语音播报（TTS 下行）+ 长文本气泡 | ✅ **已上板验证**：bridge 合成 13.6 s 长句 → `kind=0x02` 分片 → 设备 32 KB 环流式播放 + 逐片 `audio_ack`（`outcome:"ok"`）；气泡三档排版（16px 单行 / 14px 两行 / 超长分页 + 进度条）（第 8~9 批） |
| M5.6 | 派活回馈 + 记录面板 | ✅ **已上板/端到端验证**：working 每 2 s 带秒数与工具步数（`干活中… 12s·3步`）、结果按句读摘要（≤100 码点，不再半句硬截断）、完成后 TTS 念摘要；bridge 新增 `/panel?t=<token>` 网页面板 + `/panel.json`，最近 50 条派活落盘 `dispatch-history.jsonl`；分页停留 1.2 s → 默认 10 s（`ui.pageHoldMs` / `ui.pageHoldPerCharMs` 可配）（第 10 批） |

**待硬件确认（不影响软件进度）**

- **发射功率上限 8.5 dBm**：板子挂在 USB 分线器后面，13 dBm / 21 dBm 都**拿不到 IP**
  （AP 收不到认证帧），8.5 dBm 稳定可连。这同时解释了先前的"WiFi 认证间歇失败"。
  换**独立供电的 USB 口/带电源的分线器**后可以调高 `DSH_WIFI_MAX_TX_DBM4`，
  推流帧率会跟着涨（详见 `docs/bring-up.md` §4.4）。
- **推流帧率因此被压在 ~7 fps**（6 KB 一帧 ≈ 100 ms 往返），但**这已经不影响体验**：
  热点动画走本地播放（23.2 fps，零流量），推流只服务长尾动画。
- **手机热点可能按 MAC 拉黑设备**（表现为 auth expire、扫描却正常）：固件已内置
  "认证失败→降功率→轮换 MAC（存 NVS）"的自我修复，仍建议把热点换成独立路由器。
- **电池**（TP4054 充电 + `BAT_ADC` 电量）：板上没有电池，暂不接。

**已实测证明的关键性质**

- 同一份 `esp32/shared/ui/**` 既编进 PC 模拟器（SDL2，0 warning），
  又编进 ESP32-S3 固件（xtensa，0 warning）——两边界面不是"照着做的一样"，是**同一份源码**。
- **帧解码结果可被主机侧独立复核**：同一帧在 PC 上用 PIL 解出的遮罩覆盖率/中心色，
  与固件串口打印的值完全相同（`57%` / `0xEEFA`），说明解码路径没有隐含的色彩或偏移错误。
- 烘焙契约"**产物 = 显示分辨率**"后：单帧 5.0 KB、15 fps 仅 **76 KB/s**，hot 集合 17.67 MiB ——
  内置 8 MB 分区能直接放 3~5 个动画，后续 TF 卡本地播放的压力也减半。
- 模拟器渲染 320×240 正确（`pc-sim/docs/idle.png` / `dock.png`），
  上板第 1 批验收直接对照这两张图即可。


---

| M5.7 | 触控热区收口（只有宠物身体可点）+ 点击撕裂修复（帧生产者互斥/位移反馈/推流让位）+ 派活工具名进气泡 | ✅ **已上板**：模拟器 4 种点按行为验证；真机点击撕裂修复待用户复验（第 12 批） |

## 已知约束（动手前必看）

1. **GPIO26–37 被 Octal PSRAM 占死**，可用 GPIO 只有 2/3/14/21/43/44。
2. **LCD 的 RESET 接 CHIP_PU**，GPIO18 是**触摸**复位 —— 厂商 demo 的 `LV_DISP_PIN_RST=18` 是错的。
3. **背光只能开关，不能 PWM 调光**（板上只有 MOSFET）。
4. **功放使能 GPIO1 低有效**，高电平时功放关断（排查没声音先量这个脚）。
5. **没有电量计**，电池电压是电阻分压到 GPIO9，需实测标定；**板子出厂不带电池**。
6. 板上只有 **1 颗** WS2812（`XL-5050RGBC-WS2812B`，GPIO42），不是灯带。