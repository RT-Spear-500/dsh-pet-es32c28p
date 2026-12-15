#!/usr/bin/env node
/**
 * 语音录音会话自测（**不碰真实 DSH、不放音**）。
 *
 * 用假 DSH HTTP 服务 + 假设备 WS 客户端验证 `asr_begin` / `asr_cancel` /
 * `asr_commit` 的会话隔离：
 * 1. 上一句只发了 PCM 没 commit（设备侧被放弃）→ 新 `asr_begin` 必须重置录音器，
 *    下一句 commit 的 WAV 不能混进上一句的采样；
 * 2. 旧一句的异步识别结果在下一句开始后才回来 → bridge 丢弃，不下发;
 * 3. `asr_cancel` 后新会话只包含新音频。
 *
 * 用法：`node esp32/bridge/test/voice-session.mjs`
 *
 * @module bridge/test/voice-session
 */

import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import { mkdtempSync, rmSync, writeFileSync } from 'node:fs';
import http from 'node:http';
import { tmpdir } from 'node:os';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { WebSocket } from 'ws';

const HERE = path.dirname(fileURLToPath(import.meta.url));
const BRIDGE_DIR = path.resolve(HERE, '..');
const TOKEN = '0123456789abcdef0123456789abcdef';
const WAV_HEADER_BYTES = 44;

const results = [];
function pass(name, detail) {
  results.push({ ok: true, name });
  console.log(`PASS  ${name}${detail === undefined ? '' : `  ${detail}`}`);
}
function fail(name, detail) {
  results.push({ ok: false, name, detail });
  console.log(`FAIL  ${name}${detail === undefined ? '' : `  ${detail}`}`);
}
async function test(name, fn) {
  try {
    const detail = await fn();
    pass(name, detail);
  } catch (error) {
    fail(name, error instanceof Error ? error.message : String(error));
  }
}

/** 假 DSH：记录收到的 WAV 字节数，按脚本延迟/回文本。 */
function startFakeDsh() {
  const heard = [];
  /** @type {Array<{delayMs:number,text:string}>} */
  const script = [];
  const server = http.createServer((req, res) => {
    if (req.method === 'POST' && req.url.startsWith('/dsh-pet-test/voice/hear')) {
      let body = '';
      req.on('data', (c) => {
        body += c;
      });
      req.on('end', () => {
        let wavBytes = 0;
        try {
          wavBytes = Buffer.from(JSON.parse(body).audio ?? '', 'base64').length;
        } catch {
          wavBytes = -1;
        }
        const next = script.shift() ?? { delayMs: 0, text: '识别结果' };
        heard.push({ wavBytes, text: next.text });
        setTimeout(() => {
          res.writeHead(200, { 'content-type': 'application/json' });
          res.end(JSON.stringify({ ok: true, text: next.text }));
        }, next.delayMs);
      });
      return;
    }
    res.writeHead(404, { 'content-type': 'application/json' });
    res.end(JSON.stringify({ ok: false, reason: 'not_found', message: 'fake dsh' }));
  });
  return new Promise((resolve) => {
    server.listen(0, '127.0.0.1', () => {
      const { port } = server.address();
      resolve({
        base: `http://127.0.0.1:${port}/dsh-pet-test`,
        server,
        heard,
        script,
        close: () => new Promise((r) => server.close(() => r())),
      });
    });
  });
}

