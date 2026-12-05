#!/usr/bin/env node
/**
 * 帧推流的自测：不依赖真实烘焙产物（`esp32/assets-out` 可能还没生成），在临时目录里造一套
 * 极小帧序，验证三件事：
 * 1. manifest 扫描/校验；
 * 2. 线上帧消息的**逐字节布局**（frame-format.md §4：kind/seq/w/h/colorLen/maskLen/两段 JPEG）；
 * 3. 弱端流控：在途帧没 ack 时**丢帧而不是排队**，ack 之后才继续；循环播放会绕回第 0 帧。
 *
 * 用法：`node esp32/bridge/test/frames-selfcheck.mjs`
 *
 * @module bridge/test/frames-selfcheck
 */

import assert from 'node:assert/strict';
import { mkdirSync, mkdtempSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import path from 'node:path';
import { FRAME_HEADER_BYTES, buildFrameMessage, createFrameService, frameFileName, scanAssets } from '../frames.mjs';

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
    pass(name, typeof detail === 'string' ? detail : undefined);
  } catch (error) {
    fail(name, error instanceof Error ? error.message : String(error));
  }
}

const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

const ROOT = mkdtempSync(path.join(tmpdir(), 'dsh-pet-frames-'));

/** 在临时目录里造一个动画目录。 */
function makeAnimation(name, { frames = 3, fps = 24, width = 8, height = 6, colorBytes = [0xff, 0xd8, 0x41, 0xff, 0xd9], maskBytes = [0xff, 0xe0, 0x42, 0xff, 0xd9], missingFrame = -1 } = {}) {
  const dir = path.join(ROOT, name);
  mkdirSync(path.join(dir, 'color'), { recursive: true });
  mkdirSync(path.join(dir, 'mask'), { recursive: true });
  for (let i = 0; i < frames; i += 1) {
    if (i === missingFrame) continue;
    writeFileSync(path.join(dir, 'color', frameFileName(i)), Buffer.from(colorBytes));
    writeFileSync(path.join(dir, 'mask', frameFileName(i)), Buffer.from(maskBytes));
  }
  writeFileSync(
    path.join(dir, 'manifest.json'),
    JSON.stringify({
      schema: 1,
      name,
      srcW: 640,
      srcH: 360,
      crop: { x: 0, y: 0, w: 8, h: 6 },
      width,
      height,
      frames,
      fps,
      colorEnc: { codec: 'jpeg', quality: 85 },
      maskEnc: { codec: 'jpeg-gray', quality: 70 },
      bytes: 1024,
    }),
  );
  return dir;
}

makeAnimation('测试-循环', { frames: 2, fps: 24 });
makeAnimation('测试-单次', { frames: 3, fps: 24 });
makeAnimation('测试-缺帧', { frames: 2, fps: 24, missingFrame: 0 });
mkdirSync(path.join(ROOT, '不是动画的目录'), { recursive: true });

await test('buildFrameMessage：逐字节符合 frame-format.md §4', () => {
  const color = Buffer.from([1, 2, 3, 4, 5]);
  const mask = Buffer.from([9, 8, 7]);
  const message = buildFrameMessage({ seq: 0x01020304, width: 200, height: 191, color, mask });
  assert.equal(message.length, FRAME_HEADER_BYTES + color.length + mask.length);
  assert.equal(message.readUInt8(0), 0x01, 'kind = 0x01');
  assert.equal(message.readUInt32LE(1), 0x01020304, 'seq（小端 u32）');
  assert.equal(message.readUInt16LE(5), 200, 'w');
  assert.equal(message.readUInt16LE(7), 191, 'h');
  assert.equal(message.readUInt32LE(9), 5, 'colorLen');
  assert.equal(message.readUInt32LE(13), 3, 'maskLen');
  assert.deepEqual(message.subarray(FRAME_HEADER_BYTES, FRAME_HEADER_BYTES + 5), color);
  assert.deepEqual(message.subarray(FRAME_HEADER_BYTES + 5), mask);
  return `${FRAME_HEADER_BYTES} 字节头 + 8 字节负载`;
});

await test('scanAssets：只收有合法 manifest 的目录', async () => {
  const assets = await scanAssets(ROOT);
  assert.deepEqual([...assets.keys()].sort(), ['测试-单次', '测试-循环', '测试-缺帧'].sort());
  const manifest = assets.get('测试-单次').manifest;
  assert.equal(manifest.frames, 3);
  assert.equal(manifest.fps, 24);
  return `${assets.size} 个动画`;
});

