/**
 * @file probe-stream.mjs
 * @brief 推流探针：冒充一台设备连上 bridge，点播动画并统计推流字节数。
 *
 * 【为什么需要它】M3 联调时反复遇到同一个问题：板子在跑、bridge 在跑、日志里
 * 一条错误都没有，但"没有帧"。原因是 bridge **只在 dsh-pet 的动画状态变化时**
 * 才推流（state 轮询发现 `pet.anim` 变了才 applyAnim），而我们没法保证 DSH 那边
 * 此刻正好在播动画。没有帧就没法验证解码。
 *
 * 这个探针做的就是在设备侧触发一次 `cmd {op:"anim"}`（协议 §5），让 DSH 真的
 * 进入某个动画状态，于是 bridge 开始给**所有**已连接设备推流 —— 包括真板子。
 *
 * 用法（在 esp32/bridge 目录下）：
 *   node tools/probe-stream.mjs                       # 默认点播「待机呼吸休闲」12 秒
 *   node tools/probe-stream.mjs 待机呼吸休闲 20        # 动画名 + 秒数
 *   node tools/probe-stream.mjs --list                 # 列出可点播的动画
 *
 * token / 地址从 config.local.json 读，跟 bridge 本身同一份配置。
 *
 * @note 探针自己也是一台"设备"，真板子不受影响（bridge 会给所有会话推流）。
 */

import { readdirSync, readFileSync, writeFileSync } from 'node:fs';
import { networkInterfaces } from 'node:os';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import WebSocket from 'ws';

const HERE = path.dirname(fileURLToPath(import.meta.url));
const BRIDGE_DIR = path.resolve(HERE, '..');
const CONFIG_PATH = path.join(BRIDGE_DIR, 'config.local.json');

function readConfig() {
  const raw = JSON.parse(readFileSync(CONFIG_PATH, 'utf8'));
  return { token: String(raw.token ?? ''), port: Number(raw.port ?? 8790), bindIp: String(raw.bindIp ?? '') };
}

/**
 * 算出探针该连哪个地址。
 *
 * ⚠️ bridge **只绑一块具体网卡**（`bindIp=auto` 时选 WLAN 地址），不监听 127.0.0.1，
 * 所以探针连回环会 ECONNREFUSED。这里按同样思路列出候选：配置里的具体地址优先，
 * 否则遍历本机非回环 IPv4。
 */
function candidateHosts(cfg) {
  if (cfg.bindIp && cfg.bindIp !== 'auto') return [cfg.bindIp];
  const out = [];
  for (const list of Object.values(networkInterfaces())) {
    for (const addr of list ?? []) {
      if (addr.family === 'IPv4' && !addr.internal) out.push(addr.address);
    }
  }
  return out.length > 0 ? out : ['127.0.0.1'];
}

function listAnimations() {
  const dir = path.resolve(BRIDGE_DIR, '..', 'assets-out');
  const entries = [];
  for (const name of readdirSync(dir)) {
    try {
      const manifest = JSON.parse(readFileSync(path.join(dir, name, 'manifest.json'), 'utf8'));
      entries.push(`${name}  ${manifest.width}x${manifest.height} ${manifest.frames}帧 ${manifest.fps}fps`);
    } catch {
      /* 不是动画目录，跳过 */
    }
  }
  console.log(`可点播动画（${entries.length} 个）：`);
  for (const line of entries) console.log('  ' + line);
}

const args = process.argv.slice(2);
if (args[0] === '--list') {
  listAnimations();
  process.exit(0);
}

/* `--dump <文件>`：把收到的第一条二进制消息原样落盘，用于主机侧对照
 * （帧头 17 B + color JPEG + mask JPEG）。排查"板子解不出来"时，先用它确认
 * bridge 发出去的字节本身是好的。 */
const dumpFlag = args.indexOf('--dump');
const dumpPath = dumpFlag >= 0 ? args[dumpFlag + 1] : null;

/** `--ack`：像真设备一样每帧回 frame_ack。bridge 的推流泵是 ack 驱动的，
 *  不回 ack 时它只按超时兜底推进（实测约 3.7 fps），会误导"推流慢"的判断。 */