/** 拉起 bridge 子进程（临时配置，端口由系统分配）。 */
function startBridge(dshBase, tmpDir) {
  const configPath = path.join(tmpDir, 'config.json');
  const config = {
    token: TOKEN,
    dshBase,
    bindIp: '127.0.0.1',
    port: 0,
    maxfps: 15,
    petId: 'main',
    autoFixPetDisplay: false,
    dispatch: {
      bin: 'dsh',
      permissionMode: 'workspace-write',
      approvalPolicy: 'never',
      timeoutMs: 300000,
      taskDelivery: 'stdin',
      dryRun: true,
    },
    audio: { enabled: false, autoSpeak: false },
    log: { level: 'info' },
  };
  writeFileSync(configPath, JSON.stringify(config, null, 2));
  const child = spawn(
    process.execPath,
    [path.join(BRIDGE_DIR, 'index.mjs'), '--config', configPath, '--log-level', 'info'],
    { cwd: BRIDGE_DIR, stdio: ['ignore', 'pipe', 'pipe'], windowsHide: true },
  );
  let output = '';
  let resolved = false;
  const ready = new Promise((resolve, reject) => {
    const timer = setTimeout(() => {
      if (resolved) return;
      resolved = true;
      reject(new Error(`bridge 25s 内未监听：\n${output}`));
    }, 25_000);
    const onData = (chunk) => {
      output += chunk.toString('utf8');
      const match = output.match(/listening (ws:\/\/\S+)/);
      if (match && !resolved) {
        resolved = true;
        clearTimeout(timer);
        resolve(match[1]);
      }
    };
    child.stdout.on('data', onData);
    child.stderr.on('data', (chunk) => {
      output += chunk.toString('utf8');
    });
    child.on('exit', (code) => {
      if (resolved) return;
      resolved = true;
      clearTimeout(timer);
      reject(new Error(`bridge 提前退出 code=${code}：\n${output}`));
    });
  });
  return { child, ready, output: () => output };
}

function connect(url) {
  return new Promise((resolve, reject) => {
    const ws = new WebSocket(url);
    const client = { ws, inbox: [], waiters: [] };
    const timer = setTimeout(() => reject(new Error(`WS 连接超时：${url}`)), 10_000);
    ws.on('open', () => {
      clearTimeout(timer);
      resolve(client);
    });
    ws.on('message', (data, isBinary) => {
      if (isBinary) return;
      let msg;
      try {
        msg = JSON.parse(data.toString('utf8'));
      } catch {
        return;
      }
      client.inbox.push(msg);
      for (const waiter of [...client.waiters]) waiter(msg);
    });
    ws.on('error', (error) => {
      clearTimeout(timer);
      reject(error);
    });
  });
}

function waitForMessage(client, predicate, label, timeoutMs = 10_000) {
  const found = client.inbox.find(predicate);
  if (found !== undefined) return Promise.resolve(found);
  return new Promise((resolve, reject) => {
    const timer = setTimeout(() => {
      cleanup();
      reject(new Error(`等 ${label} 超时（${timeoutMs}ms）`));
    }, timeoutMs);
    const waiter = (msg) => {
      if (!predicate(msg)) return;
      cleanup();
      resolve(msg);
    };
    const cleanup = () => {
      clearTimeout(timer);
      const index = client.waiters.indexOf(waiter);
      if (index >= 0) client.waiters.splice(index, 1);
    };
    client.waiters.push(waiter);
  });
}

function sendJson(client, obj) {
  client.ws.send(JSON.stringify(obj));
}

function sendAudio(client, bytes, fill = 1) {
  const payload = Buffer.alloc(bytes + 1);
  payload[0] = 0x03;
  payload.fill(fill, 1);
  client.ws.send(payload);
}

const delay = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

