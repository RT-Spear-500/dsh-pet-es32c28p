#!/usr/bin/env node
/**
 * ESP32 宠物动画烘焙管线：WebM（VP9 + ALPHA_MODE=1）→ 彩色 JPEG + 灰度遮罩 JPEG 帧序列。
 *
 * 输入：dsh-pet/assets/webm/*.webm（640×360 / 24fps / VP9-alpha）
 * 输出：esp32/assets-out/<动画名>/{manifest.json, color/%04d.jpg, mask/%04d.jpg}
 * 契约：esp32/docs/frame-format.md（§2 磁盘布局、§5 预算）——产物必须逐字节符合它。
 *
 * 每条动画的流程（为什么是两趟解码）：
 *   1) ffprobe 读源尺寸 / fps / 时长 / 像素格式；
 *   2) 【第一趟】解码 alpha 平面（rawvideo gray，不走 JPEG 编码），在 Node 里流式扫描所有帧的
 *      alpha，求「整段动画的并集包围盒」——逐帧独立包围盒会让宠物在屏幕上抽搐；
 *      这一趟只解码、不落盘，本机约 0.2 s/动画，比「先写临时文件再裁」更省 IO；
 *   3) 【第二趟】一次解码同时产出两个流：彩色分支 crop+scale+JPEG（写 color/），
 *      alpha 分支 crop+scale 成 gray raw 从 stdout 管道交给 Node（内存里约 11 MB），
 *      由 lib/jpeg-gray.mjs 编成单通道灰度 JPEG 写 mask/（ffmpeg 的 mjpeg 编码器不支持
 *      gray8，直接输出会变成三通道，见该模块头部说明）。
 * 两趟解码换来的是：裁切框在编码前就已确定，且 mask 是真正的单通道 JPEG（契约要求 A8 平面）。
 *
 * 命令行示例（在仓库根目录执行）：
 *   node esp32/bake/bake.mjs --only 待机呼吸休闲 --only 工作状态-思考冒泡
 *   node esp32/bake/bake.mjs --preset hot
 *   node esp32/bake/bake.mjs --preset all --jobs 6
 *   node esp32/bake/bake.mjs --preset hot --fps 12 --force
 *
 * 只写 esp32/assets-out/**，不碰仓库其它文件。详见同目录 README.md。
 */

import { spawn } from 'node:child_process';
import fs from 'node:fs';
import fsp from 'node:fs/promises';
import path from 'node:path';
import process from 'node:process';
import { fileURLToPath } from 'node:url';

import { encodeGrayJpeg } from './lib/jpeg-gray.mjs';
import { parseJsonc } from './lib/jsonc.mjs';

// ==================== 常量 ====================

const HERE = path.dirname(fileURLToPath(import.meta.url));
const REPO_ROOT = path.resolve(HERE, '..', '..');
const DEFAULT_SRC_DIR = path.join(REPO_ROOT, 'dsh-pet', 'assets', 'webm');
const DEFAULT_OUT_DIR = path.join(REPO_ROOT, 'esp32', 'assets-out');
const CONFIG_FILE = path.join(REPO_ROOT, 'dsh-pet', 'assets', 'config.jsonc');

const DEFAULT_FFMPEG = 'D:\\ffmpeg-n9.0-win64-gpl-shared\\bin\\ffmpeg.exe';
const DEFAULT_FFPROBE = 'D:\\ffmpeg-n9.0-win64-gpl-shared\\bin\\ffprobe.exe';

/** 契约 §2 的 schema 版本。 */
const SCHEMA_VERSION = 1;

/** 热动画白名单（名字必须与磁盘 webm / config.jsonc 逐字一致）。 */
const HOT_PRESET = [
  '待机呼吸休闲',
  '点击回应-开心跃动',
  '点击回应-害羞惊讶',
  '点击回应-傲娇生气',
  '点击回应-挠痒咯咯笑',
  '点击回应-元气挥手',
  '被鼠标拖拽悬空反馈',
  '碰撞回应-眩晕扶额',
  '睡觉-开始',
  '睡觉-循环',
  '睡觉-起来',
  '工作状态-思考冒泡',
  '工作状态-忙碌点按',
  '工作状态-清点归档',
  '工作状态-原地踱步张望',
];

/** 彩色平面：契约要求 JPEG 质量 85（IJG 口径，映射到 ffmpeg 的 -q:v，见 ijgQualityToQscale）。 */
const COLOR_QUALITY = 85;
/** 遮罩平面：契约要求 JPEG 灰度质量 70（IJG 口径，直接喂给自研编码器）。 */
const MASK_QUALITY = 70;
/** 判定「有内容」的 alpha 阈值：背景在 VP9-alpha 里普遍被压成 1~3 的噪声，取 8 可滤掉又不太伤软边。 */
const ALPHA_THRESHOLD = 8;
/** 并集包围盒外扩的安全边（px，源图坐标），契约要求 2px。 */
const BBOX_PAD = 2;
/**
 * 默认输出宽 = **屏幕上的实际显示宽度**（ui_stage.c 的 PET_W 也是 100）。
 *
 * 早期取 200，固件用 tjpgd 1/2 降采样显示成 100 宽。实测单帧解码 80 ms
 * （彩 46 / 罩 33），而 15 fps 的预算只有 66 ms；其中一半以上算力花在
 * 马上就要丢掉的像素上。改成"烘焙即显示分辨率"后：
 *   - 解码 ~21 ms（彩 12 / 罩 8），15 fps 余量充足；
 *   - 单帧 13 KB → 5.2 KB，推流带宽和 TF 卡占用同步减半。
 * 契约 §5 已按 100 宽改写；改这个值时**必须**同步固件 frame_decode.c 的
 * FRAME_SRC_W/FRAME_SCALE 和 docs/frame-format.md。
 */
const DEFAULT_WIDTH = 100;
/** 单条动画的 ffmpeg 超时（毫秒）；正常一条 2~6 s，10 分钟兜底足够。 */
const PROCESS_TIMEOUT_MS = 10 * 60 * 1000;
/** 每动画失败后重试次数（总尝试 = 2）。 */
const MAX_ATTEMPTS = 2;

