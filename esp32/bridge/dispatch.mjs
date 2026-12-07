/**
 * 派活：把设备上一句话变成一个真正的 `dsh headless --json` 子进程，并把 NDJSON 事件流翻译成
 * 设备能懂的 `task{phase}` 进度。
 *
 * ## 调用形式（以 DSH 0.2.2 的 headless 包文档为准）
 *
 * ```sh
 * dsh --profile headless --json --permission-mode <preset> --approval-policy never - < task.txt
 * ```
 *
 * - `--json` 把 stdout 换成**按行 NDJSON 事件流**（诊断仍在 stderr）；
 * - 事件类型固定为：`session` / `status` / `text` / `thinking` / `tool_call` / `tool_result` /
 *   `final`，外加"回合外失败"的 `error`（这种流**没有** `final`）；
 * - 判定成功的唯一口径（文档明写）：**进程 exit 0 且 `final.reason.kind === 'completed'`**；
 * - 任务从 stdin 送（`-`）：见下面「为什么不把任务拼进命令行」。
 *
 * 依据：DSH 安装包内 `@deepseek-ai/dsh-headless` 的 README（machine-readable-output / exit-mapping）
 * 与 `json-stream` 源码。仓库根没有它的拷贝，所以把关键结论抄在上面，改 DSH 版本时先复核。
 *
 * ## 为什么不把任务拼进命令行
 *
 * 任务文本来自语音识别/用户输入，含 `& | % " <` 时在 Windows 上经 `cmd.exe` 会变成注入面；
 * 而 `dsh` 在 Windows 上是一个 `.cmd` 垫片，Node 从 v20.12 起禁止 `shell:false` 直接 spawn `.cmd`。
 * 两条路合起来的解法：**任务只走 stdin**，命令行上只剩本模块白名单校验过的固定参数。
 * 需要逐字复现任务描述里的 argv 形式时可用 `dispatch.taskDelivery: "argv"`（仅当 bin 解析到真正的
 * 可执行文件、不经 cmd 垫片时才允许）。
 *
 * ## 安全闸
 *
 * **必须 `confirm === true` 才真的 spawn**（设备屏幕上按了 ✓）。缺省 `dryRun: true`：
 * 首次运行会在用户 DSH 里创建 headless profile（状态变更），必须由用户显式放行。
 *
 * @module bridge/dispatch
 */

import { spawn as nodeSpawn } from 'node:child_process';
import { existsSync, statSync } from 'node:fs';
import path from 'node:path';
import { StringDecoder } from 'node:string_decoder';

/** headless 事件类型白名单：其余类型忽略（前向兼容）。 */
export const HEADLESS_EVENT_TYPES = Object.freeze([
  'session',
  'status',
  'text',
  'thinking',
  'tool_call',
  'tool_result',
  'final',
  'error',
]);

/** 单次任务文本上限（码点）：语音/屏幕输入的合理上限；超出直接拒，不浪费一次子进程。 */
export const TASK_MAX_CHARS = 2000;
/** stderr 只留尾部：诊断可能很长，但真正的失败原因通常在最后几行。 */
const STDERR_TAIL_CHARS = 8 * 1024;
/** 事件流单行上限（与 headless 的 32 KiB/行对齐，再留余量）。 */
const EVENT_LINE_MAX_CHARS = 64 * 1024;

/** 派活结果摘要上限（码点）：320×240 小屏上两行读得下。 */
export const TASK_RESULT_SUMMARY_MAX_CP = 100;
/** working 进度的最小发送间隔（ms）：设备小屏刷太快没有意义。 */
export const WORKING_PROGRESS_INTERVAL_MS = 2000;

/** 按码点数（不是 UTF-16 长度）数字符，emoji 不会被算成 2。 */
export function countCodePoints(text) {
  return Array.from(String(text ?? '')).length;
}

/** 压缩空白：段落内的换行与连续空白 → 单个空格。 */
function collapseWhitespace(text) {
  return String(text ?? '').replace(/\s+/gu, ' ').trim();
}

/**
 * 去掉一段 markdown 的**装饰**（保留文字本身）。
 *
 * 只处理会出现在"模型最终答复"里的常见形态：标题井号、引用、列表符号、分隔线、
 * 加粗/斜体/删除线、行内代码、链接/图片。代码内容保留（模型经常把结论写进代码块）。
 */
