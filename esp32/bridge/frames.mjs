/**
 * 动画帧推流：把 `esp32/assets-out/<动画名>/` 的烘焙产物按 manifest 的 fps 推给设备。
 *
 * 帧格式契约见 `esp32/docs/frame-format.md` §2（磁盘布局）与 §4（线上布局）：
 * ```
 * 偏移  类型   字段
 * 0     u8     kind = 0x01（帧）
 * 1     u32    seq            // 单调递增，设备用它丢过期帧
 * 5     u16    w
 * 7     u16    h
 * 9     u32    colorLen
 * 13    u32    maskLen
 * 17    …      colorJpeg[colorLen]
 * ..    …      maskJpeg[maskLen]
 * ```
 *
 * 弱端友好原则（protocol.md §6）：
 * - **帧不排队**：每个动画只有一个"在途帧"，没 ack 就丢中间帧（丢帧不是丢延迟）；
 * - **本地优先**：设备 `hello.caps` 里用 `anim:<名字>` 声明本地已有帧时，这里一个像素都不发；
 * - **自适应**：设备 ack 的 `decode_ms` 高了就自动降 fps 档（15/12/8）。
 *
 * @module bridge/frames
 */

import { promises as fsp } from 'node:fs';
import path from 'node:path';

/** 线上二进制 kind：0x01 = 动画帧。 */
export const KIND_FRAME = 0x01;
/** 帧头字节数：1+4+2+2+4+4。 */
export const FRAME_HEADER_BYTES = 17;
/** 在途帧等 ack 的上限：超过就当这帧丢了继续下一帧（不无限等）。 */
const DEFAULT_ACK_TIMEOUT_MS = 2000;

/** 自适应档位（从高到低）；实际用不超过配置 maxfps 的最大档。 */
export const FPS_TIERS = Object.freeze([15, 12, 8]);

let frameSeqCounter = 0;

/** 下一个全局帧序号（跨动画单调：设备只认"比当前显示更新"的序号）。 */
export function nextFrameSeq() {
  frameSeqCounter = (frameSeqCounter + 1) >>> 0;
  return frameSeqCounter;
}

/**
 * 组一个线上帧消息。
 *
 * @param {object} o
 * @param {number} o.seq
 * @param {number} o.width
 * @param {number} o.height
 * @param {Buffer|Uint8Array} o.color - 彩色 JPEG 字节。
 * @param {Buffer|Uint8Array} o.mask - 灰度 JPEG 字节。
 * @returns {Buffer} 可直接当 WS 二进制消息发送。
 */
export function buildFrameMessage(o) {
  const color = Buffer.from(o.color);
  const mask = Buffer.from(o.mask);
  const header = Buffer.alloc(FRAME_HEADER_BYTES);
  header.writeUInt8(KIND_FRAME, 0);
  header.writeUInt32LE(o.seq >>> 0, 1);
  header.writeUInt16LE(o.width & 0xffff, 5);
  header.writeUInt16LE(o.height & 0xffff, 7);
  header.writeUInt32LE(color.length, 9);
  header.writeUInt32LE(mask.length, 13);
  return Buffer.concat([header, color, mask], FRAME_HEADER_BYTES + color.length + mask.length);
}

/** 帧文件命名：4 位补零（frame-format.md §2）。 */
export function frameFileName(index) {
  return `${String(index).padStart(4, '0')}.jpg`;
}

/**
 * 读并校验一份 manifest.json。
 *
 * @param {string} dir - 动画目录。
 * @returns {Promise<object>} manifest（原样返回，缺字段已被本模块判过）。
 * @throws {Error} 文件不存在 / JSON 坏 / 关键字段缺失。
 */
export async function readManifest(dir) {
  const manifestPath = path.join(dir, 'manifest.json');
  let text;
  try {
    text = await fsp.readFile(manifestPath, 'utf8');
  } catch (error) {
    throw new Error(`读不到 ${manifestPath}：${error instanceof Error ? error.message : String(error)}`);
  }
  let manifest;
  try {
    manifest = JSON.parse(text);
  } catch (error) {
    throw new Error(`${manifestPath} 不是合法 JSON：${error instanceof Error ? error.message : String(error)}`);
  }
  const fail = (why) => {
    throw new Error(`${manifestPath} 不符合 frame-format.md §2：${why}`);
  };
  if (manifest?.schema !== 1) fail(`schema 必须是 1（实际 ${JSON.stringify(manifest?.schema)}）`);
  if (typeof manifest.name !== 'string' || manifest.name.trim() === '') fail('缺少 name');
  if (!Number.isInteger(manifest.width) || manifest.width <= 0) fail('width 必须是正整数');
  if (!Number.isInteger(manifest.height) || manifest.height <= 0) fail('height 必须是正整数');
  if (!Number.isInteger(manifest.frames) || manifest.frames <= 0) fail('frames 必须是正整数');
  if (!Number.isInteger(manifest.fps) || manifest.fps <= 0) fail('fps 必须是正整数');
  return manifest;
}

