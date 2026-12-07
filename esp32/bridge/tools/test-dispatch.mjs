/**
 * 模拟设备做一次**真实派活**验证（不依赖物理触摸）。
 *
 * 为什么需要它：设备的「按住说话 → 确认 → 派活」链路需要人手指触发，
 * 而"关掉 dry-run 后派活到底能不能真跑起来"必须单独验证。这个脚本
 * 以设备身份连上 bridge、发一条 dispatch{confirm:true}，然后把
 * task{phase} 全流程打印出来，最后按 done/error 退出。
 *
 * 用法：
 *   cd esp32/bridge
 *   node tools/test-dispatch.mjs "读一下 esp32/README.md 前 20 行并总结成一句话"
 *
 * 注意：默认 240 s 超时退出；它只是一次性验证工具，不参与 bridge 运行。
 */
import { readFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';
import WebSocket from 'ws';

const here = dirname(fileURLToPath(import.meta.url));
const bridgeDir = join(here, '..');
const cfg = JSON.parse(readFileSync(join(bridgeDir, 'config.local.json'), 'utf8'));
const task = process.argv[2] || '读一下 esp32/README.md 前 20 行，用一句话总结';
const port = Number(cfg.port) || 8790;

/* bindIp=auto 时真正监听的是本机对外网卡地址；这里用回环连不行，必须用同一块网卡。
 * 直接用配置里的 bindIp，若为 auto 则取第一个非回环 IPv4。 */
import { networkInterfaces } from 'node:os';
/* 复用 bridge 自己的网卡挑选规则（config.mjs#chooseAutoLanIp）：
 * 虚拟网卡（WSL/Docker/VMware…）扣分、无线加分、私有网段加分。
 * 直接"取第一个非回环"会选中 WSL 的 172.18.x，连不上 bridge。 */
function pickHost() {
  const bip = (cfg.bindIp || '').trim();
  if (bip && bip !== 'auto') return bip;
  const VIRTUAL = /vEthernet|VMware|VirtualBox|Hyper-V|WSL|Docker|Radmin|Tailscale|ZeroTier|Loopback|Bluetooth|蓝牙|Npcap|TAP-Windows/i;
  const WIRELESS = /WLAN|Wi-?Fi|Wireless|无线|Wifi/i;
  const cands = [];
  for (const [iface, list] of Object.entries(networkInterfaces())) {
    for (const i of list || []) {
      if (i.family === 'IPv4' && !i.internal) cands.push({ iface, address: i.address });
    }
  }
  const score = (i) => {
    let s = 0;
    if (VIRTUAL.test(i.iface)) s -= 1000;
    if (WIRELESS.test(i.iface)) s += 100;
    if (/^192\.168\./.test(i.address)) s += 30;
    else if (/^10\./.test(i.address)) s += 20;
    else if (/^172\.(1[6-9]|2\d|3[01])\./.test(i.address)) s += 10;
    return s;
  };
  cands.sort((a, b) => score(b) - score(a) || a.iface.localeCompare(b.iface));
  return cands.length > 0 ? cands[0].address : '127.0.0.1';
}
const host = pickHost();
const url = `ws://${host}:${port}/?t=${cfg.token}`;
console.log(`[test] 连接 ${url}`);

const ws = new WebSocket(url);
let done = false;
const finish = (code, why) => {
  if (done) return;
  done = true;
  console.log(`[test] ${why} → exit(${code})`);
  try { ws.close(); } catch { /* ignore */ }
  setTimeout(() => process.exit(code), 300);
};

const timer = setTimeout(() => finish(2, '总超时 240s'), 240000);

ws.on('open', () => {
  console.log('[test] 已连接，发 hello');
  ws.send(JSON.stringify({
    t: 'hello',
    fw: 'test-harness/0.1',
    w: 320,
    h: 240,
    caps: ['asr'], /* 不声明 anim:*，避免 bridge 把本地动画也推给我 */
  }));
});

ws.on('message', (data, isBinary) => {
  if (isBinary) return; /* 二进制是动画帧/PCM，这里不关心 */
  let msg;
  try { msg = JSON.parse(data.toString('utf8')); } catch { return; }
  if (msg.t === 'pong') return;
  console.log(`[test] 下行 t=${msg.t}${msg.phase ? ` phase=${msg.phase}` : ''}${msg.text ? ` text=${msg.text}` : ''}`);
  if (msg.t === 'welcome' || msg.t === 'state') {
    if (!ws._dispatched) {
      ws._dispatched = true;
      console.log(`[test] 发 dispatch（confirm=true）：${task}`);
      ws.send(JSON.stringify({ t: 'dispatch', task, confirm: true }));
    }
  } else if (msg.t === 'error') {
    console.log(`[test] bridge 报错 code=${msg.code} msg=${msg.msg}`);
  } else if (msg.t === 'task' && (msg.phase === 'done' || msg.phase === 'error')) {
    clearTimeout(timer);
    finish(msg.phase === 'done' ? 0 : 1, `任务收尾 phase=${msg.phase}`);
  }
});

ws.on('error', (err) => finish(3, `WS 错误：${err.message}`));
ws.on('close', () => {
  if (!done) finish(4, '连接被关闭');
});
