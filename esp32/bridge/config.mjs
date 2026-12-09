/**
 * 配置读取与校验：bridge 的**全部**可调项都在这里收敛成一份冻结对象，其它模块不再裸读文件。
 *
 * 安全约束写死在代码里，不依赖配置文件自觉：
 * - `bindIp` 必须是本机某块网卡上的 IPv4 字面量，**通配地址一律拒绝启动**（`0.0.0.0`/`::`/`*`）；
 * - `dshBase` 必须是回环地址——DSH 的 61 条路由没有任何鉴权，把 bridge 接到非回环就等于把它暴露出去；
 * - 首次运行生成带随机 token 的模板，模板里 `bindIp` 故意留空：先让用户填，再启动。
 *
 * 配置文件默认 `bridge/config.local.json`（不入库，见仓库根 .gitignore）。
 *
 * @module bridge/config
 */

import { randomBytes } from 'node:crypto';
import { existsSync, mkdirSync, readFileSync, statSync, writeFileSync } from 'node:fs';
import { networkInterfaces } from 'node:os';
import net from 'node:net';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

/** bridge 源码目录（本文件所在目录）。 */
export const BRIDGE_DIR = path.dirname(fileURLToPath(import.meta.url));
/** 仓库根目录（esp32/bridge → repo）。 */
export const REPO_ROOT = path.resolve(BRIDGE_DIR, '..', '..');
/** 烘焙产物默认目录：esp32/assets-out（可能还不存在，由 bake 生成）。 */
export const DEFAULT_ASSETS_DIR = path.resolve(BRIDGE_DIR, '..', 'assets-out');
/** 默认 ffmpeg（本机已装，见 esp32/docs/README 与烘焙管线说明）。 */
export const DEFAULT_FFMPEG = 'D:\\ffmpeg-n9.0-win64-gpl-shared\\bin\\ffmpeg.exe';
/** 默认配置文件名（不入库）。 */
export const DEFAULT_CONFIG_NAME = 'config.local.json';

/** 通配绑定：出现即拒绝启动。 */
const WILDCARD_BINDS = new Set(['0.0.0.0', '::', '[::]', '*', '0:0:0:0:0:0:0:0', '::0']);
/** 允许作为 dshBase 主机的回环名（DSH 只监听 loopback）。 */
const LOOPBACK_HOSTS = new Set(['127.0.0.1', '::1', '[::1]', 'localhost']);

/** dsh 的 permission-preset 名允许的字符集：会作为命令行参数传给子进程，卡死注入面。 */
const PERMISSION_MODE_PATTERN = /^[A-Za-z0-9._-]{1,64}$/;

/** 已知的权限预设（来自 DSH 的 SandboxMode 与文档示例），未知值只告警不拒绝（插件可能注册新预设）。 */
const KNOWN_PERMISSION_MODES = new Set(['read-only', 'workspace-write', 'danger-full-access', 'auto']);

/** 配置错误：消息面向人，直接打到 stderr 并退出 1。 */
export class ConfigError extends Error {
  constructor(message) {
    super(message);
    this.name = 'ConfigError';
  }
}

/**
 * 生成新模板里的配置对象。
 *
 * `bindIp` 故意是空串：模板生成出来的那一刻还起不来，必须先由用户从 `detectLanIps()` 里挑一个填上。
 *
 * @returns {object} 可直接序列化成 config.local.json 的模板。
 */
