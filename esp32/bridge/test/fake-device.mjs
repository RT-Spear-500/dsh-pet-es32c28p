#!/usr/bin/env node
/**
 * 最小设备模拟客户端：用它在没有硬件的情况下证明「设备 ⇄ bridge」链路是通的。
 *
 * 覆盖的验收点（对应 task-3 的验收清单）：
 * 1. 错 token → upgrade 阶段被 401 拒绝（不进入 WebSocket）；
 * 2. 正确 token → `hello` → `welcome`（srv/tick/maxfps/state 快照）；
 * 3. welcome 之后收到 `state`；
 * 4. `ping` → `pong`（ts 原样回显）；
 * 5. 未知 `t` 被忽略且连接不断开（protocol.md §3 的前向兼容）；
 * 6. 一封 `frame_ack`（不存在的 seq）不会把服务打挂，之后 ping 仍然通。
 *
 * 默认自己拉起一个 bridge 子进程（`test/config.test.json` + 系统分配端口），跑完关掉；
 * 也可以 `--url ws://ip:port` 指向一个已经在跑的 bridge（token 从配置文件读）。
 *
 * 用法：
 *   node esp32/bridge/test/fake-device.mjs
 *   node esp32/bridge/test/fake-device.mjs --url ws://127.0.0.1:18790 --config test/config.test.json
 *
 * @module bridge/test/fake-device
 */

import { spawn } from 'node:child_process';
import { readFileSync } from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { WebSocket } from 'ws';

const HERE = path.dirname(fileURLToPath(import.meta.url));
const BRIDGE_DIR = path.resolve(HERE, '..');
const DEFAULT_CONFIG = path.join(HERE, 'config.test.json');

/** 收集的断言结果。 */
const results = [];
/** 服务端子进程（可选）。 */
let serverChild = null;

function pass(name, detail) {
  results.push({ ok: true, name });
  console.log(`PASS  ${name}${detail === undefined ? '' : `  ${detail}`}`);
}

function fail(name, detail) {
  results.push({ ok: false, name, detail });
  console.log(`FAIL  ${name}${detail === undefined ? '' : `  ${detail}`}`);
}

/** 解析 `--name value` / `--flag`。 */
function parseArgs(argv) {
  const out = { url: '', config: DEFAULT_CONFIG };
  for (let i = 0; i < argv.length; i += 1) {
    const arg = argv[i];
    if (arg === '--url') out.url = argv[++i] ?? '';
    else if (arg === '--config') out.config = path.resolve(process.cwd(), argv[++i] ?? '');
    else if (arg === '--help' || arg === '-h') {
      console.log('用法：node test/fake-device.mjs [--url ws://ip:port] [--config path]');
      process.exit(0);
    } else {
      console.error(`未知参数：${arg}`);
      process.exit(2);
    }
  }
  return out;
}

/** 读配置文件里的 token 与端口（测试夹具）。 */
function readConfig(file) {
  const parsed = JSON.parse(readFileSync(file, 'utf8'));
  if (typeof parsed.token !== 'string' || !/^[0-9a-f]{32}$/i.test(parsed.token)) {
    throw new Error(`${file} 里的 token 不是 32 位十六进制`);
  }
  return parsed;
}

/** 拉起 bridge 子进程并等它打印 listening 行。 */
function startServer(configPath) {
  const child = spawn(
    process.execPath,
    [path.join(BRIDGE_DIR, 'index.mjs'), '--config', configPath, '--log-level', 'info'],
    { cwd: BRIDGE_DIR, stdio: ['ignore', 'pipe', 'pipe'], windowsHide: true },
  );
  serverChild = child;
  let output = '';
  let resolved = false;
  const ready = new Promise((resolve, reject) => {
    const timer = setTimeout(() => {
      if (resolved) return;
      resolved = true;
      reject(new Error(`等了 25s 没看到 listening 行；服务端输出：\n${output}`));
    }, 25_000);
    const onData = (chunk) => {
      const text = chunk.toString('utf8');
      output += text;
      for (const line of text.split(/\r?\n/)) {
        if (line.trim() !== '') console.log(`[server] ${line}`);
      }
      const match = output.match(/listening (ws:\/\/\S+)/);
      if (match && !resolved) {
        resolved = true;
        clearTimeout(timer);
        resolve({ url: match[1], output: () => output });
      }
    };
    child.stdout.on('data', onData);
    child.stderr.on('data', (chunk) => {
      output += chunk.toString('utf8');
      process.stderr.write(`[server:stderr] ${chunk.toString('utf8')}`);
    });
    child.on('exit', (code) => {
      if (resolved) return;
      resolved = true;
      clearTimeout(timer);
      reject(new Error(`bridge 提前退出（code=${code}）：\n${output}`));
    });
  });
  return { child, ready };
}

