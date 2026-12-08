/**
 * 音频：TTS 反向（DSH mp3/wav → ffmpeg → 16k mono PCM16 → 设备）与录音正向（设备 PCM 分片 → WAV → ASR）。
 *
 * 两条设计约束来自 `esp32/docs/architecture.md`：
 * 1. **设备不解 MP3**：解码全在 PC 侧用 ffmpeg 做，设备只吃裸 PCM16，省一个解码器和一类 CPU/内存问题；
 * 2. **格式固定 16kHz / 单声道 / PCM16**：上行识别与下行播放同一口径，设备 I2S 只配一次。
 *
 * PCM 播放分片的线上布局见 `protocol.md` §5（`kind=0x02`，小端）：
 * ```
 * [u8 kind][u32 seq][u16 rate][u8 ch][u8 bits][u32 len][int16 pcm…]
 * ```
 *
 * @module bridge/audio
 */

import { spawn as nodeSpawn } from 'node:child_process';
import { createHash } from 'node:crypto';
import { promises as fsp } from 'node:fs';
import os from 'node:os';
import path from 'node:path';

/** 设备侧固定采样率（16 kHz 单声道 PCM16）。 */
export const SAMPLE_RATE = 16_000;
/** 声道数。 */
export const CHANNELS = 1;
/** 位深。 */
export const BITS = 16;
/** 一个 PCM 播放分片的字节数：3200 B = 100ms，设备 I2S 缓冲的一拍。 */
export const PCM_CHUNK_BYTES = 3200;
/** 线上二进制 kind：0x02 = PCM 播放分片。 */
export const KIND_PCM = 0x02;

const WAV_HEADER_BYTES = 44;
/** ffmpeg 转换超时：TTS 音频通常几秒，30s 已经非常宽。 */
const FFMPEG_TIMEOUT_MS = 30_000;

/** 音频不可用（未装 ffmpeg / 配置关掉了音频）。 */
export class AudioUnavailableError extends Error {
  constructor(message) {
    super(message);
    this.name = 'AudioUnavailableError';
  }
}

/** 音频处理失败（ffmpeg 退出码非 0 / 输出空）。 */
export class AudioProcessError extends Error {
  constructor(message, detail) {
    super(message);
    this.name = 'AudioProcessError';
    this.detail = detail;
  }
}

/**
 * PCM16 字节流 → WAV 文件字节（44 字节标准头 + PCM）。
 *
 * @param {Buffer|Uint8Array} pcm - 裸 PCM16 小端。
 * @param {object} [o]
 * @param {number} [o.sampleRate=SAMPLE_RATE]
 * @param {number} [o.channels=CHANNELS]
 * @param {number} [o.bits=BITS]
 * @returns {Buffer} 完整 WAV 字节。
 */
export function pcmToWav(pcm, o = {}) {
  const sampleRate = o.sampleRate ?? SAMPLE_RATE;
  const channels = o.channels ?? CHANNELS;
  const bits = o.bits ?? BITS;
  const data = Buffer.from(pcm);
  const blockAlign = (channels * bits) / 8;
  const byteRate = sampleRate * blockAlign;
  const header = Buffer.alloc(WAV_HEADER_BYTES);
  header.write('RIFF', 0, 'ascii');
  header.writeUInt32LE(36 + data.length, 4);
  header.write('WAVE', 8, 'ascii');
  header.write('fmt ', 12, 'ascii');
  header.writeUInt32LE(16, 16); // fmt chunk size
  header.writeUInt16LE(1, 20); // PCM
  header.writeUInt16LE(channels, 22);
  header.writeUInt32LE(sampleRate, 24);
  header.writeUInt32LE(byteRate, 28);
  header.writeUInt16LE(blockAlign, 32);
  header.writeUInt16LE(bits, 34);
  header.write('data', 36, 'ascii');
  header.writeUInt32LE(data.length, 40);
  return Buffer.concat([header, data]);
}

/**
 * 造一个 PCM 播放分片（protocol.md §5，`kind=0x02`）。
 *
 * @param {object} o
 * @param {number} o.seq - 分片序号（单调递增，设备据此回报 audio_ack）。
 * @param {Buffer|Uint8Array} o.pcm - 本片 PCM16 小端。
 * @param {number} [o.sampleRate=SAMPLE_RATE]
 * @param {number} [o.channels=CHANNELS]
 * @param {number} [o.bits=BITS]
 * @returns {Buffer} 可直接当 WS 二进制帧发送的字节。
 */
