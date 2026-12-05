# 动画烘焙管线（bake）

把 `dsh-pet/assets/webm/` 里的 640×360 / 24fps / **VP9 + ALPHA_MODE=1** 动画，烘成
**彩色 JPEG + 单通道灰度遮罩 JPEG** 的帧序列，供 ESP32-S3 用 `esp_jpeg` 解码后直接拼成
LVGL 的 `RGB565A8` 双平面。

产物格式的唯一定义在 **`esp32/docs/frame-format.md`（帧格式契约 v1）**，本目录只负责按契约生产，
不要在这里发明格式。bake ⇄ bridge ⇄ firmware ⇄ pc-sim 四方都读那份契约。

```
esp32/bake/
├─ bake.mjs            # CLI 入口：探测 → alpha 包围盒 → 编码 → manifest
├─ lib/
│  ├─ jpeg-gray.mjs    # 单通道灰度 baseline JPEG 编码器（纯 JS，为什么需要它见下）
│  └─ jsonc.mjs        # 极简 JSONC 解析（读 config.jsonc 核对名单）
└─ README.md
```

---

## 1. 依赖

| 依赖 | 版本/路径 | 说明 |
|---|---|---|
| Node.js | ≥ 18（实测 v24） | ESM，**零第三方 npm 依赖**，只用内置模块 |
| ffmpeg / ffprobe | 默认 `D:\ffmpeg-n9.0-win64-gpl-shared\bin\{ffmpeg,ffprobe}.exe` | 必须带 `libvpx-vp9`（解码 alpha）。换路径用环境变量 `FFMPEG_PATH` / `FFPROBE_PATH` 或 `--ffmpeg/--ffprobe` |

不需要 `npm install`，不需要 Python / ImageMagick。

---

## 2. 快速开始

在**仓库根目录**执行：

```powershell
# 15 个热动画（待机/点击/拖拽/碰撞/睡觉/工作状态），输出到 esp32/assets-out
node esp32/bake/bake.mjs --preset hot

# 只烤一两个动画（改参数时最常用）
node esp32/bake/bake.mjs --only 待机呼吸休闲
node esp32/bake/bake.mjs --only 待机呼吸休闲 --only 工作状态-思考冒泡

# 全部 115 个动画
node esp32/bake/bake.mjs --preset all --jobs 6

# 强制重烤（默认已有 manifest 就跳过）
node esp32/bake/bake.mjs --preset hot --force

# 省空间：12fps + 输出到别的目录（输出体积约减半）
node esp32/bake/bake.mjs --preset hot --fps 12 --out esp32/assets-out-12fps
```

其他参数：

| 参数 | 默认 | 说明 |
|---|---|---|
| `--preset <hot\|all>` | `hot` | 预置集合；`hot` = 15 个热动画，`all` = 磁盘全部 webm（115 个） |
| `--only <名字>` | — | 只烤指定动画，可重复或逗号分隔；给出时忽略 `--preset` |
| `--out <目录>` | `esp32/assets-out` | 输出目录；相对路径按**仓库根**解析 |
| `--width <像素>` | `200` | 输出宽，高按裁切框等比取整 |
| `--fps <数字>` | 沿用源（24） | 降帧省体积；用 ffmpeg `fps` 滤镜重采样 |
| `--jobs <并发>` | `4` | 同时处理几条动画 |
| `--force` | 关 | 忽略已有 `manifest.json`，强制重烤 |
| `--src <目录>` | `dsh-pet/assets/webm` | 源 webm 目录（一般不用改） |
| `--help` | — | 用法 |

退出码：`0` 全部成功；`1` 有动画失败（会列出失败名单与原因）；`2` 参数/依赖错误；`130` 被 Ctrl+C 中断。

---

## 3. 输出结构（严格按契约 §2）

```
esp32/assets-out/<动画名>/
├─ manifest.json
├─ color/0000.jpg 0001.jpg …     # 彩色 JPEG，4:2:0，IJG 质量 85
└─ mask/0000.jpg  0001.jpg …     # 单通道灰度 JPEG，IJG 质量 70
```

`<动画名>` 与 `dsh-pet/assets/config.jsonc` 的 `animations` 名字逐字一致（中文目录名，Windows 下
用 Node `spawn` 参数数组传递，不经过 shell，不会乱码）。帧号从 `0000` 连续到 `frames-1`。

`manifest.json` 示例（实测产物）：

