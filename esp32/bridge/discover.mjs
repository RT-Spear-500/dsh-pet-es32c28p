/**
 * @file discover.mjs
 * @brief 自动发现本机 DSH 的 `dsh-pet` 插件挂载地址。
 *
 * 【为什么需要这个】
 * DSH 桌面端每次启动都用**随机端口**（实测 58428 → 61099，是 `--port 0` 的效果），
 * 而插件的挂载名 `dsh-pet-7340` 是固定的。于是 `config.local.json` 里写死的
 * `dshBase` 每重启一次电脑就失效一次，症状是 bridge 报 `dsh_unreachable`，
 * 得手工去查端口再改配置 —— 纯粹浪费生命。
 *
 * 【怎么发现】
 * 1. 用 `netstat -ano -p TCP` 拿到本机**所有 TCP 本地端点**，只留回环地址上的端口；
 * 2. 对这些端口并发探测 `<mount>/state`（dsh-pet 的 61 条路由**没有鉴权**，
 *    但只允许从本机回环访问，所以探测本身不引入新的暴露面）；
 * 3. 响应是 JSON 且带 `pets` / `counter` 就算命中 —— 只看 200 不够，别的本地
 *    服务也可能回 200。
 *
 * 【为什么不扫全端口】65535 个端口逐个 fetch 要几十秒；netstat 一次调用就能拿到
 * 真正在监听的端口（通常几十个），把候选集缩到可接受的规模。
 *
 * 【只用于本机】探测目标永远是 127.0.0.1，绝不出网卡；与 `dshBase` 的
 * "必须回环"约束一致。
 */

import { execFile } from 'node:child_process';
import { promisify } from 'node:util';

const execFileAsync = promisify(execFile);

/** 默认挂载名（dsh-pet 插件在 DSH 里的固定路径段）。 */
export const DEFAULT_DSH_MOUNT = 'dsh-pet-7340';

/**
 * 列出本机在回环地址上监听的 TCP 端口。
 *
 * @param {object} [opts]
 * @param {number} [opts.timeoutMs] - netstat 调用超时。
 * @returns {Promise<number[]>} 去重后的端口号（降序：临时端口都在高位，命中更快）。
 */
export async function listLoopbackPorts(opts = {}) {
  const timeoutMs = Number.isFinite(opts.timeoutMs) ? opts.timeoutMs : 4000;
  // 列宽固定、纯数字输出，不依赖本地化表头
  const { stdout } = await execFileAsync('netstat.exe', ['-ano', '-p', 'TCP'], {
    timeout: timeoutMs,
    windowsHide: true,
    maxBuffer: 4 * 1024 * 1024,
  });

  const ports = new Set();
  for (const line of String(stdout).split(/\r?\n/)) {
    // 形如：  TCP    127.0.0.1:61099    0.0.0.0:0    LISTENING    12345
    const m = /^\s*TCP\s+(\[[^\]]+\]|[0-9.]+):(\d+)\s+\S+\s+\S+/i.exec(line);
    if (!m) continue;
    const host = m[1];
    const port = Number.parseInt(m[2], 10);
    if (!Number.isInteger(port) || port <= 0) continue;
    const isLoopback = host === '127.0.0.1' || host === '[::1]' || host === '::1';
    if (isLoopback) ports.add(port);
  }
  return [...ports].sort((a, b) => b - a);
}

/**
 * 探测某个端口上的 dsh-pet 插件。
 *
 * @param {number} port
 * @param {string} mount
 * @param {number} timeoutMs
 * @returns {Promise<boolean>}
 */
async function probePort(port, mount, timeoutMs) {
  const url = `http://127.0.0.1:${port}/${mount}/state`;
  try {
    /* DSH 新版鉴权：配了共享密钥就带 x-dsh-bridge 头，否则探测必然 401。 */
    const headers = process.env.DSH_BRIDGE_AUTH ? { 'x-dsh-bridge': process.env.DSH_BRIDGE_AUTH } : {};
    const res = await fetch(url, { headers, signal: AbortSignal.timeout(timeoutMs) });
    if (!res.ok) return false;
    const body = await res.json();
    // 只认"像 dsh-pet /state"的响应，避免误判其它本地服务
    return body !== null && typeof body === 'object' && ('pets' in body || 'counter' in body);
  } catch {
    return false;
  }
}

/**
 * 自动发现 dsh-pet 基址（`http://127.0.0.1:<port>/<mount>`）。
 *
 * @param {object} opts
 * @param {string} [opts.mount] - 插件挂载名。
 * @param {object} [opts.log] - 日志器（可选）。
 * @param {number} [opts.timeoutMs] - 单次探测超时（默认 500 ms）。
 * @param {number} [opts.concurrency] - 并发探测数（默认 16）。
 * @param {number} [opts.attempts] - 整体重试次数（DSH 可能还在启动，默认 3）。
 * @param {number} [opts.retryDelayMs] - 重试间隔（默认 800 ms）。
 * @returns {Promise<string>} 形如 http://127.0.0.1:61099/dsh-pet-7340
 */
export async function discoverDshBase(opts = {}) {
  const mount = typeof opts.mount === 'string' && opts.mount.trim() !== ''
    ? opts.mount.trim().replace(/^\/+|\/+$/g, '')
    : DEFAULT_DSH_MOUNT;
  const log = opts.log ?? { info() {}, warn() {} };
  const timeoutMs = Number.isFinite(opts.timeoutMs) ? opts.timeoutMs : 500;
  const concurrency = Number.isFinite(opts.concurrency) ? opts.concurrency : 16;
  const attempts = Number.isFinite(opts.attempts) ? opts.attempts : 3;
  const retryDelayMs = Number.isFinite(opts.retryDelayMs) ? opts.retryDelayMs : 800;

  for (let attempt = 1; attempt <= attempts; attempt += 1) {
    let ports = [];
    try {
      ports = await listLoopbackPorts();
    } catch (error) {
      log.warn?.('列举本机端口失败', { error: error?.message ?? String(error) });
    }

    if (ports.length > 0) {
      // 分块并发：本地回环探测很快，但别一次性把几百个请求拍出去
      for (let i = 0; i < ports.length; i += concurrency) {
        const chunk = ports.slice(i, i + concurrency);
        const hits = await Promise.all(
          chunk.map(async (port) => ((await probePort(port, mount, timeoutMs)) ? port : null)),
        );
        const hit = hits.find((p) => p !== null);
        if (hit !== undefined && hit !== null) {
          const base = `http://127.0.0.1:${hit}/${mount}`;
          log.info?.('自动发现 DSH', { baseUrl: base, scanned: ports.length, attempt });
          return base;
        }
      }
    }

    if (attempt < attempts) {
      log.warn?.('还没发现 dsh-pet，稍后重试', { attempt, scanned: ports.length, mount });
      await new Promise((resolve) => {
        setTimeout(resolve, retryDelayMs);
      });
    }
  }

  throw new Error(
    `自动发现失败：本机回环端口里没有找到 /${mount}/state。` +
      '请确认 DSH 桌面端已打开、dsh-pet 插件已启用；或用 --dsh-base 指定完整地址。',
  );
}