// ==================== 全局状态 ====================

/** 正在运行的子进程，Ctrl+C 时统一杀掉。 */
const activeChildren = new Set();
/** 是否已收到中断信号。 */
let aborting = false;

// ==================== 日志与格式化 ====================

function log(msg = '') {
  process.stdout.write(`${msg}\n`);
}

function warn(msg) {
  process.stderr.write(`${msg}\n`);
}

/** 取错误信息第一行，避免把整段 ffmpeg stderr 塞进一行日志。 */
function firstLine(text) {
  return String(text ?? '').split('\n')[0];
}

function fmtBytes(n) {
  if (!Number.isFinite(n) || n < 0) return '?';
  if (n < 1024) return `${n} B`;
  if (n < 1024 * 1024) return `${(n / 1024).toFixed(1)} KB`;
  return `${(n / (1024 * 1024)).toFixed(2)} MB`;
}

function fmtSec(ms) {
  if (!Number.isFinite(ms) || ms < 0) return '?';
  if (ms < 1000) return `${Math.round(ms)}ms`;
  return `${(ms / 1000).toFixed(1)}s`;
}

/** 相对当前工作目录显示路径（不在 cwd 下则显示绝对路径）。 */
function displayPath(p) {
  const rel = path.relative(process.cwd(), p);
  return rel && !rel.startsWith('..') && !path.isAbsolute(rel) ? rel : p;
}

// ==================== 子进程封装 ====================

/**
 * 运行一个子进程，收集 stderr 尾部用于报错；stdout 可按块回调或整体收集。
 * 用参数数组 spawn（不走 shell）：Windows 下中文路径/参数由 CreateProcessW 以 UTF-16 传递，
 * 不存在控制台代码页乱码问题；windowsHide 避免弹黑框。
 *
 * @param {string} command
 * @param {string[]} args
 * @param {{ onStdout?: ((chunk: Buffer) => void) | null, collectStdout?: boolean,
 *           timeoutMs?: number, label?: string }} [options]
 * @returns {Promise<{ code: number, stdout: Buffer | null }>}
 */
function runProcess(command, args, options = {}) {
  const {
    onStdout = null,
    collectStdout = false,
    timeoutMs = PROCESS_TIMEOUT_MS,
    label = path.basename(command),
  } = options;

  return new Promise((resolve, reject) => {
    let child;
    try {
      child = spawn(command, args, { windowsHide: true, stdio: ['ignore', 'pipe', 'pipe'] });
    } catch (err) {
      reject(new Error(`无法启动 ${command}：${err.message}`));
      return;
    }
    activeChildren.add(child);

    const chunks = [];
    let collected = 0;
    let stderrTail = '';
    let settled = false;

    const timer = setTimeout(() => {
      try {
        child.kill('SIGKILL');
      } catch {
        /* ignore */
      }
      finish(new Error(`${label} 超时（>${Math.round(timeoutMs / 1000)}s），已强制终止`));
    }, timeoutMs);

    function finish(err, code = null) {
      if (settled) return;
      settled = true;
      clearTimeout(timer);
      activeChildren.delete(child);
      if (err) reject(err);
      else resolve({ code, stdout: collectStdout ? Buffer.concat(chunks) : null });
    }

    child.stdout.on('data', (chunk) => {
      if (settled) return;
      if (onStdout) {
        try {
          onStdout(chunk);
        } catch (err) {
          try {
            child.kill('SIGKILL');
          } catch {
            /* ignore */
          }
          finish(err);
        }
      } else if (collectStdout) {
        chunks.push(chunk);
        collected += chunk.length;
        if (collected > 64 * 1024 * 1024) {
          try {
            child.kill('SIGKILL');
          } catch {
            /* ignore */
          }
          finish(new Error(`${label} 的 stdout 超过 64MB，已终止`));
        }
      }
    });

    child.stderr.on('data', (chunk) => {
      // 只留最后 16KB：ffmpeg 出错时的关键行一般在末尾
      stderrTail = (stderrTail + chunk.toString('utf8')).slice(-16384);
    });

    child.on('error', (err) => finish(new Error(`无法启动 ${command}：${err.message}`)));
    child.on('close', (code) => {
      if (settled) return;
      if (code === 0) {
        finish(null, 0);
      } else {
        const detail = stderrTail.trim() ? `：\n${stderrTail.trim()}` : '';
        finish(new Error(`${label} 退出码 ${code}${detail}`));
      }
    });
  });
}

/** 带一次重试的 runProcess（中途被 Ctrl+C 打断则不再重试）。 */
async function runWithRetry(command, args, options, label) {
  let lastError = null;
  for (let attempt = 1; attempt <= MAX_ATTEMPTS; attempt++) {
    try {
      return await runProcess(command, args, { ...options, label });
    } catch (err) {
      lastError = err;
      if (attempt < MAX_ATTEMPTS && !aborting) {
        warn(`  ↻ ${label} 失败，重试一次：${firstLine(err.message)}`);
      }
    }
  }
  throw lastError;
}

// ==================== 源文件探测 ====================

/** 解析 ffprobe 的 "24/1" / "24000/1001" 帧率。 */
function parseFrameRate(text) {
  if (!text || typeof text !== 'string') return 0;
  const [num, den] = text.split('/').map(Number);
  if (!Number.isFinite(num) || !Number.isFinite(den) || den === 0) return 0;
  return num / den;
}

/** fps 写入 manifest 时取整（24.0 → 24），非整数保留 3 位小数。 */
function normalizeFps(fps) {
  const rounded = Math.round(fps * 1000) / 1000;
  return Number.isInteger(rounded) ? rounded : rounded;
}

/**
 * ffprobe 读取源元数据。必须带 `-c:v libvpx-vp9`，否则 ffprobe 只看到 yuv420p、
 * 拿不到 alpha 平面（实测：不带时 pix_fmt=yuv420p，带上才是 yuva420p）。
 */
