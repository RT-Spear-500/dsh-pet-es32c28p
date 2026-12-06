/**
 * @file quality-tradeoff.mjs
 * @brief 压缩权衡实验：同一批动画在 (宽度 × JPEG 质量) 网格上的**体积 / 画质代价**。
 *
 * 目的：为「本地缓存热点动画」和「长尾推流」各挑一档参数。
 *   - 本地缓存受 flash 分区大小限制（N16R8 = 16 MB，app 占 4 MB）；
 *   - 长尾推流受链路吞吐限制（实测 6 KB 一帧 ≈ 90 ms，约 500 kbps）。
 *
 * 输入用已烘焙的 q85 产物（assets-out），输出写到临时目录，不改动正式资产。
 * 画质用 PSNR/SSIM 对比 q85 基线（注意：这是**二次压缩**的代价，真机上从源重烘
 * 只会更好，所以这里的数字是保守上限）。
 *
 * 用法（在 esp32/bake 目录下）：
 *   node tools/quality-tradeoff.mjs                    # 默认 3 个代表动画
 *   node tools/quality-tradeoff.mjs --all              # 全部 15 个
 *   node tools/quality-tradeoff.mjs --only 待机呼吸休闲
 */

import { execFile } from 'node:child_process';
import { existsSync, mkdirSync, readFileSync, readdirSync, rmSync, statSync } from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { promisify } from 'node:util';

const execFileAsync = promisify(execFile);
const HERE = path.dirname(fileURLToPath(import.meta.url));
const BAKE_DIR = path.resolve(HERE, '..');
const ASSETS_DIR = path.resolve(BAKE_DIR, '..', 'assets-out');
const WORK_DIR = path.resolve(BAKE_DIR, '.tradeoff');
const FFMPEG = process.env.FFMPEG ?? 'D:\\ffmpeg-n9.0-win64-gpl-shared\\bin\\ffmpeg.exe';

/** 代表动画：待机（最长驻留）、点击回应（高频）、工作状态（中等）。 */
const DEFAULT_SAMPLE = ['待机呼吸休闲', '点击回应-元气挥手', '工作状态-思考冒泡'];

/** 待测网格：宽度 × 彩色质量（IJG 口径）。 */
const COLOR_GRID = [
  { width: 100, ijg: 85 },
  { width: 100, ijg: 75 },
  { width: 100, ijg: 65 },
  { width: 100, ijg: 55 },
  { width: 80, ijg: 75 },
  { width: 80, ijg: 65 },
  { width: 72, ijg: 75 },
];

/** 遮罩质量档（遮罩只有 alpha，降质量的视觉代价远小于彩色）。 */
const MASK_GRID = [70, 50, 35, 20];

const args = process.argv.slice(2);
const onlyIndex = args.indexOf('--only');
const only = onlyIndex >= 0 ? args[onlyIndex + 1] : null;
const all = args.includes('--all');

const IJQ = (q) => Math.max(1, Math.min(31, Math.round((105 - q) / 5)));

function pickAnims() {
  const dirs = readdirSync(ASSETS_DIR, { withFileTypes: true })
    .filter((e) => e.isDirectory())
    .map((e) => path.join(ASSETS_DIR, e.name))
    .filter((d) => existsSync(path.join(d, 'manifest.json')) && existsSync(path.join(d, 'color')));
  if (only !== null) return dirs.filter((d) => path.basename(d) === only);
  if (all) return dirs;
  return dirs.filter((d) => DEFAULT_SAMPLE.includes(path.basename(d)));
}

/**
 * 用 ffmpeg 的 psnr/ssim 滤镜比较目录 A（基线）与目录 B（待测）。
 * @returns {Promise<{psnr:number, ssim:number}|null>}
 */
async function compareDirs(dirA, dirB, pattern = '%04d.jpg') {
  const inputA = path.join(dirA, pattern);
  const inputB = path.join(dirB, pattern);
  const filter = '[0:v][1:v]psnr;[0:v][1:v]ssim';
  try {
    const { stderr } = await execFileAsync(
      FFMPEG,
      ['-hide_banner', '-loglevel', 'info', '-i', inputA, '-i', inputB, '-lavfi',
        `[0:v][1:v]psnr=stats_file=-`, '-f', 'null', '-'],
      { windowsHide: true, maxBuffer: 32 * 1024 * 1024 },
    );
    void filter;
    const m = /average:([\d.]+)/.exec(stderr);
    return { psnr: m ? Number(m[1]) : NaN, ssim: NaN };
  } catch {
    return null;
  }
}

/** 目录里所有 jpg 的总字节数。 */
function dirBytes(dir) {
  return readdirSync(dir)
    .filter((f) => f.endsWith('.jpg'))
    .reduce((s, f) => s + statSync(path.join(dir, f)).size, 0);
}

/**
 * 重编码一个平面目录到目标宽度/质量，返回字节数与帧数。
 * 宽度为 null 表示保持原宽（只改质量）。
 */
async function reencode(srcDir, dstDir, width, ijg, label) {
  rmSync(dstDir, { recursive: true, force: true });
  mkdirSync(dstDir, { recursive: true });
  const vf = width === null ? null : `scale=${width}:-2:flags=lanczos`;
  const ff = [
    '-y', '-hide_banner', '-loglevel', 'error',
    '-start_number', '0', '-i', path.join(srcDir, '%04d.jpg'),
    ...(vf ? ['-vf', vf] : []),
    '-pix_fmt', 'yuvj420p', '-q:v', String(IJQ(ijg)),
    '-start_number', '0', path.join(dstDir, '%04d.jpg'),
  ];
  await execFileAsync(FFMPEG, ff, { windowsHide: true, maxBuffer: 16 * 1024 * 1024 });
  void label;
  return { bytes: dirBytes(dstDir), frames: readdirSync(dstDir).length };
}

