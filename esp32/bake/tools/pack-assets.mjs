/**
 * @file pack-assets.mjs
 * @brief 把热点动画打成**一个自包含的二进制资源包**，烧进 ESP32 的 `assets` 分区。
 *
 * 【为什么是"裸分区 + 自定义格式"而不是 littlefs】
 * 资源是**只读、构建期生成**的，没有任何运行时写入需求：
 *   - 裸分区没有文件系统开销（FAT/LittleFS 每个文件都有簇浪费、目录项、挂载代码）；
 *   - 顺序读即可，帧表在内存里做成绝对值偏移，播放时零解析；
 *   - PC 侧一个 10 MB 镜像 + esptool 一次写入，比"上传 3591 个文件"可靠得多。
 * 以后要做"设备端下载缓存长尾动画"，再加一个可写文件系统分区即可，互不冲突。
 *
 * 【体积从哪来、往哪省】（实测，见 docs/bring-up.md 第 5 批）
 *   基线（100 宽 q85 + 全分辨率遮罩）hot 集合 17.67 MiB，装不进 12 MB 分区。
 *   两刀砍下去：
 *     1. 遮罩存**半分辨率**：alpha 是软边，面积降到 1/4，固件侧 2× 双线性放大，
 *        视觉几乎无损（比降质量的代价小一个数量级）；
 *     2. 彩色降到 q70/q72：相对 q85 体积约 72%，PSNR 仍在 35 dB 以上。
 *
 * 【格式 v1】小端；所有 offset 都是**包内绝对偏移**
 *   Header (32 B)
 *     u32 magic   = 'DSPK'  ('D','S','P','K' → 0x4B505344)
 *     u16 version = 1
 *     u16 animCount
 *     u32 totalBytes
 *     u32 reserved
 *     u32 reserved2
 *     u32 reserved3
 *   AnimEntry × animCount (64 B each)
 *     char name[32]        （UTF-8，NUL 补齐）
 *     u16 frameCount
 *     u8  fps
 *     u8  flags            （bit0 = loop）
 *     u16 width, height    （彩色平面尺寸 = 显示尺寸）
 *     u16 maskW, maskH     （遮罩存储尺寸，通常是一半）
 *     u32 frameTableOff    （该动画的帧表偏移）
 *     u32 dataBytes        （该动画所有帧的数据字节数）
 *     u32 reserved[2]
 *   FrameEntry × frameCount (16 B each)
 *     u32 colorOff, u32 colorLen, u32 maskOff, u32 maskLen
 *
 * 用法（在 esp32/bake 目录下）：
 *   node tools/pack-assets.mjs                       # 默认全部 15 个热点动画
 *   node tools/pack-assets.mjs --quality 72          # 彩色质量
 *   node tools/pack-assets.mjs --mask-scale 2        # 遮罩缩小倍数（2 = 半分辨率）
 *   node tools/pack-assets.mjs --only 待机呼吸休闲    # 只打一个（调试用）
 *   node tools/pack-assets.mjs --out ../firmware/assets.pack
 */

import { execFile } from 'node:child_process';
import {
  copyFileSync,
  existsSync,
  mkdirSync,
  readFileSync,
  readdirSync,
  rmSync,
  statSync,
  writeFileSync,
} from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { promisify } from 'node:util';

const execFileAsync = promisify(execFile);
const HERE = path.dirname(fileURLToPath(import.meta.url));
const BAKE_DIR = path.resolve(HERE, '..');
const ESP32_DIR = path.resolve(BAKE_DIR, '..');
const FFMPEG = process.env.FFMPEG ?? 'D:\\ffmpeg-n9.0-win64-gpl-shared\\bin\\ffmpeg.exe';

const HEADER_BYTES = 32;
const ANIM_ENTRY_BYTES = 80;
const FRAME_ENTRY_BYTES = 16;
const MAGIC = 0x4b505344; // 'DSPK'
const VERSION = 3; /* v3：+ 每动画锚点（源坐标 → 画布像素），修「角色忽大忽小/随机偏移」 */

const NAME_BYTES = 48;
const FLAG_LOOP = 1 << 0;

/** 完整热点集（与 bridge 侧 `isLoopAnimation` 的语义一致：待机/呼吸/循环类无限循环）。 */
const LOOP_PATTERN = /循环|待机|呼吸|idle/i;

