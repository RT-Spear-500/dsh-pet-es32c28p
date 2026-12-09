# 帧格式契约 v1（bake ⇄ bridge ⇄ firmware ⇄ pc-sim 四方共用）

> 这份文件是**四个模块之间的接口**。改它必须同步改四处，否则会出现"模拟器好好的、烧进去花屏"。
> 任何一方实现前先读这里，不要各自发明。

---

## 1. 为什么是"彩色 JPEG + 遮罩 JPEG"

源素材是 **640×360 / 24fps / VP9 + ALPHA_MODE=1** 的 WebM（已实测确认带 alpha）。设备没有 VP9 解码器，必须转码。

候选是"预合成到背景"（省掉 alpha）还是"带 alpha 合成"。选**带 alpha**，因为宠物要在气泡、菜单、灯效之上自由移动，预合成会把它钉死在固定位置。

于是每帧两个平面：

| 平面 | 内容 | 编码 | 解码后 |
|---|---|---|---|
| color | RGB | JPEG（4:2:0，质量 85） | RGB565，2 B/px |
| mask  | alpha | **JPEG 3 分量**（R=G=B=alpha，色度恒 128） | 取 R 通道当 A8，1 B/px |

> ⚠️ **mask 不能是单分量灰度 JPEG**。ESP32-S3 的 ROM 版 tjpgd（`ESP_ROM_HAS_JPEG_DECODE`）遇到
> 1 分量 JPEG 直接返回 `JDR_FMT3`（Not supported JPEG standard）—— 彩色帧解得动、遮罩全挂，
> 固件日志是 `jd_prepare 失败: 8`。而主机侧 PIL 能正常解灰度 JPEG，所以这个坑在 PC 上完全看不出来。
> 改成 3 分量后色度平面恒定，4:2:0 下几乎不占空间（体积反而比自写的灰度编码器小 15%）。

选 JPEG 而不是 PGM/PNG：设备上**只需要一个解码器**（ROM tjpgd），彩色和遮罩走同一条成熟路径；代价是比 PGM 多一次解码，但省掉一个自研解码器和一整类 bug。
> 优化预留：若实测算不过 15fps，把 mask 换成 4-bit RLE（体积降到约 1/3、解码几乎零成本），`frame-manifest` 增一个 `maskEnc` 字段即可，color 侧不动。

---

## 2. 磁盘布局（bake 产物，落在 TF 卡 / `assets-out/`）

```
assets-out/<anim-name>/
├─ manifest.json
├─ color/0000.jpg   0001.jpg   …        # 连续帧，4 位补零
└─ mask/0000.jpg    0001.jpg   …
```

`manifest.json`：

```jsonc
{
  "schema": 1,
  "name": "待机呼吸休闲",        // 与 dsh-pet 的 animations 目录里同名，是桥接点播的 key
  "srcW": 640, "srcH": 360,      // 原画尺寸
  "crop": { "x": 168, "y": 40, "w": 304, "h": 290 },  // 全片公共裁切框（原画坐标）
  "width": 200, "height": 191,   // 输出尺寸 = 缩放后的 crop 尺寸
  "frames": 241,
  "fps": 24,
  "colorEnc": { "codec": "jpeg", "quality": 85 },
  "maskEnc":  { "codec": "jpeg-gray", "quality": 70 },
  "bytes": 2451234               // 本动画总字节数，方便容量规划
}
```

**公共裁切框**：整段动画共用一个 `crop`（对 alpha 求并集包围盒，再加 2px 安全边），**保证帧间不抖动**。逐帧独立包围盒会让宠物在屏幕上"抽搐"。

---

## 3. 运行时内存布局：直接解进 `lv_image_dsc_t`

LVGL 9 的 `LV_COLOR_FORMAT_RGB565A8` 布局是 **「先整块 RGB565，再整块 A8」**，正好可以两个 JPEG 分别解到同一块缓冲的两端，**零拷贝**：

```
frame_buf (PSRAM, w*h*3 字节)
┌──────────────────────────┬──────────────────┐
│ RGB565 平面  w*h*2 字节   │ A8 平面  w*h 字节 │
└──────────────────────────┴──────────────────┘
     ▲ esp_jpeg 解 color      ▲ esp_jpeg 解 mask
```

