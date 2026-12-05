#!/usr/bin/env node
/**
 * 安全边界自测：把「不绑通配地址、token 在 upgrade 前校验、HTTP 面不代理 DSH」三件事各自证一遍。
 *
 * 这些不是"顺便测一下"，而是这个 bridge 存在的理由：
 * 局域网里任何一台设备都能连 8790，而它背后是一台**没有任何鉴权**的 DSH。
 *
 * 用法：`node esp32/bridge/test/security-check.mjs`
 *
 * @module bridge/test/security-check
 */

import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import { mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import net from 'node:net';
import { tmpdir } from 'node:os';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { WebSocket } from 'ws';
import { assertBindIp, assertDshBase } from '../config.mjs';

const HERE = path.dirname(fileURLToPath(import.meta.url));
const BRIDGE_DIR = path.resolve(HERE, '..');
const TEST_CONFIG = path.join(HERE, 'config.test.json');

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

/** 跑一次 bridge（期望它自己退出，或等到 listening 行）。 */
function runBridge(args, { waitForListening = false, timeoutMs = 15_000 } = {}) {
  const child = spawn(process.execPath, [path.join(BRIDGE_DIR, 'index.mjs'), ...args], {
    cwd: BRIDGE_DIR,
    stdio: ['ignore', 'pipe', 'pipe'],
    windowsHide: true,
  });
  let output = '';
  let listening = null;
  const ready = new Promise((resolve) => {
    const timer = setTimeout(() => resolve({ timedOut: true }), timeoutMs);
    const onData = (chunk) => {
      output += chunk.toString('utf8');
      if (listening === null) {
        const match = output.match(/listening (ws:\/\/\S+)/);
        if (match) {
          listening = match[1];
          if (waitForListening) {
            clearTimeout(timer);
            resolve({ listening });
          }
        }
      }
    };
    child.stdout.on('data', onData);
    child.stderr.on('data', (chunk) => {
      output += chunk.toString('utf8');
    });
    child.on('exit', (code) => {
      clearTimeout(timer);
      resolve({ exitCode: code, output });
    });
  });
  return {
    child,
    ready,
    getOutput: () => output,
    /** 等进程退出（测试结束时收尾用）。 */
    async stop() {
      if (child.exitCode !== null) return;
      child.kill();
      await Promise.race([new Promise((resolve) => child.once('exit', resolve)), sleep(3000)]);
      try {
        child.kill('SIGKILL');
      } catch {
        /* ignore */
      }
    },
  };
}

/** 连一个带指定 token 的 WS，返回握手结果。 */
function tryUpgrade(wsBase, token) {
  const url = token === null ? `${wsBase}/` : `${wsBase}/?t=${token}`;
  return new Promise((resolve) => {
    let settled = false;
    const done = (result) => {
      if (settled) return;
      settled = true;
      resolve(result);
    };
    const ws = new WebSocket(url);
    const timer = setTimeout(() => {
      try {
        ws.terminate();
      } catch {
        /* ignore */
      }
      done({ ok: false, detail: '握手 5s 无结果' });
    }, 5000);
    ws.on('open', () => {
      clearTimeout(timer);
      done({ ok: true, ws });
    });
    ws.on('unexpected-response', (req, res) => {
      clearTimeout(timer);
      res.resume();
      done({ ok: false, status: res.statusCode });
    });
    ws.on('error', (error) => {
      clearTimeout(timer);
      done({ ok: false, detail: error.message });
    });
  });
}

/** 读测试夹具里的 token（公开假凭据，仅用于 127.0.0.1 自测）。 */
const token = String(JSON.parse(readFileSync(TEST_CONFIG, 'utf8')).token).toLowerCase();
const WRONG_TOKEN = 'f'.repeat(32);

// ── 1. 配置层：通配地址一律拒绝 ──
await test('assertBindIp：通配/非法地址全部拒绝', () => {
  for (const bad of ['0.0.0.0', '::', '[::]', '*', '0:0:0:0:0:0:0:0', '::0', '127.0.0.1:8790', 'example.com', '']) {
    assert.throws(() => assertBindIp(bad), /通配|IPv4|空|绑定/, `应拒绝 ${JSON.stringify(bad)}`);
  }
  assert.equal(assertBindIp('127.0.0.1'), '127.0.0.1');
  return '0.0.0.0 / * / :: 等全部拒绝';
});

await test('assertBindIp：auto 会解析成一个具体地址，不等于放开通配', () => {
  // 这条很重要：用户看到 "auto" 容易以为"图省事就不限地址了"。
  // 实际必须仍然只绑定一块网卡，安全检查的语义不能被 auto 削弱。
  let resolved;
  try {
    resolved = assertBindIp('auto');
  } catch (error) {
    // 没有非回环网卡的环境（CI/离线）允许抛错，但必须是"没有网卡"这种原因
    assert.match(String(error?.message ?? ''), /没有检测到|auto/, 'auto 失败时要说清是没有网卡');
    return '本机无非回环网卡，auto 按预期拒绝';
  }
  assert.equal(typeof resolved, 'string');
  assert.equal(net.isIP(resolved), 4, `auto 必须解析成 IPv4 字面量，实际 ${resolved}`);
  assert.ok(!/^0\.0\.0\.0$|^::$/.test(resolved), `auto 绝不能解析成通配地址，实际 ${resolved}`);
  assert.notEqual(resolved, 'localhost');
  return `auto → ${resolved}（仍是单播地址）`;
});

await test('assertDshBase：只允许回环地址', () => {
  assert.equal(assertDshBase('http://127.0.0.1:58428/dsh-pet-7340'), 'http://127.0.0.1:58428/dsh-pet-7340');
  assert.equal(assertDshBase('http://localhost:58428/dsh-pet-7340'), 'http://localhost:58428/dsh-pet-7340');
  for (const bad of ['http://0.0.0.0:1/x', 'http://192.168.1.5:58428/x', 'https://example.com/x', 'ftp://127.0.0.1/x']) {
    assert.throws(() => assertDshBase(bad), /回环|loopback|http/i, `应拒绝 ${bad}`);
  }
  return '非回环一律拒绝';
});

// ── 2. 进程层：通配绑定直接退出 ──
await test('bindIp=0.0.0.0 拒绝启动（退出码非 0 + 明确原因）', async () => {
  const run = runBridge(['--config', TEST_CONFIG, '--bindIp', '0.0.0.0'], { timeoutMs: 12_000 });
  const result = await run.ready;
  await run.stop();
  assert.notEqual(result.exitCode, 0, `期望非 0 退出，实际 ${result.exitCode}`);
  assert.match(run.getOutput(), /通配/, `输出里应有"通配"：\n${run.getOutput()}`);
  return `exit=${result.exitCode}`;
});

await test('bindIp=* 拒绝启动', async () => {
  const run = runBridge(['--config', TEST_CONFIG, '--bindIp', '*'], { timeoutMs: 12_000 });
  const result = await run.ready;
  await run.stop();
  assert.notEqual(result.exitCode, 0);
  return `exit=${result.exitCode}`;
});

await test('config 里 bindIp 为空 → 拒绝启动并提示怎么填', async () => {
  const dir = mkdtempSync(path.join(tmpdir(), 'bridge-sec-'));
  const configPath = path.join(dir, 'config.empty.json');
  writeFileSync(
    configPath,
    JSON.stringify({
      token,
      dshBase: 'http://127.0.0.1:58428/dsh-pet-7340',
      bindIp: '',
      port: 0,
      audio: { enabled: false },
      dispatch: { dryRun: true },
    }),
  );
  const run = runBridge(['--config', configPath], { timeoutMs: 12_000 });
  const result = await run.ready;
  await run.stop();
  rmSync(dir, { recursive: true, force: true });
  assert.notEqual(result.exitCode, 0);
  assert.match(run.getOutput(), /bindIp/i);
  return `exit=${result.exitCode}`;
});

// ── 3. 在线服务：只绑本机 + 401 + 404 ──
let server = null;
try {
  server = runBridge(['--config', TEST_CONFIG], { waitForListening: true });
  const started = await server.ready;
  assert.ok(started.listening, `没等到 listening 行：\n${server.getOutput()}`);
  const wsBase = started.listening.replace(/\/$/, '');
  const url = new URL(wsBase.replace('ws://', 'http://'));
  const httpBase = `http://${url.host}`;
  console.log(`\n  bridge 监听：${wsBase}\n`);

  await test('只绑 127.0.0.1（日志行明确 wildcard=false）', () => {
    assert.match(server.getOutput(), /bindIp=127\.0\.0\.1/);
    assert.match(server.getOutput(), /wildcard=false/);
    assert.equal(url.hostname, '127.0.0.1');
    return server.getOutput().match(/listening .*/)?.[0] ?? '';
  });

  await test('普通 HTTP GET /dsh-pet-7340/state → 404（不代理 DSH）', async () => {
    const res = await fetch(`${httpBase}/dsh-pet-7340/state`);
    const body = await res.text();
    assert.equal(res.status, 404);
    assert.match(body, /not-found/);
    return `${res.status} ${body.slice(0, 60)}`;
  });

  await test('普通 HTTP GET / → 404（没有首页/版本信息）', async () => {
    const res = await fetch(`${httpBase}/`);
    assert.equal(res.status, 404);
    return `${res.status}`;
  });

  await test('WS 不带 token → upgrade 阶段 401', async () => {
    const result = await tryUpgrade(wsBase, null);
    assert.equal(result.ok, false, '不带 token 竟然连上了');
    assert.ok(result.status === 401 || /401|Unexpected server response/i.test(result.detail ?? ''), JSON.stringify(result));
    return `status=${result.status ?? result.detail}`;
  });

  await test('WS token 错 → upgrade 阶段 401', async () => {
    const result = await tryUpgrade(wsBase, WRONG_TOKEN);
    assert.equal(result.ok, false, '错 token 竟然连上了');
    assert.ok(result.status === 401 || /401|Unexpected server response/i.test(result.detail ?? ''), JSON.stringify(result));
    return `status=${result.status ?? result.detail}`;
  });

  await test('WS token 对 → 握手成功且收到 welcome', async () => {
    const result = await tryUpgrade(wsBase, token);
    assert.equal(result.ok, true, `正确 token 被拒：${JSON.stringify(result)}`);
    const ws = result.ws;
    const welcome = await new Promise((resolve, reject) => {
      const timer = setTimeout(() => reject(new Error('3s 没收到 welcome')), 3000);
      ws.on('message', (data, isBinary) => {
        if (isBinary) return;
        const msg = JSON.parse(data.toString('utf8'));
        if (msg.t === 'welcome') {
          clearTimeout(timer);
          resolve(msg);
        }
      });
      ws.send(JSON.stringify({ t: 'hello', fw: 'sec-check', w: 320, h: 240, caps: [] }));
    });
    assert.equal(typeof welcome.srv, 'string');
    ws.close();
    return `srv=${welcome.srv}`;
  });

  await test('服务端日志：401 拒绝被记录（不含 token 明文）', async () => {
    await sleep(100); // 等 WARN 日志落盘（stdout 有缓冲）
    const output = server.getOutput();
    assert.match(output, /拒绝未鉴权的 WebSocket 升级/);
    assert.doesNotMatch(output, new RegExp(token), '日志里不得出现 token 明文');
    assert.match(output, /hadToken/);
    return '日志已脱敏';
  });
} catch (error) {
  fail('在线服务安全测试', error instanceof Error ? error.message : String(error));
} finally {
  await server?.stop();
}

const failed = results.filter((r) => !r.ok);
console.log('\n══════════════════════════════════════════');
console.log(`结果：${results.length - failed.length}/${results.length} 通过`);
if (failed.length > 0) {
  console.log(`失败：${failed.map((r) => r.name).join('、')}`);
  process.exit(1);
}
console.log('security: 全部通过 ✅');
process.exit(0);
