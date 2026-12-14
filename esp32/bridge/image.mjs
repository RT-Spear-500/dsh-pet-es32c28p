/**
 * image.mjs — 桌面表情包 PNG → 设备静帧图片（JPEG，二进制 kind=0x04）。
 *
 * 为什么由 bridge 做格式转换：
 *   - 设备端只认 **JPEG**（ROM tjpgd 解码，和动画帧同一条解码器）；表情包在桌面端是
 *     384x384 PNG（100~270 KB），设备既没有 PNG 解码器，也没必要为此加一个；
 *   - 设备不解码后缩放（LVGL 每帧重采样会掉帧），所以尺寸必须**烘焙时就缩好**：
 *     等比缩进 300x220（浮层上限，见 frame_decode.c 的 FRAME_IMAGE_MAX_*）；
 *   - 转换用配置里的 ffmpeg（bridge 的音频链路已经在用同一个依赖），结果按表情包名
 *     缓存在 `bridge/.cache/images/`，同一张图只转一次（首次约 100~300 ms）。
 *
 * 线上格式（protocol.md §5，小端）：
 *   [0]      kind   u8  = 0x04
 *   [1..4]   len    u32   彩色 JPEG 字节数
 *   [5..8]   show_ms u32  设备自动收起时长（0 = 设备默认 6000 ms）
 *   [9..]    JPEG
 *
 * @module bridge/image
 */

import { spawn } from 'node:child_process';
import { createHash } from 'node:crypto';
import fs from 'node:fs/promises';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const HERE = path.dirname(fileURLToPath(import.meta.url));

/** bridge→设备：静帧图片（与 protocol.md §5 的 kind 表一致）。 */
export const KIND_IMAGE = 0x04;
/** 线上头长度：kind(1) + len(4) + show_ms(4)。 */
export const IMAGE_HEADER_BYTES = 9;

/** 与设备端 frame_decode_image() 的上限一致（300x220）。 */
const IMAGE_MAX_W = 300;
const IMAGE_MAX_H = 220;
/** 设备端 net_link 的静帧图片缓冲只有 140 KB，超过会被整帧丢弃。 */
const IMAGE_MAX_BYTES = 140 * 1024;
/** 默认展示时长：够看清一张表情包，又不至于长期挡住宠物。 */
const IMAGE_SHOW_MS = 7000;
/** ffmpeg JPEG 质量（-q:v，1~31 越小越好；q3 ≈ IJG 90，220px 方图约 15~25 KB）。 */
const IMAGE_QUALITY = '3';
/**
 * 转换版本：参与缓存键，改了 ffmpeg 参数就 +1，避免命中旧格式缓存。
 *
 * v2：强制 `-pix_fmt yuvj420p`。PNG 输入时 ffmpeg 会选 **yuvj444p**（4:4:4），
 * 而 ESP32-S3 的 ROM tjpgd 只支持 4:2:0/4:2:2/灰度 —— 4:4:4 会在 jd_prepare
 * 阶段直接返回 8（数据格式不支持），设备日志表现为「静帧图片解码失败」。
 * 烘焙动画帧同样是 yuvj420p（quality 85），所以这里与动画对齐即可。
 */
const IMAGE_CACHE_VERSION = 2;
/** 转换缓存目录（gitignore：可再生，不进仓库）。 */
const CACHE_DIR = path.join(HERE, '.cache', 'images');
/** ffmpeg 超时：正常 100~300 ms，5 s 兜底防挂起。 */
const FFMPEG_TIMEOUT_MS = 5000;

/** 文件名安全化：表情包名是中文/任意字符，缓存名用 sha1 前缀 + 可读片段。 */
function cachePathFor(name) {
  const hash = createHash('sha1')
    .update(`v${IMAGE_CACHE_VERSION}\u0000${name}`, 'utf8')
    .digest('hex')
    .slice(0, 16);
  const readable = String(name).replace(/[^\w\u4e00-\u9fa5-]+/g, '_').slice(0, 24);
  return path.join(CACHE_DIR, `${readable}-${hash}.jpg`);
}

/** 表情包名集合：兼容合并配置的两种形态（顶层 memes 或 main.memes）。 */
export function listMemeNames(getConfig) {
  let cfg = null;
  try {
    cfg = getConfig();
  } catch {
    return [];
  }
  const memes = cfg?.main?.memes ?? cfg?.memes;
  if (!memes || typeof memes !== 'object' || Array.isArray(memes)) return [];
  // 与桌面端 usableNames() 同口径：描述必须是非空字符串，模型才认得出这张图
  return Object.entries(memes)
    .filter(([, desc]) => typeof desc === 'string' && desc.trim() !== '')
    .map(([name]) => name);
}

/** 随机挑一个表情包名；没有可用表情包返回 null。 */
export function pickMemeName(getConfig) {
  const names = listMemeNames(getConfig);
  if (names.length === 0) return null;
  return names[Math.floor(Math.random() * names.length)];
}

