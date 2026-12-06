/**
 * @file rescale-to-display.mjs
 * @brief 把已烘焙的帧**重采样到屏幕实际显示分辨率**（200 宽 → 100 宽），并改写 manifest。
 *
 * 【为什么这么做】M3 联调实测：板子解一帧 200×224 的彩色 + 200×224 的遮罩要 **80 ms**
 * （彩 46 / 罩 33），而 15 fps 的预算是 66 ms —— bridge 的自适应 fps 直接把推流降到 3 fps。
 * 根因很朴素：**解出来的像素有一半要被丢掉**。tjpgd 的 1/2 降采样虽然比全解码便宜，
 * 但 Huffman/IDCT 的绝大部分工作照样要做。
 *
 * 契约改成「烘焙产物 = 屏幕像素尺寸」后：
 *   - 解码量降到约 1/4（侧边长减半 → 8×8 块数减半再减半），预计 20 ms 上下；
 *   - 数据量减半（单帧 ~13 KB → ~7 KB），推流带宽和 TF 卡占用同步减半；
 *   - 固件不再需要降采样（`FRAME_SCALE` 0），少一层换算。
 *
 * 用法（在 esp32/bake 目录下）：
 *   node tools/rescale-to-display.mjs --dry-run        # 只打印计划
 *   node tools/rescale-to-display.mjs                  # 全部动画
 *   node tools/rescale-to-display.mjs --only 待机呼吸休闲
 *
 * @note 幂等：manifest.width 已经是 100 的动画自动跳过。
 * @note 原始 200 宽帧会被**就地替换**（产物可由 bake 重新生成，源素材在 GitHub Releases）。
 */

import { execFile } from 'node:child_process';
import { existsSync, mkdirSync, readFileSync, readdirSync, renameSync, rmSync, statSync, writeFileSync } from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { promisify } from 'node:util';

const execFileAsync = promisify(execFile);

const HERE = path.dirname(fileURLToPath(import.meta.url));
const BAKE_DIR = path.resolve(HERE, '..');
const ASSETS_DIR = path.resolve(BAKE_DIR, '..', 'assets-out');
const FFMPEG = process.env.FFMPEG ?? 'D:\\ffmpeg-n9.0-win64-gpl-shared\\bin\\ffmpeg.exe';

/** 目标宽度 = 舞台上宠物图的显示宽度（与 ui_stage.c 的 PET_W 自洽）。 */
const TARGET_W = 100;
/** 彩色质量（IJG 85 → ffmpeg -q:v 4，映射见 bake.mjs 的 ijgQualityToQscale）。 */
const COLOR_QSCALE = 4;
/** 遮罩质量（IJG 70 → -q:v 7）。 */
const MASK_QSCALE = 7;

const args = process.argv.slice(2);
const dryRun = args.includes('--dry-run');
const onlyIndex = args.indexOf('--only');
const only = onlyIndex >= 0 ? args[onlyIndex + 1] : null;

/**
 * 用一条 ffmpeg 命令把整个目录的帧序列缩放重编码。
 *
 * ffmpeg 的 image2 muxer 输出编号从 1 开始，而我们的帧是 0 基，所以先写进临时目录，
 * 再整体改名（少一次逐帧进程开销，241 帧约 2 s）。
 *
 * @param {string} srcDir  源帧目录（0000.jpg…）
 * @param {number} newH    目标高
 * @param {number} qscale  ffmpeg 质量（1~31，越小越好）
 * @param {string} label   日志用
 */
