/**
 * 结构化日志：一行一条，时间戳 + 级别 + 作用域 + 消息，附加字段以 JSON 追加。
 *
 * 为什么不用第三方日志库：bridge 的运行时依赖刻意只有一个 `ws`（见 package.json），
 * 日志这种几十行能写完的东西不值得再拖一棵依赖树进来。
 * 输出永远是单行：抓 PowerShell 管道、写文件、grep 都不会被打断。
 *
 * @module bridge/log
 */

/** 级别权重：只有大于等于当前阈值的才输出。 */
const LEVEL_WEIGHT = Object.freeze({ debug: 10, info: 20, warn: 30, error: 40, silent: 100 });

/** 把字段值收敛成可 JSON 序列化的形态：Buffer / Error / BigInt / 循环引用都兜住。 */
function sanitize(value, depth = 0) {
  if (value === null || value === undefined) return value;
  const t = typeof value;
  if (t === 'string' || t === 'number' || t === 'boolean') return value;
  if (t === 'bigint') return value.toString();
  if (t === 'function' || t === 'symbol') return String(value);
  if (Buffer.isBuffer(value)) return `<Buffer ${value.length}B>`;
  if (value instanceof Error) return { name: value.name, message: value.message, code: value.code };
  if (Array.isArray(value)) return depth >= 4 ? '[…]' : value.map((v) => sanitize(v, depth + 1));
  if (t === 'object') {
    if (depth >= 4) return '{…}';
    const out = {};
    for (const [k, v] of Object.entries(value)) out[k] = sanitize(v, depth + 1);
    return out;
  }
  return String(value);
}

/**
 * 造一个 logger。
 *
 * @param {object} [opts]
 * @param {string} [opts.level='info'] 阈值：debug / info / warn / error / silent。
 * @param {string} [opts.scope='bridge'] 作用域名，会出现在每行里，便于区分模块。
 * @param {(line: string) => void} [opts.sink] 单行输出口，默认 console.log（警告及以上走 console.error 语义由调用方决定）。
 * @returns {{debug: Function, info: Function, warn: Function, error: Function, child: Function, level: string}}
 */
export function createLogger(opts = {}) {
  const scope = opts.scope ?? 'bridge';
  const threshold = LEVEL_WEIGHT[opts.level ?? 'info'] ?? LEVEL_WEIGHT.info;
  const sink = opts.sink ?? ((line) => console.log(line));

  const emit = (level, message, fields) => {
    if (LEVEL_WEIGHT[level] < threshold) return;
    const ts = new Date().toISOString();
    let line = `${ts} ${level.toUpperCase().padEnd(5)} [${scope}] ${message}`;
    if (fields !== undefined && fields !== null) {
      const safe = sanitize(fields);
      if (safe !== undefined && !(typeof safe === 'object' && Object.keys(safe).length === 0)) {
        line += ' ' + JSON.stringify(safe);
      }
    }
    sink(line);
  };

  const logger = {
    level: opts.level ?? 'info',
    debug: (message, fields) => emit('debug', message, fields),
    info: (message, fields) => emit('info', message, fields),
    warn: (message, fields) => emit('warn', message, fields),
    error: (message, fields) => emit('error', message, fields),
    /** 派生子作用域，字段不继承（每条日志自己带够上下文）。 */
    child: (childScope) => createLogger({ ...opts, scope: `${scope}/${childScope}` }),
  };
  return logger;
}

/**
 * 日志与终端里展示 token 时只留头尾：完整 token 泄露到工单/截图里就等于泄露凭据。
 *
 * @param {string} token - 完整 token。
 * @returns {string} 形如 `a1b2…9f0e` 的脱敏串；空值原样返回。
 */
export function maskToken(token) {
  if (typeof token !== 'string' || token.length === 0) return '';
  if (token.length <= 8) return '***';
  return `${token.slice(0, 4)}…${token.slice(-4)}`;
}

/**
 * 毫秒延时（可被 AbortSignal 提前打断）。
 *
 * @param {number} ms - 延时毫秒。
 * @param {AbortSignal} [signal] - 中止信号。
 * @returns {Promise<void>}
 */
export function sleep(ms, signal) {
  return new Promise((resolve) => {
    if (signal?.aborted) return resolve();
    const timer = setTimeout(done, ms);
    function done() {
      clearTimeout(timer);
      signal?.removeEventListener('abort', done);
      resolve();
    }
    signal?.addEventListener('abort', done, { once: true });
  });
}
