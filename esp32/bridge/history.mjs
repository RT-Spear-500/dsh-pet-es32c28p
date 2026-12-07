/**
 * 派活历史：最近 N 条派活记录的「内存 + JSONL 追加」两件套。
 *
 * 为什么要有它：设备只有 320×240，派活结果只能显示百来字摘要，用户看不到全文；
 * bridge 这边留一份完整记录，配 `panel.mjs` 的 HTTP 面板在手机/另一台电脑上看。
 *
 * 设计约束：
 * - **只在内存里保留最近 50 条**（面板够用，内存不涨），文件用**追加写**（进程崩了也不丢）；
 * - 启动时读文件**最后 50 条**回填内存；文件不存在就创建一个空文件；
 * - 文件路径固定 `esp32/bridge/dispatch-history.jsonl`，已写进仓库根 `.gitignore`
 *   （里面是用户的任务原文与结果，属于本地数据，不入库）；
 * - 记录里 `resultText` **保留全文不截断**；给设备的摘要另存 `summary`；
 * - 历史写盘失败**绝不能影响派活本身**：只 WARN 一次，之后继续只留内存。
 *
 * @module bridge/history
 */

import { randomBytes } from 'node:crypto';
import { appendFileSync, existsSync, mkdirSync, readFileSync, writeFileSync } from 'node:fs';
import path from 'node:path';
import { BRIDGE_DIR } from './config.mjs';

/** 内存里保留的记录条数。 */
export const HISTORY_MAX_RECORDS = 50;
/** 记录文件名（在 bridge/ 下，已 gitignore）。 */
export const HISTORY_FILE_NAME = 'dispatch-history.jsonl';
/** 默认记录文件路径。 */
export const DEFAULT_HISTORY_PATH = path.join(BRIDGE_DIR, HISTORY_FILE_NAME);

/** 把任意值收窄成 ISO 时间串；非法输入用当前时间兜底。 */
function toIsoString(value) {
  if (typeof value === 'string') {
    const parsed = Date.parse(value);
    if (!Number.isNaN(parsed)) return new Date(parsed).toISOString();
  }
  return new Date().toISOString();
}

/** 非负整数收窄。 */
function toCount(value) {
  const n = Number(value);
  return Number.isFinite(n) && n > 0 ? Math.round(n) : 0;
}

/** 字符串收窄。 */
function toText(value) {
  return typeof value === 'string' ? value : value === undefined || value === null ? '' : String(value);
}

/**
 * 工具短标签列表收窄：只留非空字符串、去重、保持首次出现顺序。
 *
 * 调用方（dispatch.mjs 的 collector）已经限成 ≤4 个；这里再兜一个 8 的上限，
 * 防止以后从旧记录/别处灌进来的数据把 JSONL 撑大。
 *
 * @param {unknown} value
 * @returns {readonly string[]}
 */
function toToolList(value) {
  if (!Array.isArray(value)) return Object.freeze([]);
  const seen = new Set();
  for (const item of value) {
    if (typeof item !== 'string') continue;
    const label = item.trim();
    if (label === '') continue;
    seen.add(label);
    if (seen.size >= 8) break;
  }
  return Object.freeze([...seen]);
}

/**
 * 造一个派活历史存储。
 *
 * @param {object} [opts]
 * @param {string} [opts.filePath=DEFAULT_HISTORY_PATH] - JSONL 文件路径（测试注入临时目录）。
 * @param {number} [opts.max=HISTORY_MAX_RECORDS] - 内存里保留的条数。
 * @param {object} [opts.logger] - 日志（info/warn/debug/error）。
 * @returns {object} {load, append, list, size, revision, path, max}
 */