const args = process.argv.slice(2);
function argValue(name, fallback) {
  const i = args.indexOf(name);
  return i >= 0 && args[i + 1] !== undefined ? args[i + 1] : fallback;
}

const ASSETS_DIR = path.resolve(ESP32_DIR, argValue('--src', 'assets-out'));
const outPath = path.resolve(ESP32_DIR, 'firmware', argValue('--out', 'assets.pack'));
const colorQuality = Number(argValue('--quality', 70));
const maskQuality = Number(argValue('--mask-quality', 70));
const maskScale = Number(argValue('--mask-scale', 2));
const only = argValue('--only', null);
const limitBytes = Number(argValue('--max-bytes', String(12 * 1024 * 1024)));
const workDir = path.join(BAKE_DIR, '.pack-work');

/** IJG 质量 → ffmpeg mjpeg 的 -q:v（线性近似 IJG ≈ 105 − 5×q，见 bake.mjs）。 */
const ijgToQscale = (q) => Math.max(1, Math.min(31, Math.round((105 - q) / 5)));

/**
 * 把整个帧目录按目标尺寸/质量重编码到临时目录。
 * @returns {Promise<{dir:string, sizes:number[]}>} 每帧字节数（按帧序）
 */
async function encodeSequence(srcDir, dstDir, scaleDiv, ijg) {
  rmSync(dstDir, { recursive: true, force: true });
  mkdirSync(dstDir, { recursive: true });
  const vf = scaleDiv > 1 ? `scale=trunc(iw/${scaleDiv}/2)*2:trunc(ih/${scaleDiv}/2)*2:flags=lanczos` : null;
  await execFileAsync(
    FFMPEG,
    [
      '-y', '-hide_banner', '-loglevel', 'error',
      '-start_number', '0', '-i', path.join(srcDir, '%04d.jpg'),
      ...(vf ? ['-vf', vf] : []),
      '-pix_fmt', 'yuvj420p', '-q:v', String(ijgToQscale(ijg)),
      '-start_number', '0', path.join(dstDir, '%04d.jpg'),
    ],
    { windowsHide: true, maxBuffer: 16 * 1024 * 1024 },
  );
  const files = readdirSync(dstDir).filter((f) => f.endsWith('.jpg')).sort();
  const sizes = files.map((f) => statSync(path.join(dstDir, f)).size);
  return { dir: dstDir, sizes };
}

/** 读 JPEG 尺寸（解析 SOF 段，够用且不依赖第三方库）。 */
function jpegSize(buf) {
  let i = 2;
  while (i + 9 < buf.length) {
    if (buf[i] !== 0xff) {
      i += 1;
      continue;
    }
    const marker = buf[i + 1];
    if (marker === 0xd8 || marker === 0xd9 || (marker >= 0xd0 && marker <= 0xd7)) {
      i += 2;
      continue;
    }
    const len = buf.readUInt16BE(i + 2);
    if (marker >= 0xc0 && marker <= 0xcf && marker !== 0xc4 && marker !== 0xc8 && marker !== 0xcc) {
      return { height: buf.readUInt16BE(i + 5), width: buf.readUInt16BE(i + 7) };
    }
    i += 2 + len;
  }
  throw new Error('不是合法 JPEG（找不到 SOF）');
}

const animDirs = readdirSync(ASSETS_DIR, { withFileTypes: true })
  .filter((e) => e.isDirectory())
  .map((e) => path.join(ASSETS_DIR, e.name))
  .filter((d) => existsSync(path.join(d, 'manifest.json')) && existsSync(path.join(d, 'color')))
  .filter((d) => only === null || path.basename(d) === only)
  .sort((a, b) => path.basename(a).localeCompare(path.basename(b), 'zh'));

if (animDirs.length === 0) {
  console.error(`没有可打包的动画（目录 ${ASSETS_DIR}）`);
  process.exit(1);
}

console.log(
  `打包 ${animDirs.length} 个动画：彩色 q${colorQuality}，遮罩 q${maskQuality} 缩小 ${maskScale}× → ${outPath}\n`,
);

rmSync(workDir, { recursive: true, force: true });
mkdirSync(workDir, { recursive: true });