export function buildTemplate() {
  return {
    _comment: '首次运行生成的模板。填好 bindIp 后重启 bridge；token 是设备配对凭据，不要外传。',
    token: randomBytes(16).toString('hex'),
    // "auto" = 自动发现 DSH 端口（推荐，DSH 每次重启都会换端口）
    dshBase: 'auto',
    // 插件挂载名；只有 dsh-pet 的挂载路径会变时才需要改
    dshMount: 'dsh-pet-7340',
    bindIp: '',
    port: 8790,
    maxfps: 15,
    // 设备端 UI 节奏（welcome.ui 下发给固件，字段名是固件契约，改名前先对齐固件同事）
    // 默认值按实测语速定（M7.16）：edge/zh-CN-XiaoyiNeural 长回复实测 ~181 ms/字（5.5 字/秒），
    // 去掉 TTS 尾部固定 ~0.86 s 静音后取 190 ms/字；12 s 上限让 2 行×14px 一页（最多 ~40 字）不被截断。
    ui: {
      pageHoldMs: 12000,
      pageHoldPerCharMs: 190,
    },
    ffmpeg: DEFAULT_FFMPEG,
    petId: '',
    assetsDir: '',
    autoFixPetDisplay: false,
    dispatch: {
      bin: 'dsh',
      permissionMode: 'workspace-write',
      approvalPolicy: 'never',
      timeoutMs: 300000,
      taskDelivery: 'stdin',
      // 子进程工作目录：空 = 继承 bridge 进程的目录。
      // **建议填一个专用目录**：headless 任务的工具写文件是相对 cwd 的，
      // 留空会让任务产物直接落进 bridge 目录（甚至仓库）。
      cwd: '',
      dryRun: true,
    },
    audio: {
      enabled: true,
      autoSpeak: true,
      voice: '',
      rate: '+0%',
      maxRecordSeconds: 60,
      cacheDir: '',
    },
    log: {
      level: 'info',
    },
  };
}

/**
 * 枚举本机可用的 IPv4 网卡地址（排除回环），给模板与报错提示用。
 *
 * @returns {Array<{iface: string, address: string}>} 网卡名 + 地址。
 */
export function detectLanIps() {
  const out = [];
  for (const [iface, list] of Object.entries(networkInterfaces())) {
    for (const info of list ?? []) {
      if (info.family === 'IPv4' && !info.internal) out.push({ iface, address: info.address });
    }
  }
  return out;
}

/**
 * 从本机网卡里挑一块"最像设备该连的那块"。
 *
 * 为什么需要：笔记本换网络（家里/公司/热点）后 WLAN 的 IPv4 会变，写死的 `bindIp`
 * 第二天就启动不了。实测本项目就撞上过：配置里是 10.217.235.36，一觉醒来网卡变成
 * 10.193.3.106，bridge 直接拒绝启动。
 *
 * 排序原则（越靠前越优先）：
 *   1. 排除虚拟/隧道网卡（VMware、Hyper-V vEthernet、Radmin、Tailscale…）——
 *      它们也能 bind，但设备永远连不上；
 *   2. 名字像无线网卡的优先（WLAN / Wi-Fi / 无线 / Wireless）；
 *   3. 私有网段优先，且 192.168 > 10 > 172.16-31（家用路由更常见 192.168）；
 *   4. 最后才按网卡名稳定排序兜底。
 *
 * @param {Array<{iface: string, address: string}>} ips - `detectLanIps()` 的结果。
 * @returns {{iface: string, address: string} | null} 没得挑时返回 null。
 */
export function chooseAutoLanIp(ips) {
  const VIRTUAL = /vEthernet|VMware|VirtualBox|Hyper-V|WSL|Docker|Radmin|Tailscale|ZeroTier|Loopback|Bluetooth|蓝牙|Npcap|TAP-Windows/i;
  const WIRELESS = /WLAN|Wi-?Fi|Wireless|无线|Wifi/i;
  const candidates = (Array.isArray(ips) ? ips : []).filter((i) => i && typeof i.address === 'string');
  if (candidates.length === 0) return null;
  const score = (i) => {
    let s = 0;
    if (VIRTUAL.test(i.iface)) s -= 1000;
    if (WIRELESS.test(i.iface)) s += 100;
    if (/^192\.168\./.test(i.address)) s += 30;
    else if (/^10\./.test(i.address)) s += 20;
    else if (/^172\.(1[6-9]|2\d|3[01])\./.test(i.address)) s += 10;
    return s;
  };
  return [...candidates].sort((a, b) => score(b) - score(a) || a.iface.localeCompare(b.iface))[0];
}