async function probeAnimation(ctx, file) {
  const args = [
    '-v', 'error',
    '-select_streams', 'v:0',
    '-c:v', 'libvpx-vp9',
    '-show_entries',
    'stream=width,height,avg_frame_rate,r_frame_rate,pix_fmt,color_space,color_range:format=duration',
    '-of', 'json',
    file,
  ];
  const { stdout } = await runWithRetry(
    ctx.ffprobe,
    args,
    { collectStdout: true, timeoutMs: 60_000 },
    `ffprobe 探测（${path.basename(file)}）`,
  );
  let info;
  try {
    info = JSON.parse(stdout.toString('utf8'));
  } catch (err) {
    throw new Error(`ffprobe 输出不是合法 JSON：${err.message}`);
  }
  const stream = info?.streams?.[0];
  if (!stream) throw new Error('ffprobe 没有找到视频流');
  const fps = parseFrameRate(stream.avg_frame_rate) || parseFrameRate(stream.r_frame_rate) || 24;
  const duration = Number(info.format?.duration) || 0;
  return {
    srcW: Number(stream.width),
    srcH: Number(stream.height),
    fps,
    duration,
    pixFmt: stream.pix_fmt || '',
    colorSpace: stream.color_space || '',
    colorRange: stream.color_range || '',
  };
}

// ==================== 第一趟：alpha 并集包围盒 ====================

/**
 * 解码 alpha 平面为 gray8 raw 流，流式扫描「整段动画所有帧的并集包围盒」。
 *
 * 为什么流式而不是写临时文件：一条 10s/24fps 动画的 alpha raw 是 640×360×241 ≈ 53MB，
 * 流式扫描只占一行缓冲，本机实测约 0.2 s/动画；写临时文件再读反而多一倍 IO。
 * 由于每帧字节数 = width*height 是 width 的整数倍，raw 流天然按行对齐，
 * 逐行扫描即可算出全局 min/max，不需要切帧。
 *
 * @returns {Promise<{ bbox: {minX:number,minY:number,maxX:number,maxY:number} | null,
 *                     decodedFrames: number }>}
 */
async function scanAlphaBbox(ctx, file, srcW, srcH, fpsFilter) {
  const filter = fpsFilter ? `fps=${fpsFilter},alphaextract` : 'alphaextract';
  const args = [
    '-v', 'error', '-nostats', '-nostdin',
    '-c:v', 'libvpx-vp9', '-i', file,
    '-map', '0:v',
    '-vf', filter,
    '-f', 'rawvideo', '-pix_fmt', 'gray', 'pipe:1',
  ];

  let minX = srcW;
  let minY = srcH;
  let maxX = -1;
  let maxY = -1;
  const rowBuf = Buffer.allocUnsafe(srcW);
  let rowFill = 0;
  let rowIndex = 0;
  let totalBytes = 0;

  /** 扫描一整行（rowBuf 从 0 开始），更新全局包围盒。 */
  const scanRow = (buf, off) => {
    const y = rowIndex % srcH;
    let left = 0;
    while (left < srcW && buf[off + left] <= ALPHA_THRESHOLD) left++;
    if (left < srcW) {
      let right = srcW - 1;
      while (right > left && buf[off + right] <= ALPHA_THRESHOLD) right--;
      if (left < minX) minX = left;
      if (right > maxX) maxX = right;
      if (y < minY) minY = y;
      if (y > maxY) maxY = y;
    }
    rowIndex++;
  };

  await runWithRetry(
    ctx.ffmpeg,
    args,
    {
      timeoutMs: ctx.timeoutMs,
      onStdout: (chunk) => {
        totalBytes += chunk.length;
        let off = 0;
        while (off < chunk.length) {
          const take = Math.min(srcW - rowFill, chunk.length - off);
          chunk.copy(rowBuf, rowFill, off, off + take);
          off += take;
          rowFill += take;
          if (rowFill === srcW) {
            scanRow(rowBuf, 0);
            rowFill = 0;
          }
        }
      },
    },
    `alpha 包围盒（${path.basename(file)}）`,
  );

  if (rowFill !== 0) {
    throw new Error(`alpha raw 流长度 ${totalBytes} 不是整行（余 ${rowFill} 字节），解码结果异常`);
  }
  const framePixels = srcW * srcH;
  if (totalBytes === 0 || totalBytes % framePixels !== 0) {
    throw new Error(`alpha raw 流长度 ${totalBytes} 不是整帧（${framePixels} 字节/帧），解码结果异常`);
  }
  return {
    bbox: maxX < 0 ? null : { minX, minY, maxX, maxY },
    decodedFrames: totalBytes / framePixels,
  };
}

/**
 * 计算全片公共裁切框：并集包围盒 + 2px 安全边，四边取偶（避免输出宽高为奇数）。
 * 取偶规则：左上向下对齐到偶数，宽高向上对齐到偶数，最后夹回源图尺寸。
 */
function computeCrop(srcW, srcH, bbox) {
  if (!bbox) {
    // 整段动画 alpha 全透明：退化为整帧（很少见，但比直接报错更稳）
    return { x: 0, y: 0, w: srcW - (srcW % 2), h: srcH - (srcH % 2), fallback: true };
  }
  let x0 = Math.max(0, bbox.minX - BBOX_PAD);
  let y0 = Math.max(0, bbox.minY - BBOX_PAD);
  const x1 = Math.min(srcW, bbox.maxX + 1 + BBOX_PAD); // 不含端点
  const y1 = Math.min(srcH, bbox.maxY + 1 + BBOX_PAD);
  x0 &= ~1;
  y0 &= ~1;
  let w = x1 - x0;
  let h = y1 - y0;
  if (w & 1) w += 1;
  if (h & 1) h += 1;
  if (x0 + w > srcW) w = srcW - x0;
  if (y0 + h > srcH) h = srcH - y0;
  if (w & 1) w -= 1;
  if (h & 1) h -= 1;
  if (w < 2 || h < 2) throw new Error(`裁切框计算异常：${w}x${h}`);
  return { x: x0, y: y0, w, h };
}

