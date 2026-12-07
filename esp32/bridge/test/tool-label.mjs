#!/usr/bin/env node
/**
 * 「设备气泡显示当前工具名」的自测：工具名 → 短标签映射、working 文案规则、collector 采集工具清单。
 *
 * 全部离线：不 spawn 真 dsh、不起服务、不联网（派活链路用注入的假子进程模拟 `--json` NDJSON）。
 *
 * 用法：`node esp32/bridge/test/tool-label.mjs`
 *
 * @module bridge/test/tool-label
 */

import assert from 'node:assert/strict';
import { EventEmitter } from 'node:events';
import {
  TASK_TOOLS_MAX,
  WORKING_TEXT_MAX_CP,
  countCodePoints,
  createDispatcher,
  createNdjsonCollector,
  formatWorkingText,
  missingToolLabel,
  toolLabel,
} from '../dispatch.mjs';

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

// ────────────────────────────── toolLabel：常见工具映射 ──────────────────────────────

/** 需求里的映射表 + DSH 真实工具名（取自安装包 @deepseek-ai/dsh-tool-* 的 name）。 */
const MAPPING_CASES = [
  ['read', '读文件'],
  ['Read', '读文件'],
  ['read_file', '读文件'],
  ['ReadFile', '读文件'],
  ['read_image', '看图片'],
  ['write', '改文件'],
  ['edit', '改文件'],
  ['apply_patch', '改文件'],
  ['str_replace_editor', '改文件'],
  ['list', '找文件'],
  ['ls', '找文件'],
  ['glob', '找文件'],
  ['find', '找文件'],
  ['grep', '搜索'],
  ['search', '搜索'],
  ['codebase_search', '搜索'],
  ['shell', '跑命令'],
  ['bash', '跑命令'],
  ['exec', '跑命令'],
  ['terminal', '跑命令'],
  ['pwsh', '跑命令'],
  ['terminal_open', '跑命令'],
  ['web_search', '联网查'],
  ['webSearch', '联网查'],
  ['web_fetch', '抓网页'],
  ['fetch', '抓网页'],
  ['curl', '抓网页'],
  ['mcp__github__read_file', '读文件'],
  ['mcp__browser__web_search', '联网查'],
  ['MCP__CS__apply_patch', '改文件'],
];

await test(`toolLabel：${MAPPING_CASES.length} 个常见工具名映射到 2~4 个汉字`, () => {
  const rows = [];
  for (const [name, expected] of MAPPING_CASES) {
    const actual = toolLabel(name);
    assert.equal(actual, expected, `${name} 应映射为 ${expected}，实际 ${JSON.stringify(actual)}`);
    assert.match(actual, /^[\u4e00-\u9fa5]{2,4}$/u, `${name} 的标签必须是 2~4 个汉字（设备气泡要短）`);
    rows.push(`${name}→${actual}`);
  }
  console.log(`      映射表：${rows.join('  ')}`);
  return `${rows.length} 项全中，最长 ${Math.max(...MAPPING_CASES.map(([, e]) => countCodePoints(e)))} 汉字`;
});

await test('toolLabel：大小写 / mcp__server__tool / 驼峰都先归一化再匹配', () => {
  assert.equal(toolLabel('mcp__server__Read_File'), '读文件');
  assert.equal(toolLabel('mcp__server__readFile'), '读文件');
  assert.equal(toolLabel('WebFetch'), '抓网页');
  assert.equal(toolLabel('codebaseSearch'), '搜索');
  assert.equal(toolLabel('fs.read_file'), '读文件', 'namespace.tool 取最后一段');
  return 'mcp / 驼峰 / 命名空间';
});

await test('toolLabel：未知工具按 ASCII 截 ≤6 字符；纯中文/空值 → 空串（表示“不知道”）', () => {
  const unknown = [
    ['todo_write', 'todowr'],
    ['screenshot', 'screen'],
    ['someReallyLongToolName', 'somere'],
    ['x', 'x'],
  ];
  const rows = [];
  for (const [name, expected] of unknown) {
    const actual = toolLabel(name);
    assert.equal(actual, expected, `${name} → ${JSON.stringify(actual)}`);
    assert.ok(actual.length <= 6, `${name} 的 ASCII 标签最多 6 字符`);
    assert.match(actual, /^[a-z0-9]*$/u, `${name} 的退化标签只能是 ASCII`);
    rows.push(`${name}→${actual || '""'}`);
  }
  for (const empty of ['', '   ', null, undefined, '中文工具', '🚀']) {
    assert.equal(toolLabel(empty), '', `${JSON.stringify(empty)} 必须返回空串`);
  }
  console.log(`      未知名：${rows.join('  ')}；空值/纯中文/emoji → ""`);
  return '退化标签 + 空串';
});

