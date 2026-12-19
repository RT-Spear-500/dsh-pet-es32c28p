/**
 * WebSocket 服务端：设备 ⇄ bridge 的唯一通道（protocol.md 全量实现）。
 *
 * 安全边界（这是本模块存在的理由）：
 * - **只绑配置里那一块网卡的 IPv4**，启动后再断言一次实际监听地址，绝不出现 `0.0.0.0`；
 * - **token 在 upgrade 之前校验**：不匹配直接回 401 并断开，不进入 WebSocket，也不回任何版本/能力信息
 *   （不泄露服务指纹）；
 * - HTTP 表面只有一个 404：DSH 的 61 条无鉴权路由绝不经由这里转发到局域网。
 *
 * 协议要点（详见 `esp32/docs/protocol.md`）：
 * - `hello` 必须 2 秒内到达，随后 `welcome` 带完整状态快照；
 * - 心跳：设备每 5s 发 `ping`，bridge 15s 收不到任何消息即判死；
 * - 文本消息统一 `{t}` 信封，未知 `t` 忽略（前向兼容）；
 * - 二进制：`kind=0x01` 帧、`kind=0x02` PCM 播放分片、`kind=0x03` 上行录音分片、
 *   `kind=0x04` 静帧图片（聊天的配图/碎碎念的表情包，见 image.mjs）；
 * - 弱端流控：帧最新覆盖（不排队）、音频分片滑动窗口 + `audio_ack`、自适应 maxfps（15/12/8）。
 *
 * @module bridge/ws
 */

import { createHash, randomBytes, timingSafeEqual } from 'node:crypto';
import { createServer } from 'node:http';
import { WebSocketServer, WebSocket } from 'ws';
import { buildPcmChunk, splitPcmChunks } from './audio.mjs';
import { FPS_TIERS } from './frames.mjs';
import { buildImageMessage, getMemeJpeg, IMAGE_HEADER_BYTES, pickMemeName } from './image.mjs';
import { summarizeTaskText, TASK_RESULT_SUMMARY_MAX_CP } from './dispatch.mjs';
import { renderPanelHtml } from './panel.mjs';

/** bridge 的协议实现版本（welcome.srv）。 */
export const SRV_VERSION = '0.1.0';
/** 设备 LVGL 定时器节拍（ms），welcome.tick；与 architecture.md 的 30ms 一致。 */
export const TICK_MS = 30;
/** hello 期限：连接后 2 秒内必须发（protocol.md §2）。 */
export const HELLO_TIMEOUT_MS = 2000;
/** 判死时间：15 秒收不到任何消息（protocol.md §2）。 */
export const DEAD_AFTER_MS = 15_000;
/** 15s 超时在设备侧是"半开连接"检测，因此 bridge 15s 也应主动断开。 */
/** 连接期间周期校时（ms）：设备主时钟是 RTC 慢时钟，靠它压住长时间漂移。 */
export const TIME_SYNC_INTERVAL_MS = 5 * 60 * 1000;

/** 上行单条 WS 消息上限：设备分片不可能这么大，超了说明对面有问题。 */
const MAX_PAYLOAD_BYTES = 64 * 1024;
/** 下行缓冲高水位：超过就丢帧（帧不值钱，内存才值钱）。 */
const OUTBOUND_HIGH_WATER_BYTES = 256 * 1024;
/**
 * 音频播放滑动窗口：最多几片未 ack（每片 100 ms）。
 *
 * 3 片只有 300 ms 余量：WiFi 一抖设备环就供不上，声音会断断续续；DMA 欠载时
 * I2S 还会重发上一段缓冲，听起来像"电音/破音"。5 片 = 500 ms，正好填满设备
 * 512 ms 的 PCM 环（再多会把环灌满，分片只能被丢掉）。
 */
const AUDIO_WINDOW = 5;
/** 音频分片等 ack 的上限：超过就当设备播不出来，中止本段。 */
const AUDIO_ACK_TIMEOUT_MS = 5000;

/** 关闭码（4000+ 为应用自定义区间）。 */
const CLOSE_HELLO_TIMEOUT = 4001;
const CLOSE_UNAUTHORIZED = 4003;
const CLOSE_HEARTBEAT = 4004;
const CLOSE_SERVER_SHUTDOWN = 4005;
const CLOSE_REPLACED = 4006;

/** 文本消息的平滑限流表：key → {ratePerSec, burst}。 */
const RATE_RULES = Object.freeze({
  chat: { ratePerSec: 0.5, burst: 2 },
  dispatch: { ratePerSec: 0.1, burst: 1 },
  cmd: { ratePerSec: 5, burst: 10 },
  asr_commit: { ratePerSec: 0.5, burst: 2 },
});

/** 循环播放的动画名启发式：manifest 没有 loop 字段（frame-format.md §2），只能按名字判断。 */
const LOOP_NAME_PATTERN = /循环|待机|呼吸|idle/i;

/**
 * 恒定时间比较 token：先 sha256 再逐字节比，长度差异不会泄漏，也不受输入长度影响。
 *
 * @param {string} expected - 配置里的 token。
 * @param {string} supplied - 请求里的 `?t=`。
 * @returns {boolean}
 */
export function tokenMatches(expected, supplied) {
  if (typeof expected !== 'string' || expected === '') return false;
  if (typeof supplied !== 'string' || supplied === '') return false;
  const a = createHash('sha256').update(expected, 'utf8').digest();
  const b = createHash('sha256').update(supplied, 'utf8').digest();
  return timingSafeEqual(a, b);
}

/** 按码点裁剪文本（不改断 emoji）。 */
function clip(text, max) {
  const points = Array.from(String(text ?? ''));
  return points.length > max ? `${points.slice(0, max).join('')}…` : points.join('');
}

/** 是否是循环动画名。 */
export function isLoopAnimation(name) {
  return typeof name === 'string' && LOOP_NAME_PATTERN.test(name);
}

/**
 * 造 WS 服务端。
 *
 * @param {object} opts
 * @param {object} opts.config - 成品配置。
 * @param {object} opts.logger - 结构化日志。
 * @param {object} opts.dsh - dsh-pet 客户端。
 * @param {object} opts.audio - 音频服务（audio.mjs）。
 * @param {object} opts.frames - 帧服务（frames.mjs）。
 * @param {object} opts.dispatcher - 派活器（dispatch.mjs）。
 * @param {object} [opts.history] - 派活历史（history.mjs）；缺省 = 不记录（单测/嵌入场景）。
 * @param {() => {state: object, meta: object}} opts.getProjection - 取当前投影（永不为 null）。
 * @param {() => string} opts.getPetId - 当前宠物 id。
 * @param {() => object|null} [opts.getConfig] - 取缓存的合并配置（cmd 的 pet/todo/display 用）。
 * @returns {object} 服务对象。
 */