/**
 * 校验并收窄 `bindIp`：必须是本机某块网卡上的 IPv4 字面量，通配地址直接拒绝。
 *
 * 特殊值 `auto`：按 `chooseAutoLanIp()` 的排序自动选一块网卡。**它仍然只会绑定
 * 一个具体地址**，绝不等于放开通配——安全检查的语义不受影响。
 *
 * @param {unknown} raw - 配置里的原值。
 * @returns {string} 通过校验的 IPv4 字面量。
 * @throws {ConfigError} 空值 / 通配 / 非 IP / 非本机地址 / auto 但无网卡。
 */
export function assertBindIp(raw) {
  const value = typeof raw === 'string' ? raw.trim() : '';
  if (value === '') {
    const hint = detectLanIps()
      .map((i) => `${i.iface}=${i.address}`)
      .join('、');
    throw new ConfigError(
      `bindIp 未配置：填本机 WLAN 网卡的 IPv4 地址，或直接填 "auto" 让它自动选（禁止通配绑定）。` +
        (hint ? `本机可用：${hint}` : '本机没有检测到非回环 IPv4 地址。') +
        '；仅本机自测可填 127.0.0.1。',
    );
  }
  if (value.toLowerCase() === 'auto') {
    const pick = chooseAutoLanIp(detectLanIps());
    if (!pick) {
      throw new ConfigError('bindIp=auto 但本机没有检测到非回环 IPv4 地址（网卡没起来？）。');
    }
    return pick.address;
  }
  if (WILDCARD_BINDS.has(value)) {
    throw new ConfigError(
      `bindIp=${value} 是通配地址，拒绝启动：bridge 会把 DSH 的能力暴露到整个局域网，` +
        '必须绑定 WLAN 网卡的具体 IPv4（设备侧靠 token 鉴权，不是靠网络隔离）。',
    );
  }
  if (net.isIP(value) !== 4) {
    throw new ConfigError(`bindIp=${value} 不是 IPv4 字面量：请填网卡地址（如 192.168.1.5），不要填主机名。`);
  }
  if (value === '127.0.0.1') return value; // 本机自测：显式回环是允许的
  const lan = detectLanIps();
  if (!lan.some((i) => i.address === value)) {
    throw new ConfigError(
      `bindIp=${value} 不是本机任何网卡上的地址（网卡没起来或填错了）。` +
        `本机可用：${lan.map((i) => `${i.iface}=${i.address}`).join('、') || '（无）'}。`,
    );
  }
  return value;
}

/**
 * 校验 `dshBase`：必须是回环地址，且是 http(s) URL；也接受特殊值 `"auto"`。
 *
 * 【为什么支持 "auto"】DSH 桌面端用 `--port 0` 启动，端口每次重启都变
 * （实测 58428 → 61099），写死的 dshBase 每重启一次就失效一次。填 `"auto"`
 * 后由 discover.mjs 扫本机回环监听端口自动找到插件挂载点。
 *
 * @param {unknown} raw - 配置里的原值。
 * @returns {string} 去掉末尾斜杠的基址，或字符串 `"auto"`。
 * @throws {ConfigError} 非法 URL / 非回环主机。
 */
export function assertDshBase(raw) {
  const text = typeof raw === 'string' ? raw.trim() : '';
  if (text.toLowerCase() === 'auto') {
    return 'auto';
  }
  let url;
  try {
    url = new URL(text);
  } catch {
    throw new ConfigError(
      `dshBase=${JSON.stringify(raw)} 不是合法 URL（示例：http://127.0.0.1:58428/dsh-pet-7340，` +
        '或填 "auto" 让 bridge 自动发现端口）。',
    );
  }
  if (url.protocol !== 'http:' && url.protocol !== 'https:') {
    throw new ConfigError(`dshBase 只支持 http/https，当前是 ${url.protocol}`);
  }
  const host = url.hostname.toLowerCase();
  if (!LOOPBACK_HOSTS.has(host) && !host.startsWith('127.')) {
    throw new ConfigError(
      `dshBase 的主机是 ${url.hostname}，不是回环地址。DSH 的 dsh-pet 路由没有鉴权，` +
        'bridge 只允许接本机 DSH（127.0.0.1 / localhost / ::1）。',
    );
  }
  return url.toString().replace(/\/+$/, '');
}

