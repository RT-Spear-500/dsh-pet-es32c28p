#!/usr/bin/env node
/**
 * gen-picture-header.mjs — 把一张表情包 PNG 变成固件里的 C 数组（内置演示图）。
 *
 * 为什么需要：设备端「图片」菜单必须**离线也能立刻展示一张图** —— 网络没连上、
 * 电脑端没开、bridge 没有配图时，用户点了不能只弹一句"没有图"。所以内置一张
 * 220x220 的 JPEG（~20 KB flash），随固件走；bridge 下发的桌面配图到了会再覆盖它
 * （显示逻辑见 main.c picture_show()）。
 *
 * 用哪些素材：默认取桌面版表情包里的 `可爱.png`（就是桌面宠物本体的立绘），
 * 一张图同时表达"这是谁"和"图片能怎么展示"。换图直接改 DEFAULT_SOURCE 或传参。
 *
 * 产物格式（与 frame_decode_image 的约束一致）：
 *   - JPEG（mjpeg），设备端 ROM tjpgd 解码，不透明（A8 全 255）；
 *   - 尺寸等比缩到 **长边 220**：浮层上限 300x220，方图 220x220 正好铺满高度。
 *   缩放必须在这里做：设备端不解码后缩放（LVGL 每帧重采样会掉帧）。
 *
 * 用法：
 *   node esp32/bake/tools/gen-picture-header.mjs
 *   node esp32/bake/tools/gen-picture-header.mjs --src <png> --out <header.h> --name demo
 */
import { spawnSync } from 'node:child_process';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const HERE = path.dirname(fileURLToPath(import.meta.url));
const ESP32_DIR = path.resolve(HERE, '..', '..');
const REPO_DIR = path.resolve(ESP32_DIR, '..');

/** 默认素材：桌面宠物本体立绘（表情包同名 key = 可爱）。 */
const DEFAULT_SOURCE = path.join(REPO_DIR, 'dsh-pet', 'assets', 'memes', '可爱.png');
const DEFAULT_OUT = path.join(ESP32_DIR, 'firmware', 'main', 'assets', 'demo_picture.h');
const DEFAULT_NAME = 'demo_picture';

/** 与 frame_decode_image() 的上限一致：300x220；方图缩到 220x220。 */
const MAX_W = 300;
const MAX_H = 220;
const JPEG_QUALITY = '3'; // ffmpeg -q:v（1~31，越小越好）；q3 ≈ IJG 90

/** ffmpeg 路径：默认与 bake 一致，可用环境变量 FFMPEG 覆盖。 */
const FFMPEG = process.env.FFMPEG || 'D:\\ffmpeg-n9.0-win64-gpl-shared\\bin\\ffmpeg.exe';

function parseArgs(argv) {
  const out = { src: DEFAULT_SOURCE, out: DEFAULT_OUT, name: DEFAULT_NAME };
  for (let i = 0; i < argv.length; i++) {
    const a = argv[i];
    if (a === '--src' && i + 1 < argv.length) out.src = path.resolve(argv[++i]);
    else if (a === '--out' && i + 1 < argv.length) out.out = path.resolve(argv[++i]);
    else if (a === '--name' && i + 1 < argv.length) out.name = argv[++i];
    else if (a === '--help' || a === '-h') out.help = true;
    else throw new Error(`未知参数：${a}`);
  }
  return out;
}

/** 用 ffmpeg 把 PNG 等比缩到 MAX_W/MAX_H 内并编码为 JPEG。 */
function bakeJpeg(src, dst) {
  const filter =
    `scale=${MAX_W}:${MAX_H}:force_original_aspect_ratio=decrease:force_divisible_by=2`;
  // '-pix_fmt yuvj420p' 必须显式指定：PNG 输入时 ffmpeg 会选 4:4:4，而设备 ROM
  // tjpgd 不解 4:4:4（jd_prepare 返回 8），表现为「静帧图片解码失败」。
  const args = [
    '-y', '-i', src, '-vf', filter,
    '-pix_fmt', 'yuvj420p',
    '-q:v', JPEG_QUALITY,
    '-f', 'mjpeg', dst,
  ];
  const r = spawnSync(FFMPEG, args, { encoding: 'utf8', windowsHide: true });
  if (r.status !== 0) {
    throw new Error(
      `ffmpeg 失败（status=${r.status ?? 'null'}）：${(r.stderr || r.error?.message || '').slice(-1200)}`,
    );
  }
  return fs.readFileSync(dst);
}