async function rescaleSequence(srcDir, newH, qscale, label) {
  const tmpDir = `${srcDir}.new`;
  rmSync(tmpDir, { recursive: true, force: true });
  mkdirSync(tmpDir, { recursive: true });

  await execFileAsync(
    FFMPEG,
    [
      '-y',
      '-loglevel',
      'error',
      '-framerate',
      '24',
      '-start_number',
      '0',
      '-i',
      path.join(srcDir, '%04d.jpg'),
      '-vf',
      `scale=${TARGET_W}:${newH}:flags=lanczos`,
      '-pix_fmt',
      'yuvj420p',
      '-q:v',
      String(qscale),
      '-start_number',
      '0',
      path.join(tmpDir, '%04d.jpg'),
    ],
    { windowsHide: true, maxBuffer: 8 * 1024 * 1024 },
  );

  // 编号平移：ffmpeg 写出 0001…000N → 我们需要 0000…000(N-1)
  const produced = readdirSync(tmpDir)
    .filter((f) => f.endsWith('.jpg'))
    .sort();
  if (produced.length === 0) {
    throw new Error(`${label}: ffmpeg 没有产出任何帧`);
  }
  rmSync(srcDir, { recursive: true, force: true });
  mkdirSync(srcDir, { recursive: true });
  for (let i = 0; i < produced.length; i++) {
    renameSync(path.join(tmpDir, produced[i]), path.join(srcDir, `${String(i).padStart(4, '0')}.jpg`));
  }
  rmSync(tmpDir, { recursive: true, force: true });
  return produced.length;
}

const anims = readdirSync(ASSETS_DIR, { withFileTypes: true })
  .filter((e) => e.isDirectory())
  .map((e) => path.join(ASSETS_DIR, e.name))
  .filter((dir) => existsSync(path.join(dir, 'manifest.json')));

let touched = 0;
let skipped = 0;
const problems = [];

for (const dir of anims) {
  const manifestPath = path.join(dir, 'manifest.json');
  const manifest = JSON.parse(readFileSync(manifestPath, 'utf8'));
  if (only !== null && manifest.name !== only) continue;
  if (manifest.width === TARGET_W) {
    skipped += 1;
    continue;
  }
  if (manifest.width !== 200) {
    problems.push(`${manifest.name}: manifest.width=${manifest.width}，期望 200（跳过）`);
    continue;
  }

  /* 用 ceil 保持与固件原 1/2 降采样的显示尺寸一致（odil 高度也走同一公式，
   * 保证彩色/遮罩严格同尺寸 —— 固件会校验两者相等，不等就丢帧）。 */
  const newH = Math.ceil(manifest.height / 2);
  const colorDir = path.join(dir, 'color');
  const maskDir = path.join(dir, 'mask');
  const colorCount = readdirSync(colorDir).filter((f) => f.endsWith('.jpg')).length;
  const maskCount = readdirSync(maskDir).filter((f) => f.endsWith('.jpg')).length;

  if (dryRun) {
    console.log(
      `  ${manifest.name}: ${manifest.width}x${manifest.height} → ${TARGET_W}x${newH}  ` +
        `(${colorCount} 彩 / ${maskCount} 罩)`,
    );
    touched += 1;
    continue;
  }

  process.stdout.write(`  ${manifest.name}: → ${TARGET_W}x${newH} …`);
  const t0 = Date.now();
  const cn = await rescaleSequence(colorDir, newH, COLOR_QSCALE, `${manifest.name}/color`);
  const mn = await rescaleSequence(maskDir, newH, MASK_QSCALE, `${manifest.name}/mask`);
  if (cn !== colorCount || mn !== maskCount) {
    problems.push(`${manifest.name}: 帧数变了（彩 ${colorCount}→${cn}，罩 ${maskCount}→${mn}），请复查`);
  }

  // manifest 是契约：宽高必须与产物一致，否则设备侧尺寸校验会丢帧
  manifest.width = TARGET_W;
  manifest.height = newH;
  writeFileSync(manifestPath, JSON.stringify(manifest, null, 2) + '\n', 'utf8');

  const bytes = readdirSync(colorDir).reduce((s, f) => s + statSync(path.join(colorDir, f)).size, 0);
  console.log(` ${((Date.now() - t0) / 1000).toFixed(1)}s，彩色 ${(bytes / 1024 / 1024).toFixed(2)} MB`);
  touched += 1;
}

console.log(
  `\n重采样${dryRun ? '（dry-run）' : ''}：处理 ${touched} 条动画，跳过 ${skipped} 条（已是 ${TARGET_W} 宽）`,
);
if (problems.length > 0) {
  console.log('问题：');
  for (const p of problems) console.log('  - ' + p);
}