```json
{
  "schema": 1,
  "name": "待机呼吸休闲",
  "srcW": 640,
  "srcH": 360,
  "crop": { "x": 192, "y": 56, "w": 248, "h": 278 },
  "width": 200,
  "height": 224,
  "frames": 241,
  "fps": 24,
  "colorEnc": { "codec": "jpeg", "quality": 85 },
  "maskEnc": { "codec": "jpeg-gray", "quality": 70 },
  "bytes": 3490145
}
```

- `crop`：**全片共用**的裁切框（原画坐标）。对整段动画所有帧的 alpha 求并集包围盒，外扩 2px，
  四边取偶；逐帧独立包围盒会让宠物在屏幕上抖。
- `width × height`：缩放后的输出尺寸（`height = round(crop.h * width / crop.w)`，所以高度随各动画
  的裁切框比例变化，不固定是 200）。
- `bytes`：本动画 `color/` + `mask/` 的**帧数据总字节数**（不含 `manifest.json` 自身，便于按帧容量规划）。
- 也已实测确认：`color/*.jpg` 为 `mjpeg / yuvj420p / 3 component / full range`，
  `mask/*.jpg` 为 `mjpeg / gray / 1 component`（即 A8 平面），两者像素尺寸完全一致。

---

## 4. 烘焙流程（每条动画）

1. **ffprobe 探测**：`-c:v libvpx-vp9` 强制按 alpha 解码流探测，读到 640×360、24fps、时长、`yuva420p`。
   > 不带 `-c:v libvpx-vp9` 时 ffprobe 只报 `yuv420p`，alpha 平面根本看不到。
2. **第一趟解码——alpha 并集包围盒**：把 alpha 解成 gray8 raw 流从管道送入 Node，逐行流式统计
   所有帧 alpha 的全局 min/max（约 55MB/动画，实测 0.2~0.5s/动画），不落盘。
3. **第二趟解码——一次出两个流**：同一次 ffmpeg 解码里 `split` 成两路：
   - 彩色：`crop → scale(lanczos) → yuvj420p → JPEG(q≈85)` 写入 `color/`；
   - alpha：`alphaextract → crop → scale(lanczos) → gray8 raw` 从 stdout 交给 Node，
     由 `lib/jpeg-gray.mjs` 编成单通道灰度 JPEG 写入 `mask/`。
   两路用**同一套 crop/scale 参数**，天然像素级对齐（实测质心偏差 < 0.03px，±4px 平移搜索最优解恒为 (0,0)）。
4. **写 `manifest.json`**：最后一步原子写（先 `.tmp` 再 rename），所以「manifest 存在」= 产物完整。
   已存在且未 `--force` 时直接跳过（断点续跑）。

**为什么 mask 不用 ffmpeg 自己编？** 本机 ffmpeg n9 的 `mjpeg` 编码器只支持
`yuvj420p / yuvj422p / yuvj444p / yuv420p / yuv422p / yuv444p`，**没有 gray8**。即使
`-pix_fmt gray`，它也会静默提升成三通道 `yuvj444p` 再编码——解码回来是 RGB，不是 A8，
直接违反契约（"mask = 1 channel 灰度 JPEG → 解码后 A8"）。所以 mask 平面用仓库内自带的
纯 JS baseline JPEG 编码器（标准亮度量化表 + ITU-T T.81 Annex K 标准 Huffman 表，IJG 质量 70）。
它输出的就是标准单分量 baseline JPEG，ffmpeg/Pillow 都能解，`esp_jpeg`（libjpeg-turbo）同样可解。

**为什么解码两趟？** 公共裁切框必须等整段 alpha 都看完才能定，而定裁切框前无法只解码一次就同时
写裁切后的 color/mask。两趟的代价是 VP9 解码多一次（实测约占单动画耗时 1/4），换来的是零临时
大文件、帧间不抖动、mask 真正单通道。若以后想再快，可以把第一趟并进第二趟的 alpha 管道，但会
让「先裁后编」的逻辑变复杂，当前 2s/动画的烘焙速度足够。

---

## 5. 质量与色彩

- **彩色质量**：契约 IJG 85。ffmpeg 的 `-q:v` 是 1~31 的 qscale 不是 IJG 质量，脚本用
  实测标定的映射 `qscale = round((105 − quality) / 5)`（q85→4）。
  标定数据（200×224 典型帧，与 Pillow 编码对比 PSNR）：
  `-q:v 3 ≈ IJG 90（37.2dB vs Pillow 37.4dB）`、`-q:v 4 ≈ IJG 85（35.5 vs 35.2dB）`、
  `-q:v 5 ≈ IJG 80（34.2 vs 33.6dB）`。
