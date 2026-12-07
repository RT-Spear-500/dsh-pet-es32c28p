# 本地动画资源包（assets pack）

热点动画**不联网**、直接从 flash 播放。这份文档是格式与流程的唯一事实来源。

> 为什么需要它：推流实测只有 **7 fps**（链路 6 KB 一帧 ≈ 90 ms，见 `bring-up.md` §4.4），
> 而板子解码一帧只要 16 ms。把热点动画搬进 flash 后**实测 23.2 fps**（目标 24），
> 且断网、开机、路由器重启都不影响。

---

## 1. 它由什么组成

| 组成 | 位置 | 说明 |
|---|---|---|
| 打包工具 | `esp32/bake/tools/pack-assets.mjs` | PC 侧：读 `assets-out/`，重编码，写 `assets.pack` |
| 资源包 | `esp32/firmware/assets.pack`（**不入库**，11 MB） | 裸二进制镜像 |
| 分区 | `partitions.csv` 的 `assets`（`data,0x40`，0x320000，12 MB） | **不是文件系统** |
| 固件读 | `esp32/firmware/main/assets/local_assets.c` | 启动读索引，播放时按帧表读 |
| 固件播 | `esp32/firmware/main/assets/local_play.c` | 绝对时间节奏推进 + 复用解码器渲染路径 |
| 烧写 | `esp32/scripts/flash-assets.ps1` | 从 partitions.csv 解析偏移，esptool 写入 |

## 2. 为什么是"裸分区"而不是 LittleFS

资源**只读、构建期生成**，没有任何运行时写入需求：

- 没有文件系统开销（簇浪费、目录项、挂载代码、掉电一致性）；
- 帧表在内存里是绝对偏移，播放时零解析；
- PC 侧一个镜像 + esptool 一次写入，比"上传 3591 个文件"可靠得多（实测写入 11.3 MB
  用 56 s，带 hash 校验）。

以后要做"设备端下载缓存长尾动画"，再加一个可写文件系统分区即可，两者互不冲突。

## 3. 格式 v3（小端，偏移都是**包内绝对偏移**）

> v1 → v2：动画名字段 32 → 48 字节（最长动画名 33 字节，32 字节会截断成半个汉字，
> bridge 就永远匹配不上、只能退回推流）。
>
> v2 → v3：每条动画多存一个**锚点** `anchor_x/anchor_y`（i16，占原来的保留位，
> 条目仍是 80 字节）。锚点 = 源画布参考点（水平中心、底边）落在本动画画布里的像素位置，
> 固件据此把所有动画钉在同一屏幕位置 —— 修「播放动画时角色随机偏移/缩小」。

```text
Header (32 B)
  u32 magic = 'DSPK'     // 'D','S','P','K' → 0x4B505344
  u16 version = 3        // v2=名字 48 字节；v3=+ 锚点
  u16 animCount          // 上限 256
  u32 totalBytes
  u32 reserved ×3

AnimEntry × animCount (80 B)
  char name[48]          // UTF-8，与 bridge 的 anim.name 完全一致
  u16 frameCount
  u8  fps
  u8  flags              // bit0 = loop（待机/呼吸类）
  u16 width, height      // 彩色平面 = 显示尺寸（统一缩放后各动画不同！）
  u16 maskW, maskH       // 遮罩存储尺寸（默认宽高各一半）
  u32 frameTableOff
  u32 dataBytes
  i16 anchorX, anchorY   // v3：源参考点(水平中心/底边)在本画布中的像素位置
  u32 reserved

FrameEntry × frameCount (16 B，紧跟该动画的动画项之后)
  u32 colorOff, u32 colorLen, u32 maskOff, u32 maskLen
```

固件行为：启动只把 `Header + AnimEntry×N`（15 KB / 115 个动画）读进内存；**开始播某个动画时**
才读它的帧表（约 4 KB）；每帧用 `esp_partition_read`（flash）或 `fseek+fread`（TF 卡）读彩色/遮罩到 PSRAM 缓冲。
不做整分区 mmap —— 省地址空间，也避开 cache 映射限制。

## 3.5 画布尺寸：用**统一缩放系数** `--k`，不要固定宽

早期用 `--width 140` 把所有动画缩到同宽，结果**角色本身**大小不一：源裁切框宽度
从 222 px（清点归档）到 632 px（蝴蝶蜜蜂环绕）差 2.85 倍，固定宽等于让特效决定角色大小，
在屏幕上就是"播不同动画时角色忽大忽小、位置还会跳"。

现在改用统一比例：`outW = round(crop.w × k)`、`outH = round(crop.h × k)`，
角色在源坐标系里多大，屏上就多大；画布宽高随内容变化（宽特效画布更宽）。

