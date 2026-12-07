#!/usr/bin/env node
/**
 * 派活回馈的自测：摘要函数 / 派活历史 / 面板 HTML / `ui` 配置钳制。
 *
 * 全是纯函数与临时目录操作：**不起服务、不 spawn dsh、不联网**，可以在任何机器上跑。
 * 端到端（设备消息形状）仍由 `fake-device.mjs` 与手工冒烟覆盖。
 *
 * 用法：`node esp32/bridge/test/dispatch-feedback.mjs`
 *
 * @module bridge/test/dispatch-feedback
 */

import assert from 'node:assert/strict';
import { existsSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import path from 'node:path';
import { normalizeConfig } from '../config.mjs';
import {
  TASK_RESULT_SUMMARY_MAX_CP,
  WORKING_PROGRESS_INTERVAL_MS,
  summarizeTaskText,
} from '../dispatch.mjs';
import { createDispatchHistory } from '../history.mjs';
import {
  PANEL_REFRESH_MS,
  clipCodePoints,
  escapeHtml,
  formatDuration,
  formatLocalTime,
  renderPanelHtml,
} from '../panel.mjs';

const results = [];
function pass(name, detail) {
  results.push({ ok: true, name });
  console.log(`PASS  ${name}${detail ? `  ${detail}` : ''}`);
}
function fail(name, detail) {
  results.push({ ok: false, name, detail });
  console.log(`FAIL  ${name}  ${detail ?? ''}`);
}
async function test(name, fn) {
  try {
    const detail = await fn();
    pass(name, typeof detail === 'string' ? detail : undefined);
  } catch (error) {
    fail(name, error instanceof Error ? error.message : String(error));
  }
}

const quietLogger = { info() {}, warn() {}, debug() {}, error() {} };
const cpLen = (s) => Array.from(String(s)).length;

// ────────────────────────────── 摘要函数 ──────────────────────────────

await test('摘要：短句原样保留', () => {
  assert.equal(summarizeTaskText('工单已完成'), '工单已完成');
  return '工单已完成';
});

await test('摘要：markdown 装饰被清掉，标题段跳过取第一段正文', () => {
  const input = [
    '## 总结',
    '',
    '**已经修好了**，改动如下：',
    '',
    '- `dispatch.mjs` 增加进度',
    '- `ws.mjs` 换摘要',
  ].join('\n');
  const output = summarizeTaskText(input);
  assert.equal(output, '已经修好了，改动如下：');
  return JSON.stringify(output);
});

await test('摘要：第一段优先（不把两段拼在一起）', () => {
  assert.equal(summarizeTaskText('第一段。\n\n第二段内容。'), '第一段。');
  return '第一段。';
});

await test('摘要：段落内换行/连续空白压成单个空格，行首 - 去掉', () => {
  assert.equal(summarizeTaskText('- 第一项\n- 第二项\n\n结尾'), '第一项 第二项');
  assert.equal(summarizeTaskText('第一行\n第二行   第三行'), '第一行 第二行 第三行');
  return '空白压缩 + 列表符号';
});

await test('摘要：长段落按码点截断到 100，优先切在逗号/句号后并补 …', () => {
  const input = '这是一段很长很长的文字，'.repeat(30);
  const output = summarizeTaskText(input);
  assert.ok(cpLen(output) <= TASK_RESULT_SUMMARY_MAX_CP, `实际 ${cpLen(output)} 码点`);
  assert.ok(output.endsWith('…'), '截断必须补省略号');
  assert.ok(input.startsWith(output.slice(0, -1)), '截断必须保留原文前缀（不能从句子中间重排）');
  assert.equal(Array.from(output).at(-2), '，', '应切在逗号之后');
  return `${cpLen(input)} 码点 → ${cpLen(output)} 码点`;
});

await test('摘要：超长无标点 → 硬切（结果仍 ≤ maxCp）', () => {
  const output = summarizeTaskText('A'.repeat(150), 50);
  assert.equal(output, `${'A'.repeat(49)}…`);
  assert.equal(cpLen(output), 50);
  return `150 → ${cpLen(output)} 码点`;
});

await test('摘要：maxCp 很小时只硬切、不越界', () => {
  assert.equal(summarizeTaskText('短句。后面还有', 4), '短句。…');
  assert.equal(cpLen(summarizeTaskText('短句。后面还有', 4)), 4);
  assert.equal(summarizeTaskText('abc', 0), '');
  return '小上限不越界';
});

await test('摘要：空文本/纯空白 → 空串', () => {
  assert.equal(summarizeTaskText(''), '');
  assert.equal(summarizeTaskText('   \n\n  '), '');
  assert.equal(summarizeTaskText(null), '');
  return '空安全';
});

await test('摘要：粗体/行内代码/链接只留文字', () => {
  assert.equal(summarizeTaskText('**完成**：`a.mjs` 以及 [说明](https://example.com)'), '完成：a.mjs 以及 说明');
  return 'markdown 清理';
});

// ────────────────────────────── 派活历史 ──────────────────────────────

await test('历史：文件不存在时创建空文件；append 落盘；内存只留最近 max 条', () => {
  const dir = mkdtempSync(path.join(tmpdir(), 'bridge-history-'));
  try {
    const filePath = path.join(dir, 'dispatch-history.jsonl');
    const history = createDispatchHistory({ filePath, max: 3, logger: quietLogger });
    const firstLoad = history.load();
    assert.equal(firstLoad.created, true);
    assert.equal(existsSync(filePath), true);
    assert.equal(history.size(), 0);

    for (let i = 1; i <= 4; i += 1) {
      history.append({
        id: `r${i}`,
        startedAt: `2026-01-0${i}T00:00:00.000Z`,
        finishedAt: `2026-01-0${i}T00:00:20.000Z`,
        task: `任务${i}`,
        ok: i % 2 === 0,
        code: i % 2 === 0 ? 'completed' : 'dispatch_failed',
        durationMs: 20_400,
        toolCalls: i,
        textChars: 887,
        resultText: '结果全文'.repeat(i),
        summary: `摘要${i}`,
      });
    }
    assert.equal(history.size(), 3, '内存只留 max 条');
    const list = history.list();
    assert.equal(list[0].id, 'r4', 'list() 新 → 旧');
    assert.equal(list.map((r) => r.id).join(','), 'r4,r3,r2');
    const rev = history.revision();
    assert.ok(rev > 0);

    // 重新加载：从文件回填最后 3 条，字段（含全文）完整保留
    const reloaded = createDispatchHistory({ filePath, max: 3, logger: quietLogger });
    assert.equal(reloaded.load().loaded, 3);
    const back = reloaded.list();
    assert.equal(back[0].id, 'r4');
    assert.equal(back[0].resultText, '结果全文'.repeat(4), 'resultText 必须全文回填，不截断');
    assert.equal(back[1].task, '任务3');
    assert.equal(back[1].ok, false);
    assert.equal(back[1].code, 'dispatch_failed');
    assert.equal(back[1].durationMs, 20_400);
    assert.equal(back[1].toolCalls, 3);
    assert.equal(back[1].textChars, 887);
    return `文件行数=${readFileSync(filePath, 'utf8').trim().split('\n').length}`;
  } finally {
    rmSync(dir, { recursive: true, force: true });
  }
});

await test('历史：坏行跳过、不影响合法记录加载', () => {
  const dir = mkdtempSync(path.join(tmpdir(), 'bridge-history-bad-'));
  try {
    const filePath = path.join(dir, 'dispatch-history.jsonl');
    const good = JSON.stringify({
      id: 'ok1',
      startedAt: '2026-01-01T00:00:00.000Z',
      finishedAt: '2026-01-01T00:00:01.000Z',
      task: 't',
      ok: true,
      code: 'completed',
      durationMs: 1,
      toolCalls: 0,
      textChars: 1,
      resultText: 'x',
      summary: 'x',
    });
    writeFileSync(filePath, `${good}\n{坏行\n\n${good}\n`, 'utf8');
    const history = createDispatchHistory({ filePath, max: 50, logger: quietLogger });
    const outcome = history.load();
    assert.equal(outcome.badLines, 1);
    assert.equal(history.size(), 2);
    return `跳过坏行 ${outcome.badLines} 行，保留 ${history.size()} 条`;
  } finally {
    rmSync(dir, { recursive: true, force: true });
  }
});

// ────────────────────────────── 面板 ──────────────────────────────

const PANEL_TOKEN = '0123456789abcdef0123456789abcdef';

function samplePanelHtml() {
  return renderPanelHtml({
    token: PANEL_TOKEN,
    now: '2026-01-01T00:00:03.000Z',
    bridge: {
      version: '0.1.0',
      dshOk: true,
      devices: 1,
      say: '主人的活干完了',
      dispatch: { running: false, dryRun: true },
    },
    dispatches: [
      {
        id: 'abc123',
        startedAt: '2026-01-01T00:00:00.000Z',
        finishedAt: '2026-01-01T00:00:20.400Z',
        task: '把 <script>alert(1)</script> 修好',
        ok: false,
        code: 'dispatch_failed',
        durationMs: 20_400,
        toolCalls: 5,
        textChars: 887,
        resultText: '<b>危险</b>\n第二行 & 符号',
        summary: '把 alert 修好',
      },
    ],
  });
}

await test('面板：自包含 HTML（含派活/刷新脚本，无外链资源）', () => {
  const html = samplePanelHtml();
  assert.match(html, /^<!doctype html>/i);
  assert.match(html, /派活记录/);
  assert.match(html, /派活/);
  assert.ok(html.includes(`var REFRESH_MS = ${PANEL_REFRESH_MS}`), '应有 3 秒自动刷新');
  assert.ok(html.includes('setInterval(tick, REFRESH_MS)'), '应定时刷新');
  assert.ok(html.includes("fetch(DATA_URL"), '应 fetch /panel.json 刷新');
  assert.doesNotMatch(html, /<script[^>]+src=/i, '不得引外链脚本');
  assert.doesNotMatch(html, /<link[^>]+href=/i, '不得引外链样式');
  assert.doesNotMatch(html, /https?:\/\//i, '自包含页面不该出现外网地址');
  return `${html.length} 字节`;
});

await test('面板：任务/结果文本全部 HTML 转义（XSS 防线）', () => {
  const html = samplePanelHtml();
  assert.ok(!html.includes('<script>alert(1)</script>'), '任务原文不得原样进 HTML');
  assert.ok(html.includes('&lt;script&gt;alert(1)&lt;/script&gt;'));
  assert.ok(!html.includes('<b>危险</b>'), '结果全文不得原样进 HTML');
  assert.ok(html.includes('&lt;b&gt;危险&lt;/b&gt;'));
  assert.ok(html.includes('&amp; 符号'));
  return '任务与全文均已转义';
});

await test('面板：表格字段（时间/任务截断/✅❌/耗时/步数/字数/details 全文）', () => {
  const html = samplePanelHtml();
  assert.match(html, /\d\d-\d\d \d\d:\d\d:\d\d/, '应有本地时间');
  assert.match(html, /20\.4s/, '耗时应格式化');
  assert.ok(html.includes('<td>5</td>'), '应有工具步数');
  assert.ok(html.includes('<td>887</td>'), '应有字数');
  assert.ok(html.includes('<details><summary>全文</summary><pre>'), '每行应能展开全文');
  assert.ok(html.includes('❌'), '失败记录应显示 ❌');
  assert.ok(html.includes('dispatch_failed'), '失败码应显示');
  // 任务截断到 40 码点（原文 27 码点，不截断），title 里放全文
  const longTask = '很长'.repeat(30);
  const longHtml = renderPanelHtml({ token: PANEL_TOKEN, dispatches: [{ task: longTask, ok: true, resultText: 'x' }] });
  const summaryText = clipCodePoints(longTask, 40);
  assert.equal(cpLen(summaryText), 41, '40 码点 + 省略号');
  assert.ok(longHtml.includes(`title="${longTask}"`), 'title 里应是全文');
  assert.ok(longHtml.includes(summaryText));
  return '表格字段齐全';
});

await test('面板：空记录时给占位行，不崩', () => {
  const html = renderPanelHtml({ token: PANEL_TOKEN, dispatches: [], bridge: {} });
  assert.match(html, /还没有派活记录/);
  return '空态 OK';
});

await test('面板小工具：escapeHtml / clipCodePoints / formatDuration / formatLocalTime', () => {
  assert.equal(escapeHtml(`<a "x" 'y' & z>`), '&lt;a &quot;x&quot; &#39;y&#39; &amp; z&gt;');
  assert.equal(clipCodePoints('一二三四五', 3), '一二三…');
  assert.equal(clipCodePoints('abc', 10), 'abc');
  assert.equal(formatDuration(860), '860ms');
  assert.equal(formatDuration(20_400), '20.4s');
  assert.equal(formatDuration(80_000), '1m20s');
  assert.equal(formatDuration(null), '—');
  assert.match(formatLocalTime('2026-01-01T00:00:00.000Z'), /^\d\d-\d\d \d\d:\d\d:\d\d$/);
  assert.equal(formatLocalTime('不是时间'), '不是时间');
  return '工具函数 OK';
});

// ────────────────────────────── config.ui（固件契约） ──────────────────────────────

const BASE_RAW = {
  token: '0'.repeat(32),
  bindIp: '127.0.0.1',
  port: 0,
  audio: { enabled: false },
  log: { level: 'silent' },
};

await test('config.ui：缺省 10000 / 500，可被 config.local.json 覆盖', () => {
  const defaults = normalizeConfig({ ...BASE_RAW });
  assert.equal(defaults.ui.pageHoldMs, 10_000);
  assert.equal(defaults.ui.pageHoldPerCharMs, 500);
  assert.ok(Object.isFrozen(defaults.ui));
  const custom = normalizeConfig({ ...BASE_RAW, ui: { pageHoldMs: 12_345, pageHoldPerCharMs: 800 } });
  assert.equal(custom.ui.pageHoldMs, 12_345);
  assert.equal(custom.ui.pageHoldPerCharMs, 800);
  return `默认 ${defaults.ui.pageHoldMs}/${defaults.ui.pageHoldPerCharMs}，覆盖生效`;
});

await test('config.ui：钳制 pageHoldMs [1500,60000]、pageHoldPerCharMs [0,2000]，非法值回默认', () => {
  const low = normalizeConfig({ ...BASE_RAW, ui: { pageHoldMs: 100, pageHoldPerCharMs: -5 } });
  assert.equal(low.ui.pageHoldMs, 1_500);
  assert.equal(low.ui.pageHoldPerCharMs, 0);
  const high = normalizeConfig({ ...BASE_RAW, ui: { pageHoldMs: 999_999, pageHoldPerCharMs: 9_999 } });
  assert.equal(high.ui.pageHoldMs, 60_000);
  assert.equal(high.ui.pageHoldPerCharMs, 2_000);
  const bad = normalizeConfig({ ...BASE_RAW, ui: { pageHoldMs: '很久', pageHoldPerCharMs: 1.5 } });
  assert.equal(bad.ui.pageHoldMs, 10_000);
  assert.equal(bad.ui.pageHoldPerCharMs, 500);
  return '钳制 + 回默认';
});

// ────────────────────────────── 小检查 ──────────────────────────────

await test('进度节流间隔常量是 2000ms（需求：最多每 2 秒一条）', () => {
  assert.equal(WORKING_PROGRESS_INTERVAL_MS, 2000);
  return '2000ms';
});

const failed = results.filter((r) => !r.ok);
console.log('\n══════════════════════════════════════════');
console.log(`结果：${results.length - failed.length}/${results.length} 通过`);
if (failed.length > 0) {
  console.log(`失败：${failed.map((r) => r.name).join('、')}`);
  process.exit(1);
}
console.log('dispatch-feedback: 全部通过 ✅（摘要/历史/面板/ui 钳制）');
process.exit(0);