/** @type {{name:string, manifest:any, colorDir:string, colorSizes:number[], maskDir:string, maskSizes:number[], maskW:number, maskH:number}[]} */
const packed = [];

for (const dir of animDirs) {
  const manifest = JSON.parse(readFileSync(path.join(dir, 'manifest.json'), 'utf8'));
  const tag = path.basename(dir);
  const color = await encodeSequence(path.join(dir, 'color'), path.join(workDir, `${tag}-c`), 1, colorQuality);
  const mask = await encodeSequence(path.join(dir, 'mask'), path.join(workDir, `${tag}-m`), maskScale, maskQuality);
  if (color.sizes.length !== mask.sizes.length) {
    console.error(`  ✗ ${tag}: 彩色 ${color.sizes.length} 帧 vs 遮罩 ${mask.sizes.length} 帧，不一致`);
    process.exit(1);
  }
  const firstMask = readFileSync(path.join(mask.dir, '0000.jpg'));
  const ms = jpegSize(firstMask);
  const totalKB = (color.sizes.reduce((a, b) => a + b, 0) + mask.sizes.reduce((a, b) => a + b, 0)) / 1024;
  console.log(
    `  ${tag.padEnd(18, ' ')} ${manifest.width}x${manifest.height} ${String(color.sizes.length).padStart(3)} 帧 ` +
      `彩色 ${(color.sizes.reduce((a, b) => a + b, 0) / 1024).toFixed(0).padStart(5)} KB + ` +
      `遮罩 ${(mask.sizes.reduce((a, b) => a + b, 0) / 1024).toFixed(0).padStart(4)} KB ` +
      `(${ms.width}x${ms.height}) = ${totalKB.toFixed(0)} KB`,
  );
  /* 锚点换算：源画布上的参考点（水平中心、底边）落到本动画画布里的像素位置。
   * 所有动画共用同一源坐标系，所以按"源坐标 × 统一缩放系数"摆放就能保证
   * 角色在屏幕上位置一致 —— 这正是修"播放动画时角色随机偏移/缩小"的关键。
   *   k 从 manifest.k 取（统一缩放模式）；老产物没有 k 时按 width/crop.w 反推。 */
  const k = Number(manifest.k) > 0 ? Number(manifest.k) : manifest.width / manifest.crop.w;
  const srcW = Number(manifest.srcW) || 640;
  const srcH = Number(manifest.srcH) || 360;
  const refX = srcW / 2;
  const refY = srcH;
  const anchorX = Math.round((refX - manifest.crop.x) * k);
  const anchorY = Math.round((refY - manifest.crop.y) * k);
  if (Math.abs(anchorX) > 32000 || Math.abs(anchorY) > 32000) {
    throw new Error(`${tag} 锚点超出 i16：${anchorX},${anchorY}`);
  }

  packed.push({
    name: tag,
    manifest,
    colorDir: color.dir,
    colorSizes: color.sizes,
    maskDir: mask.dir,
    maskSizes: mask.sizes,
    maskW: ms.width,
    maskH: ms.height,
    anchorX,
    anchorY,
  });
}

// ── 布局计算 ──
const totalFrames = packed.reduce((s, a) => s + a.colorSizes.length, 0);
const indexBytes = HEADER_BYTES + packed.length * ANIM_ENTRY_BYTES + totalFrames * FRAME_ENTRY_BYTES;
let cursor = indexBytes;
const animations = packed.map((a) => {
  const frameTableOff = cursor;
  cursor += a.colorSizes.length * FRAME_ENTRY_BYTES;
  const dataStart = cursor;
  const frames = [];
  let off = dataStart;
  for (let i = 0; i < a.colorSizes.length; i++) {
    const colorOff = off;
    off += a.colorSizes[i];
    const maskOff = off;
    off += a.maskSizes[i];
    frames.push({ colorOff, colorLen: a.colorSizes[i], maskOff, maskLen: a.maskSizes[i] });
  }
  cursor = off;
  return { ...a, frameTableOff, frames, dataBytes: off - dataStart };
});