固件侧：

```c
lv_image_dsc_t dsc = {
    .header.magic = LV_IMAGE_HEADER_MAGIC,
    .header.cf    = LV_COLOR_FORMAT_RGB565A8,
    .header.w     = m->width,
    .header.h     = m->height,
    .header.stride = m->width * 2,   /* RGB565A8 的 stride 按**彩色平面**算 */
    .data_size    = (uint32_t)m->width * m->height * 3,
    .data         = frame_buf,
};
```

> ⚠️ `stride` 填 `width*2`（彩色平面一行字节数），**不是** `width*3`。这是 LVGL 的既定语义，写错会斜切。

---

## 4. 线上格式（bridge → 设备，WebSocket 二进制帧）

一帧一个 WS 二进制消息，**小端**：

```
偏移  类型   字段
0     u8     kind = 0x01（帧）
1     u32    seq            // 单调递增，设备用它丢过期帧
5     u16    w
7     u16    h
9     u32    colorLen
13    u32    maskLen
17    …      colorJpeg[colorLen]
..    …      maskJpeg[maskLen]
```

- **设备侧丢帧策略**：解码前比对 `seq`，只处理"比当前显示的更新"的帧；解码期间到来的新帧覆盖旧帧（单槽 + 最新覆盖），**绝不排队**。慢设备表现为掉帧而不是延迟累积。
- 音频 PCM 用 `kind = 0x02`（另见 `docs/protocol.md`）。
- **静帧图片用 `kind = 0x04`**（M7.15，见 `docs/protocol.md §5`）：布局是
  `[u8 kind=0x04][u32 len][u32 show_ms][colorJpeg]`，**不透明**（只有彩色 JPEG，无遮罩）。
  它和动画帧**刻意分开**，理由有三：
  1. 图片要长期占住一块解码缓冲（展开展示几秒），不能塞进动画的双缓冲槽；
  2. 图片是低频一次性操作，不应参与 fps 自适应（把一次 50 ms 解码算进帧预算会把动画降档）；
  3. 解码落点也不同——图片解到独立的 `300×220×3` PSRAM 缓冲，不覆盖当前动画槽。
- **静态图片与动画解码必须互斥**：ROM tjpgd 的工作池全进程一份，`jd_prepare` 写、`jd_decomp` 读；
  若中间被 24 fps 动画解码插进来，工作池会被踩坏（实测症状：`jd_prepare` 成功、`jd_decomp` 返回 6）。
  设备端 `frame_decode_image()` 借用生产者锁 `s_prod` 串行化，单次代价是排队等一帧（实测整段 49~60 ms）。

---

## 5. 尺寸与预算（**以实测为准**）

**输出宽度 = 屏幕上的实际显示宽度 = 100 px**（v1 修订）。

早期烘的是 200 宽，固件用 tjpgd 的 1/2 降采样显示成 100 宽。真机实测单帧解码
**80 ms**（彩 46 / 罩 33），而 15 fps 的预算只有 66 ms —— 一半以上算力花在马上就要
丢掉的像素上，bridge 的自适应 fps 直接把推流压到 3 fps。改成"烘焙即显示尺寸"后：

| 量 | 200 宽（旧） | **100 宽（现行）** |
|---|---|---|
| 输出高度范围 | 167 ～ 261 | **84 ～ 131**（= ceil(旧高/2)） |
| 帧数 | 3,591（hot） | 3,591（不变） |
| color 单帧均值 | ≈ 10.5 KB | **≈ 3.5 KB** |
| mask 单帧均值 | ≈ 3.7 KB | **≈ 1.6 KB** |
| 单帧合计 | ≈ 14.2 KB | **≈ 5.0 KB** |
| hot 总量 | 48.58 MiB | **17.67 MiB** |
| 15 fps 带宽 | ≈ 213 KB/s | **≈ 76 KB/s** |
| 真机解码耗时 | 80 ms | **21 ms**（彩 12 / 罩 8） |

全量 115 个动画按同口径约 **120 MiB**（27,214 帧）。

**固件的内存分配按上限算，不许写死到具体动画：**