/** 等一条满足条件的消息（带超时）。 */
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

/** 连接一个 WS 客户端并维护 inbox / waiters。 */
function connect(url) {
  return new Promise((resolve, reject) => {
    const ws = new WebSocket(url);
    const client = { ws, inbox: [], waiters: [] };
    const timer = setTimeout(() => reject(new Error(`连接超时：${url}`)), 10_000);
    ws.on('open', () => {
      clearTimeout(timer);
      resolve(client);
    });
    ws.on('message', (data, isBinary) => {
      if (isBinary) {
        client.inbox.push({ binary: true, length: data.length });
        return;
      }
      let msg;
      try {
        msg = JSON.parse(data.toString('utf8'));
      } catch {
        client.inbox.push({ raw: data.toString('utf8').slice(0, 200) });
        return;
      }
      client.inbox.push(msg);
      for (const waiter of [...client.waiters]) waiter(msg);
    });
    ws.on('error', (error) => {
      clearTimeout(timer);
      reject(error);
    });
    ws.on('close', (code, reason) => {
      client.closed = { code, reason: String(reason ?? '') };
    });
  });
}

/** 断言错 token 在 upgrade 阶段被 401 拒绝。 */
function expectUnauthorized(wsUrl) {
  const badUrl = wsUrl.replace(/([?&])t=[^&]+/, `$1t=${'f'.repeat(32)}`);
  return new Promise((resolve) => {
    let settled = false;
    const done = (result) => {
      if (settled) return;
      settled = true;
      resolve(result);
    };
    const ws = new WebSocket(badUrl);
    ws.on('open', () => {
      ws.close();
      done({ ok: false, detail: '竟然升级成功了（安全边界失效）' });
    });
    ws.on('unexpected-response', (req, res) => {
      res.resume();
      done({ ok: res.statusCode === 401, status: res.statusCode });
    });
    ws.on('error', (error) => {
      // ws 在 401 时既可能给 unexpected-response，也可能直接给 error；两者都视为被拒绝
      done({ ok: true, status: `error:${error.message}` });
    });
  });
}