const totalBytes = cursor;
console.log(
  `\n合计：${packed.length} 个动画 / ${totalFrames} 帧 / ${(totalBytes / 1024 / 1024).toFixed(2)} MiB` +
    `（索引 ${(indexBytes / 1024).toFixed(0)} KB）`,
);
if (totalBytes > limitBytes) {
  console.error(
    `✗ 超出分区上限：需要 ${(totalBytes / 1024 / 1024).toFixed(2)} MiB > ${(limitBytes / 1024 / 1024).toFixed(2)} MiB\n` +
      `  调小 --quality / --mask-quality，或调大 --max-bytes（要先改 partitions.csv）。`,
  );
  process.exit(1);
}

// ── 写出 ──
const buf = Buffer.alloc(totalBytes);
buf.writeUInt32LE(MAGIC, 0);
buf.writeUInt16LE(VERSION, 4);
buf.writeUInt16LE(animations.length, 6);
buf.writeUInt32LE(totalBytes, 8);

let entryOff = HEADER_BYTES;
for (const a of animations) {
  buf.fill(0, entryOff, entryOff + ANIM_ENTRY_BYTES);
  /* 按 UTF-8 字符边界截断：直接切字节会留下半个汉字，名字就再也匹配不上了。 */
  let nameBuf = Buffer.from(a.name, 'utf8');
  if (nameBuf.length > NAME_BYTES - 1) {
    let cut = NAME_BYTES - 1;
    while (cut > 0 && (nameBuf[cut] & 0xc0) === 0x80) cut--;
    nameBuf = nameBuf.subarray(0, cut);
    console.warn(`  警告：动画名超过 ${NAME_BYTES - 1} 字节，已截断为 "${nameBuf.toString('utf8')}"`);
  }
  nameBuf.copy(buf, entryOff, 0, nameBuf.length);
  buf.writeUInt16LE(a.colorSizes.length, entryOff + 48);
  buf.writeUInt8(Math.round(a.manifest.fps) || 24, entryOff + 50);
  buf.writeUInt8(LOOP_PATTERN.test(a.name) ? FLAG_LOOP : 0, entryOff + 51);
  buf.writeUInt16LE(a.manifest.width, entryOff + 52);
  buf.writeUInt16LE(a.manifest.height, entryOff + 54);
  buf.writeUInt16LE(a.maskW, entryOff + 56);
  buf.writeUInt16LE(a.maskH, entryOff + 58);
  buf.writeUInt32LE(a.frameTableOff, entryOff + 60);
  buf.writeUInt32LE(a.dataBytes, entryOff + 64);
    /* v3 锚点：源参考点（水平中心/底边）在本动画画布中的像素位置（i16） */
    buf.writeInt16LE(a.anchorX, entryOff + 68);
    buf.writeInt16LE(a.anchorY, entryOff + 70);
  entryOff += ANIM_ENTRY_BYTES;
}

for (const a of animations) {
  let ft = a.frameTableOff;
  for (const f of a.frames) {
    buf.writeUInt32LE(f.colorOff, ft);
    buf.writeUInt32LE(f.colorLen, ft + 4);
    buf.writeUInt32LE(f.maskOff, ft + 8);
    buf.writeUInt32LE(f.maskLen, ft + 12);
    ft += FRAME_ENTRY_BYTES;
  }
}

/** 按帧表把每帧的彩色/遮罩 JPEG 原始字节写进包内对应偏移。 */
for (const a of animations) {
  for (let i = 0; i < a.frames.length; i++) {
    const f = a.frames[i];
    const colorBytes = readFileSync(path.join(a.colorDir, `${String(i).padStart(4, '0')}.jpg`));
    const maskBytes = readFileSync(path.join(a.maskDir, `${String(i).padStart(4, '0')}.jpg`));
    if (colorBytes.length !== f.colorLen || maskBytes.length !== f.maskLen) {
      throw new Error(`${a.name} 帧 ${i} 尺寸与帧表不符`);
    }
    colorBytes.copy(buf, f.colorOff);
    maskBytes.copy(buf, f.maskOff);
  }
}

mkdirSync(path.dirname(outPath), { recursive: true });
writeFileSync(outPath, buf);
rmSync(workDir, { recursive: true, force: true });

console.log(`✓ 已写出 ${outPath}（${statSync(outPath).size} B）`);
console.log('  烧写：esp32/scripts/flash-assets.ps1（按 partitions.csv 的 assets 偏移）');