- 最大单帧原始像素 = `100 × 134 × 3 = 40,200 B`（RGB565 平面 + A8 平面）
- 双缓冲 = **≈ 78 KB PSRAM**（外加两份 160 KB 负载缓冲，防极端片源）

> 高度仍可能为奇数，且**每个动画不同**（由裁切比例决定）。固件必须按 `manifest.width/height`
> 或解码出的实际尺寸处理，不能假设固定高。

容量结论：hot 17.67 MiB 仍**建议落 TF 卡**；内置 8 MB 分区已能放下 3–5 个保底动画（体积减半后更宽裕）。
显存不够就砍：`--fps 12` 实测单动画体积约减半。

**TF 卡文件系统必须开 LFN**：目录名是中文（≤13 字符），FATFS 需要
`CONFIG_FATFS_LFN_HEAP`（或 `_STACK`），否则长中文名会被截断/打不开。

---

## 6. 与 dsh-pet 的命名对齐

`name` 字段**必须**与 `dsh-pet/assets/config.jsonc` 里 `animations` 段的名字逐字相同（当前共 115 个，与 `assets/webm/*.webm` 实测 1:1）。
原因：bridge 收到 `/state` 里的 `pets.<id>.anim.name` 或菜单点播时，直接用这个名字查本地帧目录；名字对不上就退化成推流，多绕一圈并且多一次 ffmpeg 转码。

---

## 7. 色彩空间（**解码侧必须照此处理，否则整体偏色**）

- 源 WebM 是 **BT.709 + TV range（有限范围）**。
- JPEG/JFIF 的行业约定是 **BT.601 + full range（0–255）**。
- 烘焙端已显式做矩阵转换：
  `in_color_matrix=bt709 → out_color_matrix=bt601 → out_range=pc`。
  实测不转换会偏色（PSNR 35.07 → 35.46 dB，肉眼可见偏青）。

因此：
- `esp_jpeg` 解出来的 RGB565 是**直接的显示色**，固件/模拟器**不要再做任何 YUV→RGB 或 range 变换**。
- 若拿 ffmpeg 复核某一帧颜色，不要直接比较原始 YUV 值，要先按 BT.601 全范围解。

---

## 8. 烘焙侧实现事实（不是契约，但会影响下游）

1. **ffmpeg 无法输出单通道灰度 JPEG**：本机 ffmpeg n9 的 `mjpeg` 编码器不支持 `gray8`，
   `-pix_fmt gray` 会被静默提升为三通道（ffprobe 可验证）。
   - 早期因此写了一个纯 JS baseline 灰度编码器 `lib/jpeg-gray.mjs` —— 但**方向后来反了**：
     ROM tjpgd 根本不支持 1 分量 JPEG（见 §1 的警告），单分量反而不可用。
   - 现已改为：mask 用 ffmpeg 编成 **3 分量 `yuvj420p`**（色度恒 128 → 压缩后几乎不占空间），
     固件解出来后取 **R 通道**当 A8。体积比原来的自写灰度编码器还小 15%。
   - 重编码存量产物的工具：`bake/tools/migrate-mask-rgb.mjs`（幂等，按 SOF 分量数跳过已迁移帧）。
2. **烘焙产物 = 显示分辨率**：`DEFAULT_WIDTH = 100`。存量 200 宽产物用
   `bake/tools/rescale-to-display.mjs` 迁移（同时改写 manifest 的 width/height，幂等）。
3. **Huffman 表**：color 用 ffmpeg 默认的 optimal Huffman（baseline 合规，主流解码器都认）；
   mask 若将来换更小的编码器，注意 ROM tjpgd 只支持 baseline（SOF0）、8 bit。
4. `bytes` 的定义是 **`color/` + `mask/` 的帧数据总字节**（不含 manifest 自身，约 300 B/个）。
5. 烘焙是**逐字节可复现**的（同样的输入 + `--force` 两次跑出相同哈希），所以 manifest 可以安心入库做变更追踪。
6. crop 取 alpha 阈值 **8** 而不是 0：VP9-alpha 的"透明"背景实际是被压到 1–3 的噪声，
   按 0/1 判定会得到整帧包围盒、失去裁切意义。