/** 主流程。 */
async function run(opts) {
  const config = readConfig(opts.config);
  const token = config.token.toLowerCase();
  let baseUrl = opts.url;
  let serverOutput = null;

  if (baseUrl === '') {
    console.log(`\n== 拉起 bridge 子进程（config=${path.relative(BRIDGE_DIR, opts.config)}）==`);
    const started = startServer(opts.config);
    const ready = await started.ready;
    baseUrl = ready.url;
    serverOutput = ready.output;
    console.log(`\n== bridge 监听：${baseUrl} ==\n`);
  } else {
    console.log(`\n== 使用已运行的 bridge：${baseUrl} ==\n`);
  }

  const wsUrl = `${baseUrl.replace(/\/$/, '')}/?t=${token}`;

  // 1) 错 token → 401
  const unauth = await expectUnauthorized(wsUrl);
  if (unauth.ok) pass('错 token 在 upgrade 阶段被拒绝', `status=${unauth.status}`);
  else fail('错 token 在 upgrade 阶段被拒绝', unauth.detail);

  // 2) 正常握手
  console.log(`\n== 连接设备：${wsUrl.replace(token, '<token>')} ==`);
  const client = await connect(wsUrl);
  console.log('WS 已连接，发送 hello');
  const hello = { t: 'hello', fw: 'fake-0.1.0', w: 320, h: 240, caps: ['frame', 'pcm', 'asr'] };
  client.ws.send(JSON.stringify(hello));

  const welcome = await waitForMessage(client, (m) => m.t === 'welcome', 'welcome');
  const stateOk =
    welcome.state &&
    typeof welcome.state === 'object' &&
    welcome.state.pet &&
    typeof welcome.state.pet.name === 'string' &&
    typeof welcome.state.pet.sleep === 'boolean' &&
    welcome.state.battery === null &&
    welcome.state.net &&
    typeof welcome.state.net.ok === 'boolean';
  if (stateOk) {
    pass(
      'hello → welcome（带完整状态快照）',
      `srv=${welcome.srv} tick=${welcome.tick} maxfps=${welcome.maxfps}`,
    );
    console.log('welcome.state =', JSON.stringify(welcome.state));
  } else {
    fail('hello → welcome（带完整状态快照）', JSON.stringify(welcome));
  }

  // 3) welcome 后再收一条 state
  try {
    const state = await waitForMessage(client, (m) => m.t === 'state', 'state', 5000);
    pass('收到 state 消息', `pet.name=${JSON.stringify(state.state?.pet?.name)} net.ok=${state.state?.net?.ok}`);
    console.log('state =', JSON.stringify(state.state));
  } catch (error) {
    fail('收到 state 消息', error instanceof Error ? error.message : String(error));
  }

  // 4) ping → pong
  const pingTs = 1733374800123;
  client.ws.send(JSON.stringify({ t: 'ping', ts: pingTs }));
  try {
    const pong = await waitForMessage(client, (m) => m.t === 'pong', 'pong', 5000);
    if (pong.ts === pingTs) pass('ping → pong', `ts=${pong.ts} 原样回显`);
    else fail('ping → pong', `ts 不匹配：期望 ${pingTs}，实际 ${JSON.stringify(pong.ts)}`);
  } catch (error) {
    fail('ping → pong', error instanceof Error ? error.message : String(error));
  }

  // 5) 未知 t 被忽略、连接不断
  client.ws.send(JSON.stringify({ t: '这条类型设备没定义', foo: 1 }));
  client.ws.send(JSON.stringify({ t: 'frame_ack', seq: 999999, decode_ms: 12 }));
  await new Promise((resolve) => setTimeout(resolve, 150));
  if (client.closed) {
    fail('未知 t / 野 frame_ack 被忽略', `连接被断开 code=${client.closed.code}`);
  } else {
    pass('未知 t / 野 frame_ack 被忽略（连接保持）');
  }

  // 6) 忽略之后心跳仍通（证明没被静默写坏）
  client.ws.send(JSON.stringify({ t: 'ping', ts: 42 }));
  try {
    const pong = await waitForMessage(client, (m) => m.t === 'pong' && m.ts === 42, '第二个 pong', 5000);
    pass('后续 ping 仍然获得 pong', `ts=${pong.ts}`);
  } catch (error) {
    fail('后续 ping 仍然获得 pong', error instanceof Error ? error.message : String(error));
  }

  client.ws.close(1000, 'fake device done');
  await new Promise((resolve) => setTimeout(resolve, 100));

  if (serverOutput) {
    const line = serverOutput().match(/listening .*/)?.[0] ?? '(未捕获 listening 行)';
    console.log(`\n服务端监听行：${line}`);
  }
}

/** 收尾：杀掉子进程。 */
async function cleanup() {
  if (!serverChild) return;
  const child = serverChild;
  serverChild = null;
  if (child.exitCode !== null) return;
  child.kill();
  await new Promise((resolve) => {
    const timer = setTimeout(() => {
      try {
        child.kill('SIGKILL');
      } catch {
        /* ignore */
      }
      resolve();
    }, 2000);
    child.once('exit', () => {
      clearTimeout(timer);
      resolve();
    });
  });
}

const opts = parseArgs(process.argv.slice(2));
try {
  await run(opts);
} catch (error) {
  fail('测试流程', error instanceof Error ? error.message : String(error));
} finally {
  await cleanup();
}

const failed = results.filter((r) => !r.ok);
console.log('\n══════════════════════════════════════════');
console.log(`结果：${results.length - failed.length}/${results.length} 通过`);
if (failed.length > 0) {
  console.log(`失败：${failed.map((r) => r.name).join('、')}`);
  process.exit(1);
}
console.log('fake-device: 协议链路全通 ✅');
process.exit(0);