| 用途 | 命令 | k | 结果 |
|---|---|---|---|
| TF 卡（全量） | `bake.mjs --preset all --k 0.42` | 0.42 | 115 个 / 149.06 MiB，角色约 104 px 宽，最大画布 266×152 |
| flash（兜底） | `bake.mjs --preset hot --k 0.40` | 0.40 | 15 个 / 10.80 MiB |

约束：竖直可用高度只有 143 px（舞台 62..204，地面在 126+17），`k` 太大会让跳跃类动画
顶出舞台（已允许子对象溢出，但会盖到气泡区）；解码预算 41.6 ms/帧，画布越大越吃力。

**位置一致不能只靠缩放**：还要 v3 的锚点字段（`anchorX/anchorY`），固件把源参考点
钉在 `PET_GROUND_X/Y`，见 §3。

## 4. 体积：从 17.67 MiB 压到 10.80 MiB

基线（100 宽、彩色 q85、**全分辨率**遮罩）= 17.67 MiB，装不进 12 MB 分区。两刀：

| 手段 | 效果 | 代价 |
|---|---|---|
| **遮罩存半分辨率**（100×112 → 50×56） | 遮罩体积 ≈ 1/4 | 固件 2× 双线性放大；alpha 是软边，肉眼几乎无感 |
| 彩色 q85 → q70 | 体积 ≈ 72% | PSNR ≈ 35 dB（相对 q85），在 2.8" 屏上不可辨 |

实测前后（15 个动画 / 3591 帧）：

| 指标 | 基线 | 资源包 |
|---|---|---|
| 彩色 | 12.19 MiB（3.48 KB/帧） | 7.2 MiB（约 2.1 KB/帧） |
| 遮罩 | 5.49 MiB（1.56 KB/帧） | 约 2.9 MiB（半分辨率后仍按 q70） |
| 合计 | 17.67 MiB | **10.80 MiB** |
| 单帧解码 | 26 ms | **16~17 ms**（彩 10/罩 5） |

> 压缩权衡的完整曲线用 `node tools/quality-tradeoff.mjs` 现跑。要点：
> **降遮罩分辨率比降任何 JPEG 质量都划算**（体积 25%、视觉无感）；
> 彩色质量到 q65 时体积才明显下降（59%），q75 只省 14% —— 所以要么 q70 左右，要么直接 q60。

## 5. 工作流

```powershell
# 1) 烘焙（统一缩放系数；--preset all = 115 个全量，hot = 15 个热点）
cd esp32
node bake\bake.mjs --preset all --k 0.42 --jobs 6 --out assets-out-sd
node bake\bake.mjs --preset hot --k 0.40 --jobs 6 --out assets-out-flash

# 2) 打包（v3 格式，锚点由 manifest 里的 k/crop 自动算）
node bake\tools\pack-assets.mjs --src assets-out-flash --quality 70 --mask-quality 70 --max-bytes 12000000
node bake\tools\pack-assets.mjs --src assets-out-sd --quality 88 --mask-quality 88 --mask-scale 2 `
     --max-bytes 400000000 --out ..\assets-sd.pack

# 3) 烧写
#    a. 固件（分区表没改就不用 erase-flash）+ flash 兜底包
cd firmware
idf.py -p COM3 flash
cd ..\..
.\esp32\scripts\flash-assets.ps1 -Port COM3
#    b. TF 卡（全量包 + 音效）—— 卡插电脑，安全弹出后插板子
#       copy assets-sd.pack  E:\assets.pack
#       copy esp32\assets-sound\press.wav   E:\sound\duck-press.wav
#       copy esp32\assets-sound\release.wav E:\sound\duck-release.wav

# 4) 验证：串口应出现
#    sd: TF 卡已挂载：SD 58.2 GB（4-bit 20MHz，扇区 512 B）
#    assets: 本地资源包就绪：115 个动画 / 149.06 MiB（TF 卡 /sdcard/assets.pack）
#    local_play: 待机呼吸休闲：已播 240 帧，实测 24.0 fps（目标 24），单帧均 23 ms
```

bridge 侧无需任何配置：设备在 `hello.caps` 里把每个本地动画声明成 `anim:<名字>`
（插卡时 115 个、无卡 15 个），bridge 命中就**只发一条 `anim` 指令**、一个像素都不推
（日志：`动画走本地`）。这就是协议 §4 的"本地优先"。

## 6. 踩过的坑

- **改了 partitions.csv 一定要 `erase-flash`**：偏移一变，旧的 app/分区表/数据全部错位，
  现象是设备静默不启动（bootloader 都过不去），而烧写过程一切正常。
- **心跳是每 1000 tick（约 30 s）打一次**：抓 15 s 日志看不到心跳是正常的，别误判成死机。
- **半分辨率遮罩必须双线性放大**：最近邻会在角色边缘留下 2 px 锯齿台阶，2.8" 屏上很明显。
- 资源包版本号写进 header：格式改了要同时改 `PACK_VERSION` 与固件常量，
  不匹配时固件打日志并降级为"无本地资源"（推流照常），不会静默播花屏。