/**
 * 扫描烘焙产物根目录，收集「动画名 → 目录 + manifest」。
 *
 * 目录不存在是正常状态（烘焙还没跑）：返回空表，由调用方决定提示方式。
 *
 * @param {string} assetsDir - `esp32/assets-out`。
 * @param {object} [o]
 * @param {object} [o.logger] - 日志。
 * @returns {Promise<Map<string, {dir: string, manifest: object}>>}
 */
export async function scanAssets(assetsDir, o = {}) {
  const logger = o.logger;
  const found = new Map();
  let entries;
  try {
    entries = await fsp.readdir(assetsDir, { withFileTypes: true });
  } catch {
    return found;
  }
  for (const entry of entries) {
    if (!entry.isDirectory()) continue;
    const dir = path.join(assetsDir, entry.name);
    try {
      const manifest = await readManifest(dir);
      found.set(manifest.name, { dir, manifest });
    } catch (error) {
      logger?.warn?.('跳过一个动画目录', { dir, error: error instanceof Error ? error.message : String(error) });
    }
  }
  return found;
}

/**
 * 造帧服务：扫描 + 为每个设备会话建一条独立的推流泵。
 *
 * @param {object} opts
 * @param {object} opts.config - 成品配置（assetsDir / maxfps）。
 * @param {object} [opts.logger]
 * @returns {object} `{refresh, list, has, getManifest, createPump, count}`
 */