/** 取整数并按区间夹取；非法输入回退默认值。 */
function intIn(raw, def, min, max) {
  const n = typeof raw === 'number' ? raw : Number(raw);
  if (!Number.isInteger(n)) return def;
  return Math.min(max, Math.max(min, n));
}

/** 取字符串；非字符串回退默认值。 */
function str(raw, def) {
  return typeof raw === 'string' ? raw : def;
}

/** 布尔收窄：只认严格 true / false，其余回退默认值。 */
function bool(raw, def) {
  return typeof raw === 'boolean' ? raw : def;
}

/**
 * 把原始配置（文件内容 + CLI 覆盖）校验成冻结的成品配置。
 *
 * @param {object} raw - 文件解析结果与 CLI 覆盖合并后的原始对象。
 * @param {object} [meta]
 * @param {string} meta.configPath - 配置文件路径（只用于报错展示）。
 * @param {(level: string, message: string, fields?: object) => void} [meta.warn] - 告警出口。
 * @returns {Readonly<object>} 成品配置。
 * @throws {ConfigError} 任一硬约束不满足。
 */
export function normalizeConfig(raw, meta = {}) {
  const warn = meta.warn ?? (() => {});
  const configPath = meta.configPath ?? 'config.local.json';
  if (!raw || typeof raw !== 'object' || Array.isArray(raw)) {
    throw new ConfigError(`${configPath} 的顶层必须是 JSON 对象。`);
  }

  const token = str(raw.token, '').trim();
  if (!/^[0-9a-fA-F]{32}$/.test(token)) {
    throw new ConfigError(
      `${configPath} 的 token 必须是 32 位十六进制（设备配对凭据）。` +
        '重新生成：删掉 config.local.json 再启动一次。',
    );
  }

  const dshBase = assertDshBase(raw.dshBase ?? 'auto');
  const dshBaseAuto = dshBase === 'auto';
  // 插件挂载名：DSH 里 dsh-pet 的路由前缀。只有插件重装换挂载名时才需要改。
  const dshMount = str(raw.dshMount, 'dsh-pet-7340').trim().replace(/^\/+|\/+$/g, '') || 'dsh-pet-7340';
  if (dshBaseAuto) {
    warn('info', `dshBase=auto → 启动时扫描本机回环监听端口，自动定位 /${dshMount}/state（DSH 每次重启都换端口）`);
  }
  const bindIp = assertBindIp(raw.bindIp);
  const bindIpAuto = String(raw.bindIp ?? '').trim().toLowerCase() === 'auto';
  if (bindIpAuto) {
    // 明确记一笔：用户可能以为"auto"是放开通配，这里说清楚仍然只绑一个具体地址。
    warn('info', `bindIp=auto → 本次绑定 ${bindIp}（仍然只绑一块网卡，不是通配；换网后重启会自动重选）`);
  }

  const portRaw = raw.port === undefined ? 8790 : raw.port;
  const port = intIn(portRaw, 8790, 0, 65535);
  if (port === 0 && bindIp !== '127.0.0.1') {
    warn('warn', `port=0（系统分配）只建议配合 bindIp=127.0.0.1 自测；当前 bindIp=${bindIp}，设备将不知道端口。`);
  }

  const maxfps = intIn(raw.maxfps, 15, 1, 24);
  if (maxfps > 15) warn('warn', `maxfps=${maxfps} 超过 15：WLAN 与设备解码可能扛不住，推流会自动丢帧。`);

  // 设备端 UI 节奏：通过 welcome.ui 下发（字段名是**固件契约**，改名前先和固件对齐）。
  // 越界钳制而不是报错：这俩是"好看/好读"参数，配错了不该让 bridge 起不来。
  const uiRaw = raw.ui && typeof raw.ui === 'object' ? raw.ui : {};
  const ui = Object.freeze({
    /** 一屏文字的保底停留时间（毫秒）。 */
    pageHoldMs: intIn(uiRaw.pageHoldMs, 12_000, 1_500, 60_000),
    /** 每多一个字符追加的停留时间（毫秒/字，按实测语速 190 ≈ 5.3 字/秒）。 */
    pageHoldPerCharMs: intIn(uiRaw.pageHoldPerCharMs, 190, 0, 2_000),
  });

  const petId = str(raw.petId, '').trim();

  const assetsRaw = str(raw.assetsDir, '').trim();
  const assetsDir = assetsRaw === '' ? DEFAULT_ASSETS_DIR : path.resolve(BRIDGE_DIR, assetsRaw);

  const ffmpeg = str(raw.ffmpeg, DEFAULT_FFMPEG).trim() || DEFAULT_FFMPEG;
  const ffmpegOk = existsSync(ffmpeg);

  const dispatchRaw = raw.dispatch && typeof raw.dispatch === 'object' ? raw.dispatch : {};
  const permissionMode = str(dispatchRaw.permissionMode, 'workspace-write').trim() || 'workspace-write';
  if (!PERMISSION_MODE_PATTERN.test(permissionMode)) {
    throw new ConfigError(
      `dispatch.permissionMode=${JSON.stringify(permissionMode)} 含非法字符：只允许字母/数字/._-（它会被当作子进程参数）。`,
    );
  }
  if (!KNOWN_PERMISSION_MODES.has(permissionMode)) {
    warn('warn', `dispatch.permissionMode=${permissionMode} 不是已知预设（read-only/workspace-write/danger-full-access/auto），` +
      '请确认本机 DSH 的 permissionPresets 里注册过它，否则 headless 会直接报错。');
  }
  const approvalPolicy = str(dispatchRaw.approvalPolicy, 'never').trim();
  if (approvalPolicy !== 'ask' && approvalPolicy !== 'never') {
    throw new ConfigError(`dispatch.approvalPolicy 只能是 ask 或 never，当前是 ${JSON.stringify(approvalPolicy)}`);
  }
  const taskDelivery = str(dispatchRaw.taskDelivery, 'stdin').trim();
  if (taskDelivery !== 'stdin' && taskDelivery !== 'argv') {
    throw new ConfigError(`dispatch.taskDelivery 只能是 stdin 或 argv，当前是 ${JSON.stringify(taskDelivery)}`);
  }
  const dispatchCwdRaw = str(dispatchRaw.cwd, '').trim();
  const dispatchCwd = dispatchCwdRaw === '' ? '' : path.resolve(dispatchCwdRaw);
  if (dispatchCwd !== '') {
    let dirOk = false;
    try {
      dirOk = statSync(dispatchCwd).isDirectory();
    } catch {
      dirOk = false;
    }
    if (!dirOk) {
      throw new ConfigError(`dispatch.cwd=${JSON.stringify(dispatchCwd)} 不是已存在的目录：` +
        '派活会以它为工作目录跑工具，请先创建该目录（或把 dispatch.cwd 留空 = 继承 bridge 目录）。');
    }
  }
  const dispatch = Object.freeze({
    bin: str(dispatchRaw.bin, 'dsh').trim() || 'dsh',
    permissionMode,
    cwd: dispatchCwd,
    approvalPolicy,
    timeoutMs: intIn(dispatchRaw.timeoutMs, 300000, 10_000, 3_600_000),
    taskDelivery,
    // 默认 dryRun：真实 spawn 会在用户 DSH 里创建 headless profile（状态变更），
    // 必须由用户显式放行（配置改 false 或 CLI --allow-live-dispatch）。
    dryRun: bool(dispatchRaw.dryRun, true),
  });

  const audioRaw = raw.audio && typeof raw.audio === 'object' ? raw.audio : {};
  const cacheRaw = str(audioRaw.cacheDir, '').trim();
  const defaultCacheDir =
    process.platform === 'win32' && process.env.LOCALAPPDATA
      ? path.join(process.env.LOCALAPPDATA, 'dsh-pet-bridge', 'tts-cache')
      : path.join(process.env.HOME ?? process.cwd(), '.cache', 'dsh-pet-bridge', 'tts-cache');
  const audio = Object.freeze({
    enabled: bool(audioRaw.enabled, true) && ffmpegOk,
    autoSpeak: bool(audioRaw.autoSpeak, true),
    voice: str(audioRaw.voice, '').trim(),
    rate: str(audioRaw.rate, '+0%').trim() || '+0%',
    maxRecordSeconds: intIn(audioRaw.maxRecordSeconds, 60, 1, 120),
    cacheDir: cacheRaw === '' ? defaultCacheDir : path.resolve(BRIDGE_DIR, cacheRaw),
  });

  const logRaw = raw.log && typeof raw.log === 'object' ? raw.log : {};
  const level = str(logRaw.level, 'info');
  if (!['debug', 'info', 'warn', 'error', 'silent'].includes(level)) {
    throw new ConfigError(`log.level 只能是 debug/info/warn/error/silent，当前是 ${JSON.stringify(level)}`);
  }

  return Object.freeze({
    configPath,
    token,
    dshBase,
    dshBaseAuto,
    dshMount,
    bindIp,
    bindIpAuto,
    port,
    maxfps,
    ui,
    petId,
    assetsDir,
    ffmpeg,
    ffmpegOk,
    autoFixPetDisplay: bool(raw.autoFixPetDisplay, false),
    dispatch,
    audio,
    log: Object.freeze({ level }),
  });
}

