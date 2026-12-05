# 帧格式契约 v1（bake ⇄ bridge ⇄ firmware ⇄ pc-sim 四方共用）

> 这份文件是**四个模块之间的接口**。改它必须同步改四处，否则会出现"模拟器好好的、烧进去花屏"。
> 任何一方实现前先读这里，不要各自发明。

---

## 1. 为什么是"彩色 JPEG + 灰度 JPEG 遮罩"

源素材是 **640×360 / 24fps / VP9 + ALPHA_MODE=1** 的 WebM（已实测确认带 alpha）。设备没有 VP9 解码器，必须转码。

候选是"预合成到背景"（省掉 alpha）还是"带 alpha 合成"。选**带 alpha**，因为宠物要在气泡、菜单、灯效之上自由移动，预合成会把它钉死在固定位置。

于是每帧两个平面：

| 平面 | 内容 | 编码 | 解码后 |
|---|---|---|---|
| color | RGB | JPEG（4:2:0） | RGB565，2 B/px |
| mask  | alpha | **JPEG 灰度**（1 channel） | A8，1 B/px |

选灰度 JPEG 而不是 PGM/PNG：设备上**只需要 `esp_jpeg` 一个解码器**，亮度和色度都走同一条成熟路径；代价是比 PGM 多一次解码，比 1-bit RLE 大一点，但省掉一个自研解码器和一整类 bug。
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

---

## 5. 尺寸与预算（**以实测为准，不要按 200×200 硬算**）

⚠️ 这是烘焙实测后修正过的版本。原先按"每帧 200×200"估算是**错的**：
输出高度由各动画的裁切比例决定，**每个动画不一样**，且可能为奇数。

实测（`--preset hot`，200 宽）：

| 量 | 实测值 |
|---|---|
| 输出高度范围 | **167 ～ 261 px**（hot）；全量 105 ～ 267 |
| 帧数 | 多数 241，但有 **217**（`碰撞回应-眩晕扶额`）；全量还有 123 / 118 的短片 |
| hot 总帧数 | **3,591**（不是 15×241=3,615） |
| color 单帧均值 | ≈ 10.5 KB / 帧 |
| mask 单帧均值 | **≈ 3.7 KB / 帧**（比预估的 2–3 KB 大） |
| 单帧合计 | **≈ 14.2 KB** |
| hot 总量 | **48.58 MiB**（color 35.9 + mask 12.6） |
| 全量 115 个 | **325.8 MiB**（27,214 帧，实测 69 s） |

**固件的内存分配必须读 `manifest.width/height`，不许写死常量：**

- hot 里最大单帧 = `200 × 261 × 3 = 156,600 B`
- 双缓冲 = **≈ 306 KB PSRAM**（原先估的 240 KB 不够）
- 建议实现：按 156,600 B × 2 预分配，或按"当前动画的 w*h*3"动态分配（切动画时重配）

带宽：15 fps × 14.2 KB ≈ **213 KB/s**；24 fps ≈ 341 KB/s（上限参考）。

容量结论不变但更紧：hot 48.58 MiB → **确认必须落 TF 卡**；内置 8 MB 分区只放 3–5 个保底动画。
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
   `-pix_fmt gray` 会被静默提升为 `yuvj444p` 三通道（ffprobe 可验证），
   那样解出来是 3 通道，A8 平面会错位。
   → 因此 mask 由 `esp32/bake/lib/jpeg-gray.mjs`（仓库内纯 JS baseline 灰度编码器，
   标准 T.81 表）编码；输出可被 libjpeg-turbo / ffmpeg / Pillow 正常解码，
   实测与 Pillow q70 同帧 PSNR 40.03 vs 40.04 dB、字节 3539 vs 3544。
2. **Huffman 表**：color 用 ffmpeg 默认的 optimal Huffman（baseline 合规，主流解码器都认）；
   mask 用 JPEG Annex K 标准表。
   如果固件将来换成只认标准表的极小解码器，color 需要加 `-huffman default`（体积 +3.3%）。
3. `bytes` 的定义是 **`color/` + `mask/` 的帧数据总字节**（不含 manifest 自身，约 300 B/个）。
4. 烘焙是**逐字节可复现**的（同样的输入 + `--force` 两次跑出相同哈希），所以 manifest 可以安心入库做变更追踪。
5. crop 取 alpha 阈值 **8** 而不是 0：VP9-alpha 的"透明"背景实际是被压到 1–3 的噪声，
   按 0/1 判定会得到整帧包围盒、失去裁切意义。