- **色彩矩阵**：源是 BT.709 电视范围（`color_space=bt709, color_range=tv`），而 JPEG/JFIF 约定
  BT.601 全范围。scale 滤镜里显式做 `in_color_matrix=bt709:out_color_matrix=bt601:out_range=pc`
  （实测比不转换 PSNR 高 0.4dB、肉眼不偏色）。源若是 BT.601 会自动换参数，未知则只做范围转换。
- **遮罩质量**：IJG 70，直接喂自研编码器；实测与 Pillow q70 几乎一致
  （同帧 PSNR 40.03dB vs 40.04dB，字节 3539 vs 3544）。
- **alpha 阈值**：并集包围盒按 `alpha > 8` 判定（VP9-alpha 的透明背景普遍被压成 1~3 的噪声，
  实测阈值 8 能滤掉背景噪声又不伤软边；外扩 2px 安全边兜住软边像素）。

---

## 6. 实测数据（本机：Windows / 16 逻辑核）

### 15 个热动画（`--preset hot --jobs 4`，实测）

| 动画 | 帧数 | 输出尺寸 | color 均值 | mask 均值 | 总大小 |
|---|---|---|---|---|---|
| 待机呼吸休闲 | 241 | 200×224 | 10851 B | 3631 B | 3.33 MB |
| 点击回应-开心跃动 | 241 | 200×230 | 9677 B | 3586 B | 3.05 MB |
| 点击回应-害羞惊讶 | 241 | 200×167 | 7330 B | 2754 B | 2.32 MB |
| 点击回应-傲娇生气 | 241 | 200×240 | 10291 B | 3597 B | 3.19 MB |
| 点击回应-挠痒咯咯笑 | 241 | 200×233 | 11032 B | 3769 B | 3.40 MB |
| 点击回应-元气挥手 | 241 | 200×261 | 12469 B | 4049 B | 3.80 MB |
| 被鼠标拖拽悬空反馈 | 241 | 200×244 | 11225 B | 3753 B | 3.44 MB |
| 碰撞回应-眩晕扶额 | **217** | 200×252 | 11625 B | 4198 B | 3.27 MB |
| 睡觉-开始 | 241 | 200×241 | 10900 B | 3587 B | 3.33 MB |
| 睡觉-循环 | 241 | 200×201 | 7649 B | 2966 B | 2.44 MB |
| 睡觉-起来 | 241 | 200×218 | 9591 B | 3403 B | 2.99 MB |
| 工作状态-思考冒泡 | 241 | 200×223 | 11245 B | 4025 B | 3.51 MB |
| 工作状态-忙碌点按 | 241 | 200×241 | 10505 B | 4038 B | 3.34 MB |
| 工作状态-清点归档 | 241 | 200×247 | 12565 B | 4048 B | 3.82 MB |
| 工作状态-原地踱步张望 | 241 | 200×229 | 10551 B | 3997 B | 3.34 MB |
| **合计** | **3591** | — | **10493 B** | **3690 B** | **48.57 MiB** |

- 总字节 **50,930,769 B = 48.57 MiB**（color 35.93 MiB + mask 12.64 MiB），每帧平均 14.2 KB。
- 墙钟 **9.5 s**（15 个、并发 4）；单动画 1.5~2.9 s（平均 2.4 s）；`--force` 重烤结果逐字节可复现。
- 对照契约 §5「15 个热动画约 47MB（40–50MB）」：在区间内（比 45MB 中值高 7.9%）。
  其中 mask 实际约 3.7 KB/帧，比契约估计的 2–3 KB 偏高；color 10.5 KB/帧在 8–12 KB 内。
  原因：alpha 是带软边/半透明特效的灰度图，q70 下比"硬边剪影"难压。若 TF 卡紧张，用 `--fps 12`
  可把总量压到约一半（实测单动画 120 帧 1.22 MB）。
- 单动画耗时拆分（典型）：ffprobe ~0.1 s + alpha 包围盒 ~0.3 s + 彩色编码 ~0.9 s + 遮罩编码 ~0.9 s
  （并发 4 时这些阶段互相重叠）。

### 全量 115 个（`--preset all --jobs 4`，实测）

