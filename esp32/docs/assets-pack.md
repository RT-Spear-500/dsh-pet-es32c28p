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

## 3. 格式 v1（小端，偏移都是**包内绝对偏移**）

```text
Header (32 B)
  u32 magic = 'DSPK'     // 'D','S','P','K' → 0x4B505344
  u16 version = 1
  u16 animCount
  u32 totalBytes
  u32 reserved ×3

AnimEntry × animCount (64 B)
  char name[32]          // UTF-8，与 bridge 的 anim.name 完全一致
  u16 frameCount
  u8  fps
  u8  flags              // bit0 = loop（待机/呼吸类）
  u16 width, height      // 彩色平面 = 显示尺寸
  u16 maskW, maskH       // 遮罩存储尺寸（默认宽高各一半）
  u32 frameTableOff
  u32 dataBytes
  u32 reserved ×2

FrameEntry × frameCount (16 B，紧跟该动画的动画项之后)
  u32 colorOff, u32 colorLen, u32 maskOff, u32 maskLen
```

固件行为：启动只把 `Header + AnimEntry×N`（约 1 KB）读进内存；**开始播某个动画时**
才读它的帧表（约 4 KB）；每帧用 `esp_partition_read` 读彩色/遮罩到 PSRAM 缓冲（约 4 KB）。
不做整分区 mmap —— 省地址空间，也避开 cache 映射限制。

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
# 1) 生成资源包（默认 15 个热点动画，彩色 q70 + 遮罩半分辨率 q70）
cd esp32\bake
node tools\pack-assets.mjs
#    可选：--quality 65 / --mask-scale 3 / --only 待机呼吸休闲 / --max-bytes ...

# 2) 烧写固件与资源包（**分区表改过就必须先 erase-flash**）
cd ..\firmware
idf.py -p COM3 erase-flash flash     # 分区偏移变了，不擦片旧数据会错位
cd ..
.\scripts\flash-assets.ps1 -Port COM3

# 3) 验证：串口应出现
#    assets: 本地资源包就绪：15 个动画 / 10.80 MiB（分区 assets @0x320000，12288 KB）
#    local_play: 待机呼吸休闲：已播 240 帧，实测 23.2 fps（目标 24），单帧均 16 ms
```

bridge 侧无需任何配置：设备在 `hello.caps` 里把每个本地动画声明成 `anim:<名字>`
（本次 15 个），bridge 命中就**只发一条 `anim` 指令**、一个像素都不推
（日志：`动画走本地`）。这就是协议 §4 的"本地优先"。

## 6. 踩过的坑

- **改了 partitions.csv 一定要 `erase-flash`**：偏移一变，旧的 app/分区表/数据全部错位，
  现象是设备静默不启动（bootloader 都过不去），而烧写过程一切正常。
- **心跳是每 1000 tick（约 30 s）打一次**：抓 15 s 日志看不到心跳是正常的，别误判成死机。
- **半分辨率遮罩必须双线性放大**：最近邻会在角色边缘留下 2 px 锯齿台阶，2.8" 屏上很明显。
- 资源包版本号写进 header：格式改了要同时改 `PACK_VERSION` 与固件常量，
  不匹配时固件打日志并降级为"无本地资源"（推流照常），不会静默播花屏。
