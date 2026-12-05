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

## 5. 尺寸与预算（200×200 舞台）

- 单帧 PSRAM 占用：`200 * 200 * 3 = 120,000 B`。双缓冲 → **240 KB PSRAM**。
- 单帧磁盘/带宽：color ≈ 8–12 KB + mask ≈ 2–3 KB ≈ **11–15 KB**。
- 15 fps → **≈ 165–225 KB/s**，WLAN 可承受；24 fps → ≈ 264–360 KB/s，是上限参考。
- 15 个热动画 × 241 帧 × ~13 KB ≈ **47 MB** → 确认必须落 **TF 卡**，内置 8MB 分区只放 3–5 个保底动画。

---

## 6. 与 dsh-pet 的命名对齐

`name` 字段**必须**与 `dsh-pet/assets/config.jsonc` 里 `animations` 段的名字逐字相同（当前共 115 个，与 `assets/webm/*.webm` 实测 1:1）。
原因：bridge 收到 `/state` 里的 `pets.<id>.anim.name` 或菜单点播时，直接用这个名字查本地帧目录；名字对不上就退化成推流，多绕一圈并且多一次 ffmpeg 转码。