function stripMarkdownDecorations(segment) {
  return String(segment)
    // 代码围栏行（``` / ~~~，可带语言名）：只删围栏本身，代码内容保留
    .replace(/^[ \t]*(?:```|~~~).*$/gm, '')
    // 标题井号 / 引用 / 无序列表 / 有序列表
    .replace(/^[ \t]{0,3}#{1,6}[ \t]+/gm, '')
    .replace(/^[ \t]*>[ \t]?/gm, '')
    .replace(/^[ \t]*(?:[-*+]|\d{1,3}[.)])[ \t]+/gm, '')
    // 分隔线（--- / *** / ___）
    .replace(/^[ \t]*(?:[-*_][ \t]*){3,}$/gm, '')
    // 加粗 / 删除线 / 行内代码
    .replace(/\*\*(.+?)\*\*/g, '$1')
    .replace(/__(.+?)__/g, '$1')
    .replace(/~~(.+?)~~/g, '$1')
    .replace(/`([^`]*)`/g, '$1')
    // 斜体 *x* / _x_（两侧符号必须紧贴非空白，避免误删乘号/下划线标识符）
    .replace(/(^|\s)\*(?!\s)([^*\n]+?)\*(?=\s|$)/g, '$1$2')
    .replace(/(^|\s)_(?!\s)([^_\n]+?)_(?=\s|$)/g, '$1$2')
    // 图片 / 链接 → 只留文字
    .replace(/!\[([^\]]*)\]\([^)]*\)/g, '$1')
    .replace(/\[([^\]]+)\]\([^)]*\)/g, '$1')
    // 行尾硬换行空格
    .replace(/[ \t]+$/gm, '');
}

/** 段里是否有"实际内容"（字母/数字；纯标点或纯装饰不算）。 */
function hasReadableContent(text) {
  return /[\p{L}\p{N}]/u.test(text);
}