/**
 * 解析命令行参数（只认 `--name value` 形式，拒绝未知参数，避免手滑传错还静默启动）。
 *
 * @param {string[]} argv - `process.argv.slice(2)`。
 * @returns {{configPath: string, overrides: object, help: boolean, allowLiveDispatch: boolean}}
 * @throws {ConfigError} 未知参数 / 缺值 / 端口不是数字。
 */
export function parseCliArgs(argv) {
  const out = { configPath: process.env.DSH_PET_BRIDGE_CONFIG ?? '', overrides: {}, help: false, allowLiveDispatch: false };
  const takeValue = (i, name) => {
    const v = argv[i + 1];
    if (v === undefined || v.startsWith('--')) throw new ConfigError(`参数 ${name} 缺少取值。`);
    return v;
  };
  for (let i = 0; i < argv.length; i += 1) {
    const arg = argv[i];
    switch (arg) {
      case '--help':
      case '-h':
        out.help = true;
        break;
      case '--config':
        out.configPath = takeValue(i, arg);
        i += 1;
        break;
      case '--bindIp': {
        const v = takeValue(i, arg);
        out.overrides.bindIp = v;
        i += 1;
        break;
      }
      case '--port': {
        const v = takeValue(i, arg);
        const n = Number(v);
        if (!Number.isInteger(n) || n < 0 || n > 65535) throw new ConfigError(`--port=${v} 不是 0..65535 的整数。`);
        out.overrides.port = n;
        i += 1;
        break;
      }
      case '--assets':
        out.overrides.assetsDir = takeValue(i, arg);
        i += 1;
        break;
      case '--dsh-base':
        out.overrides.dshBase = takeValue(i, arg);
        i += 1;
        break;
      case '--log-level':
        out.overrides.log = { level: takeValue(i, arg) };
        i += 1;
        break;
      case '--no-audio':
        out.overrides.audio = { ...(out.overrides.audio ?? {}), enabled: false };
        break;
      case '--allow-live-dispatch':
        out.allowLiveDispatch = true;
        break;
      case '--print-config':
        out.printConfig = true;
        break;
      case '--list-pets':
        out.listPets = true;
        break;
      default:
        throw new ConfigError(`未知参数：${arg}（--help 查看支持项）`);
    }
  }
  return out;
}

