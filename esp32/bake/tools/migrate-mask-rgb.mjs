/**
 * @file migrate-mask-rgb.mjs
 * @brief 把已烘焙的**单分量灰度遮罩 JPEG** 原地重编码成**3 分量 JPEG**。
 *
 * 【为什么需要这个迁移】ROM 版 tjpgd（ESP32-S3，`ESP_ROM_HAS_JPEG_DECODE`）不认
 * 单分量灰度 JPEG —— `jd_prepare()` 直接返回 `JDR_FMT3`（Not supported JPEG standard）。
 * 彩色帧（3 分量）解得动，遮罩全挂，日志里就是这个症状。三条路里选了"改数据"：
 *   1. 换解码器（espressif/esp_jpeg）→ 引入离线依赖、+flash；
 *   2. 遮罩改 3 分量 → 数据源自己可控，固件一行不用改（本来就取 R 通道当 A8）。
 *
 * 色度平面恒为 128（灰），4:2:0 下压缩后几乎不占空间，实测体积只涨 ~5%。
 *
 * 用法（在 esp32/bake 目录下）：
 *   node tools/migrate-mask-rgb.mjs            # 原地迁移 assets-out 下全部遮罩
 *   node tools/migrate-mask-rgb.mjs --dry-run  # 只统计，不写盘
 *   node tools/migrate-mask-rgb.mjs --dir ../../assets-out/待机呼吸休闲/mask
 *
 * @note 幂等：已经是 3 分量的文件自动跳过（按 SOF0 的分量数判断）。
 */

import { execFile } from 'node:child_process';
import { readdirSync, readFileSync, statSync, writeFileSync } from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { promisify } from 'node:util';

const execFileAsync = promisify(execFile);

const HERE = path.dirname(fileURLToPath(import.meta.url));
const BAKE_DIR = path.resolve(HERE, '..');
const ASSETS_DIR = path.resolve(BAKE_DIR, '..', 'assets-out');
const FFMPEG = process.env.FFMPEG ?? 'D:\\ffmpeg-n9.0-win64-gpl-shared\\bin\\ffmpeg.exe';
const QUALITY = 70; // 与 bake.mjs 的 MASK_QUALITY 一致

const args = process.argv.slice(2);
const dryRun = args.includes('--dry-run');
const dirIndex = args.indexOf('--dir');
const maskDirs =
  dirIndex >= 0
    ? [path.resolve(args[dirIndex + 1])]
    : readdirSync(ASSETS_DIR, { withFileTypes: true })
        .filter((e) => e.isDirectory())
        .map((e) => path.join(ASSETS_DIR, e.name, 'mask'))
        .filter((p) => {
          try {
            return statSync(p).isDirectory();
          } catch {
            return false;
          }
        });

/** 读 JPEG 的 SOF 段，返回分量数（0 表示没找到 SOF）。 */
function colorComponents(buf) {
  let i = 2;
  while (i < buf.length - 9) {
    if (buf[i] !== 0xff) {
      i += 1;
      continue;
    }
    const m = buf[i + 1];
    if (m === 0xd8 || m === 0x01 || (m >= 0xd0 && m <= 0xd7)) {
      i += 2;
      continue;
    }
    if (m === 0xda) return 0;
    const seglen = (buf[i + 2] << 8) | buf[i + 3];
    if (m >= 0xc0 && m <= 0xcf && m !== 0xc4 && m !== 0xc8 && m !== 0xcc) {
      return buf[i + 9];
    }
    i += 2 + seglen;
  }
  return 0;
}

/** 用 ffmpeg 把灰度 JPEG 重编码成 yuvj420p（3 分量），原地覆盖。 */
async function reencode(file) {
  const tmp = `${file}.tmp.jpg`;
  await execFileAsync(
    FFMPEG,
    // 输入是灰度 JPEG，ffmpeg 自动转 RGB 再转 yuvj420p；色度为常数 → 极小
    ['-y', '-loglevel', 'error', '-i', file, '-pix_fmt', 'yuvj420p', '-q:v', String(Math.round((105 - QUALITY) / 5)), '-f', 'image2', tmp],
    { windowsHide: true, maxBuffer: 4 * 1024 * 1024 },
  );
  writeFileSync(file, readFileSync(tmp));
  const { unlinkSync } = await import('node:fs');
  unlinkSync(tmp);
}

let converted = 0;
let skipped = 0;
let failed = 0;
let oldBytes = 0;
let newBytes = 0;

for (const dir of maskDirs) {
  let files;
  try {
    files = readdirSync(dir).filter((f) => f.endsWith('.jpg'));
  } catch {
    continue;
  }
  const label = path.basename(path.dirname(dir));
  process.stdout.write(`[${label}] ${files.length} 帧`);
  for (const f of files) {
    const file = path.join(dir, f);
    const before = statSync(file).size;
    const ncomp = colorComponents(readFileSync(file));
    if (ncomp === 3) {
      skipped += 1;
      continue;
    }
    if (dryRun) {
      converted += 1;
      oldBytes += before;
      continue;
    }
    try {
      await reencode(file);
      converted += 1;
      oldBytes += before;
      newBytes += statSync(file).size;
    } catch (err) {
      failed += 1;
      console.error(`\n  失败 ${file}: ${err.message}`);
    }
    if (converted % 200 === 0) process.stdout.write('.');
  }
  process.stdout.write(' 完成\n');
}

const delta = newBytes - oldBytes;
console.log(
  `\n迁移${dryRun ? '（dry-run）' : ''}：转换 ${converted} 帧，跳过 ${skipped}（已是 3 分量），失败 ${failed}`,
);
if (!dryRun && converted > 0) {
  console.log(
    `体积：${(oldBytes / 1048576).toFixed(2)} MB → ${(newBytes / 1048576).toFixed(2)} MB` +
      `（${delta >= 0 ? '+' : ''}${((delta / oldBytes) * 100).toFixed(1)}%）`,
  );
}