/** 用 ffmpeg 把 PNG 文件转成 300x220 内的 JPEG 文件。 */
function ffmpegToJpeg(ffmpeg, srcPng, dstJpg) {
  const filter = `scale=${IMAGE_MAX_W}:${IMAGE_MAX_H}:force_original_aspect_ratio=decrease:force_divisible_by=2`;
  const args = [
    '-y', '-i', srcPng,
    '-vf', filter,
    '-pix_fmt', 'yuvj420p', /* ROM tjpgd 不解 4:4:4，见 IMAGE_CACHE_VERSION 注释 */
    '-q:v', IMAGE_QUALITY,
    '-f', 'mjpeg', dstJpg,
  ];
  return new Promise((resolve, reject) => {
    const child = spawn(ffmpeg, args, { windowsHide: true });
    let stderr = '';
    const timer = setTimeout(() => {
      child.kill();
      reject(new Error(`ffmpeg 超时（${FFMPEG_TIMEOUT_MS} ms）`));
    }, FFMPEG_TIMEOUT_MS);
    child.stderr.on('data', (chunk) => {
      stderr = (stderr + String(chunk)).slice(-2000);
    });
    child.on('error', (error) => {
      clearTimeout(timer);
      reject(error);
    });
    child.on('close', (code) => {
      clearTimeout(timer);
      if (code === 0) resolve();
      else reject(new Error(`ffmpeg 退出码 ${code}：${stderr.slice(-600)}`));
    });
  });
}

/**
 * 取一张表情包的设备端 JPEG（带磁盘缓存）。
 *
 * @param {string} name - 表情包名（= 桌面端 meme key）
 * @param {object} opts
 * @param {string} opts.baseUrl - dsh-pet 基址（含挂载前缀，如 http://127.0.0.1:PORT/dsh-pet-7340）
 * @param {string} opts.ffmpeg - ffmpeg 可执行文件
 * @param {object} [opts.log] - bridge logger
 * @returns {Promise<Buffer|null>} JPEG；失败返回 null（调用方给设备一个 toast，不抛）
 */
export async function getMemeJpeg(name, { baseUrl, ffmpeg, log } = {}) {
  if (typeof name !== 'string' || name.trim() === '') return null;
  const cacheFile = cachePathFor(name);
  try {
    const cached = await fs.readFile(cacheFile);
    if (cached.length > 0 && cached.length <= IMAGE_MAX_BYTES) {
      log?.debug?.('配图命中缓存', { name, bytes: cached.length });
      return cached;
    }
  } catch {
    /* 没缓存，继续走转换 */
  }

  if (typeof baseUrl !== 'string' || baseUrl === '') {
    log?.warn?.('配图失败：没有 dsh 基址', { name });
    return null;
  }
  if (typeof ffmpeg !== 'string' || ffmpeg === '') {
    log?.warn?.('配图失败：未配置 ffmpeg', { name });
    return null;
  }

  const url = `${baseUrl.replace(/\/+$/, '')}/pic/memes/${encodeURIComponent(name)}.png`;
  const tmpDir = path.join(CACHE_DIR, 'tmp');
  const stamp = `${Date.now()}-${Math.floor(Math.random() * 1e6)}`;
  const tmpPng = path.join(tmpDir, `${stamp}.png`);
  const tmpJpg = path.join(tmpDir, `${stamp}.jpg`);
  await fs.mkdir(tmpDir, { recursive: true });
  try {
    /* DSH 新版给本机 webserver 也加了鉴权（`/pic/memes/*` 同样 401）：
     * bridge 拿不到浏览器的登录 cookie，这里必须和 discover/请求一样带共享密钥，
     * 否则碎碎念/聊天的配图必然 `配图失败：取表情包 PNG 返回非 2xx`。 */
    const headers = process.env.DSH_BRIDGE_AUTH
      ? { 'x-dsh-bridge': process.env.DSH_BRIDGE_AUTH }
      : {};
    const res = await fetch(url, { headers, redirect: 'error' });
    if (!res.ok) {
      log?.warn?.('配图失败：取表情包 PNG 返回非 2xx', { name, status: res.status, url });
      return null;
    }
    const png = Buffer.from(await res.arrayBuffer());
    if (png.length === 0) {
      log?.warn?.('配图失败：表情包 PNG 为空', { name, url });
      return null;
    }
    await fs.writeFile(tmpPng, png);
    await ffmpegToJpeg(ffmpeg, tmpPng, tmpJpg);
    const jpeg = await fs.readFile(tmpJpg);
    if (jpeg.length === 0 || jpeg.length > IMAGE_MAX_BYTES) {
      log?.warn?.('配图失败：转换结果超限', { name, bytes: jpeg.length, maxBytes: IMAGE_MAX_BYTES });
      return null;
    }
    await fs.writeFile(cacheFile, jpeg);
    log?.info?.('配图已转换并缓存', { name, pngBytes: png.length, jpegBytes: jpeg.length });
    return jpeg;
  } catch (error) {
    log?.warn?.('配图失败：转换/下载异常', {
      name,
      error: error instanceof Error ? error.message : String(error),
    });
    return null;
  } finally {
    await fs.rm(tmpPng, { force: true }).catch(() => {});
    await fs.rm(tmpJpg, { force: true }).catch(() => {});
  }
}

/** 组装一条 kind=0x04 的二进制消息（头 + JPEG）。 */
export function buildImageMessage(jpeg, showMs = IMAGE_SHOW_MS) {
  if (!Buffer.isBuffer(jpeg) || jpeg.length === 0) {
    throw new Error('buildImageMessage: jpeg 为空');
  }
  if (jpeg.length > IMAGE_MAX_BYTES) {
    throw new Error(`buildImageMessage: JPEG ${jpeg.length} B 超过上限 ${IMAGE_MAX_BYTES} B`);
  }
  const buf = Buffer.allocUnsafe(IMAGE_HEADER_BYTES + jpeg.length);
  buf.writeUInt8(KIND_IMAGE, 0);
  buf.writeUInt32LE(jpeg.length, 1);
  buf.writeUInt32LE(showMs >>> 0, 5);
  jpeg.copy(buf, IMAGE_HEADER_BYTES);
  return buf;
}