export function buildPcmChunk(o) {
  const pcm = Buffer.from(o.pcm);
  const header = Buffer.alloc(13);
  header.writeUInt8(KIND_PCM, 0);
  header.writeUInt32LE(o.seq >>> 0, 1);
  header.writeUInt16LE(o.sampleRate ?? SAMPLE_RATE, 5);
  header.writeUInt8(o.channels ?? CHANNELS, 7);
  header.writeUInt8(o.bits ?? BITS, 8);
  header.writeUInt32LE(pcm.length, 9);
  return Buffer.concat([header, pcm]);
}

/**
 * 把整段 PCM 切成播放分片（按 100ms 一刀；最后一片可以更短）。
 *
 * @param {Buffer|Uint8Array} pcm
 * @param {number} [chunkBytes=PCM_CHUNK_BYTES]
 * @returns {Buffer[]} 分片数组（不会返回空数组以外的空片段）。
 */
export function splitPcmChunks(pcm, chunkBytes = PCM_CHUNK_BYTES) {
  const buf = Buffer.from(pcm);
  const size = Math.max(2, Math.floor(chunkBytes / 2) * 2); // 必须偶数：PCM16 样本不能切一半
  const out = [];
  for (let offset = 0; offset < buf.length; offset += size) out.push(buf.subarray(offset, Math.min(offset + size, buf.length)));
  return out;
}

/**
 * 录音会话：设备上行 PCM 分片按序累积，`asr_commit` 时封成 WAV。
 *
 * @param {object} o
 * @param {number} o.maxBytes - 最大累积字节数（超出后丢弃新片并置 full 标记）。
 * @returns {object} `{append, commit, reset, bytes, durationMs, isFull}`
 */
export function createRecorder(o) {
  const maxBytes = Math.max(2, Math.floor(Number(o.maxBytes) / 2) * 2);
  let chunks = [];
  let bytes = 0;
  let full = false;

  return {
    /**
     * 追加一片上行 PCM。
     *
     * @param {Buffer|Uint8Array} piece - 裸 PCM16 小端。
     * @returns {{accepted: boolean, bytes: number, full: boolean}} 是否收下（满了之后的新片被丢弃）。
     */
    append(piece) {
      const buf = Buffer.from(piece);
      if (bytes + buf.length > maxBytes) {
        full = true;
        return { accepted: false, bytes, full };
      }
      chunks.push(buf);
      bytes += buf.length;
      return { accepted: true, bytes, full: false };
    },
    /** 当前累积字节数。 */
    get bytes() {
      return bytes;
    },
    /** 当前累积时长（毫秒，按 16k mono PCM16 折算）。 */
    get durationMs() {
      return Math.round((bytes / (SAMPLE_RATE * 2)) * 1000);
    },
    /** 是否已到达容量上限。 */
    get isFull() {
      return full;
    },
    /**
     * 收尾并封 WAV。
     *
     * @returns {{wav: Buffer, durationMs: number}} WAV 与时长。
     * @throws {AudioProcessError} 一个字节都没录到时。
     */
    commit() {
      if (bytes === 0) throw new AudioProcessError('录音为空，无法送识别');
      const durationMs = this.durationMs;
      const wav = pcmToWav(Buffer.concat(chunks));
      chunks = [];
      bytes = 0;
      full = false;
      return { wav, durationMs };
    },
    /** 丢弃本次录音（设备取消/超时）。 */
    reset() {
      chunks = [];
      bytes = 0;
      full = false;
    },
  };
}

/**
 * 造音频服务。
 *
 * @param {object} opts
 * @param {object} opts.config - 成品配置（用 `audio` / `ffmpeg` / `ffmpegOk`）。
 * @param {object} opts.dsh - dsh-pet 客户端（`speak()` 在这里被调用）。
 * @param {object} [opts.logger] - 日志。
 * @param {Function} [opts.spawnImpl] - 注入 spawn（测试用假 ffmpeg）。
 * @returns {object} `{enabled, speakToPcm, createRecorder, summarizeError}`
 */