function computeOutHeight(cropW, cropH, outW) {
  return Math.max(2, Math.round((cropH * outW) / cropW));
}

// ==================== 质量映射 / 色彩矩阵 ====================

/**
 * IJG 质量（0~100）→ ffmpeg mjpeg 编码器的 -q:v（1~31，越小越好）。
 * 实测标定（200×224 典型帧，与 Pillow quality 对比 PSNR）：
 *   -q:v 3 ≈ IJG 90（PSNR 37.2dB / Pillow q90 37.4dB）
 *   -q:v 4 ≈ IJG 85（PSNR 35.5dB / Pillow q85 35.2dB）
 *   -q:v 5 ≈ IJG 80（PSNR 34.2dB / Pillow q80 33.6dB）
 * 线性近似 IJG ≈ 105 − 5×qscale，因此 qscale = round((105 − quality)/5)。
 */
function ijgQualityToQscale(quality) {
  const q = Math.min(31, Math.max(1, Math.round((105 - quality) / 5)));
  return q;
}

/**
 * 彩色分支的色彩矩阵转换参数。
 * 源是 BT.709 电视范围（yuv420p tv），而 JPEG/JFIF 约定是 BT.601 全范围；
 * 不转换直接扔给 JPEG 解码器会因系数不匹配偏色（实测 PSNR 35.07dB vs 转换后 35.46dB）。
 * 这些参数追加在 scale 滤镜后面。
 */
function colorMatrixFilter(colorSpace) {
  const cs = String(colorSpace || '').toLowerCase();
  if (cs === 'bt709') return ':in_color_matrix=bt709:out_color_matrix=bt601:out_range=pc';
  if (cs === 'smpte170m' || cs === 'bt601' || cs === 'bt470bg' || cs === 'bt470') {
    return ':in_color_matrix=bt601:out_color_matrix=bt601:out_range=pc';
  }
  // 未知矩阵：只做范围转换（可能轻微偏色，但比输出电视范围正确）
  return ':out_range=pc';
}

// ==================== 第二趟：彩色 JPEG + alpha raw ====================

/**
 * 第二趟解码：一次 ffmpeg 调用同时
 *   - 把彩色平面 crop+scale 后编成 JPEG 写到 color/%04d.jpg（4:2:0，IJG q85）
 *   - 把 alpha 平面 crop+scale 后以 gray8 raw 从 stdout 交给调用方（每帧 width*height 字节）
 * 这样彩色与遮罩来自同一次解码、同一套 crop/scale 参数，天然对齐。
 *
 * @returns {Promise<Buffer>} 拼接后的 alpha raw（长度 = frames × outW × outH）
 */
async function encodeColorAndAlpha(ctx, srcFile, animName, crop, outW, outH, fpsFilter, colorMatrix) {
  const colorDir = path.join(ctx.outDir, animName, 'color');
  const pre = fpsFilter ? `fps=${fpsFilter},` : '';
  const cropFilter = `crop=${crop.w}:${crop.h}:${crop.x}:${crop.y}`;
  const colorScale = `scale=${outW}:${outH}:flags=lanczos${colorMatrix}`;
  const maskScale = `scale=${outW}:${outH}:flags=lanczos`;
  const filterComplex =
    `[0:v]${pre}split=2[ca][ma];` +
    `[ca]${cropFilter},${colorScale},format=yuvj420p[col];` +
    `[ma]alphaextract,${cropFilter},${maskScale},format=gray[mask]`;

  const args = [
    '-v', 'error', '-nostats', '-nostdin',
    '-c:v', 'libvpx-vp9', '-i', srcFile,
    '-filter_complex', filterComplex,
    '-map', '[col]',
    '-q:v', String(ijgQualityToQscale(COLOR_QUALITY)),
    '-pix_fmt', 'yuvj420p',
    '-start_number', '0',
    path.join(colorDir, '%04d.jpg'),
    '-map', '[mask]',
    '-f', 'rawvideo', '-pix_fmt', 'gray', 'pipe:1',
  ];

  let lastError = null;
  for (let attempt = 1; attempt <= MAX_ATTEMPTS; attempt++) {
    // 重试前清空 color/，避免上一次半截产物残留导致帧数对不上
    await fsp.rm(colorDir, { recursive: true, force: true });
    await fsp.mkdir(colorDir, { recursive: true });
    try {
      const chunks = [];
      let collected = 0;
      await runProcess(ctx.ffmpeg, args, {
        timeoutMs: ctx.timeoutMs,
        label: `ffmpeg 编码（${animName}）`,
        onStdout: (chunk) => {
          collected += chunk.length;
          if (collected > 1024 * 1024 * 1024) throw new Error('alpha raw 超过 1GB，参数异常？');
          chunks.push(chunk);
        },
      });
      return Buffer.concat(chunks);
    } catch (err) {
      lastError = err;
      if (attempt < MAX_ATTEMPTS && !aborting) {
        warn(`  ↻ ffmpeg 编码失败，重试一次：${firstLine(err.message)}`);
      }
    }
  }
  throw lastError;
}

// ==================== 单条动画烘焙 ====================

/**
 * 烘焙一条动画；已存在 manifest 且未 --force 时跳过（断点续跑）。
 * @returns {Promise<object>} 结果对象（供汇总）
 */