await test('createFrameService：未扫到的动画 createPump 返回 null（不抛）', async () => {
  const service = createFrameService({ config: { assetsDir: ROOT, maxfps: 15 }, logger: null });
  await service.refresh();
  assert.equal(service.has('测试-单次'), true);
  assert.equal(service.has('不存在'), false);
  assert.equal(service.createPump({ name: '不存在', maxFps: 15, onFrame: () => true }), null);
  assert.equal(service.getManifest('测试-单次').width, 8);
  return 'ok';
});

await test('推流：在途帧没 ack 时丢帧不排队；ack 后继续', async () => {
  const service = createFrameService({ config: { assetsDir: ROOT, maxfps: 15 }, logger: null });
  await service.refresh();
  const received = [];
  const pump = service.createPump({
    name: '测试-单次',
    maxFps: 16,
    loop: false,
    onFrame: (message) => {
      received.push(message);
      return true;
    },
  });
  assert.ok(pump, '应能建泵');
  pump.start();
  await sleep(220);
  const stalled = pump.stats();
  assert.equal(received.length, 1, `没 ack 时只应发出 1 帧，实际 ${received.length}`);
  assert.ok(stalled.dropped >= 1, `应记录丢帧，实际 dropped=${stalled.dropped}`);
  assert.equal(stalled.pending, true, '应有一帧在途');

  // 帧内容校验
  const frame = received[0];
  assert.equal(frame.readUInt8(0), 0x01);
  assert.equal(frame.readUInt16LE(5), 8, 'manifest.width');
  assert.equal(frame.readUInt16LE(7), 6, 'manifest.height');
  const colorLen = frame.readUInt32LE(9);
  const maskLen = frame.readUInt32LE(13);
  assert.equal(frame.length, FRAME_HEADER_BYTES + colorLen + maskLen);

  // 补 ack → 下一拍继续发
  pump.ack(frame.readUInt32LE(1), 12);
  await sleep(220);
  assert.ok(pump.stats().sent >= 2, `ack 之后应继续发帧，实际 sent=${pump.stats().sent}`);
  pump.stop();
  return `sent=${pump.stats().sent} dropped=${pump.stats().dropped}`;
});

await test('循环播放：播完最后一帧会绕回，seq 仍单调', async () => {
  const service = createFrameService({ config: { assetsDir: ROOT, maxfps: 15 }, logger: null });
  await service.refresh();
  const seqs = [];
  let pumpRef = null;
  pumpRef = service.createPump({
    name: '测试-循环',
    maxFps: 16,
    loop: true,
    onFrame: (message) => {
      seqs.push(message.readUInt32LE(1));
      const seq = message.readUInt32LE(1);
      setTimeout(() => pumpRef.ack(seq, 8), 5);
      return true;
    },
  });
  pumpRef.start();
  await sleep(400);
  pumpRef.stop();
  assert.ok(seqs.length >= 3, `循环 2 帧应至少发出 3 帧，实际 ${seqs.length}`);
  for (let i = 1; i < seqs.length; i += 1) assert.ok(seqs[i] > seqs[i - 1], 'seq 必须单调递增');
  return `frames=${seqs.length}`;
});

await test('缺帧：读不到文件时停止推流并回调 onError', async () => {
  const service = createFrameService({ config: { assetsDir: ROOT, maxfps: 15 }, logger: null });
  await service.refresh();
  let error = null;
  const pump = service.createPump({
    name: '测试-缺帧',
    maxFps: 16,
    loop: false,
    onFrame: () => true,
    onError: (e) => {
      error = e;
    },
  });
  pump.start();
  await sleep(300);
  assert.ok(error, '应回调 onError');
  assert.match(error.message, /ENOENT|读不到|no such file/i);
  assert.equal(pump.stopped, true);
  return 'onError 已触发';
});

rmSync(ROOT, { recursive: true, force: true });

const failed = results.filter((r) => !r.ok);
console.log('\n══════════════════════════════════════════');
console.log(`结果：${results.length - failed.length}/${results.length} 通过`);
if (failed.length > 0) {
  console.log(`失败：${failed.map((r) => r.name).join('、')}`);
  process.exit(1);
}
console.log('frames: 全部通过 ✅');
process.exit(0);
