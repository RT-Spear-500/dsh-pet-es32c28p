#!/usr/bin/env node
/**
 * gen-sound-header.mjs — 把音效 WAV 变成固件里的 C 数组（兜底音源）。
 *
 * 为什么需要：音效优先从 TF 卡 `/sdcard/sound/*.wav` 读，但**没插卡也要能响**。
 * 两段音效一共 ~13 KB，直接嵌进 flash 成本极低，比"没卡就没声音"好得多。
 *
 * 输入格式要求：16 kHz / 单声道 / s16le PCM（bake 阶段已用 ffmpeg 转好）。
 * 只嵌入 PCM 数据（跳过 WAV 头），播放端按固定格式解释。
 *
 * 用法：
 *   node esp32/bake/tools/gen-sound-header.mjs
 */
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const HERE = path.dirname(fileURLToPath(import.meta.url));
const ESP32_DIR = path.resolve(HERE, '..', '..');
const SRC_DIR = path.join(ESP32_DIR, 'assets-sound');
const OUT_FILE = path.join(ESP32_DIR, 'firmware', 'main', 'audio', 'duck_sound.h');

const EXPECT_RATE = 16000;

/** 解析 WAV：返回 PCM 数据与格式信息。只支持 PCM（format 1）。 */
function parseWav(buf, file) {
  if (buf.toString('ascii', 0, 4) !== 'RIFF' || buf.toString('ascii', 8, 12) !== 'WAVE') {
    throw new Error(`${file}: 不是 RIFF/WAVE`);
  }
  let off = 12;
  let fmt = null;
  let data = null;
  while (off + 8 <= buf.length) {
    const id = buf.toString('ascii', off, off + 4);
    const size = buf.readUInt32LE(off + 4);
    const body = off + 8;
    if (id === 'fmt ') {
      fmt = {
        format: buf.readUInt16LE(body),
        channels: buf.readUInt16LE(body + 2),
        rate: buf.readUInt32LE(body + 4),
        bits: buf.readUInt16LE(body + 14),
      };
    } else if (id === 'data') {
      data = buf.subarray(body, Math.min(body + size, buf.length));
    }
    off = body + size + (size & 1);
  }
  if (fmt === null || data === null) throw new Error(`${file}: 缺少 fmt/data 块`);
  if (fmt.format !== 1 || fmt.bits !== 16) throw new Error(`${file}: 需要 PCM s16le，实际 format=${fmt.format} bits=${fmt.bits}`);
  if (fmt.channels !== 1) throw new Error(`${file}: 需要单声道，实际 ${fmt.channels} 声道`);
  if (fmt.rate !== EXPECT_RATE) throw new Error(`${file}: 需要 ${EXPECT_RATE} Hz，实际 ${fmt.rate} Hz`);
  return { pcm: data, rate: fmt.rate };
}

/** PCM 转 C 数组字面量（每行 12 个数，方便人眼扫）。 */
function toCArray(name, pcm) {
  const samples = pcm.length / 2;
  const lines = [];
  for (let i = 0; i < samples; i += 12) {
    const row = [];
    for (let j = i; j < Math.min(i + 12, samples); j++) {
      row.push(pcm.readInt16LE(j * 2));
    }
    lines.push(`    ${row.join(', ')},`);
  }
  return { samples, text: lines.join('\n') };
}

/**
 * 峰值归一化到 TARGET_PEAK（与固件 AUDIO_TARGET_PEAK 一致）。
 *
 * 增益上限 16 倍（+24 dB）：小黄鸭"松开"原素材只有 -30 dB（峰值 2142），要 ~11 倍才和
 * "按下"等响；上限给到 16 让这类素材也能拉齐，同时不至于把底噪放大成噪声。
 *
 * 插件素材 `click-duck.wav` 峰值只有满幅的 ~3%，直接放几乎听不见（实测麦克风
 * 回声只有 176，而同样音量的 1 kHz 正弦能到 7354）。素材响度不可控，所以在
 * **生成时**就拉齐，别指望素材本身够响。上限 8 倍，避免把底噪一起放大。
 */
const TARGET_PEAK = 24000;
function normalize(pcm) {
  let peak = 0;
  for (let i = 0; i < pcm.length / 2; i++) {
    const v = Math.abs(pcm.readInt16LE(i * 2));
    if (v > peak) peak = v;
  }
  if (peak === 0 || peak >= TARGET_PEAK) return { gain: 1, peak };
  const gain = Math.min(TARGET_PEAK / peak, 16);
  for (let i = 0; i < pcm.length / 2; i++) {
    const v = Math.max(-32768, Math.min(32767, Math.round(pcm.readInt16LE(i * 2) * gain)));
    pcm.writeInt16LE(v, i * 2);
  }
  return { gain, peak };
}

const press = parseWav(fs.readFileSync(path.join(SRC_DIR, 'press.wav')), 'press.wav');
const release = parseWav(fs.readFileSync(path.join(SRC_DIR, 'release.wav')), 'release.wav');
const pressNorm = normalize(press.pcm);
const releaseNorm = normalize(release.pcm);
console.log(`  归一化：按下 峰值 ${pressNorm.peak} → ×${pressNorm.gain.toFixed(2)}，` +
  `松手 峰值 ${releaseNorm.peak} → ×${releaseNorm.gain.toFixed(2)}`);
const pressC = toCArray('press', press.pcm);
const releaseC = toCArray('release', release.pcm);

const out = `/**
 * @file duck_sound.h
 * @brief 小黄鸭音效的**内嵌兜底**音源（自动生成，勿手改）。
 *
 * 由 esp32/bake/tools/gen-sound-header.mjs 从 esp32/assets-sound 下的 wav 生成。
 * 格式：16 kHz / 单声道 / s16le。TF 卡上 /sdcard/sound 下的 wav 优先，没卡时用这里的。
 *
 * 按下 / 松手拆成两段：按下取鸭子叫声的起音（"嘎"），松手取收尾（"啊"），
 * 这样触摸反馈有"按下-松手"两个听觉事件，比单声"啪"更有手感。
 */
#pragma once

#include <stdint.h>

#define DUCK_SOUND_RATE 16000

/** 按下音效：${(pressC.samples / EXPECT_RATE * 1000).toFixed(0)} ms。 */
static const int16_t duck_sound_press[${pressC.samples}] = {
${pressC.text}
};

/** 松手音效：${(releaseC.samples / EXPECT_RATE * 1000).toFixed(0)} ms。 */
static const int16_t duck_sound_release[${releaseC.samples}] = {
${releaseC.text}
};
`;

fs.mkdirSync(path.dirname(OUT_FILE), { recursive: true });
fs.writeFileSync(OUT_FILE, out, 'utf8');
console.log(`✔ 已生成 ${path.relative(ESP32_DIR, OUT_FILE)}`);
console.log(`  按下 ${pressC.samples} 采样（${((pressC.samples / EXPECT_RATE) * 1000).toFixed(0)} ms）`);
console.log(`  松手 ${releaseC.samples} 采样（${((releaseC.samples / EXPECT_RATE) * 1000).toFixed(0)} ms）`);