async function bakeOne(ctx, name, order, total) {
  const tag = `[${String(order).padStart(2, ' ')}/${total}]`;
  const srcFile = path.join(ctx.srcDir, `${name}.webm`);
  const animDir = path.join(ctx.outDir, name);
  const manifestPath = path.join(animDir, 'manifest.json');

  // 断点续跑：manifest 是最后一步原子写入的，存在即视为完整产物
  if (!ctx.force && fs.existsSync(manifestPath)) {
    let manifest = null;
    try {
      manifest = JSON.parse(await fsp.readFile(manifestPath, 'utf8'));
    } catch {
      /* 坏 manifest 当作不存在 */
    }
    if (manifest && manifest.name === name) {
      log(`${tag} ⏭   ${name}（manifest 已存在，跳过：${manifest.frames} 帧 / ${fmtBytes(manifest.bytes)}）`);
      return {
        name,
        skipped: true,
        frames: Number(manifest.frames) || 0,
        bytes: Number(manifest.bytes) || 0,
        colorBytes: 0,
        maskBytes: 0,
      };
    }
    warn(`${tag} ⚠   ${name} 的 manifest 无法解析，重新烘焙`);
  }

  if (!fs.existsSync(srcFile)) throw new Error(`找不到源文件：${displayPath(srcFile)}`);

  log(`${tag} ▶   ${name}`);
  const startedAt = performance.now();
  const t = {};

  // ---- 1) 探测 ----
  let tMark = performance.now();
  const probe = await probeAnimation(ctx, srcFile);
  t.probe = performance.now() - tMark;
  if (probe.pixFmt !== 'yuva420p') {
    warn(`${tag} ⚠   ${name}: 源像素格式为 ${probe.pixFmt || '未知'}（预期 yuva420p），alpha 可能缺失`);
  }

  const fpsFilter = ctx.fps && Math.abs(ctx.fps - probe.fps) > 1e-6 ? ctx.fps : 0;
  const fpsOut = normalizeFps(fpsFilter || probe.fps);

  // ---- 2) 第一趟：alpha 并集包围盒 ----
  tMark = performance.now();
  const { bbox, decodedFrames } = await scanAlphaBbox(ctx, srcFile, probe.srcW, probe.srcH, fpsFilter);
  t.bbox = performance.now() - tMark;

  const expectedFrames = Math.round(probe.duration * (fpsFilter || probe.fps));
  if (expectedFrames > 0 && decodedFrames !== expectedFrames) {
    warn(`${tag} ⚠   ${name}: 解码到 ${decodedFrames} 帧，按时长估算 ${expectedFrames} 帧（不影响烘焙，仅提示）`);
  }
  const crop = computeCrop(probe.srcW, probe.srcH, bbox);
  if (crop.fallback) warn(`${tag} ⚠   ${name}: alpha 全透明，退化为整帧裁切`);
  /* 输出尺寸有两种模式：
   *   - 固定宽（ctx.width）：旧行为，所有动画都缩放到同一宽度。**问题很大**：源裁切宽
   *     222~632，宽动画（放烟花/蝴蝶环绕）里的角色会被压到 0.22 倍，看起来"忽大忽小"。
   *   - 统一系数（ctx.k）：所有动画乘同一个比例，角色大小/位置在源坐标系里保持一致，
   *     画布宽高随内容变化（宽特效画布更宽，但角色不变形）。这是修"随机缩小"的关键。
   */
  let outW;
  let outH;
  if (ctx.k > 0) {
    outW = Math.max(2, Math.round((crop.w * ctx.k) / 2) * 2);
    outH = Math.max(2, Math.round((crop.h * ctx.k) / 2) * 2);
  } else {
    outW = ctx.width;
    outH = computeOutHeight(crop.w, crop.h, outW);
  }

  // ---- 3) 第二趟：彩色 JPEG + alpha raw ----
  tMark = performance.now();
  const rawMask = await encodeColorAndAlpha(
    ctx,
    srcFile,
    name,
    crop,
    outW,
    outH,
    fpsFilter,
    colorMatrixFilter(probe.colorSpace),
  );
  t.encode = performance.now() - tMark;

  const frameBytes = outW * outH;
  if (rawMask.length === 0 || rawMask.length % frameBytes !== 0) {
    throw new Error(`alpha raw 长度 ${rawMask.length} 不是整帧（${frameBytes} 字节/帧）`);
  }
  const frames = rawMask.length / frameBytes;
  if (frames !== decodedFrames) {
    throw new Error(`两趟解码帧数不一致：彩色/alpha ${frames} 帧 vs 包围盒 ${decodedFrames} 帧`);
  }

  // 校验 color/ 产物数量与命名
  const colorDir = path.join(animDir, 'color');
  const maskDir = path.join(animDir, 'mask');
  const colorNames = (await fsp.readdir(colorDir)).filter((f) => /^\d{4}\.jpg$/.test(f)).sort();
  if (colorNames.length !== frames) {
    throw new Error(`color/ 里有 ${colorNames.length} 帧，alpha raw 是 ${frames} 帧，产物不匹配`);
  }
  let colorBytes = 0;
  for (const f of colorNames) colorBytes += (await fsp.stat(path.join(colorDir, f))).size;

  // ---- 4) 内存里把 alpha raw 编成单通道灰度 JPEG ----
  tMark = performance.now();
  await fsp.rm(maskDir, { recursive: true, force: true });
  await fsp.mkdir(maskDir, { recursive: true });
  let maskBytes = 0;
  for (let i = 0; i < frames; i++) {
    const jpeg = encodeGrayJpeg(
      rawMask.subarray(i * frameBytes, (i + 1) * frameBytes),
      outW,
      outH,
      MASK_QUALITY,
    );
    await fsp.writeFile(path.join(maskDir, `${String(i).padStart(4, '0')}.jpg`), jpeg);
    maskBytes += jpeg.length;
    // 每 16 帧让出一次事件循环：-(--jobs) 路并发时其它 ffmpeg 的 stdout 管道才能及时排空
    if ((i & 15) === 15) await new Promise((resolve) => setImmediate(resolve));
  }
  t.mask = performance.now() - tMark;

  // ---- 5) manifest.json（契约 §2 字段，最后原子写入） ----
  const bytes = colorBytes + maskBytes;
  const manifest = {
    schema: SCHEMA_VERSION,
    name,
    srcW: probe.srcW,
    srcH: probe.srcH,
    crop: { x: crop.x, y: crop.y, w: crop.w, h: crop.h },
    width: outW,
    height: outH,
    k: ctx.k,
    frames,
    fps: fpsOut,
    colorEnc: { codec: 'jpeg', quality: COLOR_QUALITY },
    maskEnc: { codec: 'jpeg-gray', quality: MASK_QUALITY },
    bytes,
  };
  const tmpPath = `${manifestPath}.tmp`;
  await fsp.writeFile(tmpPath, `${JSON.stringify(manifest, null, 2)}\n`, 'utf8');
  await fsp.rename(tmpPath, manifestPath);

  const ms = performance.now() - startedAt;
  log(
    `${tag} ✔   ${name}  ${frames}帧 ${outW}x${outH} ` +
      `crop(${crop.x},${crop.y},${crop.w},${crop.h}) ${fmtBytes(bytes)} ` +
      `用时 ${fmtSec(ms)}（探测${fmtSec(t.probe)} bbox${fmtSec(t.bbox)} 彩编${fmtSec(t.encode)} 遮编${fmtSec(t.mask)}）`,
  );
  return {
    name,
    skipped: false,
    frames,
    bytes,
    colorBytes,
    maskBytes,
    width: outW,
    height: outH,
    crop,
    ms,
  };
}