export function createFrameService(opts) {
  const { config } = opts;
  const logger = opts.logger ?? { info() {}, warn() {}, debug() {}, error() {} };
  /** @type {Map<string, {dir: string, manifest: object}>} */
  let assets = new Map();

  /**
   * 重新扫描磁盘（烘焙产物可能在中途生成/更新）。
   *
   * @returns {Promise<{count: number, dir: string}>}
   */
  async function refresh() {
    assets = await scanAssets(config.assetsDir, { logger });
    logger.info('扫描烘焙产物', { dir: config.assetsDir, animations: assets.size });
    return { count: assets.size, dir: config.assetsDir };
  }

  /**
   * 建一条推流泵（一个设备会话同一时刻最多一条）。
   *
   * @param {object} o
   * @param {string} o.name - 动画名（manifest.name）。
   * @param {number} o.maxFps - 当前允许的 fps 上限（配置 maxfps / 自适应档）。
   * @param {boolean} [o.loop=false] - 播完是否重头循环。
   * @param {(message: Buffer) => boolean} o.onFrame - 发送回调；返回 false 表示被丢弃（如 outbound 缓冲满）。
   * @param {() => void} [o.onEnd] - 非循环播完回调。
   * @param {(error: Error) => void} [o.onError] - 读帧/校验失败回调。
   * @returns {object|null} 泵；没有该动画的烘焙产物时 null。
   */
  function createPump(o) {
    const asset = assets.get(o.name);
    if (!asset) return null;
    const colorDir = path.join(asset.dir, 'color');
    const maskDir = path.join(asset.dir, 'mask');
    let fpsCap = Math.max(1, Math.min(16, Math.floor(o.maxFps || config.maxfps)));
    let nextIndex = 0;
    let inFlightSeq = null;
    let inFlightAt = 0;
    let timer = null;
    let stopped = false;
    let reading = false;
    let sent = 0;
    let dropped = 0;
    let acked = 0;
    let lastDecodeMs = null;
    /** 连续丢帧计数：设备一直不 ack 时用来判断"它卡死了"而不是"网络抖一下"。 */
    let consecutiveDrops = 0;

    const stats = () => ({ sent, dropped, acked, lastDecodeMs, consecutiveDrops, fps: effectiveFps(), pending: inFlightSeq !== null });

    /** 实际生效 fps = min(manifest.fps, 上限)。 */
    function effectiveFps() {
      return Math.max(1, Math.min(Number(asset.manifest.fps) || 24, fpsCap));
    }

    function schedule(delayMs) {
      if (stopped) return;
      timer = setTimeout(tick, Math.max(1, delayMs));
      timer.unref?.();
    }

    async function tick() {
      timer = null;
      if (stopped) return;
      const interval = 1000 / effectiveFps();
      const now = Date.now();
      if (inFlightSeq !== null) {
        if (now - inFlightAt > DEFAULT_ACK_TIMEOUT_MS) {
          // 等太久：当这帧丢了。不降 fps（由 frame_ack 的 decode_ms 决定档位），继续推进
          logger.debug('帧 ack 超时，按丢帧处理', { name: o.name, seq: inFlightSeq });
          inFlightSeq = null;
          dropped += 1;
        } else {
          // 上一帧还没解码完：本拍直接丢（最新覆盖，不排队）
          dropped += 1;
          consecutiveDrops += 1;
          if (consecutiveDrops === 30) logger.warn('设备连续丢帧', { name: o.name, dropped });
          schedule(interval);
          return;
        }
      }
      if (reading) {
        dropped += 1;
        schedule(interval);
        return;
      }
      reading = true;
      const index = nextIndex;
      try {
        const [color, mask] = await Promise.all([
          fsp.readFile(path.join(colorDir, frameFileName(index))),
          fsp.readFile(path.join(maskDir, frameFileName(index))),
        ]);
        if (stopped) return;
        const seq = nextFrameSeq();
        const message = buildFrameMessage({
          seq,
          width: asset.manifest.width,
          height: asset.manifest.height,
          color,
          mask,
        });
        const accepted = o.onFrame(message) !== false;
        if (accepted) {
          inFlightSeq = seq;
          inFlightAt = Date.now();
          sent += 1;
          consecutiveDrops = 0;
        } else {
          dropped += 1; // 发送端主动丢（outbound 缓冲满）：不占用在途名额
        }
        nextIndex = index + 1;
        if (nextIndex >= asset.manifest.frames) {
          if (o.loop === true) {
            nextIndex = 0;
          } else {
            stopped = true;
            logger.info('动画推流播完', { name: o.name, frames: sent, dropped });
            o.onEnd?.();
            return;
          }
        }
      } catch (error) {
        const wrapped = error instanceof Error ? error : new Error(String(error));
        logger.error('读帧失败，停止推流', { name: o.name, index, error: wrapped.message });
        stopped = true;
        o.onError?.(wrapped);
        return;
      } finally {
        reading = false;
      }
      schedule(interval);
    }

    return {
      name: o.name,
      manifest: asset.manifest,
      start() {
        logger.info('开始推流', {
          name: o.name,
          frames: asset.manifest.frames,
          srcFps: asset.manifest.fps,
          fps: effectiveFps(),
          size: `${asset.manifest.width}x${asset.manifest.height}`,
        });
        schedule(0);
      },
      stop() {
        stopped = true;
        if (timer !== null) clearTimeout(timer);
        timer = null;
        inFlightSeq = null;
      },
      /** 设备 frame_ack：确认在途帧（stale 的忽略）。 */
      ack(seq, decodeMs) {
        if (inFlightSeq === null || seq !== inFlightSeq) return false;
        /* 诊所：ack 往返 = 从发帧到收到 ack。板子侧实测"组装 9 ms + ack 写 2 ms"，
         * 所以这个数如果远大于那两项，问题就在链路/调度而不是解码。 */
        const rttMs = inFlightAt > 0 ? Date.now() - inFlightAt : -1;
        inFlightSeq = null;
        acked += 1;
        if (acked <= 12) logger.info('帧 ack 往返', { name: o.name, rttMs });
        if (Number.isFinite(decodeMs)) lastDecodeMs = Number(decodeMs);
        return true;
      },
      /** 调整 fps 上限（自适应降档/升档由 ws 层算好传进来）。 */
      setMaxFps(next) {
        const capped = Math.max(1, Math.min(16, Math.floor(Number(next) || config.maxfps)));
        if (capped === fpsCap) return;
        fpsCap = capped;
        logger.info('推流 fps 调整', { name: o.name, fps: effectiveFps() });
      },
      stats,
      get stopped() {
        return stopped;
      },
    };
  }

  return {
    refresh,
    /** 已知动画名列表。 */
    list: () => [...assets.keys()],
    has: (name) => assets.has(name),
    getManifest: (name) => assets.get(name)?.manifest ?? null,
    count: () => assets.size,
    createPump,
  };
}