- **115/115 全部成功**，墙钟 **69.1 s**，0 失败 0 警告；输出 27,214 帧，**325.82 MiB**
  （color 238.64 MiB + mask 87.18 MiB），每帧平均 12.3 KB、每动画平均 2.83 MB。
- 帧数不是写死 241：实测 110 个 241 帧、3 个 123 帧、1 个 118 帧、1 个 217 帧（源片本身更短），
  脚本按实际解码帧数写 manifest。
- 输出高度范围 105~267 px（各动画裁切框比例不同），固件必须按 `manifest.width/height` 用，不能写死。
- 容量规划参考：TF 卡装下全部 115 个约需 **326 MB**；只装 15 个热动画约 **49 MB**，
  内置 8MB 分区按契约只能放 2~3 个保底动画（按每动画 2.3~3.8 MB）。

### 视觉/定量校验（已实际执行）

- 把 `color/0100.jpg` + `mask/0100.jpg`（当 alpha）合成 PNG 后用肉眼看：人物轮廓、发丝、蕾丝头饰、
  表情气泡与 sparkle 都与遮罩贴合，无缺块/无背景渗色；2× 放大看边缘也没有明显黑边。
- 定量：mask 与源 alpha 的 PSNR 38.7~40.6 dB（JPEG q70 正常水平）、质心偏差 <0.03 px、
  ±4px 平移搜索最优解恒为 (0,0)；color 与源 RGB 的 PSNR 34.8~36.2 dB。

---

## 7. 断点续跑 / 重烤

- 默认：`<out>/<名字>/manifest.json` 存在即跳过（会打印跳过的帧数与体积）。
- `--force`：删掉该动画的旧 `color/`、`mask/` 重烤（不会动其它动画）。
- 单条动画失败会自动重试一次；仍失败则该动画记为失败、继续烤其它动画，最后以退出码 1 结束并列出失败名单。
- Ctrl+C：终止所有 ffmpeg 子进程，未完成的动画不会留下 manifest（下次会重烤），已完成的保留。

---

## 8. 常见问题

**Q：ffmpeg 找不到 / 想换版本？**
`--ffmpeg <路径>` / `--ffprobe <路径>`，或环境变量 `FFMPEG_PATH` / `FFPROBE_PATH`。必须带 `libvpx-vp9`。

**Q：中文动画名会不会乱码/找不到文件？**
不会。子进程用 Node `spawn(cmd, args数组)`（Windows 走 `CreateProcessW`，UTF-16），不经过 shell，
不依赖控制台代码页；`windowsHide: true` 不弹窗。ffprobe 元数据用 `-of json` 解析，不解析人读文本。

**Q：为什么 mask 是脚本自己编的，不是 ffmpeg？**
见 §4：本机 ffmpeg 的 mjpeg 编码器不支持 gray8，会静默输出三通道 JPEG，设备侧按 A8 用会错位。
自研编码器只做单分量 baseline JPEG，标准量化/Huffman 表，解码端兼容性最好。

**Q：为什么输出高度不是 200？**
契约的 200×191 是示例：`width` 固定 200，`height` 按该动画公共裁切框的宽高比等比取整，
所以每条动画不同（167~261 都出现过）。固件必须读 `manifest.width/height`，不能写死 200×200。

**Q：为什么不同动画的 crop 不一样、有的高度很大？**
crop 是每条动画自己的 alpha 并集包围盒 + 2px，再取偶。素材本身有的大动作（举手/跳跃/头顶气泡）
会让包围盒变高，输出就更高；这是这套格式的预期行为。

**Q：`bytes` 为什么和「整个目录大小」差几百字节？**
`bytes` 只算 `color/` + `mask/` 的帧数据，不含 `manifest.json` 自身（约 300 B），方便按帧做容量规划。

**Q：manifest 会入库吗？**
契约同目录的 `<名字>/manifest.json` 是给 bridge/firmware 读的烘焙清单。仓库 `.gitignore` 目前
把整个 `esp32/assets-out/` 忽略了（`!esp32/assets-out/**/manifest.json` 因为父目录被忽略而不生效），
若需要入库清单，得让 lead 调 `.gitignore`（例如 `esp32/assets-out/*` + `!esp32/assets-out/*/`），
本目录不负责改仓库根文件。

**Q：能只重烤某一条吗？**
`node esp32/bake/bake.mjs --only 动画名 --force`。