// ==================== 名单与配置 ====================

/**
 * 读 config.jsonc，收集 `animations` 段里出现的所有动画名（数组元素 / 对象的 name 字段）。
 * 用于核对「配置名单 ↔ 磁盘 webm」是否一一对应；解析失败只告警不阻断。
 * @returns {Promise<Set<string> | null>}
 */
async function loadConfigNames() {
  try {
    const text = await fsp.readFile(CONFIG_FILE, 'utf8');
    const config = parseJsonc(text);
    const animations = config?.animations;
    if (!animations || typeof animations !== 'object') return null;
    const names = new Set();
    const walk = (node) => {
      if (typeof node === 'string') {
        names.add(node);
        return;
      }
      if (Array.isArray(node)) {
        for (const item of node) walk(item);
        return;
      }
      if (node && typeof node === 'object') {
        for (const [key, value] of Object.entries(node)) {
          if (key === 'name' && typeof value === 'string') names.add(value);
          else if (value && typeof value === 'object') walk(value);
        }
      }
    };
    walk(animations);
    if (Array.isArray(animations.categories)) {
      for (const category of animations.categories) {
        if (category && typeof category.id === 'string') names.delete(category.id);
      }
    }
    return names;
  } catch (err) {
    warn(`⚠ 读取 ${displayPath(CONFIG_FILE)} 失败（跳过名单核对）：${firstLine(err.message)}`);
    return null;
  }
}

// ==================== 命令行 ====================

const USAGE = `ESP32 宠物动画烘焙管线（WebM/VP9-alpha → 彩色 JPEG + 灰度遮罩 JPEG）

用法：
  node esp32/bake/bake.mjs [选项]

选项：
  --preset <hot|all>   烘焙预置集合（默认 hot）
                          hot = 15 个热动画（待机/点击/拖拽/碰撞/睡觉/工作状态）
                          all = dsh-pet/assets/webm 下全部动画（115 个）
  --only <动画名>      只烘焙指定动画，可重复（如 --only A --only B）；给出时忽略 --preset
  --out <目录>         输出目录（默认 esp32/assets-out，相对路径按仓库根解析）
  --width <像素>       输出宽（默认 200，按裁切框等比算高）
    --k <系数>           统一缩放系数（如 0.46）：所有动画乘同一比例，角色大小/位置一致，**推荐**
  --fps <数字>         输出帧率（默认沿用源 24fps；降到 12 可省约一半体积）
  --jobs <并发>        同时处理几条动画（默认 4）
  --force              忽略已有 manifest，强制重烤
  --src <目录>         源 webm 目录（默认 dsh-pet/assets/webm，一般不用改）
  --help               显示本帮助

环境变量：
  FFMPEG_PATH / FFPROBE_PATH  覆盖 ffmpeg / ffprobe 可执行文件路径
                              默认 D:\\ffmpeg-n9.0-win64-gpl-shared\\bin\\{ffmpeg,ffprobe}.exe

示例（在仓库根目录执行）：
  node esp32/bake/bake.mjs --only 待机呼吸休闲 --only 工作状态-思考冒泡
  node esp32/bake/bake.mjs --preset hot
  node esp32/bake/bake.mjs --preset hot --fps 12 --out esp32/assets-out-12fps
  node esp32/bake/bake.mjs --preset all --jobs 6
  node esp32/bake/bake.mjs --preset hot --force
`;

function die(message) {
  warn(`错误：${message}`);
  warn('用 --help 查看用法。');
  return 2;
}

/**
 * 解析命令行参数。
 * 支持 `--flag value` 与 `--flag=value` 两种写法；--only 可重复。
 */
