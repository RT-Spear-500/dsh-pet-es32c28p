#!/usr/bin/env node
/**
 * 派活器的自测：**绝不真的 spawn `dsh`**，全部用注入的假子进程。
 *
 * 为什么必须这样测：第一次真的跑 `dsh --profile headless` 会在用户的 DSH 里创建 headless profile，
 * 属于需要用户批准的状态变更。本脚本用假 spawn 覆盖 NDJSON 解析、确认闸、超时、取消与命令拼装，
 * 真实链路留给用户显式放行后手工验。
 *
 * 用法：`node esp32/bridge/test/dispatch-dry-run.mjs`
 *
 * @module bridge/test/dispatch-dry-run
 */

import assert from 'node:assert/strict';
import { EventEmitter } from 'node:events';
import {
  buildSpawnPlan,
  createDispatcher,
  createNdjsonCollector,
  isCredentialError,
  parseNdjsonLine,
  resolveExecutable,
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

/** 测试用的 dispatch 配置。 */
const BASE_DISPATCH = {
  bin: 'dsh',
  permissionMode: 'workspace-write',
  approvalPolicy: 'never',
  timeoutMs: 300_000,
  taskDelivery: 'stdin',
  dryRun: true,
};

/**
 * 造一个假 spawn：不用真的起进程就能喂 NDJSON。
 *
 * @param {object} o
 * @param {string[]} [o.lines] - 子进程 stdout 要吐的行。
 * @param {number} [o.exitCode=0]
 * @param {number} [o.delayMs=5]
 * @param {boolean} [o.hang] - true = 永不 close（测超时）。
 * @returns {{spawnImpl: Function, calls: object[], children: object[]}}
 */
function makeFakeSpawn(o = {}) {
  const calls = [];
  const children = [];
  const spawnImpl = (file, args, options) => {
    calls.push({ file, args, options });
    const child = new EventEmitter();
    child.stdout = new EventEmitter();
    child.stderr = new EventEmitter();
    child.stdin = { data: '', on() {}, end(data) { child.stdin.data = data; } };
    child.pid = 4242;
    child.killed = false;
    child.exitCode = null;
    child.kill = () => {
      child.killed = true;
    };
    children.push(child);
    if (o.hang !== true) {
      setTimeout(() => {
        for (const line of o.lines ?? []) child.stdout.emit('data', Buffer.from(`${line}\n`));
        child.exitCode = o.exitCode ?? 0;
        child.emit('close', o.exitCode ?? 0, null);
      }, o.delayMs ?? 5);
    }
    return child;
  };
  return { spawnImpl, calls, children };
}

/** 一份典型的成功事件流（事件形状取自 DSH 安装包内 headless 的 json-stream 源码）。 */
const SUCCESS_LINES = [
  JSON.stringify({ type: 'session', sessionId: 'session-test-1', cwd: 'C:\\work' }),
  JSON.stringify({ type: 'status', phase: 'turn_start', turn: 1 }),
  JSON.stringify({ type: 'thinking', text: '先看看仓库结构' }),
  JSON.stringify({ type: 'status', phase: 'step_start', turn: 1, step: 1 }),
  JSON.stringify({ type: 'tool_call', callId: 'c1', tool: 'read', args: '{"path":"README.md"}' }),
  JSON.stringify({ type: 'status', phase: 'step_end', turn: 1, step: 1 }),
  JSON.stringify({ type: 'tool_result', callId: 'c1', status: 'ok' }),
  JSON.stringify({ type: 'text', text: '工单已完成' }),
  JSON.stringify({ type: 'status', phase: 'turn_end', turn: 1, reason: { kind: 'completed' } }),
  JSON.stringify({ type: 'final', sessionId: 'session-test-1', reason: { kind: 'completed' }, text: '工单已完成' }),
];

await test('NDJSON 行解析：坏行返回 null，好行返回对象', () => {
  assert.equal(parseNdjsonLine('not json'), null);
  assert.equal(parseNdjsonLine(''), null);
  assert.equal(parseNdjsonLine('[1,2,3]'), null);
  const parsed = parseNdjsonLine('{"type":"final","text":"x"}');
  assert.equal(parsed.type, 'final');
  return 'ok';
});

await test('buildSpawnPlan（stdin 模式）：任务不进命令行，命令行参数固定', () => {
  const plan = buildSpawnPlan({
    config: BASE_DISPATCH,
    task: '把服务启动那层跑通 & echo 注入 | whoami',
    executable: { path: 'C:/tools/dsh.exe', isCmdShim: false },
    platform: 'win32',
    env: {},
  });
  assert.equal(plan.stdinPayload, '把服务启动那层跑通 & echo 注入 | whoami', '任务必须走 stdin');
  assert.deepEqual(plan.args.slice(0, 7), [
    '--profile',
    'headless',
    '--json',
    '--permission-mode',
    'workspace-write',
    '--approval-policy',
    'never',
  ]);
  assert.equal(plan.args.at(-1), '-', 'stdin 模式以 - 结尾');
  assert.equal(plan.file, 'C:/tools/dsh.exe');
  return plan.display;
});

await test('buildSpawnPlan（Windows .cmd 垫片）：用 cmd.exe /d /s /c 启动，任务仍走 stdin', () => {
  const plan = buildSpawnPlan({
    config: BASE_DISPATCH,
    task: 'hi',
    executable: { path: 'C:/Users/x/AppData/Local/dsh.cmd', isCmdShim: true },
    platform: 'win32',
    env: { ComSpec: 'C:\\Windows\\system32\\cmd.exe' },
  });
  assert.equal(plan.file, 'C:\\Windows\\system32\\cmd.exe');
  assert.deepEqual(plan.args.slice(0, 3), ['/d', '/s', '/c']);
  assert.match(plan.args[3], /dsh\.cmd --profile headless --json .*never -/);
  assert.equal(plan.stdinPayload, 'hi');
  return plan.args[3];
});

await test('buildSpawnPlan：argv 模式遇到 .cmd 垫片必须拒绝（避免 cmd 注入）', () => {
  assert.throws(
    () =>
      buildSpawnPlan({
        config: { ...BASE_DISPATCH, taskDelivery: 'argv' },
        task: 'x',
        executable: { path: 'C:/tools/dsh.cmd', isCmdShim: true },
        platform: 'win32',
        env: {},
      }),
    /不安全/,
  );
  return '拒绝';
});

await test('buildSpawnPlan：argv 模式 + 真可执行文件 → 任务作为最后一个参数', () => {
  const plan = buildSpawnPlan({
    config: { ...BASE_DISPATCH, taskDelivery: 'argv' },
    task: '跑测试',
    executable: { path: '/usr/local/bin/dsh', isCmdShim: false },
    platform: 'linux',
    env: {},
  });
  assert.equal(plan.stdinPayload, null);
  assert.equal(plan.args.at(-1), '跑测试');
  return '/usr/local/bin/dsh --profile headless --json … "跑测试"';
});

await test('resolveExecutable：按 PATHEXT 找到 dsh.cmd（Windows）', () => {
  const hit = resolveExecutable('dsh', {
    platform: 'win32',
    env: { PATH: 'C:\\bin;D:\\tools', PATHEXT: '.CMD;.EXE' },
    isFile: (p) => p.toLowerCase() === 'c:\\bin\\dsh.cmd',
  });
  assert.equal(hit?.path.toLowerCase(), 'c:\\bin\\dsh.cmd');
  assert.equal(hit?.isCmdShim, true);
  const miss = resolveExecutable('nope', {
    platform: 'win32',
    env: { PATH: 'C:\\bin', PATHEXT: '.CMD' },
    isFile: () => false,
  });
  assert.equal(miss, null);
  return 'PATHEXT 生效';
});

await test('确认闸：confirm !== true 时绝不 spawn', async () => {
  const fake = makeFakeSpawn({ lines: SUCCESS_LINES });
  const dispatcher = createDispatcher({ dispatchConfig: { ...BASE_DISPATCH, dryRun: false }, spawnImpl: fake.spawnImpl });
  const result = await dispatcher.run({ task: '危险操作', confirm: false });
  assert.equal(result.code, 'confirm_required');
  assert.equal(fake.calls.length, 0, '未确认时不得调用 spawn');
  return 'spawn 调用 0 次';
});

await test('dry-run：confirm=true 也不 spawn，但给出完整命令', async () => {
  const fake = makeFakeSpawn({ lines: SUCCESS_LINES });
  const dispatcher = createDispatcher({ dispatchConfig: { ...BASE_DISPATCH, dryRun: true }, spawnImpl: fake.spawnImpl });
  const result = await dispatcher.run({ task: '看看仓库', confirm: true });
  assert.equal(result.ok, false);
  assert.equal(result.code, 'dry_run');
  assert.equal(fake.calls.length, 0);
  assert.match(result.command ?? '', /--profile headless/);
  return result.command;
});

await test('成功事件流：final.reason.kind=completed → done + 文本', async () => {
  const fake = makeFakeSpawn({ lines: SUCCESS_LINES, exitCode: 0 });
  const phases = [];
  const dispatcher = createDispatcher({ dispatchConfig: { ...BASE_DISPATCH, dryRun: false }, spawnImpl: fake.spawnImpl });
  const result = await dispatcher.run({
    task: '看看仓库',
    confirm: true,
    onProgress: (p) => phases.push(p.phase),
  });
  assert.equal(result.ok, true);
  assert.equal(result.phase, 'done');
  assert.equal(result.reasonKind, 'completed');
  assert.equal(result.text, '工单已完成');
  assert.equal(result.sessionId, 'session-test-1');
  assert.equal(result.toolCalls, 1);
  assert.ok(phases.includes('working'), `进度里应有 working：${phases.join(',')}`);
  assert.ok(phases.includes('done'), `进度里应有 done：${phases.join(',')}`);
  // 任务必须经 stdin 送进子进程
  assert.equal(fake.children[0].stdin.data, '看看仓库');
  return `text=${result.text} phases=${phases.join('→')}`;
});

await test('回合失败：final.reason.kind=error + 退出码 1 → error', async () => {
  const lines = [
    JSON.stringify({ type: 'session', sessionId: 'session-x' }),
    JSON.stringify({ type: 'text', text: '半截' }),
    JSON.stringify({
      type: 'final',
      sessionId: 'session-x',
      reason: { kind: 'error', error: { code: 'E_MODEL', message: '模型超时' } },
      text: '',
    }),
  ];
  const fake = makeFakeSpawn({ lines, exitCode: 1 });
  const dispatcher = createDispatcher({ dispatchConfig: { ...BASE_DISPATCH, dryRun: false }, spawnImpl: fake.spawnImpl });
  const result = await dispatcher.run({ task: 't', confirm: true });
  assert.equal(result.ok, false);
  assert.equal(result.phase, 'error');
  assert.match(result.text, /模型超时/);
  return result.text;
});

await test('回合外失败：只有 error 事件、没有 final、退出码 1 → error', async () => {
  const lines = [JSON.stringify({ type: 'error', message: 'dsh: profile not found' })];
  const fake = makeFakeSpawn({ lines, exitCode: 1 });
  const dispatcher = createDispatcher({ dispatchConfig: { ...BASE_DISPATCH, dryRun: false }, spawnImpl: fake.spawnImpl });
  const result = await dispatcher.run({ task: 't', confirm: true });
  assert.equal(result.ok, false);
  assert.match(result.text, /profile not found/);
  return result.text;
});

await test('空输出 + 非零退出：报错但不崩', async () => {
  const fake = makeFakeSpawn({ lines: [], exitCode: 2 });
  const dispatcher = createDispatcher({ dispatchConfig: { ...BASE_DISPATCH, dryRun: false }, spawnImpl: fake.spawnImpl });
  const result = await dispatcher.run({ task: 't', confirm: true });
  assert.equal(result.ok, false);
  assert.equal(result.exitCode, 2);
  return result.text;
});

await test('超时：到点杀子进程并回 dispatch_timeout', async () => {
  const fake = makeFakeSpawn({ hang: true });
  const dispatcher = createDispatcher({
    dispatchConfig: { ...BASE_DISPATCH, dryRun: false, timeoutMs: 250 },
    spawnImpl: fake.spawnImpl,
  });
  const result = await dispatcher.run({ task: 't', confirm: true });
  assert.equal(result.code, 'dispatch_timeout');
  assert.equal(fake.children[0].killed, true, '超时必须 kill 子进程');
  return `code=${result.code}`;
});

await test('并发保护：已有任务在跑时第二次派活回 dsh_busy', async () => {
  const fake = makeFakeSpawn({ lines: SUCCESS_LINES, delayMs: 120 });
  const dispatcher = createDispatcher({ dispatchConfig: { ...BASE_DISPATCH, dryRun: false }, spawnImpl: fake.spawnImpl });
  const first = dispatcher.run({ task: '第一条', confirm: true });
  await new Promise((resolve) => setTimeout(resolve, 20));
  const second = await dispatcher.run({ task: '第二条', confirm: true });
  assert.equal(second.code, 'dsh_busy');
  const firstResult = await first;
  assert.equal(firstResult.ok, true);
  return '第二次被拒';
});

await test('空任务 / 超长任务被拒（在 spawn 之前）', async () => {
  const fake = makeFakeSpawn({ lines: SUCCESS_LINES });
  const dispatcher = createDispatcher({ dispatchConfig: { ...BASE_DISPATCH, dryRun: false }, spawnImpl: fake.spawnImpl });
  assert.equal((await dispatcher.run({ task: '   ', confirm: true })).code, 'bad_request');
  assert.equal((await dispatcher.run({ task: 'x'.repeat(2001), confirm: true })).code, 'bad_request');
  assert.equal(fake.calls.length, 0);
  return 'spawn 调用 0 次';
});

await test('事件收集器：无 final 时退回 text 事件拼接，未知类型忽略', () => {
  const collector = createNdjsonCollector();
  collector.push({ type: 'session', sessionId: 's1' });
  collector.push({ type: 'text', text: '第一段' });
  collector.push({ type: 'text', text: '第二段' });
  collector.push({ type: '某个未来事件', foo: 1 });
  const out = collector.finish({ exitCode: 0 });
  assert.equal(out.text, '第一段\n第二段');
  assert.equal(out.unknownTypeCount, 1);
  assert.equal(out.sessionId, 's1');
  return out.text.replace('\n', '␊');
});

// ── 打印真实环境解析出来的命令（给 lead 手工做 live 测试时照抄）──
console.log('\n── 本机解析出的真实派活命令（dry-run 展示，未执行）──');
try {
  const realPlanned = buildSpawnPlan({ config: { ...BASE_DISPATCH }, task: '<任务文本>' });
  console.log(`  ${realPlanned.display}`);
  console.log(`  任务投递方式：${realPlanned.stdinPayload === null ? 'argv' : 'stdin'}`);
} catch (error) {
  console.log(`  （本机解析失败：${error instanceof Error ? error.message : String(error)}）`);
}

// ── 凭证缺失必须与"任务失败"区分开 ───────────────────────────────────────────
// 这条断言用的是**真实首跑拿到的** final.reason.error 原文（2026-12-05 实测）：
// dsh headless 是独立子进程，读不到桌面应用凭据服务里的 Key，只能读环境变量。
// 若不单独识别，设备上会显示"派活失败"，而用户实际只需要配个 DEEPSEEK_API_KEY。
{
  const real =
    'llm-deepseek: no API key for provider route "deepseek-official"; store DEEPSEEK_API_KEY ' +
    'through the credentials service (the web Models page writes it), or export DEEPSEEK_API_KEY ' +
    'in the launching environment';
  assert.equal(isCredentialError({ code: 'MISSING_CREDENTIAL', message: real }), true);
  assert.equal(isCredentialError({ message: real }), true, '仅凭 message 也要认出来（code 可能换名）');
  assert.equal(isCredentialError({ code: 'CONFIG_ERROR', message: '模型不存在' }), false);
  assert.equal(isCredentialError(null), false);
  assert.equal(isCredentialError({}), false);
  pass('凭证缺失被单独识别（MISSING_CREDENTIAL → no_credential，不当成任务失败）');
}

const failed = results.filter((r) => !r.ok);

console.log('\n══════════════════════════════════════════');
console.log(`结果：${results.length - failed.length}/${results.length} 通过`);
if (failed.length > 0) {
  console.log(`失败：${failed.map((r) => r.name).join('、')}`);
  process.exit(1);
}
console.log('dispatch: 全部通过（未真正执行 dsh headless）✅');
process.exit(0);
