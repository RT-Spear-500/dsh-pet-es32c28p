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

## 当前进度

| 里程碑 | 内容 | 状态 |
|---|---|---|
| M0 | 工程骨架、工具链跑通、PC 模拟器、烘焙管线、固件能编译 | ✅ 完成 |
| M1 | 共享 UI 成型、HAL 冻结、**固件编进同一份 UI + 真实 BSP/触摸驱动** | ✅ **已上板验证**：点亮 + 触摸四点全中（详见 `docs/bring-up.md` 第 1 批） |
| M2 | bridge + 真实 DSH 联机（bridge 已完成）；固件侧 WiFi/WS/帧解压 | 🟡 **连接链路已通**：WiFi(-24 dBm) → WS(token) → hello/welcome → state 同步 → 动画帧持续流入，30 s 零重连；**帧解码显示待做**（详见第 3 批） |
| M3 | 双核 + 本地播放（TF 卡），首次上板验收 | — |
| M4 | 派活链路 + 确认闸 + 灯效 + 调优 | — |

**已实测证明的关键性质**

- 同一份 `esp32/shared/ui/**` 既编进 PC 模拟器（SDL2，0 warning），
  又编进 ESP32-S3 固件（xtensa，0 warning）——两边界面不是"照着做的一样"，是**同一份源码**。
- 固件 `idf.py build` 通过：app bin 641,856 B，最小应用分区 4 MB，余量 85%。
- 模拟器渲染 320×240 正确（`pc-sim/docs/idle.png` / `dock.png`），
  上板第 1 批验收直接对照这两张图即可。


---

## 已知约束（动手前必看）

1. **GPIO26–37 被 Octal PSRAM 占死**，可用 GPIO 只有 2/3/14/21/43/44。
2. **LCD 的 RESET 接 CHIP_PU**，GPIO18 是**触摸**复位 —— 厂商 demo 的 `LV_DISP_PIN_RST=18` 是错的。
3. **背光只能开关，不能 PWM 调光**（板上只有 MOSFET）。
4. **功放使能 GPIO1 低有效**，高电平时功放关断（排查没声音先量这个脚）。
5. **没有电量计**，电池电压是电阻分压到 GPIO9，需实测标定；**板子出厂不带电池**。
6. 板上只有 **1 颗** WS2812（`XL-5050RGBC-WS2812B`，GPIO42），不是灯带。