async function main() {
  const dsh = await startFakeDsh();
  const tmp = mkdtempSync(path.join(tmpdir(), 'dsh-pet-voice-'));
  const bridge = startBridge(dsh.base, tmp);
  let client = null;
  try {
    const url = await bridge.ready;
    client = await connect(`${url.replace(/\/$/, '')}/?t=${TOKEN}`);
    sendJson(client, { t: 'hello', fw: 'fake-voice', w: 320, h: 240, caps: ['pcm', 'asr'] });
    await waitForMessage(client, (m) => m.t === 'welcome', 'welcome');

    await test('上一句遗留 PCM 不会混进下一句 WAV', async () => {
      /* utt=1 只发音频不 commit（模拟设备放弃/没来得及发完）。 */
      sendJson(client, { t: 'asr_begin', utt: 1 });
      sendAudio(client, 8000, 1);
      await delay(80);
      /* utt=2 正常录音并提交。旧代码 bridge 只会在 asr_commit 重置录音器，
       * 这里会把 8000 B 旧采样一起拼进去。 */
      sendJson(client, { t: 'asr_begin', utt: 2 });
      sendAudio(client, 3200, 2);
      dsh.script.push({ delayMs: 0, text: '第二句' });
      sendJson(client, { t: 'asr_commit', utt: 2, dur_ms: 100 });
      const reply = await waitForMessage(
        client,
        (m) => m.t === 'asr_text' && m.utt === 2,
        'asr_text utt=2',
      );
      assert.equal(reply.text, '第二句');
      assert.equal(dsh.heard.length, 1);
      assert.equal(
        dsh.heard[0].wavBytes,
        WAV_HEADER_BYTES + 3200,
        `WAV 只应包含 3200 B 当前句采样，实际 ${dsh.heard[0].wavBytes} B`,
      );
      return `wavBytes=${dsh.heard[0].wavBytes}`;
    });

    await test('旧句迟到的识别结果被丢弃', async () => {
      sendJson(client, { t: 'asr_begin', utt: 3 });
      sendAudio(client, 3200, 3);
      dsh.script.push({ delayMs: 300, text: '旧句' });
      sendJson(client, { t: 'asr_commit', utt: 3, dur_ms: 100 });
      /* 不等 utt=3 的结果，立刻开始下一句。 */
      sendJson(client, { t: 'asr_begin', utt: 4 });
      sendAudio(client, 6400, 4);
      dsh.script.push({ delayMs: 0, text: '新句' });
      sendJson(client, { t: 'asr_commit', utt: 4, dur_ms: 200 });
      const reply = await waitForMessage(
        client,
        (m) =>
          (m.t === 'asr_text' && m.utt === 4) ||
          (m.t === 'error' && m.utt === 4 && String(m.code).startsWith('asr_')),
        'utt=4 结果',
      );
      assert.equal(reply.t, 'asr_text');
      assert.equal(reply.utt, 4);
      assert.equal(reply.text, '新句');
      await delay(450); /* 给旧结果足够时间回来 */
      const stale = client.inbox.find((m) => m.t === 'asr_text' && m.utt === 3);
      assert.equal(stale, undefined, '旧句 utt=3 不应下发');
      const lastBytes = dsh.heard[dsh.heard.length - 1].wavBytes;
      assert.equal(lastBytes, WAV_HEADER_BYTES + 6400);
      return `new wavBytes=${lastBytes}`;
    });

    await test('asr_cancel 清掉旧录音，新会话音频独立', async () => {
      sendJson(client, { t: 'asr_begin', utt: 5 });
      sendAudio(client, 9600, 5);
      await delay(50);
      sendJson(client, { t: 'asr_cancel', utt: 5 });
      await delay(50);
      sendJson(client, { t: 'asr_begin', utt: 6 });
      sendAudio(client, 1600, 6);
      dsh.script.push({ delayMs: 0, text: '第三句' });
      sendJson(client, { t: 'asr_commit', utt: 6, dur_ms: 50 });
      const reply = await waitForMessage(
        client,
        (m) => m.t === 'asr_text' && m.utt === 6,
        'asr_text utt=6',
      );
      assert.equal(reply.text, '第三句');
      const last = dsh.heard[dsh.heard.length - 1];
      assert.equal(last.wavBytes, WAV_HEADER_BYTES + 1600);
      return `wavBytes=${last.wavBytes}`;
    });
  } finally {
    try {
      client?.ws.close();
    } catch {
      /* ignore */
    }
    bridge.child.kill();
    await dsh.close();
    rmSync(tmp, { recursive: true, force: true });
  }

  const passed = results.filter((r) => r.ok).length;
  console.log(`\n结果：${passed}/${results.length} 通过`);
  if (passed !== results.length) process.exit(1);
}

main().catch((error) => {
  console.error(error);
  process.exit(1);
});