export function createBridgeWsServer(opts) {
  const { config, dsh, audio, frames, dispatcher } = opts;
  const logger = opts.logger;
  const log = logger.child('ws');
  const getProjection = opts.getProjection;
  const getConfig = opts.getConfig ?? (() => null);
  const history = opts.history ?? null;

  /** 已连接会话。 */
  const sessions = new Set();
  let httpServer = null;
  let wss = null;
  let listenAddr = null;
  let shuttingDown = false;
  let heartbeatTimer = null;
  let failedAuthCount = 0;
  /** 面板（普通 HTTP）鉴权失败计数：与 WS 分开记，日志里能区分攻击面。 */
  let failedPanelAuthCount = 0;

  // ─────────────────────────────── 会话 ───────────────────────────────

  /**
   * 造一个设备会话。
   *
   * @param {import('ws').WebSocket} ws - 已升级的连接。
   * @returns {object} 会话对象。
   */
  function createSession(ws) {
    const session = {
      id: randomBytes(4).toString('hex'),
      ws,
      connectedAt: Date.now(),
      lastRecvAt: Date.now(),
      /** 最近一次校时（welcome.time 或周期 time）；连接后每 5 分钟补发一条。 */
      lastTimeSyncAt: Date.now(),
      helloDone: false,
      device: null,
      /** hello.caps 转成 Set，供 `anim:<名字>` 本地动画判定。 */
      caps: new Set(),
      /** 当前 fps 档位下标（0 = 最高档）。 */
      fpsTier: 0,
      decodeEma: null,
      lowStreak: 0,
      highStreak: 0,
      /** 推流泵（同一时刻最多一条）。 */
      pump: null,
      /** 当前动画名（去重用）。 */
      lastAnimName: null,
      /** 已提示过"缺少动画"的名字，避免反复 toast。 */
      warnedMissing: new Set(),
      /** 最近一次 asr_commit 的序号：迟到的旧结果按它丢弃（设备每次录音 +1）。 */
      asrLatest: 0,
      /** 录音会话（收到第一个上行 PCM 分片时创建）。 */
      recorder: null,
      /** 音频播放状态。 */
      playback: null,
      audioSeq: 0,
      /** 最近一次已念过的 say counter（防止重连/重放时重复念）。 */
      lastSayCounter: 0,
      /** 朗读队列：合成与播放并行，连续台词之间不留"等 ffmpeg"的空档。 */
      speechQueue: [],
      speechRunning: false,
      /** 朗读代次：设备开始录音时 +1，让"正在合成、还没入队"的旧台词过期丢弃。 */
      speechEpoch: 0,
      /** TTS 连续失败次数（>=3 后本会话关闭自动朗读）。 */
      ttsFailures: 0,
      ttsDisabled: false,
      /** 限流桶。 */
      buckets: new Map(),
      helloTimer: null,
    };

    session.fpsTiers = FPS_TIERS.filter((t) => t <= config.maxfps);
    if (session.fpsTiers.length === 0) session.fpsTiers = [Math.max(1, Math.min(15, config.maxfps))];

    /** 当前允许的 fps。 */
    session.maxFps = () => session.fpsTiers[session.fpsTier];

    /** 发一条 JSON；连接不在 OPEN 就静默丢弃。 */
    session.sendJson = (obj) => {
      if (ws.readyState !== WebSocket.OPEN) return false;
      try {
        ws.send(JSON.stringify(obj));
        return true;
      } catch (error) {
        log.debug('发送文本失败', { session: session.id, error: error instanceof Error ? error.message : String(error) });
        return false;
      }
    };

    /** 发一条二进制；帧走"缓冲高水位就丢"的弱端策略。 */
    session.sendBinary = (buffer) => {
      if (ws.readyState !== WebSocket.OPEN) return false;
      if (ws.bufferedAmount > OUTBOUND_HIGH_WATER_BYTES) return false;
      try {
        ws.send(buffer, { binary: true });
        return true;
      } catch {
        return false;
      }
    };

    /** 发协议级错误（`error` 消息），不主动断开。 */
    session.fail = (code, msg) => {
      session.sendJson({ t: 'error', code, msg: String(msg ?? '').slice(0, 200) });
    };

    /** 关闭连接（会触发 close 清理）。 */
    session.close = (code, reason) => {
      try {
        ws.close(code, String(reason ?? '').slice(0, 123));
      } catch {
        ws.terminate?.();
      }
    };

    /** 每个 key 一个令牌桶。 */
    session.allow = (key) => {
      const rule = RATE_RULES[key];
      if (!rule) return true;
      const now = Date.now();
      let bucket = session.buckets.get(key);
      if (!bucket) {
        bucket = { tokens: rule.burst, last: now };
        session.buckets.set(key, bucket);
      }
      bucket.tokens = Math.min(rule.burst, bucket.tokens + ((now - bucket.last) / 1000) * rule.ratePerSec);
      bucket.last = now;
      if (bucket.tokens < 1) return false;
      bucket.tokens -= 1;
      return true;
    };

    return session;
  }

  /** 释放会话占用的资源（泵、录音、定时器）。 */
  function disposeSession(session) {
    if (session.helloTimer) clearTimeout(session.helloTimer);
    session.helloTimer = null;
    session.pump?.stop();
    session.pump = null;
    session.recorder?.reset();
    session.recorder = null;
    if (session.playback) {
      session.playback.finish('closed');
      session.playback = null;
    }
    session.speechQueue.length = 0;
    session.speechRunning = false;
    sessions.delete(session);
  }

  // ─────────────────────────────── 上行消息 ───────────────────────────────

  /** 处理 hello：校验设备信息 → 回 welcome（带全量状态）→ 对齐当前动画。 */
  function handleHello(session, msg) {
    if (session.helloDone) {
      // 重复 hello：幂等重发 welcome（设备重连后可能重放）
      sendWelcome(session);
      return;
    }
    const fw = typeof msg.fw === 'string' ? msg.fw : '';
    const w = Number(msg.w);
    const h = Number(msg.h);
    const caps = Array.isArray(msg.caps) ? msg.caps.filter((c) => typeof c === 'string') : [];
    if (!isFinite(w) || !isFinite(h) || w <= 0 || h <= 0 || w > 4096 || h > 4096) {
      session.fail('bad_request', 'hello.w/h 非法');
      session.close(4002, 'bad hello');
      return;
    }
    session.device = { fw, w: Math.floor(w), h: Math.floor(h), caps };
    session.caps = new Set(caps);
    session.helloDone = true;
    if (session.helloTimer) clearTimeout(session.helloTimer);
    session.helloTimer = null;
    log.info('设备已握手', {
      session: session.id,
      fw,
      screen: `${Math.floor(w)}x${Math.floor(h)}`,
      caps,
      // 声明了 anim:<名字> 的设备走本地播放，bridge 一个像素都不推
      localAnims: caps.filter((c) => c.startsWith('anim:')).length,
    });
    const projection = getProjection();
    sendWelcome(session, projection);
    // 冷启动对齐：把当前动画/睡眠状态立刻推下去（推流类需要 bridge 起泵）
    session.lastSayCounter = projection.meta.sayCounter;
    applyAnim(session, projection.meta.animName, { force: true });
  }

  /** 发 welcome（`state` 是完整快照，protocol.md §2）。 */
  function sendWelcome(session, projection = getProjection()) {
    const ui = config.ui ?? {};
    session.lastTimeSyncAt = Date.now();
    session.sendJson({
      t: 'welcome',
      srv: SRV_VERSION,
      tick: TICK_MS,
      maxfps: session.maxFps(),
      /* PC 侧墙钟（Unix ms）：设备没有 RTC/NTP，用它校准 UI 时钟（未校准会显示 "--:--"）。 */
      time: Date.now(),
      // 设备端 UI 节奏：字段名是**固件契约**（固件同事正在解析这两个字段，改名先对齐）。
      // 值已在 config.mjs 里钳制：pageHoldMs [1500,60000]、pageHoldPerCharMs [0,2000]。
      ui: {
        pageHoldMs: ui.pageHoldMs ?? 12_000,
        pageHoldPerCharMs: ui.pageHoldPerCharMs ?? 190,
      },
      state: projection.state,
    });
    // welcome 之后立刻再推一条同内容的 `state`：设备可以把「首帧」与「后续更新」走同一条代码路径，
    // 不必为 welcome.state 单写一份解析；重复的幂等快照对设备无副作用（protocol.md §6.5）。
    session.sendJson({ t: 'state', state: projection.state });
    log.debug('已发 welcome', { session: session.id, maxfps: session.maxFps() });
  }

  /** 处理 ping：原样回 pong。 */
  function handlePing(session, msg) {
    session.sendJson({ t: 'pong', ts: msg.ts ?? null });
  }

  /** 处理 frame_ack：确认在途帧 + 自适应 fps。 */
  function handleFrameAck(session, msg) {
    const seq = Number(msg.seq);
    const decodeMs = Number(msg.decode_ms);
    if (!Number.isInteger(seq)) return;
    const matched = session.pump?.ack(seq, decodeMs) ?? false;
    if (!matched) return;
    if (!Number.isFinite(decodeMs) || decodeMs < 0) return;
    session.decodeEma = session.decodeEma === null ? decodeMs : session.decodeEma * 0.75 + decodeMs * 0.25;
    const tierCount = session.fpsTiers.length;
    if (session.decodeEma > 60 && session.fpsTier < tierCount - 1) {
      session.lowStreak += 1;
      if (session.lowStreak >= 3) {
        session.fpsTier += 1;
        session.lowStreak = 0;
        session.highStreak = 0;
        session.pump?.setMaxFps(session.maxFps());
        log.info('解码慢，降 fps 档', { session: session.id, fps: session.maxFps(), decodeEma: Math.round(session.decodeEma) });
      }
    } else if (session.decodeEma < 25 && session.fpsTier > 0) {
      session.highStreak += 1;
      if (session.highStreak >= 30) {
        session.fpsTier -= 1;
        session.highStreak = 0;
        session.lowStreak = 0;
        session.pump?.setMaxFps(session.maxFps());
        log.info('解码恢复，升 fps 档', { session: session.id, fps: session.maxFps(), decodeEma: Math.round(session.decodeEma) });
      }
    } else {
      session.lowStreak = 0;
      session.highStreak = 0;
    }
  }

  /** 处理上行录音分片（二进制 `kind=0x03`）。 */
  function handleAudioChunk(session, payload) {
    if (payload.length <= 1) return;
    if (!session.recorder) {
      cancelSpeech(session, '录音分片');
      session.recorder = audio.createRecorder();
      /* 新一句的第一个分片 = 上一条 asr_text 已经过期：哪怕它还在路上，
       * 也按 asrLatest=0 在回来时丢掉，避免"显示上一次识别内容"。 */
      session.asrLatest = 0;
      log.debug('开始录音累积', { session: session.id });
    }
    const result = session.recorder.append(payload.subarray(1));
    if (!result.accepted) {
      session.sendJson({ t: 'error', code: 'recording_full', msg: '录音太长，已截断' });
    }
  }

  /**
   * 设备开始录音时打断朗读：停掉当前播放、清空排队、让正在合成的旧台词过期。
   *
   * 不做这件事时，TTS 会一直盖着用户说话（实测设备在播 13.5 s 回答时喊唤醒，
   * 6 s 无人声窗口在 TTS 播放期间就耗完了）。已经发给设备的分片不用等 ack：
   * 设备的录音态会直接把收到的 TTS 分片丢弃并立刻 audio_ack。
   *
   * @param {object} session
   * @param {string} reason - 日志里的打断来源。
   */
  function cancelSpeech(session, reason) {
    const queued = session.speechQueue.length;
    session.speechQueue.length = 0;
    session.speechEpoch += 1;
    if (session.playback) {
      log.info('打断朗读', { session: session.id, reason, queued });
      session.playback.finish('cancelled');
    }
  }

  /**
   * 处理 asr_begin：设备开始一次新录音。
   *
   * 每次录音都显式重置录音器。只靠 `asr_commit` 重置不够：设备可能在旧录音
   * 没发完/被放弃时直接开始下一句，残留采样就会被拼进下一句的 WAV，识别出
   * "前两次 + 这一次"的一整段。
   */
  function handleAsrBegin(session, msg) {
    const utt = Number.isSafeInteger(msg.utt) && msg.utt > 0 ? msg.utt : null;
    if (utt !== null && utt < session.asrLatest) {
      log.warn('过期的 asr_begin，忽略', { session: session.id, utt, latest: session.asrLatest });
      return;
    }
    /* 录音一开始就停掉正在播的 TTS：不打断的话提示音/用户的话都被喇叭盖住，
     * 自动录音的 6 s 无人声窗口也会在 TTS 播放期间白白流逝。 */
    cancelSpeech(session, 'asr_begin');
    session.asrLatest = utt ?? 0;
    session.recorder = audio.createRecorder();
    log.info('开始录音会话', { session: session.id, utt: utt ?? '—' });
  }

  /** 处理 asr_cancel：设备放弃了这一句（没听到人声/太短/清理旧会话）。 */
  function handleAsrCancel(session, msg) {
    const utt = Number.isSafeInteger(msg.utt) && msg.utt > 0 ? msg.utt : null;
    if (utt !== null && utt < session.asrLatest) {
      log.warn('过期的 asr_cancel，忽略', { session: session.id, utt, latest: session.asrLatest });
      return;
    }
    session.recorder = null;
    session.asrLatest = 0;
    log.info('取消录音会话', { session: session.id, utt: utt ?? '—' });
  }

  /** 处理 asr_commit：拼 WAV → /voice/hear → asr_text。 */
  async function handleAsrCommit(session, msg) {
    /* 设备给每次录音编了递增序号 `utt`：识别是异步的，上一句的结果可能在用户
     * 已经开始说下一句时才回来。带上它回传，设备据此丢掉迟到的旧结果；bridge
     * 这边也按它判断"结果回来时是不是已经有更新的一次 commit"，有就干脆不发。 */
    const utt = Number.isSafeInteger(msg.utt) && msg.utt > 0 ? msg.utt : null;
    if (utt !== null && utt < session.asrLatest) {
      log.warn('过期录音的 asr_commit，丢弃', { session: session.id, utt, latest: session.asrLatest });
      return;
    }
    const recorder = session.recorder;
    session.recorder = null;
    if (utt !== null) session.asrLatest = utt;
    if (!recorder || recorder.bytes === 0) {
      session.sendJson({
        t: 'error',
        code: 'asr_failed',
        msg: '没收到录音数据',
        ...(utt === null ? {} : { utt }),
      });
      return;
    }
    let wav;
    let durationMs;
    let bytes;
    try {
      bytes = recorder.bytes;
      ({ wav, durationMs } = recorder.commit());
    } catch (error) {
      session.sendJson({
        t: 'error',
        code: 'asr_failed',
        msg: '录音为空',
        ...(utt === null ? {} : { utt }),
      });
      log.warn('asr_commit 时没有可用录音', { session: session.id });
      return;
    }
    const expectedMs = Number(msg.dur_ms);
    log.info('开始识别', {
      session: session.id,
      utt: utt ?? '—',
      bytes,
      durationMs,
      durMsFromDevice: Number.isFinite(expectedMs) ? expectedMs : null,
    });
    try {
      const text = await dsh.hear(wav);
      if (session.ws.readyState !== WebSocket.OPEN) return;
      if (utt !== null && session.asrLatest !== utt) {
        log.info('识别结果已过期（期间又提交了新录音），丢弃', {
          session: session.id,
          utt,
          latest: session.asrLatest,
        });
        return;
      }
      /* provider 对纯静音/噪声会回空串：这不是"识别成功"，别让设备弹一个空气泡
       * 和确认条（否则用户看到的就是"上一条还挂着"或空内容）。 */
      if (text.trim() === '') {
        session.sendJson({
          t: 'error',
          code: 'asr_failed',
          msg: '没听清，再说一次',
          ...(utt === null ? {} : { utt }),
        });
        log.info('识别结果为空（静音/噪声）', { session: session.id, utt: utt ?? '—' });
        return;
      }
      session.sendJson({ t: 'asr_text', text, final: true, ...(utt === null ? {} : { utt }) });
      log.info('识别完成', { session: session.id, utt: utt ?? '—', chars: Array.from(text).length });
    } catch (error) {
      if (utt !== null && session.asrLatest !== utt) {
        log.warn('旧录音识别失败且已过期，丢弃', { session: session.id, utt, latest: session.asrLatest });
        return;
      }
      log.warn('语音识别失败', { session: session.id, error: error instanceof Error ? error.message : String(error) });
      session.sendJson({
        t: 'error',
        code: 'asr_failed',
        msg: audio.summarizeError(error),
        ...(utt === null ? {} : { utt }),
      });
    }
  }

  /**
   * 把桌面表情包转成 kind=0x04 静帧图片并下发给设备。
   *
   * 为什么是"发完文字再发图"而不是把图塞进 say：设备的 say 是纯文本气泡，
   * 图片走单独的二进制消息 + 全屏浮层（点一下就收起）。聊天/碎碎念的回复里
   * 带 image 字段时才调用；失败只记日志（设备仍显示内置演示图或上一条）。
   *
   * @param {object} session - WS 会话（有 sendBinary/sendJson）
   * @param {string} name - 表情包名
   * @param {string} [why='配图'] - 日志用来源标记
   */
  async function sendPicture(session, name, why = '配图') {
    if (typeof name !== 'string' || name === '') return false;
    const jpeg = await getMemeJpeg(name, { baseUrl: dsh.baseUrl, ffmpeg: config.ffmpeg, log });
    if (jpeg === null) {
      try {
        session.sendJson({ t: 'toast', text: `配图不可用：${clip(name, 24)}`, level: 'warn' });
      } catch {
        /* 连接已关：提示发不出去就别再往上抛，调用方只关心 false */
      }
      return false;
    }
    const buf = buildImageMessage(jpeg);
    if (!session.sendBinary(buf)) {
      log.warn('配图下发失败（连接不可写/缓冲满）', { session: session.id, name });
      return false;
    }
    log.info('下发配图', {
      session: session.id,
      name,
      why,
      jpegBytes: jpeg.length,
      messageBytes: IMAGE_HEADER_BYTES + jpeg.length,
    });
    return true;
  }

  /** 处理 chat：转发给 dsh-pet /chat；回复写进 say 叶子后由状态推回（不在桥上重复发）。 */
  async function handleChat(session, msg) {
    const text = typeof msg.text === 'string' ? msg.text.trim() : '';
    if (text === '') {
      session.fail('bad_request', 'chat.text 为空');
      return;
    }
    if (!session.allow('chat')) {
      session.fail('rate_limited', '说话太快了，歇一下');
      return;
    }
    session.sendJson({ t: 'toast', text: '已发给 DSH…', level: 'info' });
    try {
      const reply = await dsh.chat(text);
      log.info('对话完成', {
        session: session.id,
        chars: Array.from(text).length,
        replyChars: Array.from(reply.text).length,
        hasImage: typeof reply.image === 'string' && reply.image !== '',
      });
      // 回复已由 dsh-pet 写进 pets.<id>.say，下一次 /state 长轮询会把它推给所有设备；
      // 配图（如果有）单独走二进制 kind=0x04，不阻塞文字气泡。
      if (typeof reply.image === 'string' && reply.image !== '') {
        // 配图失败不影响文字回复：只记日志（sendPicture 内部已吞掉转换/下载错误）
        void sendPicture(session, reply.image, 'chat').catch((error) => {
          log.warn('聊天配图下发异常', { error: error instanceof Error ? error.message : String(error) });
        });
      }
    } catch (error) {
      const mapped = mapDshError(error);
      session.fail(mapped.code, mapped.msg);
      log.warn('对话失败', { session: session.id, code: mapped.code, error: mapped.detail });
    }
  }

  /**
   * 把一轮派活结论落进历史（写盘失败绝不影响派活结论）。
   *
   * @param {object} result - `dispatcher.run()` 的返回值。
   * @param {{task: string, startedAt: string, finishedAt: string}} meta
   */
  function recordDispatchResult(result, meta) {
    if (!history) return;
    try {
      const rawText = typeof result.text === 'string' ? result.text : '';
      const fallback = result.ok ? '做完了' : '执行失败';
      history.append({
        startedAt: meta.startedAt,
        finishedAt: meta.finishedAt,
        task: meta.task,
        ok: result.ok === true,
        code:
          typeof result.code === 'string' && result.code !== ''
            ? result.code
            : result.ok
              ? 'completed'
              : 'unknown',
        durationMs: result.durationMs,
        toolCalls: result.toolCalls,
        // 用了哪些工具（短标签，去重、≤4 个）：面板/以后的历史 UI 用；设备只从 task.done.tools 看
        tools: Array.isArray(result.tools) ? result.tools : [],
        textChars: Array.from(rawText).length,
        // 面板看全文：这里刻意**不截断**
        resultText: rawText,
        summary: summarizeTaskText(rawText || fallback, TASK_RESULT_SUMMARY_MAX_CP),
      });
    } catch (error) {
      log.warn('派活记录写入失败（已忽略，不影响派活结论）', {
        error: error instanceof Error ? error.message : String(error),
      });
    }
  }

  /**
   * 发 task 的最终结论（done/error）。
   *
   * `text` 用 `summarizeTaskText` 压成 320×240 小屏可读的摘要（不再是半句硬截断）；
   * 另带扩展字段（设备端会忽略，面板/日志/排障用）：
   * `fullChars` 原始字数、`durationMs` 耗时、`steps` 工具步数、`tools` 用过的工具短标签。
   * **`text` 摘要本身不因 tools 变长**：工具清单是给面板/以后的功能用的，不占设备气泡。
   *
   * @param {object} session
   * @param {object} result
   * @param {string} fallbackText - result.text 为空时的兜底文案。
   * @returns {string} 发出去的摘要（TTS 复用同一段文字）。
   */
  function sendTaskOutcome(session, result, fallbackText) {
    const rawText = typeof result.text === 'string' && result.text !== '' ? result.text : fallbackText;
    const summary = summarizeTaskText(rawText, TASK_RESULT_SUMMARY_MAX_CP);
    session.sendJson({
      t: 'task',
      phase: result.ok ? 'done' : 'error',
      text: summary,
      fullChars: Array.from(String(result.text ?? '')).length,
      durationMs: Number.isFinite(result.durationMs) ? Math.round(result.durationMs) : 0,
      steps: Number.isInteger(result.toolCalls) ? result.toolCalls : 0,
      // 用了哪些工具（短标签，去重、按首次出现顺序、最多 4 个；没调用过就 []）
      tools: Array.isArray(result.tools) ? result.tools : [],
    });
    return summary;
  }

  /**
   * 派活结束后把摘要念一遍（设备在别处，光看文字不够）。
   *
   * 刻意复用自动朗读那套：`audio.speakToPcm()` + `streamPcm()` + `session.ttsFailures` 计数
   * （连续 3 次失败置 `ttsDisabled`），**不另写一套重试/去重**。
   *
   * 顺序保证：调用方已经先 `sendJson(task{done|error})`，这里只 `void` 异步起语音 ——
   * 语音慢、失败都绝不改变 task 消息顺序，也绝不把派活判成失败。
   *
   * @param {object} session
   * @param {string} text - summarizeTaskText 的摘要。
   */
  function speakTaskSummary(session, text) {
    if (!audio.enabled || config.audio.autoSpeak !== true) return;
    if (session.ttsDisabled) return;
    queueSpeech(session, typeof text === 'string' ? text.trim() : '', 'dispatch');
  }

  /** 处理 dispatch：确认闸 → 子进程 → task{phase}。 */
  async function handleDispatch(session, msg) {
    const task = typeof msg.task === 'string' ? msg.task.trim() : '';
    if (msg.confirm !== true) {
      // protocol.md §4：未确认"只回一个 task{phase:'need_confirm'}"
      session.sendJson({ t: 'task', phase: 'need_confirm', text: clip(task || '请确认后派活', 60) });
      return;
    }
    if (!session.allow('dispatch')) {
      session.fail('rate_limited', '派活太频繁');
      return;
    }
    if (dispatcher.isRunning()) {
      session.sendJson({ t: 'task', phase: 'error', text: '已有任务在跑' });
      session.fail('dsh_busy', '已有任务在跑');
      return;
    }
    if (task === '') {
      session.sendJson({ t: 'task', phase: 'error', text: '任务为空' });
      return;
    }
    // 先把 started 推下去：设备立刻看到"已开始"，不用等子进程第一行输出
    session.sendJson({ t: 'task', phase: 'started', text: clip(task, 80) });
    const startedAt = new Date().toISOString();
    const result = await dispatcher.run({
      task,
      confirm: true,
      onProgress: (progress) => {
        if (progress.phase === 'working') {
          // text 已由 dispatch.mjs 按「距上次发送 ≥ 2s 或粗粒度阶段变化（工具名变了）」节流：
          // 刚启动「干活中…」；运行中「干活中… 12s」；有工具调用「干活中… 12s·读文件」
          // （工具名不可知时才退回「干活中… 12s·3步」）。
          session.sendJson({ t: 'task', phase: 'working', text: progress.text ?? '干活中…' });
        }
      },
    });
    const finishedAt = new Date().toISOString();
    // 先落历史（含失败/dry-run），面板才有完整记录；再发设备结论。
    recordDispatchResult(result, { task, startedAt, finishedAt });
    if (result.code === 'dsh_busy') session.fail('dsh_busy', result.text);
    if (result.code === 'dry_run') {
      // 安全默认：不真的执行，把"为什么没执行"如实告诉用户（不当成成功）。
      // 不念 TTS：dry-run 没真的干活，念一句"演练模式"只会打扰。
      session.fail('dry_run', 'dry-run：未真正执行（安全默认）');
      session.sendJson({ t: 'task', phase: 'error', text: 'dry-run：未真正执行' });
      log.warn('设备请求派活，但 bridge 处于 dry-run', { session: session.id });
      return;
    }
    const summary = sendTaskOutcome(session, result, result.ok ? '做完了' : '执行失败');
    // task{done|error} 已经同步入队（sendJson），这里再异步起语音：设备先看到结论，再听到声音。
    speakTaskSummary(session, summary);
    if (!result.ok && result.code === 'dispatch_failed') session.fail('dispatch_failed', '任务执行失败');
  }

  /**
   * 处理菜单命令（protocol.md §4 的 `cmd`）。
   *
   * `op` 与 dsh-pet 路由的映射见 README「cmd op 映射」；不认识的 op 回 `bad_request`（不静默）。
   */
  async function handleCmd(session, msg) {
    const op = typeof msg.op === 'string' ? msg.op : '';
    const args = msg.args && typeof msg.args === 'object' ? msg.args : {};
    if (!session.allow('cmd')) {
      session.fail('rate_limited', '操作太频繁');
      return;
    }
    try {
      switch (op) {
        case 'anim': {
          const name = typeof args.name === 'string' ? args.name.trim() : '';
          if (name === '') throw new BadCmd('anim 需要 args.name');
          const facing = args.facing === 'left' || args.facing === 'right' ? args.facing : undefined;
          await dsh.playAnim({ name, ...(facing === undefined ? {} : { facing }) });
          break;
        }
        case 'sleep':
          await dsh.sleep();
          break;
        case 'wake':
          await dsh.wake();
          break;
        case 'work-status': {
          if (args.clear === true) {
            await dsh.clearWorkStatus();
          } else {
            const state = typeof args.state === 'string' ? args.state : '';
            if (!['thinking', 'working', 'result', 'waiting', 'success', 'error'].includes(state)) {
              throw new BadCmd('work-status 需要 args.state（六档之一）或 args.clear=true');
            }
            const task = typeof args.task === 'string' ? clip(args.task, 40) : undefined;
            await dsh.setWorkStatus({ state, ...(task === undefined ? {} : { task }) });
          }
          break;
        }
        case 'whisper': {
          const image = typeof args.image === 'string' ? args.image : undefined;
          const reply = await dsh.whisper(image === undefined ? {} : { image });
          log.info('碎碎念完成', {
            session: session.id,
            replyChars: Array.from(reply.text).length,
            hasImage: typeof reply.image === 'string' && reply.image !== '',
          });
          // 桌面版把配图渲染在气泡里；设备版把同一张图全屏浮层展示（kind=0x04）
          if (typeof reply.image === 'string' && reply.image !== '') {
            await sendPicture(session, reply.image, 'whisper');
          }
          break;
        }
        case 'image': {
          /* 设备「图片」菜单：先本地展示内置演示图，再到这里要一张桌面表情包。
           * args.name 可指定（调试/自动化用），缺省随机 —— 与桌面版「配图」菜单同池。 */
          const wanted = typeof args.name === 'string' && args.name.trim() !== '' ? args.name.trim() : null;
          const name = wanted ?? pickMemeName(getConfig);
          if (name === null) throw new BadCmd('配置里没有可用表情包（memes 为空）');
          const ok = await sendPicture(session, name, 'menu');
          if (!ok) throw new BadCmd(`配图下发失败：${clip(name, 24)}`);
          break;
        }
        case 'balance':
          await dsh.refreshBalance();
          session.sendJson({ t: 'toast', text: '已让电脑端刷新余额', level: 'info' });
          break;
        case 'weather': {
          const env = await dsh.queryEnvironment({ fresh: true });
          const weather = env.weather ?? {};
          const summary = [
            env.city ?? '',
            typeof weather.summary === 'string' ? weather.summary : '',
            Number.isFinite(weather.temperatureC) ? `${weather.temperatureC}℃` : '',
          ]
            .filter((s) => s !== '')
            .join(' ');
          session.sendJson({ t: 'toast', text: clip(summary || '天气已更新', 60), level: 'info' });
          break;
        }
        case 'todo': {
          const action = typeof args.action === 'string' ? args.action : 'list';
          if (action === 'list') {
            const todos = await dsh.listTodos();
            const open = todos.filter((t) => t && t.done !== true).length;
            session.sendJson({ t: 'toast', text: `待办 ${todos.length} 项（未完成 ${open}）`, level: 'info' });
          } else if (action === 'add') {
            const text = typeof args.text === 'string' ? args.text.trim() : '';
            if (text === '') throw new BadCmd('todo add 需要 args.text');
            const todo = await dsh.addTodo(text);
            session.sendJson({ t: 'toast', text: `已记下：${clip(text, 30)}`, level: 'info' });
            log.info('新增待办', { session: session.id, id: todo?.id ?? null });
          } else if (action === 'done' && typeof args.id === 'string') {
            await dsh.patchTodo(args.id, { done: true });
            session.sendJson({ t: 'toast', text: '已勾掉一条待办', level: 'info' });
          } else if (action === 'remove' && typeof args.id === 'string') {
            await dsh.removeTodo(args.id);
            session.sendJson({ t: 'toast', text: '已删除一条待办', level: 'info' });
          } else {
            throw new BadCmd(`不支持的 todo action：${action}`);
          }
          break;
        }
        case 'display': {
          const display = typeof args.display === 'string' ? args.display : '';
          if (!['web', 'desktop', 'both', 'none'].includes(display)) {
            throw new BadCmd('display 需要 args.display（web/desktop/both/none）');
          }
          await dsh.setPetDisplay({ display });
          log.info('已改宠物显示位置（写配置）', { session: session.id, display });
          break;
        }
        case 'pet': {
          // 「摸摸头」：dsh-pet 没有点击路由，点击回应是渲染端本地行为。
          // 折中做法：从配置的 animations.clicks 里随机点播一个"点击回应"动画，让 PC 端同步反应。
          const cfg = getConfig();
          const clicks = cfg?.main?.animations?.clicks;
          const pool = Array.isArray(clicks) ? clicks.filter((n) => typeof n === 'string' && n !== '') : [];
          if (pool.length === 0) throw new BadCmd('配置里没有点击回应动画（animations.clicks）');
          const name = pool[Math.floor(Math.random() * pool.length)];
          await dsh.playAnim({ name });
          log.info('摸摸头 → 点播点击回应', { session: session.id, name });
          break;
        }
        case 'home': {
          // 「回家」：dsh-pet 的 home 是渲染端本地行为（清会话位置、回配置角落），没有 HTTP 路由。
          // 折中做法：按配置 position.corner 折算成归一化坐标，用 /position 让宠物走回角落。
          const corner = cfgCorner(getConfig, dsh.petId);
          await dsh.position(cornerToPosition(corner));
          break;
        }
        default:
          throw new BadCmd(`未知 cmd op：${op}`);
      }
    } catch (error) {
      if (error instanceof BadCmd) {
        session.fail('bad_request', error.message);
        return;
      }
      const mapped = mapDshError(error);
      session.fail(mapped.code, mapped.msg);
      log.warn('菜单动作失败', { session: session.id, op, code: mapped.code, error: mapped.detail });
    }
  }

  /** 处理设备日志上报：落 bridge 日志（WARN 级，带设备侧来源）。 */
  function handleDeviceLog(session, msg) {
    const level = ['debug', 'info', 'warn', 'error'].includes(msg.level) ? msg.level : 'warn';
    const text = clip(msg.msg, 500);
    log[level === 'error' ? 'error' : level === 'debug' ? 'debug' : 'warn']('设备日志', {
      session: session.id,
      deviceLevel: level,
      msg: text,
    });
  }

  /** 二进制消息分发：按 kind 首字节。 */
  function handleBinary(session, data) {
    if (!Buffer.isBuffer(data) || data.length === 0) return;
    const kind = data.readUInt8(0);
    if (kind === 0x03) {
      handleAudioChunk(session, data);
      return;
    }
    log.debug('忽略未知二进制 kind', { session: session.id, kind });
  }

  /** 文本消息分发（含未握手的前置校验）。 */
  async function handleText(session, raw) {
    let msg;
    try {
      msg = JSON.parse(raw);
    } catch {
      session.fail('bad_json', '消息不是合法 JSON');
      return;
    }
    if (!msg || typeof msg !== 'object' || Array.isArray(msg)) {
      session.fail('bad_json', '消息必须是 JSON 对象');
      return;
    }
    const t = typeof msg.t === 'string' ? msg.t : '';
    /* 诊断：把"设备到底发来了什么"打出来。心跳超时排查时，这行与设备端
     * `net: ping：已发` 必须一一对应；对不上就说明帧没到 bridge 或 ws 没派发。 */
    if (t !== '' && t !== 'ack') {
      log.info('收到设备消息', { session: session.id, t, bytes: Buffer.byteLength(raw) });
    }
    if (!t) {
      session.fail('bad_json', '消息缺少 t 字段');
      return;
    }

    if (!session.helloDone) {
      if (t === 'hello') {
        handleHello(session, msg);
      } else {
        session.fail('hello_required', '连接后 2 秒内必须先发 hello');
        session.close(CLOSE_HELLO_TIMEOUT, 'hello required');
      }
      return;
    }

    switch (t) {
      case 'hello':
        handleHello(session, msg);
        break;
      case 'ping':
        handlePing(session, msg);
        break;
      case 'chat':
        void handleChat(session, msg);
        break;
      case 'dispatch':
        void handleDispatch(session, msg);
        break;
      case 'cmd':
        void handleCmd(session, msg);
        break;
      case 'frame_ack':
        handleFrameAck(session, msg);
        break;
      case 'audio_ack':
        handleAudioAck(session, msg);
        break;
      case 'asr_commit':
        void handleAsrCommit(session, msg);
        break;
      case 'asr_begin':
        handleAsrBegin(session, msg);
        break;
      case 'asr_cancel':
        handleAsrCancel(session, msg);
        break;
      case 'log':
        handleDeviceLog(session, msg);
        break;
      default:
        // protocol.md §3：未知 t 必须忽略，不得报错断开（前向兼容）
        log.debug('忽略未知 t', { session: session.id, t });
        break;
    }
  }

  // ─────────────────────────────── 下行推流 ───────────────────────────────

  /**
   * 给一个会话对齐动画：本地优先 → 推流 → 缺失提示。
   *
   * @param {object} session - 设备会话。
   * @param {string|null} name - 动画名。
   * @param {object} [o]
   * @param {boolean} [o.force] - 同名也重推（hello 冷启动用）。
   */
  /**
   * 动画优先级：点击回应是渲染端本地行为（PC 上点一下会连发几个），对设备来说是
   * "环境动画"—— 不该打断设备上正在播的一次性动作；工作/睡觉等状态动画则是
   * "语义动画"，允许立刻切。
   */
  function animPriority(name) {
    const clicks = getConfig()?.main?.animations?.clicks;
    return Array.isArray(clicks) && clicks.includes(name) ? 'ambient' : 'state';
  }

  function applyAnim(session, name, o = {}) {
    if (!session.helloDone) return;
    if (name === session.lastAnimName && o.force !== true) return;
    session.lastAnimName = name;
    session.pump?.stop();
    session.pump = null;
    if (!name) return;

    // 1) 设备声明本地已有：只发一条 anim，不发像素（protocol.md §6.4）
    if (session.caps.has(`anim:${name}`)) {
      const manifest = frames.getManifest(name);
      session.sendJson({
        t: 'anim',
        name,
        fps: manifest?.fps ?? session.maxFps(),
        loop: isLoopAnimation(name),
        source: 'local',
        priority: animPriority(name),
      });
      log.info('动画走本地', { session: session.id, name });
      return;
    }

    // 2) PC 上有烘焙产物：推流
    if (frames.has(name)) {
      const manifest = frames.getManifest(name);
      session.sendJson({
        t: 'anim',
        name,
        fps: Math.min(manifest?.fps ?? session.maxFps(), session.maxFps()),
        loop: isLoopAnimation(name),
        source: 'stream',
        priority: animPriority(name),
      });
      const pump = frames.createPump({
        name,
        maxFps: session.maxFps(),
        loop: isLoopAnimation(name),
        onFrame: (message) => session.sendBinary(message),
        onEnd: () => {
          session.pump = null;
          // 播完停在最后一帧即可；下一拍状态变化会推新动画
        },
        onError: (error) => {
          session.pump = null;
          session.fail('frame_error', `读帧失败：${clip(error.message, 60)}`);
        },
      });
      if (pump) {
        session.pump = pump;
        pump.start();
      }
      return;
    }

    // 3) 既不在设备也不在 PC：明确告诉用户，别让设备黑着等
    if (!session.warnedMissing.has(name)) {
      session.warnedMissing.add(name);
      session.sendJson({ t: 'toast', text: `缺少动画：${clip(name, 24)}`, level: 'warn' });
      log.warn('动画缺失（本地与烘焙产物都没有）', { session: session.id, name, assetsDir: config.assetsDir });
    }
  }

  /** 处理 audio_ack：推进播放窗口。 */
  function handleAudioAck(session, msg) {
    const playback = session.playback;
    if (!playback) return;
    const seq = Number(msg.seq);
    if (!Number.isInteger(seq)) return;
    playback.ack(seq);
  }

  /**
   * 把一段 PCM 推给设备（滑动窗口 + audio_ack；不排队，上一段没播完就丢新的）。
   *
   * @param {object} session - 设备会话。
   * @param {Buffer} pcm - 16k mono PCM16。
   * @returns {Promise<'ok'|'timeout'|'closed'|'busy'|'dropped'>} 播完结局。
   */
  function streamPcm(session, pcm) {
    if (session.playback) return Promise.resolve('busy');
    const chunks = splitPcmChunks(pcm);
    if (chunks.length === 0) return Promise.resolve('dropped');
    const baseSeq = ++session.audioSeq;
    return new Promise((resolve) => {
      const state = {
        baseSeq,
        chunks,
        acked: 0,
        sent: 0,
        done: false,
        timer: null,
        finish(reason) {
          if (state.done) return;
          state.done = true;
          if (state.timer) clearTimeout(state.timer);
          if (session.playback === state) session.playback = null;
          resolve(reason);
        },
        ack(seq) {
          const index = seq - baseSeq;
          if (index < 0 || index >= chunks.length) return;
          state.acked = Math.max(state.acked, index + 1);
          log.debug('TTS 收 ack', { session: session.id, seq, index, acked: state.acked, sent: state.sent });
          resetTimer();
          if (state.acked >= chunks.length) {
            state.finish('ok');
            return;
          }
          pump();
        },
      };
      function resetTimer() {
        if (state.timer) clearTimeout(state.timer);
        state.timer = setTimeout(() => state.finish('timeout'), AUDIO_ACK_TIMEOUT_MS);
        state.timer.unref?.();
      }
      function pump() {
        while (!state.done && state.sent < chunks.length && state.sent - state.acked < AUDIO_WINDOW) {
          const seq = baseSeq + state.sent;
          const message = buildPcmChunk({ seq, pcm: chunks[state.sent] });
          const accepted = session.sendBinary(message);
          if (!accepted) {
            state.finish('dropped');
            return;
          }
          state.sent += 1;
          log.debug('TTS 发片', { session: session.id, seq, sent: state.sent, acked: state.acked });
        }
        resetTimer();
        if (state.acked >= chunks.length) state.finish('ok');
      }
      session.playback = state;
      pump();
    });
  }

  /**
   * 把一段文本排进会话的朗读队列。
   *
   * **为什么不是"合成完立刻播"**：TTS 合成要 1.5~2 s（上游 + ffmpeg），而一句话只播
   * 2~4 s。旧实现每收到一句都从合成开始等，前一句播完到下一句开口之间就有 1~2 s
   * 空档 —— 连续几句听起来就是"断断续续"。现在合成**立即开始、与当前播放并行**，
   * 播完上一段时下一段的 PCM 已经在队列里，切段基本无缝。
   *
   * 队列只留最新 2 段：语音比状态慢太多时，更早的台词已经过期，念出来反而更乱。
   *
   * @param {object} session
   * @param {string} text - 要念的文本。
   * @param {string} source - 'say'（状态气泡）| 'dispatch'（派活结果），只用于日志。
   */
  function queueSpeech(session, text, source) {
    if (!audio.enabled || config.audio.autoSpeak !== true) return;
    if (session.ttsDisabled) return;
    const say = typeof text === 'string' ? text.trim() : '';
    if (say === '') return;
    /* 设备正在录音：这句朗读跳过（气泡文字照常显示），别在用户说话时开喇叭。 */
    if (session.recorder) {
      log.info('设备录音中，跳过朗读', { session: session.id, source });
      return;
    }
    const epoch = session.speechEpoch;
    void (async () => {
      try {
        const { pcm, durationMs } = await audio.speakToPcm(say);
        if (session.ttsDisabled || session.ws.readyState !== WebSocket.OPEN) return;
        /* 合成期间设备开始录音/换了新一句：旧台词已经过期，不再入队。 */
        if (epoch !== session.speechEpoch || session.recorder) return;
        session.speechQueue.push({ pcm, durationMs, source });
        while (session.speechQueue.length > 2) {
          const dropped = session.speechQueue.shift();
          log.info('朗读排队丢弃旧段', { session: session.id, durationMs: dropped.durationMs, source: dropped.source });
        }
        pumpSpeech(session);
      } catch (error) {
        session.ttsFailures += 1;
        log.warn('朗读失败', {
          session: session.id,
          failures: session.ttsFailures,
          error: error instanceof Error ? error.message : String(error),
          source,
        });
        if (session.ttsFailures === 1) session.fail('tts_failed', audio.summarizeError(error));
        if (session.ttsFailures >= 3) {
          session.ttsDisabled = true;
          log.warn('本会话关闭自动朗读（连续失败 3 次）', { session: session.id });
        }
      }
    })();
  }

  /** 队列泵：同一时刻只播一段，播完立刻接下一段（不重新合成）。 */
  function pumpSpeech(session) {
    if (session.speechRunning || session.speechQueue.length === 0) return;
    if (session.recorder) {
      session.speechQueue.length = 0;
      return;
    }
    const item = session.speechQueue.shift();
    session.speechRunning = true;
    void (async () => {
      try {
        const outcome = await streamPcm(session, item.pcm);
        log.info('朗读完成', {
          session: session.id,
          durationMs: item.durationMs,
          outcome,
          source: item.source,
          queued: session.speechQueue.length,
        });
        if (outcome === 'ok') session.ttsFailures = 0;
      } finally {
        session.speechRunning = false;
        pumpSpeech(session);
      }
    })();
  }

  /**
   * 状态变化时按会话触发自动朗读（`audio.autoSpeak`），失败不刷屏。
   *
   * @param {object} projection - 最新投影。
   */
  function pushSayAudio(projection) {
    if (!audio.enabled || config.audio.autoSpeak !== true) return;
    const { sayText, sayCounter } = projection.meta;
    if (!sayText) return;
    for (const session of sessions) {
      if (!session.helloDone || session.ttsDisabled) continue;
      if (sayCounter <= session.lastSayCounter) continue;
      session.lastSayCounter = sayCounter;
      queueSpeech(session, sayText, 'say');
    }
  }

  /**
   * 推送一份新投影：state + 动画 + 朗读触发。
   *
   * @param {{state: object, meta: object}} projection
   */
  function pushProjection(projection) {
    for (const session of sessions) {
      if (!session.helloDone) continue;
      session.sendJson({ t: 'state', state: projection.state });
      applyAnim(session, projection.meta.animName);
    }
    pushSayAudio(projection);
  }

  /** 广播一条 toast（如 DSH 连接状态变化）。 */
  function broadcastToast(text, level = 'warn') {
    for (const session of sessions) {
      if (session.helloDone) session.sendJson({ t: 'toast', text, level });
    }
  }

  /** 广播协议级错误。 */
  function broadcastError(code, msg) {
    for (const session of sessions) {
      if (session.helloDone) session.fail(code, msg);
    }
  }

  // ─────────────────────────────── 服务生命周期 ───────────────────────────────

  /** 升级前鉴权：不合格直接写 401 并断开，不进入 WS。 */
  function handleUpgrade(req, socket, head) {
    let url;
    try {
      url = new URL(req.url ?? '/', 'http://bridge.invalid');
    } catch {
      writeUnauthorized(socket);
      return;
    }
    const supplied = url.searchParams.get('t');
    if (!tokenMatches(config.token, supplied ?? '')) {
      failedAuthCount += 1;
      if (failedAuthCount === 1 || failedAuthCount % 20 === 0) {
        log.warn('拒绝未鉴权的 WebSocket 升级', {
          count: failedAuthCount,
          remote: req.socket.remoteAddress ?? '',
          // 只记"有没有带 token"，不记 token 本身（日志泄露等于凭据泄露）
          hadToken: supplied !== null,
        });
      }
      writeUnauthorized(socket);
      return;
    }
    if (shuttingDown) {
      writeHttpStatus(socket, 503, 'Service Unavailable');
      return;
    }
    wss.handleUpgrade(req, socket, head, (ws) => {
      wss.emit('connection', ws, req);
    });
  }

  /** 回 401（无版本信息、无 Server 指纹），然后断开。 */
  function writeUnauthorized(socket) {
    writeHttpStatus(socket, 401, 'Unauthorized');
  }

  /** 写一个最小 HTTP 响应并断开（upgrade 前用，避开 HTTP parser 的默认页）。 */
  function writeHttpStatus(socket, status, phrase) {
    try {
      socket.write(
        `HTTP/1.1 ${status} ${phrase}\r\n` +
          'Connection: close\r\n' +
          'Content-Length: 0\r\n' +
          'Content-Type: text/plain\r\n' +
          '\r\n',
      );
    } catch {
      /* ignore */
    }
    socket.destroy();
  }

  /** 定时巡检：hello 超时 / 心跳超时。 */
  function heartbeatTick() {
    const now = Date.now();
    for (const session of sessions) {
      if (!session.helloDone) {
        if (now - session.connectedAt > HELLO_TIMEOUT_MS) {
          session.fail('hello_timeout', '连接后 2 秒内没有 hello');
          session.close(CLOSE_HELLO_TIMEOUT, 'hello timeout');
        }
        continue;
      }
      if (now - session.lastRecvAt > DEAD_AFTER_MS) {
        log.warn('设备心跳超时，断开', { session: session.id, silentMs: now - session.lastRecvAt });
        try {
          session.ws.terminate();
        } catch {
          /* ignore */
        }
        disposeSession(session);
        continue;
      }
      /* 已连接期间周期校时：设备把墙钟基准放 RTC 内存，收到后立刻重定基准。 */
      if (now - session.lastTimeSyncAt >= TIME_SYNC_INTERVAL_MS) {
        session.lastTimeSyncAt = now;
        session.sendJson({ t: 'time', time: now });
        log.info('周期校时已下发', { session: session.id, time: now });
      }
    }
  }

  // ───────────────────── 派活面板（普通 HTTP，token 鉴权） ─────────────────────

  /**
   * 面板顶部要显示的 bridge 状态快照（也是 `/panel.json` 的 `bridge` 字段）。
   *
   * @returns {object}
   */
  function buildPanelBridgeStatus() {
    let state = {};
    try {
      state = getProjection()?.state ?? {};
    } catch {
      state = {};
    }
    const net = state.net && typeof state.net === 'object' ? state.net : {};
    const pet = state.pet && typeof state.pet === 'object' ? state.pet : {};
    const dispatchConfig = config.dispatch && typeof config.dispatch === 'object' ? config.dispatch : {};
    return {
      version: SRV_VERSION,
      dshOk: net.ok === true,
      rttMs: Number.isFinite(net.rtt) ? net.rtt : null,
      devices: sessions.size,
      pet: typeof pet.name === 'string' ? pet.name : '',
      say: typeof pet.say === 'string' && pet.say !== '' ? pet.say : null,
      dispatch: {
        running: typeof dispatcher.isRunning === 'function' ? dispatcher.isRunning() === true : false,
        dryRun: dispatchConfig.dryRun !== false,
        permissionMode: typeof dispatchConfig.permissionMode === 'string' ? dispatchConfig.permissionMode : '',
      },
      listen:
        listenAddr && typeof listenAddr === 'object'
          ? { address: listenAddr.address, port: listenAddr.port }
          : null,
    };
  }

  /** 写一个普通 HTTP 纯文本响应（与 upgrade 前直接写 socket 的路径分开）。 */
  function writePlainHttp(res, status, body = '') {
    try {
      res.writeHead(status, {
        'content-type': 'text/plain; charset=utf-8',
        'content-length': Buffer.byteLength(body),
      });
      res.end(body);
    } catch {
      /* 连接已断 */
    }
  }

  /** 写一个 JSON 响应（面板数据，永不被缓存）。 */
  function writeJsonHttp(res, status, payload) {
    const body = JSON.stringify(payload);
    try {
      res.writeHead(status, {
        'content-type': 'application/json; charset=utf-8',
        'cache-control': 'no-store',
        'content-length': Buffer.byteLength(body),
      });
      res.end(body);
    } catch {
      /* 连接已断 */
    }
  }

  /**
   * 普通 HTTP GET 路由（与 WebSocket upgrade 完全分流）。
   *
   * - `GET /panel?t=<token>` → 自包含 HTML 面板（内联 CSS/JS，不引外网资源）；
   * - `GET /panel.json?t=<token>` → `{ok, now, rev, bridge, dispatches}`；
   * - token 不对 → **401 纯文本**（复用 `tokenMatches`，与 WS 同一套恒定时间比较）；
   * - 其余路径 → 404（绝不把 DSH 的无鉴权路由转发出去）；不做 POST。
   */
  function handleHttpRequest(req, res) {
    let url;
    try {
      url = new URL(req.url ?? '/', 'http://bridge.invalid');
    } catch {
      writePlainHttp(res, 400, 'Bad Request');
      return;
    }
    const pathname = url.pathname;
    const method = String(req.method ?? 'GET').toUpperCase();
    const isPanel = pathname === '/panel' || pathname === '/panel/' || pathname === '/panel.json';
    if (!isPanel) {
      // 只记 pathname：req.url 的 query 里可能带 token，日志不能泄露凭据
      log.debug('拒绝普通 HTTP 请求', { method, path: pathname });
      writeJsonHttp(res, 404, { ok: false, reason: 'not-found' });
      return;
    }
    if (method !== 'GET') {
      // 面板是只读的：不做 POST/PUT/DELETE
      writePlainHttp(res, 405, 'Method Not Allowed');
      return;
    }
    const supplied = url.searchParams.get('t');
    if (!tokenMatches(config.token, supplied ?? '')) {
      failedPanelAuthCount += 1;
      if (failedPanelAuthCount === 1 || failedPanelAuthCount % 20 === 0) {
        log.warn('拒绝未鉴权的面板请求', {
          count: failedPanelAuthCount,
          remote: req.socket.remoteAddress ?? '',
          hadToken: supplied !== null,
          path: pathname, // 同样不记 query
        });
      }
      writePlainHttp(res, 401, 'Unauthorized');
      return;
    }

    const now = new Date().toISOString();
    const dispatches = history ? history.list() : [];
    const bridge = buildPanelBridgeStatus();
    if (pathname === '/panel.json') {
      writeJsonHttp(res, 200, {
        ok: true,
        now,
        rev: history ? history.revision() : 0,
        bridge,
        dispatches,
      });
      return;
    }
    const html = renderPanelHtml({ token: String(supplied ?? ''), dispatches, bridge, now });
    try {
      res.writeHead(200, {
        'content-type': 'text/html; charset=utf-8',
        'cache-control': 'no-store',
        'x-content-type-options': 'nosniff',
        'content-length': Buffer.byteLength(html),
      });
      res.end(html);
    } catch {
      /* 连接已断 */
    }
  }

  const server = {
    /**
     * 启动服务（只绑配置里那一块网卡的 IPv4）。
     *
     * @returns {Promise<{address: string, port: number, url: string}>}
     */
    async start() {
      httpServer = createServer((req, res) => {
        // HTTP 表面：404（其余路径）+ /panel 与 /panel.json 两个 **token 保护** 的只读路由。
        // WebSocket upgrade 走 httpServer 的 'upgrade' 事件，这里绝不碰。
        try {
          handleHttpRequest(req, res);
        } catch (error) {
          log.warn('处理普通 HTTP 请求抛错', {
            error: error instanceof Error ? error.message : String(error),
          });
          try {
            res.destroy();
          } catch {
            /* ignore */
          }
        }
      });
      httpServer.headersTimeout = 10_000;
      httpServer.requestTimeout = 10_000;
      wss = new WebSocketServer({
        noServer: true,
        perMessageDeflate: false,
        maxPayload: MAX_PAYLOAD_BYTES,
        clientTracking: false,
      });
      httpServer.on('upgrade', handleUpgrade);
      wss.on('connection', (ws, req) => {
        const session = createSession(ws);
        sessions.add(session);
        log.info('设备连接', {
          session: session.id,
          remote: req.socket.remoteAddress ?? '',
          total: sessions.size,
        });
        ws.on('message', (data, isBinary) => {
          session.lastRecvAt = Date.now();
          try {
            if (isBinary) {
              handleBinary(session, Buffer.isBuffer(data) ? data : Buffer.from(data));
            } else {
              void handleText(session, Buffer.isBuffer(data) ? data.toString('utf8') : String(data));
            }
          } catch (error) {
            log.error('处理设备消息抛错', {
              session: session.id,
              error: error instanceof Error ? error.message : String(error),
            });
            session.fail('internal', 'bridge 处理消息失败');
          }
        });
        ws.on('close', (code, reason) => {
          log.info('设备断开', { session: session.id, code, reason: String(reason ?? '').slice(0, 80), total: sessions.size - 1 });
          disposeSession(session);
        });
        ws.on('error', (error) => {
          log.warn('设备连接错误', { session: session.id, error: error instanceof Error ? error.message : String(error) });
        });
        session.helloTimer = setTimeout(() => {
          if (session.helloDone) return;
          session.fail('hello_timeout', '连接后 2 秒内没有 hello');
          session.close(CLOSE_HELLO_TIMEOUT, 'hello timeout');
        }, HELLO_TIMEOUT_MS);
        session.helloTimer.unref?.();
      });

      await new Promise((resolve, reject) => {
        const onError = (error) => {
          httpServer.removeListener('listening', onListening);
          reject(error);
        };
        const onListening = () => {
          httpServer.removeListener('error', onError);
          resolve();
        };
        httpServer.once('error', onError);
        httpServer.once('listening', onListening);
        httpServer.listen(config.port, config.bindIp);
      });

      listenAddr = httpServer.address();
      // 启动后再断言一次：任何情况下都不允许通配监听（config 已拦，这里是第二道）
      const addr = listenAddr.address;
      if (addr === '0.0.0.0' || addr === '::' || addr === '::0' || addr === '::ffff:0.0.0.0') {
        await this.shutdown();
        throw new Error(`实际监听地址是通配地址 ${addr}，拒绝运行（这是安全边界，不是配置问题）。`);
      }
      if (config.bindIp !== '127.0.0.1' && addr !== config.bindIp) {
        await this.shutdown();
        throw new Error(`实际监听地址 ${addr} 与配置 bindIp=${config.bindIp} 不一致，拒绝运行。`);
      }

      heartbeatTimer = setInterval(heartbeatTick, 1000);
      heartbeatTimer.unref?.();

      const url = `ws://${addr.includes(':') ? `[${addr}]` : addr}:${listenAddr.port}/?t=<token>`;
      return { address: addr, port: listenAddr.port, url, family: listenAddr.family };
    },

    /** 当前监听信息（未启动 null）。 */
    get listening() {
      return listenAddr;
    },

    sessionCount: () => sessions.size,
    pushProjection,
    broadcastToast,
    broadcastError,

    /** 优雅关闭：断开所有设备、停心跳、关服务器。 */
    async shutdown() {
      shuttingDown = true;
      if (heartbeatTimer) clearInterval(heartbeatTimer);
      heartbeatTimer = null;
      for (const session of [...sessions]) {
        try {
          session.pump?.stop();
          session.close(CLOSE_SERVER_SHUTDOWN, 'server shutdown');
          session.ws.terminate();
        } catch {
          /* ignore */
        }
        disposeSession(session);
      }
      if (wss) {
        wss.close();
        wss = null;
      }
      if (httpServer) {
        await new Promise((resolve) => httpServer.close(() => resolve()));
        httpServer = null;
      }
      listenAddr = null;
      log.info('WS 服务已关闭');
    },
  };

  return server;
}

