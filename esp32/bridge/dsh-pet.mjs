/**
 * dsh-pet HTTP 客户端：bridge 里所有对 DSH 的调用都走这里，别处不许直接 `fetch`。
 *
 * 契约来源（按优先级）：
 * 1. 仓库根 `openapi.yaml`（官方规范）；
 * 2. `dsh-pet/src/host/routes/*.ts`（实现，字段名以它为准）；
 * 3. 仓库根 `API.md`（概览）。
 *
 * 三条 dsh-pet 的脾气必须记住，全在这层兜住：
 * - **业务失败是 HTTP 200 + `{ok:false,reason,message}`**：只看状态码会把失败体当成功；
 * - GET / DELETE 不读 body（这里也就不发）；
 * - `/voice/speak` 成功时回**音频字节**不是 JSON，只有失败才是 JSON —— 按 Content-Type 分流。
 *
 * @module bridge/dsh-pet
 */

/** DSH 没起来 / 端口不对 / 连接被重置：可重试的传输层故障。 */
export class DshUnreachableError extends Error {
  constructor(message, cause) {
    super(message);
    this.name = 'DshUnreachableError';
    this.cause = cause;
  }
}

/** 请求超时（长轮询到点不算超时，见 pollState）。 */
export class DshTimeoutError extends DshUnreachableError {
  constructor(message, cause) {
    super(message, cause);
    this.name = 'DshTimeoutError';
  }
}

/** 业务失败：`{ok:false, reason, message}`，`reason` 是 dsh-pet 的 wire 词汇。 */
export class PetApiError extends Error {
  constructor(reason, message, extra = {}) {
    super(message || reason || 'dsh-pet 业务失败');
    this.name = 'PetApiError';
    this.reason = reason;
    this.extra = extra;
  }
}

/** 响应不是预期的 JSON / 结构损坏：插件版本不匹配或中间有代理。 */
export class PetProtocolError extends Error {
  constructor(message) {
    super(message);
    this.name = 'PetProtocolError';
  }
}

/** 这些 reason 说明 DSH 侧没配能力/没起来，不是请求写错了（供上层区分类别）。 */
export const CAPABILITY_MISSING_REASONS = Object.freeze(['provider-missing', 'unsupported']);

/** dsh-pet 的 surface 取值（`?surface=` 必填于多个动作路由；`any` = 我不看渲染结果）。 */
export const SURFACE = Object.freeze({ web: 'web', desktop: 'desktop', both: 'both', any: 'any' });

/** 长轮询 timeout 的契约上限（dsh-pet `MAX_STATE_WAIT_MS`）。 */
export const MAX_STATE_WAIT_MS = 10_000;

/** 一次 /state 请求的额外余量：长轮询挂 10s 时，客户端超时必须比它大，否则永远先超时。 */
const POLL_CLIENT_MARGIN_MS = 5_000;

/**
 * 造 dsh-pet 客户端。
 *
 * @param {object} opts
 * @param {string} opts.baseUrl - 例 `http://127.0.0.1:58428/dsh-pet-7340`（结尾斜杠会被去掉）。
 * @param {string} [opts.petId] - 默认操作哪只宠物（可后续 setPetId 换）。
 * @param {object} [opts.logger] - 结构化日志。
 * @param {number} [opts.defaultTimeoutMs=15000] - 普通请求超时。
 * @returns {object} 客户端实例。
 */