/** 一段是否只是 markdown 标题行（`# 标题`，可多行）；纯标题不算"内容段落"。 */
function isHeadingOnly(segment) {
  const lines = String(segment ?? '')
    .split(/\r?\n/)
    .filter((line) => line.trim() !== '');
  return lines.length > 0 && lines.every((line) => /^[ \t]{0,3}#{1,6}[ \t]+\S/.test(line));
}

/** 码点截断 + 尽量断在句子/分句边界之后（返回总长 ≤ maxCp，含省略号）。 */
function truncateAtBoundary(text, maxCp) {
  const points = Array.from(String(text ?? ''));
  if (points.length <= maxCp) return points.join('');
  if (maxCp <= 1) return points.slice(0, Math.max(0, maxCp)).join('');
  // 给省略号留 1 个码点，保证总长不超过 maxCp
  const budget = maxCp - 1;
  const head = points.slice(0, budget);
  const boundary = /[\s。！？；，,.;!?]/u;
  // 从后往前找边界，但至少保留一半内容，避免"切到只剩一个字 + …"
  const minKeep = Math.ceil(head.length / 2);
  let keep = -1;
  for (let i = head.length - 1; i >= minKeep; i -= 1) {
    if (boundary.test(head[i])) {
      keep = i + 1;
      break;
    }
  }
  const body = keep > 0 ? head.slice(0, keep) : head;
  return `${body.join('').replace(/[ \t]+$/u, '')}…`;
}

/**
 * 把 DSH 的最终文本压成**适合 320×240 小屏**的摘要（纯函数，便于单测）。
 *
 * 规则：
 * 1. 多个连续空白/换行压成单个空格；去掉 markdown 的 `#`、`**`、`` ` ``、行首 `- ` 等装饰（保留文字）；
 * 2. **第一段优先**（第一个空行前）——小屏最该先看到结论；纯标题行（`## 总结`）不算内容段落会跳过；
 *    若第一段太长、或清洗后没有实际内容（纯符号/分隔线），退回整段；
 * 3. 按**码点**截断到 maxCp，截断补 `…`，尽量切在 `。！？；，,.;!? ` 之后，找不到再硬切。
 *
 * @param {string} text - DSH 的原始最终文本（可含 markdown）。
 * @param {number} [maxCp=100] - 摘要上限（码点，含省略号）。
 * @returns {string} 可直接发给设备的短句。
 */
export function summarizeTaskText(text, maxCp = TASK_RESULT_SUMMARY_MAX_CP) {
  const raw = String(text ?? '');
  const cap = Number.isFinite(maxCp) ? Math.max(0, Math.floor(maxCp)) : TASK_RESULT_SUMMARY_MAX_CP;
  if (raw.trim() === '' || cap === 0) return '';

  // 1) 先按空行分段（段内换行留给空白压缩）
  const paragraphs = raw
    .split(/\r?\n[ \t]*\r?\n/)
    .filter((p) => p.trim() !== '')
    .map((p) => ({ text: collapseWhitespace(stripMarkdownDecorations(p)), headingOnly: isHeadingOnly(p) }))
    .filter((p) => p.text !== '');
  if (paragraphs.length === 0) return '';

  // 2) 第一段优先；纯标题行（`## 总结` 之类）不是内容段落，跳过它取第一段正文。
  //    第一段正文太长 / 没有实际内容时，退回整段。
  const firstBody = paragraphs.find((p) => !p.headingOnly && hasReadableContent(p.text));
  const first = firstBody ?? paragraphs[0];
  const firstUsable = hasReadableContent(first.text) && countCodePoints(first.text) <= cap;
  const picked = firstUsable ? first.text : collapseWhitespace(paragraphs.map((p) => p.text).join(' '));

  // 3) 智能断句截断
  return truncateAtBoundary(picked, cap);
}

/** 派活参数不合法（配置/环境问题，不是任务本身失败）。 */
export class DispatchConfigError extends Error {
  constructor(message) {
    super(message);
    this.name = 'DispatchConfigError';
  }
}

/**
 * 判断 final.reason.error 是不是"没凭证"这一类。
 *
 * 为什么单独认它：`dsh headless` 是**独立子进程**，读不到桌面应用存在凭据服务里的
 * API Key，只能读环境变量。首跑实测得到：
 *   code = "MISSING_CREDENTIAL"
 *   message = 'llm-deepseek: no API key for provider route "deepseek-official"…'
 * 这属于**bridge 的部署配置问题**，不该按"任务失败"报给设备 ——
 * 否则用户看到的是"派活失败"，实际只需要配个环境变量。
 *
 * 用 code 优先、message 关键字兜底（CLI 版本变化时 code 可能换名）。
 */
export function isCredentialError(err) {
  if (!err || typeof err !== 'object') return false;
  const code = typeof err.code === 'string' ? err.code : '';
  if (code === 'MISSING_CREDENTIAL' || code === 'NO_CREDENTIAL' || code === 'AUTH_FAILED') return true;
  const msg = typeof err.message === 'string' ? err.message : '';
  return /no API key|MISSING_CREDENTIAL|DEEPSEEK_API_KEY|unauthor|invalid api key/i.test(msg);
}

/**
 * 在 PATH 里解析可执行文件（Windows 下 `dsh` 实际是 `dsh.cmd`，Node 不会自动补 PATHEXT）。
 *
 * @param {string} bin - 配置里的 `dispatch.bin`。
 * @param {object} [o]
 * @param {NodeJS.ProcessEnv} [o.env=process.env] - 用于取 PATH / PATHEXT。
 * @param {(p: string) => boolean} [o.isFile=existsSync] - 存在性判断（测试注入）。
 * @param {string} [o.platform=process.platform] - 测试注入。
 * @returns {{path: string, isCmdShim: boolean}|null} 解析结果；找不到 null。
 */
export function resolveExecutable(bin, o = {}) {
  const env = o.env ?? process.env;
  const isFile = o.isFile ?? ((p) => existsSync(p) && statSync(p).isFile());
  const platform = o.platform ?? process.platform;
  const name = String(bin ?? '').trim();
  if (name === '') return null;

  // 显式路径（含分隔符）直接校验，不再扫 PATH
  if (name.includes('/') || name.includes('\\')) {
    const resolved = path.resolve(name);
    if (!isFile(resolved)) return null;
    return { path: resolved, isCmdShim: platform === 'win32' && /\.(cmd|bat)$/i.test(resolved) };
  }

  const dirs = String(env.PATH ?? env.Path ?? '')
    .split(path.delimiter)
    .filter((d) => d.trim() !== '');
  // Windows：按 PATHEXT 顺序尝试；Node 的 spawn 不会替我们补扩展名
  const exts =
    platform === 'win32'
      ? String(env.PATHEXT ?? '.COM;.EXE;.BAT;.CMD').split(';').filter(Boolean)
      : [''];
  for (const dir of dirs) {
    for (const ext of exts) {
      const candidate = path.join(dir, name + ext);
      if (!isFile(candidate)) continue;
      return { path: candidate, isCmdShim: platform === 'win32' && /\.(cmd|bat)$/i.test(candidate) };
    }
    // 无扩展名但确实存在的可执行文件（POSIX / 少数 Windows 工具）
    const bare = path.join(dir, name);
    if (isFile(bare)) return { path: bare, isCmdShim: false };
  }
  return null;
}

/** 命令行参数里允许逐字出现的字符集：本模块传的参数都在白名单内，杜绝 cmd 元字符。 */
const SAFE_ARG = /^[A-Za-z0-9._:/\\-]+$/;

/** 给 cmd.exe 的命令行片段加引号（只用于路径；其余参数已被白名单校验）。 */
function quoteForCmd(text) {
  if (SAFE_ARG.test(text)) return text;
  if (text.includes('"') || /[\r\n\0]/.test(text)) {
    throw new DispatchConfigError(`无法安全地传给 cmd.exe 的参数：${JSON.stringify(text)}`);
  }
  return `"${text}"`;
}

/**
 * 造「怎么起子进程」的计划（纯函数，可单测；不真的 spawn）。
 *
 * @param {object} o
 * @param {object} o.config - 成品配置里的 `dispatch` 段。
 * @param {string} o.task - 任务文本。
 * @param {object} [o.executable] - `resolveExecutable` 的结果；缺省为 null（测试注入用）。
 * @param {string} [o.platform=process.platform]
 * @param {NodeJS.ProcessEnv} [o.env=process.env]
 * @returns {{file: string, args: string[], options: object, stdinPayload: string|null, display: string}}
 * @throws {DispatchConfigError} 解析不到 dsh / argv 模式要经 cmd 垫片 / 参数非法。
 */
export function buildSpawnPlan(o) {
  const dispatch = o.config;
  const platform = o.platform ?? process.platform;
  const env = o.env ?? process.env;
  const task = String(o.task ?? '');

  const permissionMode = String(dispatch.permissionMode ?? '');
  if (!SAFE_ARG.test(permissionMode)) {
    throw new DispatchConfigError(`permissionMode=${JSON.stringify(permissionMode)} 不在安全字符集内。`);
  }
  const approvalPolicy = String(dispatch.approvalPolicy ?? 'never');
  if (approvalPolicy !== 'ask' && approvalPolicy !== 'never') {
    throw new DispatchConfigError(`approvalPolicy 只能是 ask 或 never。`);
  }

  const fixedArgs = [
    '--profile',
    'headless',
    '--json',
    '--permission-mode',
    permissionMode,
    '--approval-policy',
    approvalPolicy,
  ];

  const delivery = dispatch.taskDelivery === 'argv' ? 'argv' : 'stdin';
  const exe = o.executable ?? resolveExecutable(dispatch.bin ?? 'dsh', { env, platform });
  if (!exe) {
    throw new DispatchConfigError(
      `PATH 里找不到 dsh（dispatch.bin=${JSON.stringify(dispatch.bin ?? 'dsh')}）。` +
        '确认 dsh 已安装并在 PATH 里（Windows 上通常是 dsh.cmd）。',
    );
  }

  if (delivery === 'argv') {
    if (exe.isCmdShim && platform === 'win32') {
      throw new DispatchConfigError(
        'dispatch.taskDelivery="argv" 在 Windows 的 dsh.cmd 垫片下不安全（任务文本会出现在 cmd 命令行上）。' +
          '改用默认的 "stdin"，或把 dispatch.bin 指向一个真正的 .exe。',
      );
    }
    if (task.length === 0) throw new DispatchConfigError('任务为空，拒绝派活。');
    return {
      file: exe.path,
      args: [...fixedArgs, task],
      options: { windowsHide: true },
      stdinPayload: null,
      display: `${exe.path} ${[...fixedArgs, '<task>'].join(' ')}`,
    };
  }

  // 默认：任务走 stdin，命令行上只有固定参数（`-` = 从 stdin 读任务，见 headless 文档）
  const args = [...fixedArgs, '-'];
  if (exe.isCmdShim && platform === 'win32') {
    const comspec = env.ComSpec ?? env.COMSPEC ?? 'cmd.exe';
    // /d 跳过 AutoRun、/s 让 cmd 只剥最外层引号：整条命令再包一层引号，语义与直接执行一致
    const commandLine = `${quoteForCmd(exe.path)} ${args.map(quoteForCmd).join(' ')}`;
    return {
      file: comspec,
      args: ['/d', '/s', '/c', `"${commandLine}"`],
      options: { windowsHide: true, windowsVerbatimArguments: true },
      stdinPayload: task,
      display: `cmd ${['/d', '/s', '/c', commandLine].join(' ')}`,
    };
  }
  return {
    file: exe.path,
    args,
    options: { windowsHide: true },
    stdinPayload: task,
    display: `${exe.path} ${args.join(' ')}`,
  };
}

/**
 * 解析一行 NDJSON：非 JSON / 非对象返回 null（headless 的 stderr 不会混进 stdout，但别的插件警告可能）。
 *
 * @param {string} line - 一行文本。
 * @returns {object|null}
 */
export function parseNdjsonLine(line) {
  const text = String(line ?? '').trim();
  if (text === '' || text[0] !== '{') return null;
  try {
    const parsed = JSON.parse(text);
    return parsed && typeof parsed === 'object' && !Array.isArray(parsed) ? parsed : null;
  } catch {
    return null;
  }
}

/**
 * NDJSON 事件收集器：把一条事件流的结论收敛成「completed / 失败原因 / 最终文本」。
 *
 * @param {object} [o]
 * @param {(evt: object) => void} [o.onEvent] - 每个已知事件回调（用于向设备推 working 进度）。
 * @returns {object} 收集器：`push(event)` / `finish({exitCode})` / `snapshot()`。
 */
export function createNdjsonCollector(o = {}) {
  const onEvent = o.onEvent ?? (() => {});
  const texts = [];
  const errors = [];
  let sessionId = '';
  let finalText = null;
  let reason = null;
  let toolCalls = 0;
  let eventCount = 0;
  let lastTool = '';
  let unknownTypeCount = 0;

  const push = (event) => {
    const type = typeof event?.type === 'string' ? event.type : '';
    if (type === '') return;
    eventCount += 1;
    switch (type) {
      case 'session':
        sessionId = String(event.sessionId ?? '');
        break;
      case 'status':
        // turn_start / step_start / step_end / turn_end：只用于进度，不参与结论
        break;
      case 'text':
        if (typeof event.text === 'string' && event.text !== '') texts.push(event.text);
        break;
      case 'thinking':
        break;
      case 'tool_call':
        toolCalls += 1;
        lastTool = typeof event.tool === 'string' ? event.tool : '';
        break;
      case 'tool_result':
        break;
      case 'final':
        if (event.reason && typeof event.reason === 'object') reason = event.reason;
        if (typeof event.text === 'string') finalText = event.text;
        break;
      case 'error':
        if (typeof event.message === 'string') errors.push(event.message);
        break;
      default:
        unknownTypeCount += 1;
        return; // 未知类型不回调
    }
    onEvent(event);
  };

  const finish = (finishMeta = {}) => {
    const exitCode = Number(finishMeta.exitCode ?? 0);
    const reasonKind = typeof reason?.kind === 'string' ? reason.kind : null;
    const ok = exitCode === 0 && reasonKind === 'completed';
    // 最终答案：final.text 优先（文档保证是无损答案）；没有则拼 text 事件（兼容旧版/截断）
    const text = typeof finalText === 'string' && finalText !== '' ? finalText : texts.join('\n');
    return {
      ok,
      phase: ok ? 'done' : 'error',
      reasonKind,
      reasonError: reason?.kind === 'error' && reason?.error ? reason.error : null,
      text,
      sessionId,
      toolCalls,
      lastTool,
      eventCount,
      unknownTypeCount,
      exitCode,
      errors,
      durationMs: finishMeta.durationMs ?? 0,
    };
  };

  return {
    push,
    finish,
    snapshot: () => ({ sessionId, toolCalls, eventCount, text: finalText ?? texts.join('\n'), reason }),
  };
}

/**
 * 造派活器。
 *
 * @param {object} opts
 * @param {object} opts.dispatchConfig - 成品配置的 `dispatch` 段。
 * @param {object} [opts.logger] - 日志。
 * @param {Function} [opts.spawnImpl] - 注入 spawn（测试用假子进程）。
 * @param {string} [opts.cwd] - 子进程工作目录；空 = 继承当前进程。
 * @param {boolean} [opts.dryRun] - 覆盖配置里的 dryRun（CLI 显式放行用）。
 * @returns {object} {run({task, confirm, onProgress}), cancel(), isRunning(), plannedCommand()}
 */
export function createDispatcher(opts) {
  const dispatchConfig = opts.dispatchConfig;
  const logger = opts.logger ?? { info() {}, warn() {}, debug() {}, error() {} };
  const spawnImpl = opts.spawnImpl ?? nodeSpawn;
  const cwd = typeof opts.cwd === 'string' && opts.cwd !== '' ? path.resolve(opts.cwd) : undefined;
  const dryRun = typeof opts.dryRun === 'boolean' ? opts.dryRun : dispatchConfig.dryRun !== false;

  /** 当前正在跑的一次派活。 */
  let current = null;

  /** 杀整棵进程树：只 kill 直接子进程在 Windows 上会留下孙进程（dsh 会起工具进程）。 */
  function killTree(child) {
    if (!child || child.killed || child.exitCode !== null) return;
    try {
      child.kill();
    } catch {
      /* 已经死了 */
    }
    if (process.platform === 'win32' && child.pid) {
      try {
        spawnImpl('taskkill', ['/pid', String(child.pid), '/T', '/F'], { windowsHide: true, stdio: 'ignore' });
      } catch {
        /* 尽力而为 */
      }
    }
  }

  /**
   * 派一次活。
   *
   * @param {object} o
   * @param {string} o.task - 任务文本。
   * @param {boolean} o.confirm - 用户在设备屏幕上按了 ✓。
   * @param {(p: {phase: string, text?: string}) => void} [o.onProgress] - 进度回调（转到设备 task 消息）。
   * @returns {Promise<object>} 结论；永不 reject（失败也是返回对象）。
   */
  async function run(o) {
    const task = typeof o.task === 'string' ? o.task.trim() : '';
    // 第一道闸：没有屏幕上按过 ✓ 就绝不 spawn（protocol.md §4 / §5 的确认闸）
    if (o.confirm !== true) {
      return {
        ok: false,
        phase: 'need_confirm',
        code: 'confirm_required',
        text: '需要先在设备屏幕上按 ✓ 确认',
      };
    }
    if (task === '') {
      return { ok: false, phase: 'error', code: 'bad_request', text: '任务为空' };
    }
    if (Array.from(task).length > TASK_MAX_CHARS) {
      return { ok: false, phase: 'error', code: 'bad_request', text: `任务过长（上限 ${TASK_MAX_CHARS} 字）` };
    }
    if (task.includes('\0')) {
      return { ok: false, phase: 'error', code: 'bad_request', text: '任务含非法字符' };
    }
    if (current) {
      return { ok: false, phase: 'error', code: 'dsh_busy', text: '已有任务在跑，等它结束或先取消' };
    }

    const startedAt = Date.now();
    let plan;
    try {
      plan = buildSpawnPlan({ config: dispatchConfig, task });
    } catch (error) {
      logger.error('派活启动失败（子进程计划）', { error: error instanceof Error ? error.message : String(error) });
      return {
        ok: false,
        phase: 'error',
        code: 'dispatch_config',
        text: error instanceof Error ? error.message : String(error),
      };
    }

    if (dryRun) {
      logger.warn('派活处于 dry-run：只打印命令，不真的启动 dsh headless', { command: plan.display });
      return {
        ok: false,
        phase: 'error',
        code: 'dry_run',
        text: 'dry-run：不会真的执行（配置 dispatch.dryRun=false 后才会派活）',
        command: plan.display,
      };
    }

    logger.info('派活启动', { command: plan.display, delivery: dispatchConfig.taskDelivery ?? 'stdin', cwd: cwd ?? process.cwd() });

    return await new Promise((resolve) => {
      let settled = false;
      let child;
      try {
        child = spawnImpl(plan.file, plan.args, { ...plan.options, cwd, env: process.env, stdio: ['pipe', 'pipe', 'pipe'] });
      } catch (error) {
        logger.error('派活 spawn 失败', { error: error instanceof Error ? error.message : String(error) });
        resolve({
          ok: false,
          phase: 'error',
          code: 'spawn_failed',
          text: `启动 dsh 失败：${error instanceof Error ? error.message : String(error)}`,
          durationMs: Date.now() - startedAt,
        });
        return;
      }

      const decoder = new StringDecoder('utf8');
      let lineBuffer = '';
      let stderrTail = '';
      let sawEvent = false;
      /** 最近一次 working 进度发送时间（0 = 还没发过）。 */
      let lastProgressAt = 0;
      /** 粗粒度进度阶段：'' → 'run' → 'tool'；阶段变化允许立即补发一条。 */
      let progressStage = '';
      let progressTimer = null;

      // 任务只从 stdin 送进来（默认 taskDelivery="stdin"）：子进程不再读命令行上的用户输入。
      // 文档口径：`-` 位置参数 = 从 stdin 读任务，管道内容逐字（含换行）作为任务文本。
      if (child.stdin) {
        child.stdin.on('error', () => {
          /* 子进程提前退出会 EPIPE，结论由 close 事件给出 */
        });
        child.stdin.end(plan.stdinPayload ?? '');
      }

      const timer = setTimeout(() => {
        if (settled) return;
        logger.warn('派活超时，杀掉子进程树', { timeoutMs: dispatchConfig.timeoutMs });
        killTree(child);
        settle({
          ok: false,
          phase: 'error',
          code: 'dispatch_timeout',
          text: `任务超时（${Math.round((dispatchConfig.timeoutMs ?? 300000) / 1000)}s）已中止`,
        });
      }, dispatchConfig.timeoutMs ?? 300_000);
      // 故意不 unref：超时计时器必须在"除了它没有别的 handle"时也能把进程叫醒去杀子进程

      /** 当前 working 进度文案（刚启动 → 带秒数 → 有工具调用再带步数）。 */
      const buildWorkingProgress = () => {
        const snapshot = collector ? collector.snapshot() : { toolCalls: 0 };
        const elapsedMs = Math.max(0, Date.now() - startedAt);
        const elapsedSec = Math.floor(elapsedMs / 1000);
        const steps = Number(snapshot.toolCalls ?? 0) || 0;
        const base = elapsedSec > 0 ? `干活中… ${elapsedSec}s` : '干活中…';
        return {
          text: steps > 0 ? `${base}·${steps}步` : base,
          elapsedMs,
          steps,
          stage: steps > 0 ? 'tool' : 'run',
        };
      };

      /**
       * 给设备补发 working 进度（设备小屏，不许刷屏）。
       *
       * 节流规则：距上次发送 >= 2s，**或**粗粒度阶段变化（'run' → 'tool'，一次任务最多多一条）
       * 才真的发；因此任意两条 working 至少相隔 2s 是常态，最长每 2s 一条。
       * 收尾（done/error）不走这里，仍由 settle 发最后一条。
       */
      const postWorking = ({ force = false } = {}) => {
        if (settled) return;
        const progress = buildWorkingProgress();
        const now = Date.now();
        const stageChanged = progress.stage !== progressStage;
        if (!force && !stageChanged && now - lastProgressAt < WORKING_PROGRESS_INTERVAL_MS) return;
        lastProgressAt = now;
        progressStage = progress.stage;
        try {
          o.onProgress?.({ phase: 'working', text: progress.text, elapsedMs: progress.elapsedMs, steps: progress.steps });
        } catch (error) {
          logger.warn('进度回调抛错（已忽略）', { error: error instanceof Error ? error.message : String(error) });
        }
      };

      let collector = null;
      collector = createNdjsonCollector({
        onEvent: (event) => {
          sawEvent = true;
          // 事件只用来"催促"进度，真正的节流在 postWorking 里：事件再多也不会刷屏。
          postWorking();
          if (event.type === 'tool_call' && typeof event.tool === 'string') {
            logger.debug('派活工具调用', { tool: event.tool });
          }
        },
      });

      // 兜底节拍：事件稀疏（模型长时间思考）时也保证每 2 秒左右有一条进度，
      // 别让设备盯着"干活中…"干等 20 秒。
      progressTimer = setInterval(() => postWorking(), 1000);

      const handleLine = (line) => {
        const event = parseNdjsonLine(line);
        if (event === null) {
          if (line.trim() !== '') logger.debug('忽略非 NDJSON 行', { line: line.slice(0, 200) });
          return;
        }
        collector.push(event);
      };

      const settle = (resultPatch) => {
        if (settled) return;
        settled = true;
        clearTimeout(timer);
        if (progressTimer) clearInterval(progressTimer);
        progressTimer = null;
        current = null;
        const durationMs = Date.now() - startedAt;
        const result = { sessionId: '', ...resultPatch, durationMs };
        logger.info('派活结束', {
          ok: result.ok,
          phase: result.phase,
          code: result.code ?? null,
          durationMs,
          exitCode: result.exitCode ?? null,
          toolCalls: result.toolCalls ?? 0,
          textChars: typeof result.text === 'string' ? Array.from(result.text).length : 0,
        });
        try {
          o.onProgress?.({ phase: result.phase, text: result.text });
        } catch {
          /* 设备侧问题不影响结论 */
        }
        resolve(result);
      };

      current = {
        startedAt,
        cancel: () => {
          if (settled) return;
          logger.warn('派活被取消，杀掉子进程树');
          killTree(child);
          settle({ ok: false, phase: 'error', code: 'cancelled', text: '任务已取消' });
        },
        child,
      };

      // 子进程起来了就先给一条"干活中…"（刚启动文案），别让设备等第一行事件。
      postWorking({ force: true });

      child.stdout?.on('data', (chunk) => {
        lineBuffer += decoder.write(chunk);
        if (lineBuffer.length > EVENT_LINE_MAX_CHARS) {
          // 异常超长行：截断丢弃，避免内存被一条坏流撑爆
          lineBuffer = lineBuffer.slice(-EVENT_LINE_MAX_CHARS);
        }
        let idx;
        while ((idx = lineBuffer.indexOf('\n')) >= 0) {
          const line = lineBuffer.slice(0, idx).replace(/\r$/, '');
          lineBuffer = lineBuffer.slice(idx + 1);
          handleLine(line);
        }
      });

      child.stderr?.on('data', (chunk) => {
        const text = chunk.toString('utf8');
        stderrTail = (stderrTail + text).slice(-STDERR_TAIL_CHARS);
        for (const line of text.split(/\r?\n/)) {
          if (line.trim() !== '') logger.warn('dsh stderr', { line: line.trim().slice(0, 500) });
        }
      });

      child.on('error', (error) => {
        settle({
          ok: false,
          phase: 'error',
          code: 'spawn_failed',
          text: `子进程错误：${error instanceof Error ? error.message : String(error)}`,
        });
      });

      child.on('close', (code, signal) => {
        // 收尾：把解码器里剩的字节与最后一行不完整 JSON 也处理掉
        lineBuffer += decoder.end();
        if (lineBuffer.trim() !== '') handleLine(lineBuffer);
        const outcome = collector.finish({ exitCode: code ?? (signal ? 1 : 0), durationMs: Date.now() - startedAt });
        if (!outcome.ok && outcome.errors.length > 0) {
          settle({
            ok: false,
            phase: 'error',
            code: 'dispatch_failed',
            text: outcome.errors[0],
            exitCode: outcome.exitCode,
            stderrTail: stderrTail.trim(),
            sessionId: outcome.sessionId,
            toolCalls: outcome.toolCalls,
          });
          return;
        }
        // 凭证缺失要和"任务失败"分开报：这是**桥接的配置问题**，不是用户的活干砸了。
        // 实测首跑会得到 final.reason.error.code = "MISSING_CREDENTIAL"，
        // 因为 dsh headless 是**独立子进程**，拿不到桌面应用存在凭据服务里的 API Key，
        // 只能读环境变量。设备上必须能一眼看出"该去配 Key 了"，而不是显示派活失败。
        if (!outcome.ok && outcome.reasonError && isCredentialError(outcome.reasonError)) {
          settle({
            ok: false,
            phase: 'error',
            code: 'no_credential',
            text: '桥接缺少 DEEPSEEK_API_KEY：请在本机环境变量里配置后重启 bridge',
            detail: String(outcome.reasonError.message ?? ''),
            exitCode: outcome.exitCode,
            stderrTail: stderrTail.trim(),
            sessionId: outcome.sessionId,
            toolCalls: outcome.toolCalls,
          });
          return;
        }
        if (!outcome.ok && outcome.reasonError) {
          settle({
            ok: false,
            phase: 'error',
            code: 'dispatch_failed',
            text: String(outcome.reasonError.message ?? outcome.reasonError.code ?? '模型回合失败'),
            exitCode: outcome.exitCode,
            stderrTail: stderrTail.trim(),
            sessionId: outcome.sessionId,
            toolCalls: outcome.toolCalls,
          });
          return;
        }
        if (!outcome.ok && outcome.reasonKind === null && !sawEvent) {
          settle({
            ok: false,
            phase: 'error',
            code: 'dispatch_failed',
            text: stderrTail.trim().split('\n').slice(-1)[0] || `dsh 退出码 ${outcome.exitCode}，没有输出事件流`,
            exitCode: outcome.exitCode,
            stderrTail: stderrTail.trim(),
          });
          return;
        }
        settle({
          ok: outcome.ok,
          phase: outcome.phase,
          code: outcome.ok ? 'completed' : 'dispatch_failed',
          text: outcome.text,
          exitCode: outcome.exitCode,
          reasonKind: outcome.reasonKind,
          stderrTail: stderrTail.trim(),
          sessionId: outcome.sessionId,
          toolCalls: outcome.toolCalls,
        });
      });
    });
  }

  // 提前把「要起什么命令」算出来（--help / 日志 / 自测用；找不到 dsh 时返回错误说明而不是抛）
  function plannedCommand() {
    try {
      return { ok: true, ...buildSpawnPlan({ config: dispatchConfig, task: '<任务文本>' }) };
    } catch (error) {
      return { ok: false, error: error instanceof Error ? error.message : String(error) };
    }
  }

  return {
    run,
    cancel: () => current?.cancel(),
    isRunning: () => current !== null,
    plannedCommand,
    get dryRun() {
      return dryRun;
    },
  };
}