/** 深合并两份普通对象（数组整体替换，不拼接）。 */
function mergeDeep(base, patch) {
  if (!patch || typeof patch !== 'object' || Array.isArray(patch)) return base;
  const out = { ...base };
  for (const [k, v] of Object.entries(patch)) {
    const cur = out[k];
    out[k] = currIsPlainObject(cur) && currIsPlainObject(v) ? mergeDeep(cur, v) : v;
  }
  return out;
}

/** 是否是「可以深合并」的普通对象（null / 数组 / Date 都不算）。 */
function currIsPlainObject(v) {
  return v !== null && typeof v === 'object' && !Array.isArray(v);
}

/**
 * 打印模板内容（首次生成时给用户抄）。
 *
 * @param {string} filePath - 写入位置。
 * @param {object} template - 模板对象。
 * @returns {string} 给人看的多行文本。
 */
export function formatTemplateHint(filePath, template) {
  const lines = [
    '',
    '══════════════════════════════════════════════════════════════════',
    ` 已生成配置模板：${filePath}`,
    ' 它包含随机 token，且 bindIp 故意留空 —— 请先填写再启动。',
    ` 本机网卡 IPv4：${
      detectLanIps()
        .map((i) => `${i.iface}=${i.address}`)
        .join('、') || '（没有检测到非回环 IPv4）'
    }`,
    '──────────────────────────────────────────────────────────────────',
    JSON.stringify(template, null, 2),
    '══════════════════════════════════════════════════════════════════',
    '',
  ];
  return lines.join('\n');
}

