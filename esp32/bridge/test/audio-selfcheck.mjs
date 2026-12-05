#!/usr/bin/env node
/**
 * 音频自测：**不碰 DSH、不出声**，用本地生成的 WAV 走一遍真实 ffmpeg 转码链路。
 *
 * 覆盖：
 * 1. `pcmToWav`：WAV 头字段（RIFF/WAVE/fmt/data、采样率、声道、位深、长度）；
 * 2. `splitPcmChunks` / `buildPcmChunk`：100ms 切片与线上分片布局（protocol.md §5，kind=0x02）；
 * 3. `createRecorder`：上行分片累积、超限丢弃、`asr_commit` 封 WAV；
 * 4. `createAudioService.speakToPcm`：假 dsh 返回 WAV → 真 ffmpeg 转 16k mono PCM16 → 缓存命中。
 *
 * 需要本机 ffmpeg（配置里的 `ffmpeg`）；不存在时第 4 项标 SKIP，其余仍跑。
 *
 * 用法：`node esp32/bridge/test/audio-selfcheck.mjs`
 *
 * @module bridge/test/audio-selfcheck
 */

import assert from 'node:assert/strict';
import { createHash } from 'node:crypto';
import { existsSync, mkdtempSync, readFileSync, readdirSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import path from 'node:path';
import {
  BITS,
  CHANNELS,
  KIND_PCM,
  PCM_CHUNK_BYTES,
  SAMPLE_RATE,
  buildPcmChunk,
  createAudioService,
  createRecorder,
  pcmToWav,
  splitPcmChunks,
} from '../audio.mjs';
import { DEFAULT_FFMPEG } from '../config.mjs';

const results = [];
function pass(name, detail) {
  results.push({ ok: true, name });
  console.log(`PASS  ${name}${detail ? `  ${detail}` : ''}`);
}
function fail(name, detail) {
  results.push({ ok: false, name, detail });
  console.log(`FAIL  ${name}  ${detail ?? ''}`);
}
async function test(name, fn) {
  try {
    const detail = await fn();
    if (detail === 'SKIP') return;
    pass(name, typeof detail === 'string' ? detail : undefined);
  } catch (error) {
    fail(name, error instanceof Error ? error.message : String(error));
  }
}

const CACHE_DIR = mkdtempSync(path.join(tmpdir(), 'dsh-pet-audio-'));

/** 生成一段 440Hz 正弦的 PCM16（16k mono）。 */
function makeSinePcm(seconds, freq = 440) {
  const samples = Math.floor(SAMPLE_RATE * seconds);
  const pcm = Buffer.alloc(samples * 2);
  for (let i = 0; i < samples; i += 1) {
    const value = Math.round(Math.sin((2 * Math.PI * freq * i) / SAMPLE_RATE) * 12000);
    pcm.writeInt16LE(value, i * 2);
  }
  return pcm;
}

await test('pcmToWav：WAV 头字段正确', () => {
  const pcm = makeSinePcm(0.1);
  const wav = pcmToWav(pcm);
  assert.equal(wav.subarray(0, 4).toString('ascii'), 'RIFF');
  assert.equal(wav.readUInt32LE(4), 36 + pcm.length);
  assert.equal(wav.subarray(8, 12).toString('ascii'), 'WAVE');
  assert.equal(wav.subarray(12, 16).toString('ascii'), 'fmt ');
  assert.equal(wav.readUInt16LE(20), 1, 'PCM 格式');
  assert.equal(wav.readUInt16LE(22), CHANNELS);
  assert.equal(wav.readUInt32LE(24), SAMPLE_RATE);
  assert.equal(wav.readUInt32LE(28), SAMPLE_RATE * CHANNELS * 2, 'byteRate');
  assert.equal(wav.readUInt16LE(32), CHANNELS * 2, 'blockAlign');
  assert.equal(wav.readUInt16LE(34), BITS);
  assert.equal(wav.subarray(36, 40).toString('ascii'), 'data');
  assert.equal(wav.readUInt32LE(40), pcm.length);
  assert.equal(wav.length, 44 + pcm.length);
  return `${pcm.length} B PCM → ${wav.length} B WAV`;
});

await test('splitPcmChunks：按 100ms 切片，最后一片可短', () => {
  const pcm = makeSinePcm(0.25); // 250ms → 8000 B
  const chunks = splitPcmChunks(pcm);
  assert.equal(chunks.length, 3, `应为 3 片，实际 ${chunks.length}`);
  assert.equal(chunks[0].length, PCM_CHUNK_BYTES);
  assert.equal(chunks[1].length, PCM_CHUNK_BYTES);
  assert.equal(chunks[2].length, pcm.length - 2 * PCM_CHUNK_BYTES);
  assert.equal(Buffer.concat(chunks).length, pcm.length, '拼接后必须与输入等长');
  return chunks.map((c) => c.length).join('+');
});

await test('buildPcmChunk：逐字节符合 protocol.md §5（kind=0x02）', () => {
  const pcm = Buffer.from([1, 2, 3, 4]);
  const chunk = buildPcmChunk({ seq: 0x0a0b0c0d, pcm });
  assert.equal(chunk.readUInt8(0), KIND_PCM);
  assert.equal(chunk.readUInt32LE(1), 0x0a0b0c0d, 'seq 小端 u32');
  assert.equal(chunk.readUInt16LE(5), SAMPLE_RATE);
  assert.equal(chunk.readUInt8(7), CHANNELS);
  assert.equal(chunk.readUInt8(8), BITS);
  assert.equal(chunk.readUInt32LE(9), pcm.length);
  assert.deepEqual(chunk.subarray(13), pcm);
  assert.equal(chunk.length, 13 + pcm.length);
  return '13 字节头';
});

await test('createRecorder：累积 → 超限丢弃 → commit 封 WAV', () => {
  // 上限 200ms = 6400B
  const recorder = createRecorder({ maxBytes: SAMPLE_RATE * 2 * 0.2 });
  const piece = makeSinePcm(0.1); // 3200B
  assert.equal(recorder.append(piece).accepted, true);
  assert.equal(recorder.append(piece).accepted, true);
  assert.equal(recorder.durationMs, 200);
  const overflow = recorder.append(piece);
  assert.equal(overflow.accepted, false, '超限必须拒绝');
  assert.equal(overflow.full, true);
  assert.equal(recorder.bytes, SAMPLE_RATE * 2 * 0.2 - 0, '超限不改变已累积字节');
  const { wav, durationMs } = recorder.commit();
  assert.equal(durationMs, 200);
  assert.equal(wav.subarray(0, 4).toString('ascii'), 'RIFF');
  assert.equal(wav.readUInt32LE(40), 6400, 'data 长度 = 累积字节');
  assert.equal(recorder.bytes, 0, 'commit 后清空');
  assert.throws(() => recorder.commit(), /录音为空/);
  return '200ms 封 WAV';
});

await test('speakToPcm：假 dsh 的 WAV → 真 ffmpeg → 16k mono PCM16 + 缓存命中', async () => {
  if (!existsSync(DEFAULT_FFMPEG)) return 'SKIP';
  const sourceWav = pcmToWav(makeSinePcm(0.5));
  let speakCalls = 0;
  const fakeDsh = {
    async speak(text) {
      speakCalls += 1;
      assert.ok(typeof text === 'string' && text.length > 0);
      return { bytes: sourceWav, contentType: 'audio/wav' };
    },
  };
  const config = {
    ffmpeg: DEFAULT_FFMPEG,
    ffmpegOk: true,
    audio: {
      enabled: true,
      autoSpeak: false,
      voice: '',
      rate: '+0%',
      maxRecordSeconds: 5,
      cacheDir: CACHE_DIR,
    },
  };
  const service = createAudioService({ config, dsh: fakeDsh });
  assert.equal(service.enabled, true);

  const first = await service.speakToPcm('这是一个音频链路自测');
  assert.equal(first.cached, false);
  assert.ok(Math.abs(first.pcm.length - SAMPLE_RATE * 2 * 0.5) <= 4 * 2 * 5, `PCM 长度应≈16000B，实际 ${first.pcm.length}`);
  assert.ok(first.pcm.length % 2 === 0, 'PCM16 长度必须是偶数');
  assert.ok(first.durationMs >= 490 && first.durationMs <= 510, `时长应≈500ms，实际 ${first.durationMs}`);

  const second = await service.speakToPcm('这是一个音频链路自测');
  assert.equal(second.cached, true, '第二次必须命中磁盘缓存');
  assert.equal(speakCalls, 1, '缓存命中时不得再调 dsh.speak');
  assert.deepEqual(second.pcm, first.pcm);

  const files = readdirSync(CACHE_DIR).filter((f) => f.endsWith('.pcm'));
  assert.equal(files.length, 1, `缓存目录应有 1 个 pcm，实际 ${files.length}`);
  const expectedKey = createHash('sha256').update(`\u0000+0%\u0000这是一个音频链路自测`, 'utf8').digest('hex');
  assert.equal(files[0], `${expectedKey}.pcm`, '缓存文件名 = sha256(voice|rate|text)');
  assert.equal(readFileSync(path.join(CACHE_DIR, files[0])).length, first.pcm.length);

  // 空文本要拒绝，而不是让 ffmpeg 吃空输入
  await assert.rejects(() => service.speakToPcm('   '), /合成文本为空/);
  return `PCM ${first.pcm.length}B / ${first.durationMs}ms，缓存 1 命中 1`;
});

await test('createRecorder + speakToPcm 关闭时给出明确错误', async () => {
  const service = createAudioService({
    config: { ffmpeg: DEFAULT_FFMPEG, ffmpegOk: false, audio: { enabled: false, cacheDir: CACHE_DIR, maxRecordSeconds: 1 } },
    dsh: { speak: async () => ({ bytes: Buffer.alloc(0), contentType: 'audio/wav' }) },
  });
  assert.equal(service.enabled, false);
  await assert.rejects(() => service.speakToPcm('x'), /未启用/);
  const recorder = service.createRecorder();
  const piece = makeSinePcm(0.1);
  assert.equal(recorder.append(piece).accepted, true, 'maxRecordSeconds=1（32000B）时 3200B 应被接受');
  assert.equal(recorder.bytes, piece.length);
  return 'ok';
});

rmSync(CACHE_DIR, { recursive: true, force: true });

const failed = results.filter((r) => !r.ok);
console.log('\n══════════════════════════════════════════');
console.log(`结果：${results.length - failed.length}/${results.length} 通过`);
if (failed.length > 0) {
  console.log(`失败：${failed.map((r) => r.name).join('、')}`);
  process.exit(1);
}
console.log('audio: 全部通过 ✅');
process.exit(0);