const ackMode = args.includes('--ack');
const animName = args.find((a) => !/^\d+$/.test(a) && a !== '--dump' && a !== dumpPath && a !== '--ack') ?? '待机呼吸休闲';
const seconds = Number(args.find((a) => /^\d+$/.test(a)) ?? 12);

const cfg = readConfig();
if (cfg.token === '') {
  console.error('config.local.json 里没有 token');
  process.exit(1);
}

/** 连一个地址，成功返回 WebSocket，失败/超时返回 null。 */
function tryConnect(url, timeoutMs = 1500) {
  return new Promise((resolve) => {
    const socket = new WebSocket(url);
    const timer = setTimeout(() => {
      socket.terminate();
      resolve(null);
    }, timeoutMs);
    socket.once('open', () => {
      clearTimeout(timer);
      resolve(socket);
    });
    socket.once('error', () => {
      clearTimeout(timer);
      resolve(null);
    });
  });
}

/** 依次试候选地址，第一个连上的就用。 */
async function connectAny() {
  for (const host of candidateHosts(cfg)) {
    const url = `ws://${host}:${cfg.port}/?t=${cfg.token}`;
    const socket = await tryConnect(url);
    if (socket !== null) {
      return { ws: socket, url };
    }
    console.log(`[probe] ${host}:${cfg.port} 连不上，换下一个`);
  }
  return null;
}

const conn = await connectAny();
if (conn === null) {
  console.error(`[probe] 连不上 bridge（候选：${candidateHosts(cfg).join(', ')}:${cfg.port}）`);
  console.error('[probe] bridge 没在跑？先 npm start');
  process.exit(1);
}
const ws = conn.ws;
console.log(`[probe] 已连接 ${conn.url}`);

let frames = 0;
let bytes = 0;
let animMsgs = 0;
const t0 = Date.now();

ws.send(JSON.stringify({
  t: 'hello',
  fw: 'probe-0.1.0',
  w: 320,
  h: 240,
  caps: ['frame'],
}));

ws.on('message', (data, isBinary) => {
  if (isBinary) {
    frames += 1;
    bytes += data.length;
    /* 帧头：kind(1) + seq(4, LE) + w(2) + h(2) + colorLen(4) + maskLen(4) + …，
     * seq 在偏移 1。回 ack 时只要 seq 对得上，bridge 就认为这帧被消化了。 */
    if (ackMode && data.length >= 5) {
      const seq = data.readUInt32LE(1);
      ws.send(JSON.stringify({ t: 'frame_ack', seq, decode_ms: 5 }));
    }
    if (dumpPath !== null && frames === 1) {
      writeFileSync(dumpPath, data);
      console.log(`[probe] 已落盘首帧 ${data.length} B -> ${dumpPath}`);
    }
    return;
  }
  const msg = JSON.parse(data.toString());
  if (msg.t === 'welcome') {
    console.log('[probe] welcome', JSON.stringify(msg).slice(0, 200));
    setTimeout(() => {
      console.log(`[probe] 点播动画「${animName}」`);
      ws.send(JSON.stringify({ t: 'cmd', op: 'anim', args: { name: animName } }));
    }, 400);
  } else if (msg.t === 'anim') {
    animMsgs += 1;
    console.log('[probe] anim 指令', JSON.stringify(msg).slice(0, 200));
  } else if (msg.t === 'toast' || msg.t === 'error') {
    console.log(`[probe] ${msg.t}`, JSON.stringify(msg).slice(0, 200));
  }
});

ws.on('error', (err) => console.log('[probe] 连接错误：', err.message));

setTimeout(() => {
  const elapsed = (Date.now() - t0) / 1000;
  const kbps = elapsed > 0 ? bytes / 1024 / elapsed : 0;
  console.log(
    `[probe] 结束：${elapsed.toFixed(1)}s  二进制帧=${frames}  字节=${bytes}  ${kbps.toFixed(1)} KB/s  anim指令=${animMsgs}`,
  );
  ws.close();
  process.exit(0);
}, seconds * 1000);