export function createDshPetClient(opts) {
  const baseUrl = String(opts.baseUrl ?? '').replace(/\/+$/, '');
  if (!/^https?:\/\//.test(baseUrl)) throw new Error(`dshBase 非法：${opts.baseUrl}`);
  const logger = opts.logger ?? null;
  const defaultTimeoutMs = opts.defaultTimeoutMs ?? 15_000;
  let petId = opts.petId ?? '';

  /** 拼 URL：查询参数里 null/undefined 直接跳过（不写 "undefined" 这种脏值）。 */
  function buildUrl(pathname, query) {
    const url = new URL(`${baseUrl}/${String(pathname).replace(/^\/+/, '')}`);
    for (const [k, v] of Object.entries(query ?? {})) {
      if (v === undefined || v === null) continue;
      url.searchParams.set(k, String(v));
    }
    return url;
  }

  /** 合并两个 AbortSignal（超时 + 外部取消），任一触发即中止。 */
  function anySignal(a, b) {
    if (!a) return b;
    if (!b) return a;
    return AbortSignal.any([a, b]);
  }

  /**
   * 发一次请求。
   *
   * @param {string} pathname - 相对 dshBase 的路径。
   * @param {object} [o]
   * @param {string} [o.method='GET']
   * @param {object} [o.query] - 查询参数。
   * @param {unknown} [o.body] - 有值时按 JSON 发。
   * @param {number} [o.timeoutMs]
   * @param {'json'|'binary'} [o.expect='json']
   * @param {AbortSignal} [o.signal] - 调用方取消。
   * @returns {Promise<any>} JSON 对象（业务失败已抛错）或 `{bytes, contentType}`。
   */
  async function request(pathname, o = {}) {
    const method = o.method ?? 'GET';
    const expect = o.expect ?? 'json';
    const timeoutMs = o.timeoutMs ?? defaultTimeoutMs;
    const url = buildUrl(pathname, o.query);
    const controller = new AbortController();
    const timer = setTimeout(() => controller.abort(new Error('request timeout')), timeoutMs);
    const signal = anySignal(controller.signal, o.signal);
    const headers = {};
    /* DSH 新版给本机 webserver 也加了鉴权：浏览器用登录 cookie，bridge 没有。
     * 配了共享密钥就带上 x-dsh-bridge 头（配合 dsh-bridge-auth 插件放行）。 */
    if (process.env.DSH_BRIDGE_AUTH) {
      headers['x-dsh-bridge'] = process.env.DSH_BRIDGE_AUTH;
    }
    let payload;
    if (o.body !== undefined) {
      headers['content-type'] = 'application/json';
      payload = JSON.stringify(o.body);
    }
    let response;
    try {
      response = await fetch(url, { method, headers, body: payload, signal, redirect: 'error' });
    } catch (error) {
      clearTimeout(timer);
      if (controller.signal.aborted && !o.signal?.aborted) {
        throw new DshTimeoutError(`${method} ${url.pathname} 超时（${timeoutMs}ms）`, error);
      }
      throw new DshUnreachableError(
        `连不上 DSH：${method} ${url}（${error instanceof Error ? error.message : String(error)}）`,
        error,
      );
    }

    try {
      const contentType = String(response.headers.get('content-type') ?? '');
      if (expect === 'binary') {
        if (contentType.includes('application/json')) {
          const text = await response.text();
          let parsed;
          try {
            parsed = JSON.parse(text);
          } catch {
            throw new PetProtocolError(`voice 接口返回了无法解析的 JSON（HTTP ${response.status}）`);
          }
          if (parsed && parsed.ok === false) {
            throw new PetApiError(String(parsed.reason ?? 'unknown'), String(parsed.message ?? ''));
          }
          throw new PetProtocolError(`voice 接口预期音频字节，实际返回 JSON：${text.slice(0, 120)}`);
        }
        if (!response.ok) {
          throw new PetProtocolError(`voice 接口 HTTP ${response.status}（content-type=${contentType || '无'}）`);
        }
        const ab = await response.arrayBuffer();
        return { bytes: Buffer.from(ab), contentType: contentType || 'application/octet-stream' };
      }

      const text = await response.text();
      let parsed;
      try {
        parsed = JSON.parse(text);
      } catch {
        throw new PetProtocolError(
          `${method} ${url.pathname} 返回的不是 JSON（HTTP ${response.status}，content-type=${contentType || '无'}）：` +
            text.slice(0, 160),
        );
      }
      if (parsed && typeof parsed === 'object' && parsed.ok === false) {
        throw new PetApiError(
          String(parsed.reason ?? 'unknown'),
          String(parsed.message ?? ''),
          Object.fromEntries(Object.entries(parsed).filter(([k]) => k !== 'ok' && k !== 'reason' && k !== 'message')),
        );
      }
      if (!response.ok) {
        throw new PetProtocolError(`HTTP ${response.status}（${method} ${url.pathname}）`);
      }
      return parsed;
    } catch (error) {
      if (error instanceof PetApiError || error instanceof PetProtocolError) throw error;
      if (controller.signal.aborted && !o.signal?.aborted) {
        throw new DshTimeoutError(`${method} ${url.pathname} 读响应超时`, error);
      }
      throw new DshUnreachableError(`读 DSH 响应失败：${method} ${url.pathname}`, error);
    } finally {
      clearTimeout(timer);
    }
  }

  /** 统一的 pet / surface 查询参数：petId 为空时不带 pet（部分路由允许缺省）。 */
  const petQuery = (extra = {}) => ({ pet: petId || undefined, ...extra });

  const client = {
    get baseUrl() {
      return baseUrl;
    },
    get petId() {
      return petId;
    },
    /** 换当前操作的宠物（配置/reload 后由装配层调用）。 */
    setPetId(id) {
      petId = String(id ?? '');
    },

    /**
     * 轻量健康检查：GET /state 不带长轮询参数，立刻返回。
     *
     * @param {number} [timeoutMs=3000]
     * @returns {Promise<{ok: boolean, rttMs: number, error?: string}>} 不抛错，供轮询层判活。
     */
    async probe(timeoutMs = 3000) {
      const startedAt = Date.now();
      try {
        const state = await request('state', { timeoutMs });
        return { ok: true, rttMs: Date.now() - startedAt, counter: state?.counter ?? 0 };
      } catch (error) {
        return { ok: false, rttMs: Date.now() - startedAt, error: error instanceof Error ? error.message : String(error) };
      }
    },

    /**
     * 立即拉一次全量状态（不带 since/timeout）。
     *
     * @param {object} [o]
     * @param {number} [o.timeoutMs]
     * @returns {Promise<object>} `PollState`（见 openapi.yaml#PollState）。
     */
    getState(o = {}) {
      return request('state', { timeoutMs: o.timeoutMs ?? defaultTimeoutMs });
    },

    /**
     * 长轮询一次状态。
     *
     * `since` 与 `timeout` **成对必填**（dsh-pet 契约）；`timeout=0` 合法，表示下一拍立刻返回。
     * 到点返回「没变化」也是成功，不算超时——客户端超时被刻意设得比 timeout 大 5s。
     *
     * @param {object} o
     * @param {number} o.since - 上一拍拿到的顶层 counter。
     * @param {number} [o.timeoutMs=10000] - 挂起上限，夹到 0..10000。
     * @param {AbortSignal} [o.signal] - 关机时取消。
     * @returns {Promise<object>} 最新 `PollState`。
     */
    pollState(o) {
      const since = Number(o.since);
      if (!Number.isInteger(since) || since < 0) throw new Error(`pollState.since 非法：${o.since}`);
      const timeoutMs = Math.min(MAX_STATE_WAIT_MS, Math.max(0, Math.floor(Number(o.timeoutMs ?? MAX_STATE_WAIT_MS))));
      return request('state', {
        query: { since, timeout: timeoutMs },
        timeoutMs: timeoutMs + POLL_CLIENT_MARGIN_MS,
        signal: o.signal,
      });
    },

    /**
     * 读合并后的成品配置（顶层是「条目名 → 条目配置」，条目里的 `pets[]` 才是实例）。
     *
     * @returns {Promise<object>}
     */
    getConfig() {
      return request('config', { timeoutMs: 20_000 });
    },

    /**
     * 对话：POST /chat?pet=&surface=，body `{text}`。
     *
     * @param {string} text - 用户这句话。
     * @param {object} [o]
     * @param {string} [o.surface='any'] - 设备端不是 web/desktop 渲染端，用 any。
     * @param {number} [o.timeoutMs=60000] - 生成回复可能很慢。
     * @returns {Promise<{text: string, image?: string}>}
     */
    async chat(text, o = {}) {
      const res = await request('chat', {
        method: 'POST',
        query: petQuery({ surface: o.surface ?? SURFACE.any }),
        body: { text },
        timeoutMs: o.timeoutMs ?? 60_000,
      });
      return { text: String(res?.text ?? ''), ...(typeof res?.image === 'string' ? { image: res.image } : {}) };
    },

    /**
     * 语音识别：POST /voice/hear，body `{audio: base64, provider?}`。
     *
     * @param {Buffer|Uint8Array} audio - 完整 WAV 字节（16k mono PCM16，见 audio.mjs）。
     * @param {object} [o]
     * @param {string} [o.provider] - 缺省用 DSH 配置里的识别实现。
     * @param {number} [o.timeoutMs=60000]
     * @returns {Promise<string>} 识别文本（可能为空串）。
     */
    async hear(audio, o = {}) {
      const res = await request('voice/hear', {
        method: 'POST',
        body: {
          audio: Buffer.from(audio).toString('base64'),
          ...(o.provider ? { provider: o.provider } : {}),
        },
        timeoutMs: o.timeoutMs ?? 60_000,
      });
      return String(res?.text ?? '');
    },

    /**
     * 语音合成：POST /voice/speak，**成功回音频字节**，失败回 JSON（已由 request 分流）。
     *
     * @param {string} text - 待合成文本（dsh-pet 上限 500 UTF-16 chars，这里不截断，超限让它报错）。
     * @param {object} [o]
     * @param {string} [o.voice] - 音色限定 id（`provider/音色`）；空 = 用 DSH 配置里的。
     * @param {string} [o.rate='+0%'] - 语速表达式。
     * @param {number} [o.timeoutMs=60000]
     * @returns {Promise<{bytes: Buffer, contentType: string}>}
     */
    speak(text, o = {}) {
      return request('voice/speak', {
        method: 'POST',
        body: {
          text,
          ...(o.voice ? { voice: o.voice } : {}),
          ...(o.rate ? { rate: o.rate } : {}),
        },
        timeoutMs: o.timeoutMs ?? 60_000,
        expect: 'binary',
      });
    },

    /**
     * 点播动画：POST /anim?pet=&surface=，body `{name}` 或 `{url}`（二选一），可选 `facing`。
     *
     * @param {object} o
     * @param {string} [o.name] - 池内动画名。
     * @param {string} [o.url] - 第三方素材完整地址（http/https）。
     * @param {'left'|'right'} [o.facing]
     * @param {string} [o.surface='any']
     * @returns {Promise<{playbackId: string}>}
     */
    async playAnim(o) {
      const body = {};
      if (o.name !== undefined) body.name = o.name;
      if (o.url !== undefined) body.url = o.url;
      if (o.facing !== undefined) body.facing = o.facing;
      const res = await request('anim', {
        method: 'POST',
        query: petQuery({ surface: o.surface ?? SURFACE.any }),
        body,
      });
      return { playbackId: String(res?.playbackId ?? '') };
    },

    /**
     * 外部写入工作状态：POST /work-status，body `{state, task?}`。
     *
     * @param {object} o
     * @param {'thinking'|'working'|'result'|'waiting'|'success'|'error'} o.state
     * @param {string|null} [o.task] - 任务详情文案（≤40 码点，dsh-pet 会拒绝更长的）。
     * @returns {Promise<object>}
     */
    setWorkStatus(o) {
      return request('work-status', { method: 'POST', body: { state: o.state, ...(o.task === undefined ? {} : { task: o.task }) } });
    },

    /** 清空外部工作状态槽：DELETE /work-status（幂等，204 无体）。 */
    clearWorkStatus() {
      return request('work-status', { method: 'DELETE' }).catch((error) => {
        // 204 无响应体 —— 我们的 JSON 解析会把它当协议错误，这里按成功处理（契约就是 204）。
        if (error instanceof PetProtocolError) return {};
        throw error;
      });
    },

    /** 让它睡下：POST /sleep?pet=（需要 pet）。 */
    sleep() {
      if (!petId) return Promise.reject(new Error('sleep 需要 petId'));
      return request('sleep', { method: 'POST', query: { pet: petId } });
    },

    /** 叫醒：POST /wake?pet=（幂等）。 */
    wake() {
      if (!petId) return Promise.reject(new Error('wake 需要 petId'));
      return request('wake', { method: 'POST', query: { pet: petId } });
    },

    /**
     * 改显示位置：POST /pet-display，body `{id, display}`。
     *
     * 注意这是**写配置**（落盘 + 异步重启桌面 Helper），只在用户显式开启 autoFixPetDisplay 时调用。
     *
     * @param {object} o
     * @param {string} [o.id] - 宠物 id，缺省用当前 petId。
     * @param {'web'|'desktop'|'both'|'none'} o.display
     * @returns {Promise<object>} 改动后的成品聚合。
     */
    setPetDisplay(o) {
      return request('pet-display', { method: 'POST', body: { id: o.id ?? petId, display: o.display } });
    },

    /**
     * 碎碎念：POST /whisper?pet=&surface=（需要 surface，any 放行 display:none）。
     *
     * @param {object} [o]
     * @param {string} [o.image] - 指定池内配图名（不传 = 随机）。
     * @param {string} [o.surface='any']
     * @returns {Promise<{text: string, image?: string}>}
     */
    async whisper(o = {}) {
      const res = await request('whisper', {
        method: 'POST',
        query: petQuery({ surface: o.surface ?? SURFACE.any, image: o.image }),
        timeoutMs: 60_000,
      });
      return { text: String(res?.text ?? ''), ...(typeof res?.image === 'string' ? { image: res.image } : {}) };
    },

    /** 刷新余额：POST /balance?pet=&surface=（数据只从 /state 出，这里只回 ok）。 */
    refreshBalance(o = {}) {
      return request('balance', { method: 'POST', query: petQuery({ surface: o.surface ?? SURFACE.any }) });
    },

    /**
     * 查环境（城市 + 天气）：POST /environment?pet=&surface=&fresh=1。
     *
     * @param {object} [o]
     * @param {boolean} [o.fresh=true] - true = 跳过缓存。
     * @returns {Promise<{region?: string, city?: string, weather?: object}>}
     */
    async queryEnvironment(o = {}) {
      const res = await request('environment', {
        method: 'POST',
        query: petQuery({ surface: o.surface ?? SURFACE.any, fresh: o.fresh === false ? '0' : '1' }),
        timeoutMs: 30_000,
      });
      return {
        ...(typeof res?.region === 'string' ? { region: res.region } : {}),
        ...(typeof res?.city === 'string' ? { city: res.city } : {}),
        ...(res?.weather && typeof res.weather === 'object' ? { weather: res.weather } : {}),
      };
    },

    /**
     * 读待办清单：GET /todos → `{todos: Todo[]}`。
     *
     * @returns {Promise<Array<object>>}
     */
    async listTodos() {
      const res = await request('todos');
      return Array.isArray(res?.todos) ? res.todos : [];
    },

    /**
     * 新建待办：POST /todos，body `{text, dueAt?}`。
     *
     * @param {string} text - 正文（1..200 码点）。
     * @param {number|null} [dueAt] - 到期时刻（epoch ms），null = 无期限。
     * @returns {Promise<object>} 新建的 todo。
     */
    async addTodo(text, dueAt = null) {
      const res = await request('todos', { method: 'POST', body: { text, dueAt } });
      return res?.todo ?? null;
    },

    /**
     * 改一条待办：PATCH /todos/{id}，body 可含 `text` / `dueAt` / `done` 至少一个。
     *
     * @param {string} id
     * @param {object} patch
     * @returns {Promise<object|null>}
     */
    async patchTodo(id, patch) {
      const res = await request(`todos/${encodeURIComponent(id)}`, { method: 'PATCH', body: patch });
      return res?.todo ?? null;
    },

    /** 删一条待办：DELETE /todos/{id}（幂等）。 */
    async removeTodo(id) {
      const res = await request(`todos/${encodeURIComponent(id)}`, { method: 'DELETE' });
      return res?.removed === true;
    },

    /**
     * 第三方菜单点击上报：POST /menu/click，body `{owner,label,pet}`。
     *
     * @param {object} o
     * @param {string} o.owner
     * @param {string} o.label
     * @returns {Promise<object>} `{delivered: boolean}`
     */
    menuClick(o) {
      return request('menu/click', { method: 'POST', body: { owner: o.owner, label: o.label, pet: petId } });
    },

    /**
     * 第三方投喂气泡：POST /broadcast?pet=&surface=，body `{text, duration?, anim?, image?, url?, speak?}`。
     *
     * @param {object} o
     * @param {string} o.text
     * @param {number} [o.duration] - 毫秒，缺省 10s，0 = 不显示。
     * @param {boolean} [o.anim] - 是否联动动画，缺省 true。
     * @param {boolean} [o.speak] - 是否念出来（配合 surface=web/desktop 才写 voiceTo）。
     * @returns {Promise<object>}
     */
    broadcast(o) {
      return request('broadcast', {
        method: 'POST',
        query: petQuery({ surface: o.surface ?? SURFACE.any }),
        body: {
          text: o.text,
          ...(o.duration === undefined ? {} : { duration: o.duration }),
          ...(o.anim === undefined ? {} : { anim: o.anim }),
          ...(o.image === undefined ? {} : { image: o.image }),
          ...(o.url === undefined ? {} : { url: o.url }),
          ...(o.speak === undefined ? {} : { speak: o.speak }),
        },
      });
    },

    /**
     * 挪位置：POST /position?pet=&surface=，body `{x, y, mode, duration?}`。
     *
     * `x`/`y` 是宠物**中心**的归一化坐标（0~1）；越界会被 dsh-pet 夹取，响应里回实际生效值。
     *
     * @param {object} o
     * @param {number} o.x - 0~1。
     * @param {number} o.y - 0~1。
     * @param {'instant'|'spring'|'line'} [o.mode='spring']
     * @param {number} [o.duration] - 仅 mode=line 生效（毫秒）。
     * @param {string} [o.surface='any']
     * @returns {Promise<{x: number, y: number}>} 实际生效坐标。
     */
    async position(o) {
      const res = await request('position', {
        method: 'POST',
        query: petQuery({ surface: o.surface ?? SURFACE.any }),
        body: {
          x: o.x,
          y: o.y,
          mode: o.mode ?? 'spring',
          ...(o.duration === undefined ? {} : { duration: o.duration }),
        },
      });
      return { x: Number(res?.x ?? o.x), y: Number(res?.y ?? o.y) };
    },

    /**
     * 清空气泡：POST /bubble/clear?pet=&surface=（幂等）。
     */
    clearBubble(o = {}) {
      return request('bubble/clear', { method: 'POST', query: petQuery({ surface: o.surface ?? SURFACE.any }) });
    },

    /**
     * 查播放回执：GET /playback/{id}?wait=<ms>。
     *
     * @param {string} id - `/anim` 返回的 playbackId。
     * @param {object} [o]
     * @param {number} [o.waitMs=0] - 0 = 立即返回；>0 挂起等播放结论（上限 10000）。
     * @returns {Promise<object>} `{status: accepted|playing|ended|failed, ...}`
     */
    getPlayback(id, o = {}) {
      const wait = Math.min(MAX_STATE_WAIT_MS, Math.max(0, Math.floor(Number(o.waitMs ?? 0))));
      return request(`playback/${encodeURIComponent(id)}`, {
        query: { wait },
        timeoutMs: wait + POLL_CLIENT_MARGIN_MS,
      });
    },

  };

  return client;
}