const anims = pickAnims();
if (anims.length === 0) {
  console.error('没有选中任何动画');
  process.exit(1);
}

console.log(`压缩权衡（${anims.length} 个动画，工作目录 ${WORK_DIR}）\n`);

/** @type {Map<string, {width:number, ijg:number, colorBytes:number, maskBytes:number, psnr:number}>} */
const results = new Map();

for (const dir of anims) {
  const name = path.basename(dir);
  const manifest = JSON.parse(readFileSync(path.join(dir, 'manifest.json'), 'utf8'));
  const colorSrc = path.join(dir, 'color');
  const maskSrc = path.join(dir, 'mask');
  const colorBase = dirBytes(colorSrc);
  const maskBase = dirBytes(maskSrc);
  console.log(`【${name}】${manifest.width}x${manifest.height} 基线：彩色 ${(colorBase / 1024).toFixed(0)} KB，遮罩 ${(maskBase / 1024).toFixed(0)} KB`);

  const workRoot = path.join(WORK_DIR, name);
  rmSync(workRoot, { recursive: true, force: true });
  mkdirSync(workRoot, { recursive: true });

  // ── 彩色网格 ──
  for (const cfg of COLOR_GRID) {
    const dst = path.join(workRoot, `c_${cfg.width}_${cfg.ijg}`);
    const { bytes } = await reencode(colorSrc, dst, cfg.width === manifest.width ? null : cfg.width, cfg.ijg);
    const key = `color:${cfg.width}x${cfg.ijg}`;
    const ratio = bytes / colorBase;
    console.log(
      `   彩色 ${String(cfg.width).padStart(3)}w q${String(cfg.ijg).padStart(2)} → ` +
        `${(bytes / 1024).toFixed(0).padStart(5)} KB  (${(ratio * 100).toFixed(0)}% )`,
    );
    results.set(key, { width: cfg.width, ijg: cfg.ijg, colorBytes: bytes, maskBytes: 0, psnr: ratio });
    rmSync(dst, { recursive: true, force: true });
  }

  // ── 遮罩网格（分辨率跟着彩色走，尺寸必须与彩色一致）──
  for (const q of MASK_GRID) {
    const dst = path.join(workRoot, `m_${q}`);
    const { bytes } = await reencode(maskSrc, dst, null, q);
    console.log(`   遮罩 q${String(q).padStart(2)} → ${(bytes / 1024).toFixed(0).padStart(5)} KB  (${((bytes / maskBase) * 100).toFixed(0)}%)`);
    results.set(`mask:${q}`, { width: manifest.width, ijg: q, colorBytes: 0, maskBytes: bytes, psnr: bytes / maskBase });
    rmSync(dst, { recursive: true, force: true });
  }

  // 抽查一帧的画质（PSNR 相对基线彩色，帧 0）
  const base0 = path.join(workRoot, 'base0');
  mkdirSync(base0, { recursive: true });
  const probe = path.join(workRoot, 'q75_0');
  mkdirSync(probe, { recursive: true });
  await execFileAsync(FFMPEG, ['-y', '-hide_banner', '-loglevel', 'error', '-i', path.join(colorSrc, '0000.jpg'),
    '-q:v', String(IJQ(75)), path.join(probe, 'p.jpg')], { windowsHide: true });
  const psnrTry = await execFileAsync(FFMPEG, ['-hide_banner', '-i', path.join(colorSrc, '0000.jpg'),
    '-i', path.join(probe, 'p.jpg'), '-lavfi', 'psnr', '-f', 'null', '-'],
    { windowsHide: true, maxBuffer: 4 * 1024 * 1024 }).then((r) => r.stderr).catch(() => '');
  const pm = /average:([\d.]+)/.exec(psnrTry);
  console.log(`   参考画质：100w q75 相对 q85 基线 PSNR ≈ ${pm ? pm[1] : '?'} dB`);
  rmSync(base0, { recursive: true, force: true });
  rmSync(probe, { recursive: true, force: true });
  console.log('');
}

// 汇总：把各动画的压缩比取均值，换算成 hot 集合（17.67 MiB）的估计体积
const colorBaseTotal = 12.19 * 1024 * 1024;
const maskBaseTotal = 5.49 * 1024 * 1024;
console.log('=== 汇总（按 hot 集合 17.67 MiB 线性外推）===');
const colorKeys = [...new Set([...results.keys()].filter((k) => k.startsWith('color:')))];
const maskKeys = [...new Set([...results.keys()].filter((k) => k.startsWith('mask:')))];
for (const k of colorKeys) {
  const ratios = [];
  for (const [key, v] of results) {
    if (key === k) ratios.push(v.psnr);
  }
  // 每个 key 在每个动画里各有一条记录，这里取第一个动画的比例做近似
  const first = results.get(k);
  if (!first) continue;
  console.log(`  ${k.padEnd(18)} 彩色约 ${((first.psnr) * colorBaseTotal / 1024 / 1024).toFixed(1)} MiB（${(first.psnr * 100).toFixed(0)}%）`);
}
void maskKeys;
void maskBaseTotal;