/** JPEG 像素尺寸（解析 SOF0/SOF2 段），用来把尺寸写进注释/校验。 */
function jpegSize(buf) {
  let off = 2;
  while (off + 9 < buf.length) {
    if (buf[off] !== 0xff) {
      off++;
      continue;
    }
    const marker = buf[off + 1];
    const len = buf.readUInt16BE(off + 2);
    if (marker >= 0xc0 && marker <= 0xcf && marker !== 0xc4 && marker !== 0xc8 && marker !== 0xcc) {
      return { h: buf.readUInt16BE(off + 5), w: buf.readUInt16BE(off + 7) };
    }
    off += 2 + len;
  }
  throw new Error('没找到 JPEG SOF 段');
}

/** 字节数组转 C 字面量（每行 16 个，行宽可控）。 */
function toCArray(name, buf) {
  const lines = [];
  for (let i = 0; i < buf.length; i += 16) {
    const row = Array.from(buf.subarray(i, i + 16), (b) => b.toString(10)).join(', ');
    lines.push(`    ${row},`);
  }
  return `static const uint8_t ${name}_jpeg[] = {\n${lines.join('\n')}\n};\n`;
}

function main() {
  const opt = parseArgs(process.argv.slice(2));
  if (opt.help) {
    console.log('用法: node esp32/bake/tools/gen-picture-header.mjs [--src png] [--out header.h] [--name demo_picture]');
    return;
  }
  if (!fs.existsSync(opt.src)) throw new Error(`素材不存在：${opt.src}`);
  if (!fs.existsSync(FFMPEG)) throw new Error(`找不到 ffmpeg：${FFMPEG}（可用环境变量 FFMPEG 覆盖）`);

  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'dsh-pic-'));
  const tmpJpg = path.join(tmpDir, 'demo.jpg');
  const jpeg = bakeJpeg(opt.src, tmpJpg);
  const { w, h } = jpegSize(jpeg);
  fs.rmSync(tmpDir, { recursive: true, force: true });

  const header = `/**
 * @file ${path.basename(opt.out)}
 * @brief 设备端内置演示图片（自动生成，勿手改）。
 *
 * 由 esp32/bake/tools/gen-picture-header.mjs 生成：
 *   node esp32/bake/tools/gen-picture-header.mjs
 *
 * 素材：${path.relative(REPO_DIR, opt.src).replace(/\\/g, '/')}
 * 产物：${w}x${h} JPEG（${(jpeg.length / 1024).toFixed(1)} KB），不透明，
 *       上限 ${MAX_W}x${MAX_H} 与 frame_decode_image() 一致。
 *
 * 用途：互动菜单「图片」先本地展示这张图（离线可用），bridge 随后下发的
 * 桌面配图（kind=0x04）到了会覆盖它；见 main.c picture_show()。
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#define DEMO_PICTURE_W ${w}
#define DEMO_PICTURE_H ${h}

${toCArray(opt.name, jpeg)}
static const size_t ${opt.name}_jpeg_len = sizeof(${opt.name}_jpeg);
`;

  fs.mkdirSync(path.dirname(opt.out), { recursive: true });
  fs.writeFileSync(opt.out, header, 'utf8');
  console.log(
    `已生成 ${path.relative(REPO_DIR, opt.out)}：${w}x${h}，${jpeg.length} 字节（${(jpeg.length / 1024).toFixed(1)} KB）`,
  );
}

try {
  main();
} catch (error) {
  console.error(`gen-picture-header 失败：${error.message}`);
  process.exit(1);
}