function parseArgs(argv) {
  const opts = {
    preset: null,
    only: [],
    out: DEFAULT_OUT_DIR,
    width: DEFAULT_WIDTH,
    k: 0, /* >0 时按统一比例缩放（角色大小一致），忽略 width */
    fps: 0,
    jobs: 4,
    force: false,
    src: DEFAULT_SRC_DIR,
    ffmpeg: process.env.FFMPEG_PATH || DEFAULT_FFMPEG,
    ffprobe: process.env.FFPROBE_PATH || DEFAULT_FFPROBE,
    help: false,
  };

  const takesValue = new Set(['preset', 'only', 'out', 'width', 'k', 'fps', 'jobs', 'src', 'ffmpeg', 'ffprobe']);

  for (let i = 0; i < argv.length; i++) {
    const raw = argv[i];
    if (!raw.startsWith('--')) return { error: `未知参数：${raw}` };
    const eq = raw.indexOf('=');
    const flag = (eq >= 0 ? raw.slice(0, eq) : raw).slice(2);
    const inline = eq >= 0 ? raw.slice(eq + 1) : null;

    if (flag === 'help') {
      opts.help = true;
      continue;
    }
    if (flag === 'force') {
      if (inline !== null) return { error: '--force 不接受取值' };
      opts.force = true;
      continue;
    }
    if (!takesValue.has(flag)) return { error: `未知参数：--${flag}` };
    let value = inline;
    if (value === null) {
      i += 1;
      if (i >= argv.length) return { error: `--${flag} 缺少取值` };
      value = argv[i];
    }
    switch (flag) {
      case 'preset':
        if (!['hot', 'all'].includes(value)) return { error: `--preset 只接受 hot 或 all，收到：${value}` };
        opts.preset = value;
        break;
      case 'only':
        // 允许 --only A,B 的逗号写法（动画名里不含 ASCII 逗号）
        for (const item of value.split(',')) {
          const name = item.trim();
          if (name) opts.only.push(name);
        }
        break;
      case 'out':
        opts.out = path.resolve(REPO_ROOT, value);
        break;
      case 'src':
        opts.src = path.resolve(REPO_ROOT, value);
        break;
      case 'ffmpeg':
        opts.ffmpeg = value;
        break;
      case 'ffprobe':
        opts.ffprobe = value;
        break;
      case 'k': {
        /* 统一缩放系数：0.2~1.0 合理。给 0 表示回到固定宽模式。 */
        const n = Number(value);
        if (!Number.isFinite(n) || n < 0 || n > 2) return { error: `--k 需要 0~2 的数字，收到：${value}` };
        opts.k = n;
        break;
      }
      case 'width': {
        const n = Number(value);
        if (!Number.isInteger(n) || n < 16 || n > 1024) return { error: `--width 需要 16~1024 的整数，收到：${value}` };        opts.width = n;
        break;
      }
      case 'fps': {
        const n = Number(value);
        if (!Number.isFinite(n) || n <= 0 || n > 120) return { error: `--fps 需要 (0,120] 的数字，收到：${value}` };
        opts.fps = n;
        break;
      }
      case 'jobs': {
        const n = Number(value);
        if (!Number.isInteger(n) || n < 1 || n > 32) return { error: `--jobs 需要 1~32 的整数，收到：${value}` };
        opts.jobs = n;
        break;
      }
      default:
        return { error: `未知参数：--${flag}` };
    }
  }
  if (opts.preset === null) opts.preset = 'hot';
  return { opts };
}

// ==================== 主流程 ====================

/** 简单并发池：按 items 顺序把下标分配给 jobs 个 worker；返回与 items 等长的结果数组。 */
async function runPool(items, jobs, worker) {
  const results = new Array(items.length);
  let cursor = 0;
  const runners = [];
  for (let w = 0; w < Math.min(jobs, items.length); w++) {
    runners.push(
      (async () => {
        for (;;) {
          if (aborting) return;
          const index = cursor++;
          if (index >= items.length) return;
          try {
            results[index] = { ok: true, value: await worker(items[index], index) };
          } catch (err) {
            results[index] = { ok: false, error: err };
          }
        }
      })(),
    );
  }
  await Promise.all(runners);
  return results;
}