// ────────────────────────────── formatWorkingText ──────────────────────────────

await test('working 文案：刚启动 / 只带秒数 / 带工具名 / 工具名不可知退回步数', () => {
  const cases = [
    [{ elapsedMs: 0, steps: 0 }, '干活中…'],
    [{ elapsedMs: 400, steps: 0 }, '干活中…'],
    [{ elapsedMs: 12_300, steps: 0 }, '干活中… 12s'],
    [{ elapsedMs: 12_300, steps: 3, toolLabel: '读文件' }, '干活中… 12s·读文件'],
    [{ elapsedMs: 12_300, steps: 3, toolLabel: '改文件' }, '干活中… 12s·改文件'],
    [{ elapsedMs: 12_300, steps: 3, toolLabel: '' }, '干活中… 12s·3步'],
    [{ elapsedMs: 500, steps: 1, toolLabel: '读文件' }, '干活中… 1s·读文件'],
    [{ elapsedMs: 300_000, steps: 7, toolLabel: missingToolLabel(7) }, '干活中… 300s·7步'],
  ];
  const rows = [];
  for (const [input, expected] of cases) {
    const actual = formatWorkingText(input);
    assert.equal(actual, expected, `输入 ${JSON.stringify(input)} → ${JSON.stringify(actual)}`);
    assert.ok(
      countCodePoints(actual) <= WORKING_TEXT_MAX_CP,
      `${JSON.stringify(actual)} 超过 ${WORKING_TEXT_MAX_CP} 码点`,
    );
    rows.push(actual);
  }
  console.log(`      文案：${rows.join('  |  ')}`);
  return `全部 ≤ ${WORKING_TEXT_MAX_CP} 码点`;
});

// ────────────────────────────── collector：采集工具清单 ──────────────────────────────

/** 造一条 tool_call 事件（字段与 DSH headless json-stream 的真实形状一致）。 */
const toolCall = (tool, callId = `c-${tool}`) => ({ type: 'tool_call', callId, tool, input: {} });

await test('collector：tools 去重、按首次出现顺序、最多 4 个；lastToolLabel 取最近一次', () => {
  const collector = createNdjsonCollector();
  collector.push({ type: 'session', sessionId: 's1' });
  collector.push(toolCall('read'));
  collector.push(toolCall('grep'));
  collector.push(toolCall('read')); // 重复 → 去重
  const mid = collector.snapshot();
  assert.deepEqual(mid.tools, ['读文件', '搜索']);
  assert.equal(mid.lastToolLabel, '读文件');
  assert.equal(mid.toolCalls, 3);

  collector.push(toolCall('write'));
  collector.push(toolCall('glob'));
  collector.push(toolCall('web_search')); // 第 5 个 → 只留前 4 个
  const out = collector.finish({ exitCode: 0 });
  assert.deepEqual(out.tools, ['读文件', '搜索', '改文件', '找文件']);
  assert.ok(out.tools.length <= TASK_TOOLS_MAX);
  assert.equal(out.lastTool, 'web_search');
  assert.equal(out.lastToolLabel, '联网查');
  return `tools=${JSON.stringify(out.tools)}`;
});

await test('collector：tool_call 只有 callId 没有工具名 → 退化成「调用工具 #N」，不进 tools', () => {
  const collector = createNdjsonCollector();
  collector.push({ type: 'tool_call', callId: 'c1' });
  const snapshot = collector.snapshot();
  assert.equal(snapshot.lastToolLabel, '调用工具 #1');
  collector.push(toolCall('read', 'c2'));
  assert.equal(collector.snapshot().lastToolLabel, '读文件');
  const out = collector.finish({ exitCode: 0 });
  assert.deepEqual(out.tools, ['读文件'], '退化标签不算真实工具');
  return `lastToolLabel→${snapshot.lastToolLabel}`;
});

await test('collector：没有工具调用 → tools=[]、lastToolLabel=""（working 保持老步数文案）', () => {
  const collector = createNdjsonCollector();
  collector.push({ type: 'text', text: '直接回答' });
  const out = collector.finish({ exitCode: 0 });
  assert.deepEqual(out.tools, []);
  assert.equal(out.lastToolLabel, '');
  assert.equal(out.lastTool, '');
  return 'tools=[]';
});

// ────────────────────────────── 派活链路：工具名真的进 working 文案 ──────────────────────────────