/** 菜单命令参数不合法（回给设备 bad_request）。 */
class BadCmd extends Error {
  constructor(message) {
    super(message);
    this.name = 'BadCmd';
  }
}

/**
 * 把 dsh-pet 的业务失败翻译成设备的错误码。
 *
 * protocol.md §8 只列了 6 个错误码，不足以表达全部菜单动作失败；这里在列出来的基础上扩展
 * （设备按 §8 的约定忽略不认识的 code，只显示 msg）。
 *
 * @param {unknown} error - 抛出的异常。
 * @returns {{code: string, msg: string, detail: string}} 设备码 / 用户可读短句 / 日志细节。
 */
export function mapDshError(error) {
  const detail = error instanceof Error ? error.message : String(error);
  if (error && typeof error === 'object' && typeof error.reason === 'string') {
    const reason = error.reason;
    const map = {
      'pet-not-displayed': ['pet_not_displayed', '宠物被设成不显示，改一下 DSH 的显示位置'],
      sleeping: ['sleeping', '桌宠睡着了，先叫醒它'],
      locked: ['locked', '桌宠正被别的程序占用'],
      'lock-required': ['locked', '桌宠正被占用'],
      'lock-lost': ['locked', '占用已失效'],
      'bad-request': ['bad_request', '参数不对'],
      'unknown-pet': ['unknown_pet', '配置里没有这只宠物'],
      'pet-required': ['unknown_pet', '没指定宠物'],
      'unknown-animation': ['unknown_animation', 'DSH 里没有这个动画'],
      sleeping_blocked: ['sleeping', '桌宠睡着了'],
      'provider-missing': ['provider_missing', '电脑端没配模型/语音服务'],
      'voice-busy': ['voice_busy', '语音服务忙，稍后再试'],
      'no-sleep-animations': ['action_failed', '没有配置睡觉动画'],
      'rate_limited': ['rate_limited', '请求太快'],
    };
    const hit = map[reason];
    if (hit) return { code: hit[0], msg: hit[1], detail: `${reason}: ${detail}` };
    return { code: 'action_failed', msg: clip(detail || 'DSH 拒绝了这次操作', 60), detail: `${reason}: ${detail}` };
  }
  if (error && typeof error === 'object' && error.name === 'DshUnreachableError') {
    return { code: 'dsh_unreachable', msg: '电脑端没开或连接断了', detail };
  }
  if (error && typeof error === 'object' && error.name === 'DshTimeoutError') {
    return { code: 'dsh_unreachable', msg: '电脑端响应超时', detail };
  }
  return { code: 'internal', msg: 'bridge 内部错误', detail };
}

/** 从缓存配置里取某只宠物的 `position.corner`（取不到回 undefined）。 */
function cfgCorner(getConfig, petId) {
  const config = getConfig();
  if (!config || typeof config !== 'object') return undefined;
  for (const entry of Object.values(config)) {
    const pets = entry && typeof entry === 'object' && Array.isArray(entry.pets) ? entry.pets : [];
    const hit = pets.find((p) => p && p.id === petId);
    if (hit) return hit.position?.corner;
  }
  return undefined;
}

/** 四角 → 归一化坐标（provisional：bridge 不知道渲染端视口尺寸，只按比例估计）。 */
export function cornerToPosition(corner) {
  switch (corner) {
    case 'top-left':
      return { x: 0.12, y: 0.18, mode: 'spring' };
    case 'top-right':
      return { x: 0.88, y: 0.18, mode: 'spring' };
    case 'bottom-left':
      return { x: 0.12, y: 0.85, mode: 'spring' };
    case 'bottom-right':
    default:
      return { x: 0.88, y: 0.85, mode: 'spring' };
  }
}