export function createDispatchHistory(opts = {}) {
  const filePath =
    typeof opts.filePath === 'string' && opts.filePath !== '' ? path.resolve(opts.filePath) : DEFAULT_HISTORY_PATH;
  const max = Number.isInteger(opts.max) && opts.max > 0 ? opts.max : HISTORY_MAX_RECORDS;
  const logger = opts.logger ?? { info() {}, warn() {}, debug() {}, error() {} };
  /** 记录按"旧 → 新"排列；面板取 list() 时反转成"新 → 旧"。 */
  const records = [];
  /** 内容版本号：面板用它判断"要不要重绘表格"（用户展开的 <details> 不被无谓刷新收起）。 */
  let revision = 0;
  let persistFailed = false;

  /** 只留最近 max 条。 */
  function trim() {
    while (records.length > max) records.shift();
  }

  /**
   * 启动回填：读文件里最后 max 条合法 JSON 行；文件不存在则创建空文件。
   *
   * @returns {{loaded: number, created: boolean, badLines: number}} 回填结果。
   */
  function load() {
    let created = false;
    try {
      mkdirSync(path.dirname(filePath), { recursive: true });
      if (!existsSync(filePath)) {
        writeFileSync(filePath, '', 'utf8');
        created = true;
      }
    } catch (error) {
      logger.warn('派活记录文件创建失败（面板仍可用，只是不落盘）', {
        filePath,
        error: error instanceof Error ? error.message : String(error),
      });
      return { loaded: 0, created: false, badLines: 0 };
    }

    let text = '';
    try {
      text = readFileSync(filePath, 'utf8');
    } catch (error) {
      logger.warn('派活记录文件读取失败（本次以空历史启动）', {
        filePath,
        error: error instanceof Error ? error.message : String(error),
      });
      return { loaded: 0, created, badLines: 0 };
    }

    let badLines = 0;
    const parsed = [];
    for (const line of text.split(/\r?\n/)) {
      if (line.trim() === '') continue;
      try {
        const record = JSON.parse(line);
        if (record && typeof record === 'object' && !Array.isArray(record)) parsed.push(record);
        else badLines += 1;
      } catch {
        badLines += 1; // 半行/坏行跳过，不让一行坏 JSON 拖垮整份历史
      }
    }
    records.length = 0;
    records.push(...parsed.slice(-max));
    revision += 1;
    if (badLines > 0) logger.warn('派活记录文件里有坏行（已跳过）', { filePath, badLines });
    logger.info('派活历史已加载', {
      filePath,
      lines: parsed.length,
      kept: records.length,
      max,
      created,
    });
    return { loaded: records.length, created, badLines };
  }

  /**
   * 追加一条记录（内存 + 文件）。字段均做了收窄，调用方不用自己洗数据。
   *
   * @param {object} entry
   * @param {string} [entry.id] - 不传则生成短随机 id。
   * @param {string} entry.startedAt - 开始时间（ISO）。
   * @param {string} entry.finishedAt - 结束时间（ISO）。
   * @param {string} entry.task - 任务原文。
   * @param {boolean} entry.ok - 是否成功。
   * @param {string} [entry.code] - 结论码（completed / dispatch_timeout / …）。
   * @param {number} [entry.durationMs]
   * @param {number} [entry.toolCalls]
   * @param {string[]} [entry.tools] - 本次派活用过的工具短标签（如 ["读文件","搜索"]；去重、≤4 个）。
   * @param {number} [entry.textChars] - 原始结果字数（码点）。
   * @param {string} [entry.resultText] - 原始结果全文（不截断）。
   * @param {string} [entry.summary] - 给设备的摘要（summarizeTaskText 的结果）。
   * @returns {object} 落库后的记录（含最终 id）。
   */
  function append(entry = {}) {
    const record = Object.freeze({
      // 短随机 id 足够面板里认行；不跨进程合并，不需要全局唯一
      id: typeof entry.id === 'string' && entry.id !== '' ? entry.id : randomBytes(3).toString('hex'),
      startedAt: toIsoString(entry.startedAt),
      finishedAt: toIsoString(entry.finishedAt),
      task: toText(entry.task),
      ok: entry.ok === true,
      code: toText(entry.code),
      durationMs: toCount(entry.durationMs),
      toolCalls: toCount(entry.toolCalls),
      // 用了哪些工具（设备短标签，如 ["读文件","搜索"]）：面板/以后的历史 UI 用
      tools: toToolList(entry.tools),
      textChars: toCount(entry.textChars),
      resultText: toText(entry.resultText),
      summary: toText(entry.summary),
    });
    records.push(record);
    trim();
    revision += 1;

    try {
      appendFileSync(filePath, `${JSON.stringify(record)}\n`, 'utf8');
    } catch (error) {
      // 落盘失败不是派活失败：只提示一次，面板继续用内存里的记录。
      if (!persistFailed) {
        persistFailed = true;
        logger.warn('派活记录写盘失败（后续只保留内存）', {
          filePath,
          error: error instanceof Error ? error.message : String(error),
        });
      }
    }
    return record;
  }

  return {
    load,
    append,
    /** 记录列表（新 → 旧，面板直接用）。 */
    list: () => [...records].reverse(),
    size: () => records.length,
    /** 内容版本号：每次 load/append 递增。 */
    revision: () => revision,
    path: filePath,
    max,
  };
}