async function main() {
  const parsed = parseArgs(process.argv.slice(2));
  if (parsed.error) return die(parsed.error);
  const opts = parsed.opts;
  if (opts.help) {
    log(USAGE);
    return 0;
  }

  // 依赖检查
  for (const [label, file] of [
    ['ffmpeg', opts.ffmpeg],
    ['ffprobe', opts.ffprobe],
  ]) {
    if (!fs.existsSync(file)) {
      return die(`找不到 ${label}：${file}\n  可用环境变量 ${label.toUpperCase()}_PATH 指定，或改脚本顶部的默认路径。`);
    }
  }
  if (!fs.existsSync(opts.src)) return die(`源目录不存在：${opts.src}`);

  const outDir = opts.out;
  const srcDir = opts.src;

  // 磁盘上的 115 个 webm
  const diskFiles = (await fsp.readdir(srcDir, { withFileTypes: true }))
    .filter((entry) => entry.isFile() && entry.name.toLowerCase().endsWith('.webm'))
    .map((entry) => entry.name.slice(0, -5));
  const diskSet = new Set(diskFiles);
  if (diskSet.size === 0) return die(`源目录里没有 .webm：${srcDir}`);

  // config.jsonc 名单核对（只告警，以磁盘为准）
  const configNames = await loadConfigNames();
  if (configNames) {
    const missingOnDisk = [...configNames].filter((n) => !diskSet.has(n));
    const notInConfig = [...diskSet].filter((n) => !configNames.has(n));
    if (missingOnDisk.length > 0) {
      warn(
        `⚠ config.jsonc 声明了 ${missingOnDisk.length} 个动画，但磁盘缺少同名 webm（以磁盘为准）：` +
          missingOnDisk.join('、'),
      );
    }
    if (notInConfig.length > 0) {
      warn(
        `⚠ 磁盘有 ${notInConfig.length} 个 webm 未出现在 config.jsonc 的 animations 段里（以磁盘为准）：` +
          notInConfig.join('、'),
      );
    }
    if (missingOnDisk.length === 0 && notInConfig.length === 0) {
      log(`名单核对：config.jsonc 与磁盘 ${diskSet.size} 个 webm 一一对应 ✓`);
    }
  }

  // 要烘焙的名单
  const preFailures = [];
  let names;
  if (opts.only.length > 0) {
    names = [...new Set(opts.only)];
    for (const name of names) {
      if (!diskSet.has(name)) preFailures.push({ name, error: new Error(`磁盘没有该动画的 webm：${path.join(srcDir, `${name}.webm`)}`) });
    }
    names = names.filter((name) => diskSet.has(name));
  } else if (opts.preset === 'hot') {
    names = [...HOT_PRESET];
    const missingHot = names.filter((name) => !diskSet.has(name));
    for (const name of missingHot) {
      preFailures.push({ name, error: new Error('hot 预设里的动画在磁盘上找不到同名 webm') });
    }
    names = names.filter((name) => diskSet.has(name));
    if (configNames) {
      const notInConfig = names.filter((name) => !configNames.has(name));
      if (notInConfig.length > 0) warn(`⚠ hot 预设里这些名字未出现在 config.jsonc 中（以磁盘为准）：${notInConfig.join('、')}`);
    }
  } else {
    names = [...diskSet].sort((a, b) => a.localeCompare(b, 'zh-Hans-CN'));
  }

  if (names.length === 0) {
    if (preFailures.length > 0) {
      for (const { name, error } of preFailures) warn(`  ✖ ${name}：${firstLine(error.message)}`);
      return 1;
    }
    return die('没有可烘焙的动画（名单为空）');
  }

  const ctx = {
    srcDir,
    outDir,
    width: opts.width,
      k: opts.k,
    fps: opts.fps,
    jobs: opts.jobs,
    force: opts.force,
    ffmpeg: opts.ffmpeg,
    ffprobe: opts.ffprobe,
    timeoutMs: PROCESS_TIMEOUT_MS,
  };
  await fsp.mkdir(outDir, { recursive: true });

  const presetLabel = opts.only.length > 0 ? `--only（${names.length} 个）` : `--preset ${opts.preset}`;
  log('ESP32 宠物动画烘焙管线（WebM/VP9-alpha → 彩色 JPEG + 灰度遮罩 JPEG）');
  log(`  契约：esp32/docs/frame-format.md（schema ${SCHEMA_VERSION}）`);
  log(`  源目录：${displayPath(srcDir)}（${diskSet.size} 个 webm）`);
  log(`  输出：  ${displayPath(outDir)}`);
  log(
    `  任务：  ${presetLabel}，共 ${names.length} 个动画；宽 ${ctx.width}px，` +
      `fps ${ctx.fps || '沿用源'}，并发 ${ctx.jobs}${ctx.force ? '，--force 强制重烤' : ''}`,
  );
  log(`  ffmpeg：${ctx.ffmpeg}`);
  log('');

  const wallStart = performance.now();

  const results = await runPool(names, ctx.jobs, (name, index) => bakeOne(ctx, name, index + 1, names.length));

  // 汇总
  const elapsed = performance.now() - wallStart;
  const okResults = results.filter((r) => r && r.ok).map((r) => r.value);
  const failResults = results
    .map((r, i) => ({ r, name: names[i] }))
    .filter(({ r }) => r && !r.ok)
    .map(({ r, name }) => ({ name, error: r.error }))
    .concat(preFailures);

  const baked = okResults.filter((r) => !r.skipped);
  const skipped = okResults.filter((r) => r.skipped);
  const bakedFrames = baked.reduce((s, r) => s + r.frames, 0);
  const bakedBytes = baked.reduce((s, r) => s + r.bytes, 0);
  const bakedColor = baked.reduce((s, r) => s + (r.colorBytes || 0), 0);
  const bakedMask = baked.reduce((s, r) => s + (r.maskBytes || 0), 0);
  const skippedBytes = skipped.reduce((s, r) => s + r.bytes, 0);
  const skippedFrames = skipped.reduce((s, r) => s + r.frames, 0);

  const totalCount = names.length + preFailures.length;
  log('');
  log('===== 烘焙完成 =====');
  log(`动画：成功 ${baked.length}，跳过 ${skipped.length}，失败 ${failResults.length}（共 ${totalCount}）`);
  if (baked.length > 0) {
    log(
      `本次新烤：${bakedFrames} 帧，${fmtBytes(bakedBytes)}` +
        `（color ${fmtBytes(bakedColor)} + mask ${fmtBytes(bakedMask)}）`,
    );
    log(
      `平均：每动画 ${fmtBytes(bakedBytes / baked.length)}，每帧 ${fmtBytes(bakedBytes / Math.max(1, bakedFrames))}` +
        `；单动画墙钟均值 ${fmtSec(baked.reduce((s, r) => s + r.ms, 0) / baked.length)}`,
    );
  }
  if (skipped.length > 0) {
    log(`已存在（跳过未重烤）：${skipped.length} 个，合计 ${skippedFrames} 帧 / ${fmtBytes(skippedBytes)}`);
  }
  log(`总用时：${fmtSec(elapsed)}（并发 ${ctx.jobs}）`);

  // 对照契约 §5（15 个热动画约 40–50MB）
  const totalBytesForBudget = bakedBytes + skippedBytes;
  if (totalBytesForBudget > 0) {
    const mib = totalBytesForBudget / (1024 * 1024);
    log(`体积合计：${totalBytesForBudget} B = ${mib.toFixed(2)} MiB`);
    if (opts.preset === 'hot' && opts.only.length === 0 && names.length === HOT_PRESET.length) {
      const delta = ((mib - 45) / 45) * 100;
      log(
        `对照契约 §5：15 个热动画预估 40–50MB；实测 ${mib.toFixed(2)} MiB` +
          `（相对 45MB 中值 ${delta >= 0 ? '+' : ''}${delta.toFixed(1)}%）`,
      );
    }
  }
  if (baked.length > 0) {
    log(
      `预估 --all（115 个，粗略线性）：${fmtSec((elapsed / Math.max(1, baked.length)) * 115)}` +
        `（以本次并发 ${ctx.jobs}、平均 ${fmtSec(elapsed / Math.max(1, baked.length))}/动画计）`,
    );
  }
  log(`输出目录：${displayPath(outDir)}`);

  if (failResults.length > 0) {
    log('');
    log(`失败 ${failResults.length} 个：`);
    for (const { name, error } of failResults) {
      log(`  ✖ ${name}：${firstLine(error.message)}`);
    }
  }

  if (aborting) return 130;
  return failResults.length > 0 ? 1 : 0;
}

// Ctrl+C：杀掉子进程，让 worker 尽快退出（第二次 Ctrl+C 强制退出）
process.on('SIGINT', () => {
  if (aborting) {
    warn('\n再次收到 Ctrl+C，强制退出。');
    process.exit(130);
  }
  aborting = true;
  warn('\n收到 Ctrl+C，正在终止 ffmpeg 子进程…');
  for (const child of activeChildren) {
    try {
      child.kill('SIGKILL');
    } catch {
      /* ignore */
    }
  }
});

main()
  .then((code) => {
    process.exitCode = code;
  })
  .catch((err) => {
    warn(`未捕获错误：${err?.stack || err}`);
    process.exitCode = 1;
  });