/**
 * 读配置：不存在 → 生成模板并抛 ConfigError（不启动）；存在 → 解析、合并 CLI 覆盖、校验。
 *
 * @param {object} opts
 * @param {string} [opts.configPath] - 显式配置路径；空 = `bridge/config.local.json`。
 * @param {object} [opts.overrides] - CLI 覆盖项（见 parseCliArgs）。
 * @param {boolean} [opts.allowLiveDispatch] - `--allow-live-dispatch`：覆盖 dispatch.dryRun=false。
 * @param {{warn: Function, info: Function}} [opts.logger] - 日志出口。
 * @returns {{config: Readonly<object>, generated: boolean, template: object|null, path: string}}
 * @throws {ConfigError} 模板刚生成 / 配置非法。
 */
export function loadConfig(opts = {}) {
  const logger = opts.logger;
  const configPath = opts.configPath ? path.resolve(process.cwd(), opts.configPath) : path.join(BRIDGE_DIR, DEFAULT_CONFIG_NAME);

  let parsed = null;
  if (existsSync(configPath)) {
    let text;
    try {
      text = readFileSync(configPath, 'utf8');
    } catch (error) {
      throw new ConfigError(`读不了配置文件 ${configPath}：${error instanceof Error ? error.message : String(error)}`);
    }
    try {
      parsed = JSON.parse(text);
    } catch (error) {
      throw new ConfigError(`配置文件 ${configPath} 不是合法 JSON：${error instanceof Error ? error.message : String(error)}`);
    }
  } else {
    const template = buildTemplate();
    mkdirSync(path.dirname(configPath), { recursive: true });
    try {
      writeFileSync(configPath, JSON.stringify(template, null, 2) + '\n', { encoding: 'utf8', flag: 'wx' });
    } catch (error) {
      throw new ConfigError(`生成配置模板失败（${configPath}）：${error instanceof Error ? error.message : String(error)}`);
    }
    if (logger) {
      for (const line of formatTemplateHint(configPath, template).split('\n')) logger.info(line);
    }
    throw new ConfigError(
      `已生成配置模板 ${configPath}，但 bindIp 还是空串：填好本机 WLAN 网卡的 IPv4 后重启。` +
        '（模板里的 token 是设备配对凭据，请同步写进设备配网流程。）',
    );
  }

  const merged = mergeDeep(parsed, opts.overrides ?? {});
  if (opts.allowLiveDispatch === true) {
    merged.dispatch = { ...(merged.dispatch ?? {}), dryRun: false };
  }
  const warn = (level, message, fields) => logger?.[level]?.(message, fields);
  const config = normalizeConfig(merged, { configPath, warn });

  if (!config.ffmpegOk) {
    logger?.warn?.(
      `ffmpeg 不存在：${config.ffmpeg} —— TTS 转 PCM 不可用（音频相关功能自动关闭）。` +
        '装好 ffmpeg 或改配置里的 ffmpeg 路径。',
    );
  }
  return { config, generated: false, template: null, path: configPath };
}
