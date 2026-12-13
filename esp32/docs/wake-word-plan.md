# 唤醒词（WakeNet）实施方案 —— 计划稿

> 状态：**已完成并上板验证**（2026-12-13，第 29 批 / M7.19）。
> **最终选型改为方案 B：MultiNet 自定义命令词「你好鲸鲸」**（不训练、不花钱），
> 模型 `mn5q8_cn` 放 TF 卡而不是 flash；WakeNet9 方案保留在文末作为备选记录。
> 落地细节、内存代价、真机坑与实测见 [`bring-up.md`](bring-up.md) §29。

## 1. 目标与验收

**目标**：把现在的“按住说话”升级成“喊一声就听”：

```
待机 → 喊「你好鲸鲸」→ 提示音 + 气泡「我在听…」→ 自动录音（静音断句）
     → 上行 ASR → 确认条（派活/对话/算了）→ 回到待机
```

**验收（必须全部实测）**

| # | 指标 | 目标 |
|---|---|---|
| 1 | 唤醒率（安静房间 1 m） | ≥ 95%（20 次 ≥ 19 次） |
| 2 | 唤醒率（电视/对话噪声，SNR≈5 dB） | ≥ 85% |
| 3 | 误唤醒 | 安静连续 4 h ≤ 2 次；电视伴音 2 h ≤ 2 次 |
| 4 | 唤醒延迟（说完到上屏“我在听”） | ≤ 300 ms |
| 5 | 播放中不误唤醒 | TTS/音乐播放全程 0 次自唤醒（先暂停检测，AEC 后可选打断） |
| 6 | 稳态开销 | 内部 RAM 增量 ≤ 90 KB；PSRAM ≤ 1.2 MB；CPU ≤ 35%（单核） |
| 7 | 与现有功能共存 | 24 fps 动画不掉帧；PTT、确认条、设置页、录音不被打断 |

## 2. 硬件与现状（已确认）

| 项 | 现状 |
|---|---|
| 芯片 | ESP32-S3R8（双核 240 MHz，8 MB Octal PSRAM，16 MB QSPI Flash） |
| 音频 | ES8311 做 **ADC + DAC**；模拟 MEMS 咪 `LMA2718B381-OA7` 差分进 `MIC1P/MIC1N`；SC8002B 功放；I2S0 全双工（MCLK 4 / BCLK 5 / WS 7 / **DIN 6 / DOUT 8**） |
| 采集 | PTT 录音已有：`audio_in_start()` 开 RX，16 kHz / 单声道 / 16 bit |
| 播放 | `audio_out` 任务写 I2S TX（PCM 分片 16 kHz）；播放 PCM 可作为 AEC 参考通道 |
| Flash | app 分区 3 MB，当前固件 `0x26a6a0`，余 **0x95960 ≈ 613 KB** |
| 空闲分区 | `storage` 832 KB（littlefs，**目前完全没用**）→ 可改成唤醒词模型分区，**assets/coredump 偏移不变** |
| 内部 RAM | 真机内存水位日志：内部最小空闲曾到 **19 KB**（重负载时）→ 需要专项实测 |
| 现有语音链路 | 按住说话 → 上行 PCM → bridge/DSH ASR；识别结果 → 确认条三按钮 |

## 3. 选型

### 方案 A（推荐）：ESP-SR WakeNet9 + AFE（1 mic + 1 ref，AEC）

- 组件：`espressif/esp-sr`（组件管理器可拉到 **2.6.2**；本方案按该版本验证）。
- 官方 ESP32-S3 benchmark（1 mic + 1 playback ref，SR_LOW_COST）：

| 模块 | 内部 RAM | PSRAM | CPU（单核） |
|---|---|---|---|
| AFE（AEC+VAD+WakeNet 管线） | 60.1 KB | 739.7 KB | feed 8.8% + fetch 9.8% |
| WakeNet9 quantised（2ch） | 16 KB | 324 KB | 3.0 ms / 32 ms 帧（≈9.4%） |
| **合计** | **≈ 76 KB** | **≈ 1.06 MB** | **≈ 28%** |