export function createAudioService(opts) {
  const { config, dsh } = opts;
  const logger = opts.logger ?? { info() {}, warn() {}, debug() {}, error() {} };
  const spawnImpl = opts.spawnImpl ?? nodeSpawn;
  const enabled = config.audio.enabled === true && config.ffmpegOk === true;
  const cacheDir = config.audio.cacheDir;
  /** 每段文本的合成串行化：同文本并发请求只合成一次。 */
  const inflight = new Map();

  if (enabled) {
    // 缓存目录可能不存在：启动时就建，免得第一次说话才发现
    fsp.mkdir(cacheDir, { recursive: true }).catch((error) => {
      logger.warn('建 TTS 缓存目录失败（合成仍可用，只是不缓存）', {
        cacheDir,
        error: error instanceof Error ? error.message : String(error),
      });
    });
  }

  /** 缓存键：限定音色 + 语速 + 文本（与 dsh-pet 的缓存口径一致，但设备侧要的是 PCM）。 */
  function cacheKey(text, voice, rate) {
    return createHash('sha256').update(`${voice ?? ''}\u0000${rate ?? ''}\u0000${text}`, 'utf8').digest('hex');
  }

  /** 缓存文件路径。 */
  function cachePath(key) {
    return path.join(cacheDir, `${key}.pcm`);
  }

  /**
   * 用 ffmpeg 把任意音频字节转成 16k mono PCM16（从 stdin 进、stdout 出，不落临时文件）。
   *
   * @param {Buffer} input - mp3 / wav 原始字节。
   * @returns {Promise<Buffer>} 裸 PCM16 小端。
   * @throws {AudioUnavailableError|AudioProcessError}
   */
  function ffmpegToPcm(input) {
    if (!config.ffmpegOk) throw new AudioUnavailableError('ffmpeg 不可用：无法转码音频');
    const args = [
      '-hide_banner',
      '-loglevel',
      'error',
      '-i',
      'pipe:0',
      '-f',
      's16le',
      '-acodec',
      'pcm_s16le',
      '-ac',
      String(CHANNELS),
      '-ar',
      String(SAMPLE_RATE),
      'pipe:1',
    ];
    return new Promise((resolve, reject) => {
      let child;
      try {
        child = spawnImpl(config.ffmpeg, args, { windowsHide: true, stdio: ['pipe', 'pipe', 'pipe'] });
      } catch (error) {
        reject(new AudioProcessError(`启动 ffmpeg 失败：${error instanceof Error ? error.message : String(error)}`));
        return;
      }
      const out = [];
      let stderr = '';
      let settled = false;
      const timer = setTimeout(() => {
        if (settled) return;
        settled = true;
        try {
          child.kill();
        } catch {
          /* ignore */
        }
        reject(new AudioProcessError(`ffmpeg 超时（${FFMPEG_TIMEOUT_MS}ms）`));
      }, FFMPEG_TIMEOUT_MS);
      timer.unref?.();

      child.stdout?.on('data', (chunk) => out.push(chunk));
      child.stderr?.on('data', (chunk) => {
        stderr = (stderr + chunk.toString('utf8')).slice(-4096);
      });
      child.on('error', (error) => {
        if (settled) return;
        settled = true;
        clearTimeout(timer);
        reject(new AudioProcessError(`ffmpeg 进程错误：${error instanceof Error ? error.message : String(error)}`));
      });
      child.on('close', (code) => {
        if (settled) return;
        settled = true;
        clearTimeout(timer);
        const pcm = Buffer.concat(out);
        if (code !== 0 || pcm.length === 0) {
          reject(new AudioProcessError(`ffmpeg 转码失败（exit=${code}）`, stderr.trim()));
          return;
        }
        resolve(pcm);
      });
      child.stdin?.on('error', () => {
        /* 子进程提前退出时 EPIPE：结论由 close 给 */
      });
      child.stdin?.end(input);
    });
  }

  /**
   * 调 DSH `/voice/speak`，对**可重试**的上游失败重试两次（0.4 s / 0.9 s 退避）。
   *
   * 为什么需要：DSH 的语音服务是单飞/单槽（同一时刻只合成一条），而桌宠的 Web 端
   * 也会自动朗读同一句 say —— 两边同时请求时，其中一边会拿到 `voice synthesis
   * failed`。真实日志里这类失败约占 1/3，表现就是"某句话没念、直接跳到下一句"，
   * 听感上像台词断了。等一下再试一般就能拿到（实测能救回）。
   *
   * `provider-missing`（没配语音服务）这类确定性失败不重试，否则只是白等。
   *
   * @param {string} text
   * @param {{voice?: string, rate?: string}} o
   * @returns {Promise<{bytes: Buffer, contentType: string}>}
   */
  async function speakWithRetry(text, o) {
    const backoffMs = [0, 400, 900];
    let lastError;
    for (let attempt = 0; attempt < backoffMs.length; attempt += 1) {
      if (backoffMs[attempt] > 0) {
        await new Promise((resolve) => setTimeout(resolve, backoffMs[attempt]));
      }
      try {
        return await dsh.speak(text, o);
      } catch (error) {
        lastError = error;
        const reason = error && typeof error === 'object' ? error.reason : undefined;
        if (reason === 'provider-missing' || reason === 'bad-request') throw error;
        const retryable =
          reason === 'voice-busy' ||
          reason === 'voice-failed' ||
          reason === 'generate-error' || /* 实测 DSH 在抢槽失败时回的就是这个 reason */
          /synthesis|busy|timeout|temporar/i.test(String(error?.message ?? ''));
        if (!retryable || attempt === backoffMs.length - 1) throw error;
        logger.warn('TTS 合成失败，退避重试', {
          attempt: attempt + 1,
          reason,
          error: error instanceof Error ? error.message : String(error),
        });
      }
    }
    throw lastError;
  }

  /**
   * 合成一段文本并转成设备可直接播放的 PCM（磁盘缓存按 text+voice+rate 哈希）。
   *
   * @param {string} text - 文本；超过 dsh-pet 的 500 字符上限时截断（设备气泡本来就短）。
   * @param {object} [o]
   * @param {string} [o.voice] - 覆盖配置里的音色。
   * @param {string} [o.rate] - 覆盖配置里的语速。
   * @returns {Promise<{pcm: Buffer, cached: boolean, durationMs: number}>}
   * @throws {AudioUnavailableError|AudioProcessError|Error} 业务失败（PetApiError）原样抛出。
   */
  async function speakToPcm(text, o = {}) {
    if (!enabled) throw new AudioUnavailableError('音频未启用（audio.enabled=false 或 ffmpeg 不可用）');
    const trimmed = String(text ?? '').trim();
    if (trimmed === '') throw new AudioProcessError('合成文本为空');
    // dsh-pet /voice/speak 限 500 UTF-16 chars；截断而不是报错：设备只是念一段提示音
    const clipped = trimmed.length > 480 ? `${trimmed.slice(0, 480)}…` : trimmed;
    const voice = o.voice ?? config.audio.voice;
    const rate = o.rate ?? config.audio.rate;
    const key = cacheKey(clipped, voice, rate);
    const file = cachePath(key);

    // 同文本并发：复用在途 Promise，避免重复调上游合成
    const existing = inflight.get(key);
    if (existing) return existing;

    const task = (async () => {
      try {
        const cached = await fsp.readFile(file);
        if (cached.length > 0) {
          return { pcm: cached, cached: true, durationMs: Math.round((cached.length / (SAMPLE_RATE * 2)) * 1000) };
        }
      } catch {
        /* 缓存不存在：继续合成 */
      }
      const startedAt = Date.now();
      const audio = await speakWithRetry(clipped, { voice: voice || undefined, rate });
      const pcm = await ffmpegToPcm(audio.bytes);
      const durationMs = Math.round((pcm.length / (SAMPLE_RATE * 2)) * 1000);
      logger.info('TTS 合成完成', {
        chars: Array.from(clipped).length,
        srcType: audio.contentType,
        pcmBytes: pcm.length,
        durationMs,
        ms: Date.now() - startedAt,
      });
      // 原子写缓存：先写临时名再改名，避免半截文件被当成有效缓存
      try {
        await fsp.mkdir(cacheDir, { recursive: true });
        const tmp = `${file}.${process.pid}.tmp`;
        await fsp.writeFile(tmp, pcm);
        await fsp.rename(tmp, file);
      } catch (error) {
        logger.warn('写 TTS 缓存失败（不影响本次播放）', {
          error: error instanceof Error ? error.message : String(error),
        });
      }
      return { pcm, cached: false, durationMs };
    })().finally(() => {
      inflight.delete(key);
    });

    inflight.set(key, task);
    return task;
  }

  /** 造录音会话（容量按配置的 maxRecordSeconds 折算字节数）。 */
  function createRecording() {
    return createRecorder({ maxBytes: config.audio.maxRecordSeconds * SAMPLE_RATE * 2 });
  }

  /**
   * 把音频相关异常翻译成设备能显示的短句（不把 URL / 内部细节带出去）。
   *
   * @param {unknown} error
   * @returns {string}
   */
  function summarizeError(error) {
    if (error instanceof AudioUnavailableError) return '电脑端音频不可用';
    if (error && typeof error === 'object' && typeof error.reason === 'string') {
      // PetApiError：provider-missing / voice-busy / bad-request …
      if (error.reason === 'provider-missing') return '电脑端没配语音服务';
      if (error.reason === 'voice-busy') return '语音服务忙，稍后再试';
      return '语音服务报错';
    }
    if (error instanceof AudioProcessError) return '音频处理失败';
    return '语音失败';
  }

  return {
    enabled,
    speakToPcm,
    createRecorder: createRecording,
    summarizeError,
    /** 缓存目录（日志 / README 展示用）。 */
    get cacheDir() {
      return cacheDir;
    },
    /** 本机临时目录（ffmpeg 不用，但保留给将来落盘调试）。 */
    get tmpDir() {
      return os.tmpdir();
    },
  };
}