/** 与 dispatch-dry-run.mjs 同款的假子进程（绝不 spawn 真 dsh）：按时间表喂 NDJSON。 */
function makeFakeSpawn({ schedule = [], closeAtMs = 1500 } = {}) {
  let child = null;
  const spawnImpl = () => {
    child = new EventEmitter();
    child.stdout = new EventEmitter();
    child.stderr = new EventEmitter();
    child.stdin = { on() {}, end() {} };
    child.pid = 5150;
    child.killed = false;
    child.exitCode = null;
    child.kill = () => {
      child.killed = true;
    };
    setTimeout(() => {
      child.stdout.emit('data', Buffer.from(`${JSON.stringify({ type: 'session', sessionId: 's-tool' })}\n`));
    }, 10);
    for (const { atMs, lines } of schedule) {
      setTimeout(() => {
        for (const line of lines) child.stdout.emit('data', Buffer.from(`${line}\n`));
      }, atMs);
    }
    setTimeout(() => {
      child.exitCode = 0;
      child.emit('close', 0, null);
    }, closeAtMs);
    return child;
  };
  return { spawnImpl, get child() { return child; } };
}

const BASE_DISPATCH = {
  bin: 'dsh',
  permissionMode: 'workspace-write',
  approvalPolicy: 'never',
  timeoutMs: 60_000,
  taskDelivery: 'stdin',
  dryRun: false,
};

await test('派活链路：tool_call 到达后 working.text 带工具名，done 结果带 tools', async () => {
  const fake = makeFakeSpawn({
    schedule: [
      {
        atMs: 700, // 距"刚启动"那条 > 500ms 的阶段变化间隔 → 应该立刻补发一条带工具名的
        lines: [
          JSON.stringify(toolCall('read', 'c1')),
          JSON.stringify({ type: 'tool_result', callId: 'c1', status: 'completed', result: 'ok' }),
        ],
      },
      {
        atMs: 1300, // 工具名变了 → 再补一条（节流允许，但不会每条事件都发）
        lines: [
          JSON.stringify(toolCall('edit', 'c2')),
          JSON.stringify({ type: 'tool_result', callId: 'c2', status: 'completed', result: 'ok' }),
        ],
      },
      {
        atMs: 1500,
        lines: [JSON.stringify({ type: 'final', sessionId: 's-tool', reason: { kind: 'completed' }, text: '看完也改完了。' })],
      },
    ],
    closeAtMs: 1700,
  });
  const dispatcher = createDispatcher({ dispatchConfig: BASE_DISPATCH, spawnImpl: fake.spawnImpl });
  const progress = [];
  const result = await dispatcher.run({ task: '看看 README 再改一处', confirm: true, onProgress: (p) => progress.push(p) });

  const working = progress.filter((p) => p.phase === 'working').map((p) => p.text);
  assert.ok(
    working.some((text) => text.includes('·读文件')),
    `working 文案里必须出现工具名，实际收到：${JSON.stringify(working)}`,
  );
  assert.ok(
    working.some((text) => text.includes('·改文件')),
    `最新工具名应替换旧名，实际收到：${JSON.stringify(working)}`,
  );
  for (const text of working) {
    assert.ok(countCodePoints(text) <= WORKING_TEXT_MAX_CP, `working 文案超长：${JSON.stringify(text)}`);
  }
  // 工具名变化只允许"提前补发"，不能变成每个事件一条：3 个事件批次只应多发 2 条（读、改）
  assert.ok(working.length <= 4, `working 被刷屏了：${JSON.stringify(working)}`);
  assert.equal(result.ok, true, `派活应成功：${JSON.stringify(result)}`);
  assert.deepEqual(result.tools, ['读文件', '改文件'], `done.tools 不对：${JSON.stringify(result.tools)}`);
  assert.equal(result.toolCalls, 2);
  console.log(`      working 序列：${working.join('  →  ')}`);
  console.log(`      done.tools：${JSON.stringify(result.tools)}`);
  return `${working.length} 条 working，2 个工具标签`;
});

// ────────────────────────────── 收尾 ──────────────────────────────

const failed = results.filter((r) => !r.ok);
console.log('\n══════════════════════════════════════════');
console.log(`结果：${results.length - failed.length}/${results.length} 通过`);
if (failed.length > 0) {
  console.log(`失败：${failed.map((r) => r.name).join('、')}`);
  process.exit(1);
}
console.log('tool-label: 全部通过 ✅（映射 / working 文案 / done.tools）');
process.exit(0);