- 性能（官方）：1 m 安静 98%、SNR 4 dB 96%、AEC 打断 -10 dB 96%，误唤醒约 **12 h 一次**。
- **模型体积（本项目 spike 实测）**：`wn9_hilexin + vadnet1_medium` 打包出的
  `srmodels.bin = 291,149 B（284 KB）`，CMake 打印 `Recommended Partition Size: 286K`。
- 内置唤醒词（免训练，Kconfig 40+ 个里挑）：**你好小智**、**你好小鑫**、小爱同学、
  你好喵伴、Hi 乐鑫/ESP、Hi Jason…；自定义“嗨小蓝”需要乐鑫 WakeNet 定制（后续再谈）。

### 方案 B：模型放 SD 卡（`CONFIG_MODEL_IN_SDCARD`）
- 省掉 flash 分区改动，但每次开机要读卡（卡已修到“掉一下能自愈”，但唤醒是常驻功能，
  依赖卡不如依赖 flash）。作为备选记录。

### 方案 C：microWakeWord（TFLite Micro）自定义唤醒词
- 唤醒词完全自主（可以就叫“嗨小蓝”），但需要自己训练模型、调 TFLite Micro、
  精度/误唤醒都要自己背；RAM/flash 也不低。**本轮不选**，留作路线图备选。

**结论：先按方案 A 做“你好小智/你好小鑫”，把链路跑通、把误唤醒数据测出来；
名字定制等链路稳定后再评估（定制模型可以直接换掉 srmodels.bin，不动架构）。**

## 4. 架构设计

### 4.1 模块划分

```
audio_in (I2S RX, 16k mono) ──► wakeword_task (Core0)
                                   │  AFE::feed（mic + ref）
                                   │  AFE::fetch → 唤醒事件
                                   ▼
                           语音事件队列（复用 net_voice_event 思路）
                                   ▼
                    LVGL 任务：提示音 + 气泡「我在听…」
                                   ▼
                     自动录音（VAD 静音 600 ms 断句）→ 现有 PTT 上行链路
```

- 新增 `main/voice/wakeword.c/.h`：持有 AFE 句柄、I2S 读任务、检测状态机；
  **不直接碰 LVGL**，事件入队由 `main.c` 的 LVGL 循环消费（与现有语音事件一致）。
- 采集与 PTT 共用 `audio_in`：唤醒监听常开；PTT 按下时**暂停**监听（避免自己触发），
  松开后恢复。参考通道（ref）从 `audio_out` 的播放 PCM 旁路（先做“播放时暂停检测”，
  AEC 参考通道放到阶段 4）。
- 任务放置：`wakeword_task` 固定 Core0（与 net_task 同核，优先级低于 net、高于 idle），
  LVGL/动画仍 Core1 → 24 fps 不受影响。

### 4.2 状态机

| 状态 | 行为 |
|---|---|
| `WW_IDLE` | 持续 feed/fetch；命中唤醒词 → `WW_GREET` |
| `WW_GREET` | 播提示音（“叮”）、气泡「我在听…」、开录音；1.5 s 内没听到人声 → 退回 IDLE |
| `WW_RECORD` | 录音 + VAD 断句（600 ms 静音或 10 s 上限）→ 发 ASR |
| `WW_HOLD` | 确认条显示期间不监听；确认/取消后回 IDLE |
| 暂停条件 | PTT 录音中、确认条可见、设置页可见、TTS/音频播放中（阶段 4 前） |

### 4.3 分区与模型

```csv
# 只改这一行：storage → model（其余偏移全部不变）
model,      data, 0x40,     0xF20000, 0x60000,   # 384 KB，实测模型 284 KB
coredump,   data, coredump, 0xFF0000, 0x10000,   # 不动
```

- `idf.py flash` 会自动把 `build/srmodels/srmodels.bin` 写到 `model` 分区；
  **assets 分区偏移没变，不需要重烧 12 MB 资源包**。
- 若将来模型变大：0xF20000 起还有 0x60000 余量（storage 原 832 KB）；再不够再压缩字体。

## 5. 集成障碍（spike 已踩到，附解法）

| 问题 | 现象 | 解法 |
|---|---|---|
| `third_party/cjson` 与 esp-sr 的 `espressif__cjson` 命名冲突 | esp-sr CMakeLists `idf_component_get_property(espressif__cjson)` 找不到组件 | 推荐：**把 esp-sr 及其依赖一起 vendor 到 `third_party/`**（与现有“离线可重复构建”策略一致），并把 cjson 目录名改成 `espressif__cjson` 或改用 `override_path` |
| 组件管理器走代理会 TLS 失败 | 设了 `HTTPS_PROXY=127.0.0.1:7897` 后 registry 连不上；**直连可以** | 构建 esp-sr 依赖时不要设代理；spike 已验证直连可拉到 2.6.2 |
| 模型分区 | 需要 `model` 数据分区，否则 flash 脚本不生成 | 如上改 `partitions.csv`（storage 未使用，改动无副作用） |
| 内部 RAM 水位低 | 内部 RAM 最小空闲曾到 19 KB，AFE 要 ~60 KB 内部 | 实施第一步先量 `heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)`；不够则：AFE 分配改 PSRAM（如配置支持）/调小 LVGL 缓冲/把帧解码缓冲挪 PSRAM |
| esp-sr 未 vendor 会拉一堆依赖 | esp-dl/esp-dsp/dl_fft/cjson 都从 registry 来，构建不可离线复现 | 同上，统一 vendor 进 `third_party/`（fetch-third-party.ps1 增加条目） |

## 6. 分阶段施工计划

| 阶段 | 内容 | 验收 |
|---|---|---|
| **29-1 集成**（1 轮） | vendor esp-sr + 依赖；`model` 分区；`wakeword.c` 骨架：AFE 无 AEC、只跑 `wn9`，串口 `{"cmd":"wake"}` 打印状态/统计；上板连续跑 10 分钟看 CPU/RAM/稳定性 | 串口能看到 `WakeNet 就绪`、内部 RAM 增量、CPU 占用；10 分钟不崩、动画不掉帧 |
| **29-2 唤醒指标**（1 轮） | 真机测唤醒率/误唤醒（安静、电视、不同距离、不同音量）；调 `DET_MODE`/阈值；对比 wn9s / wn10 | 达到 §1 的 1~3 项指标，数据写进 bring-up |
| **29-3 自动录音链路**（1 轮） | 唤醒 → 提示音/气泡 → VAD 断句 → 现有 ASR 上行；与 PTT/确认条互斥；串口注入 `{"cmd":"wakeinject"}` 回归全链路 | 喊一句 → 屏幕出现识别结果 → 确认条 → 派活成功；PTT 不冲突 |
| **29-4 AEC/打断**（可选） | 播放 PCM 作 ref 送 AFE；播报中可唤醒、可打断 | 播报中喊唤醒词能打断 TTS；不自唤醒 |

## 7. 风险与预案

1. **内部 RAM 不够**（最高风险）：先量再定。预案：AFE 走 PSRAM 分配、缩小 LVGL 双缓冲、
   帧解码缓冲改 PSRAM；实在不行用 WakeNet9s（参数量更少）。
2. **误唤醒高**：内置模型对电视/聊天敏感度未知；预案：二次确认（唤醒后 1.5 s 无语音自动退）、
   提高检测阈值、必要时换 tts3 版本模型。
3. **唤醒词不是宠物名**：先用“你好小智/你好小鑫”上线；定制“嗨小蓝”走乐鑫定制或
   microWakeWord（路线图备选）。
4. **功耗/发热**：常开监听是新增稳态负载（~28% 单核）；当前无电池，先不设限；
   装电池后需要测待机电流并做“低功耗监听策略”（例如屏幕熄灭时降频）。
5. **SD 卡模型方案**：只作为 flash 空间不够时的备选，不作为首选（唤醒不该依赖可拔插介质）。

## 8. Spike 数据（2026-12-12，`ww-spike` 分支构建，未上板）

- esp-sr 版本：**2.6.2**（`^2.5.0` 解析结果）；拉取正常（**直连**，不要设代理）。
- 模型：`wn9_hilexin` + `vadnet1_medium` → `srmodels.bin = 291,149 B`，
  `Recommended Partition Size: 286K`。
- app 尺寸：spike 里 esp-sr 还没有被业务代码引用（链接器按需裁剪），
  `0x26a000`；**接入后真实增量**预计 ~100–200 KB，靠 613 KB 余量 + model 分区承载。
- 分区替换已验证：`model` 放在原 `storage` 起始 0xF20000、长度 0x60000，
  assets（0x320000/12 MB）与 coredump（0xFF0000）偏移不变。
- 结论：**方案 A 可行**；下一轮直接进入 29-1。

## 9. 最终落地：方案 B（MultiNet，2026-12-13）

方案 A（WakeNet9）的模型要进 flash 分区、AFE 常驻开销也大；真机把 WakeNet 换上去后
内部 RAM 只剩几 KB，WiFi 都起不来。最后按用户拍的板走 **方案 B：MultiNet 自定义命令词**——
不训练、不花钱、模型 2.2 MB 放 TF 卡，和三段式「唤醒 → 自动录音 → ASR」完全兼容。

| 项 | 方案 A（WakeNet9，放弃） | 方案 B（MultiNet，落地） |
|---|---|---|
| 唤醒词 | 只能用官方自带词表 | **任意中文拼音**：`ni hao jing jing`（你好鲸鲸） |
| 模型位置 | `model` 分区 286 KB（占 flash） | TF 卡 `/sdcard/srmodels/mn5q8_cn/` 2.2 MB |
| 内部 RAM | AFE + WakeNet ≈ 76 KB | 模型 + 命令表实测 **≈ 95 KB**（110 KB → 14.8 KB） |
| PSRAM | 1.06 MB | 模型常驻 2.2 MB + 共享录音环 32 KB |
| 输出 | 只有“命中/未命中” | 带命令词 id（以后可加「开灯」「睡觉」等指令） |
| 结论 | 内部 RAM 不够，回退 | **真机通过**：TTS 命中 prob 0.28~0.57，自动录音 → ASR 全链路打通 |

实现要点（对应代码 `main/voice/wake_word.c`）：

- `esp_srmodel_init("/sdcard/srmodels")` 扫卡（`CONFIG_MODEL_IN_SDCARD=y`），
  日志里的模型名是 `mn5q8_cn`；分区表完全没动。
- 命令词运行时下发：`esp_mn_commands_alloc` → `esp_mn_commands_add(1, "ni hao jing jing")`
  → `esp_mn_commands_update()`，第二遍只在 `detect()` 的 DETECTED 状态下重新 arm。
- **I2S RX 常开**：唤醒任务独占 RX，录音不再开关通道（反复 disable/enable 会把电平搞坏），
  录音时同一份 512 样本 PCM 同时推进 PSRAM 共享环（1 s），`voice_task` 从环里取。
- 唤醒任务 prio 6（必须 ≥ 本地播放，否则 detect 积压饿死 IDLE0 → task_wdt）。
- VAD：峰值 > 30‰ 连续 200 ms 算听到；800 ms 静音收尾；6 s 没人声放弃且**不送静音**
  （实测静音会被 ASR 猜成上一句）。
