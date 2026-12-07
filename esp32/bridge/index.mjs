#!/usr/bin/env node
/**
 * bridge 入口：装配所有模块 + 长轮询循环 + 优雅退出 + 结构化日志。
 *
 * 启动顺序刻意固定：
 * 1. 读配置（缺 `bindIp` 直接拒绝启动，不会先绑再说）；
 * 2. 探 DSH、拉 `/config` 选出目标宠物（DSH 没起来也照常启动，设备会看到 `net.ok=false`）；
 * 3. 扫烘焙产物、装音频/派活器；
 * 4. **最后**才开 WS 监听——前四步任何一步抛硬错误都还没暴露端口。
 *
 * 用法：
 * ```
 * node esp32/bridge/index.mjs                      # 默认读 bridge/config.local.json
 * node esp32/bridge/index.mjs --config test/config.test.json --port 0
 * node esp32/bridge/index.mjs --help
 * ```
 *
 * @module bridge/index
 */

import { ConfigError, loadConfig, parseCliArgs } from './config.mjs';
import { createLogger, maskToken, sleep } from './log.mjs';
import { createDshPetClient, DshTimeoutError, DshUnreachableError, PetApiError } from './dsh-pet.mjs';
import { choosePetId, createStateProjector, listPetInstances, projectState } from './state-projector.mjs';
import { createDispatcher } from './dispatch.mjs';
import { createDispatchHistory } from './history.mjs';
import { createAudioService } from './audio.mjs';
import { createFrameService } from './frames.mjs';
import { createBridgeWsServer } from './ws.mjs';
import { discoverDshBase } from './discover.mjs';

/** 一次 /state 长轮询的挂起时长（dsh-pet 上限 10s）。 */
const POLL_TIMEOUT_MS = 10_000;
/** DSH 重连退避：1s 起、5s 封顶。 */
const RECONNECT_MIN_MS = 1000;
const RECONNECT_MAX_MS = 5000;

/** 用法说明。 */
const USAGE = `dsh-pet bridge（ESP32 桌宠 ⇄ DeepSeek Harness）

用法：
  node esp32/bridge/index.mjs [选项]

选项：
  --config <path>        配置文件路径（默认 esp32/bridge/config.local.json）
  --bindIp <ipv4>        覆盖 bindIp（必须是本机网卡地址，禁止 0.0.0.0）
  --port <n>             覆盖端口（0 = 系统分配，仅本机自测用）
  --assets <dir>         覆盖烘焙产物目录（默认 esp32/assets-out）
  --dsh-base <url|auto>  覆盖 dsh-pet 基址（必须回环；auto=自动发现端口）
  --log-level <level>    debug | info | warn | error | silent
  --no-audio             关闭音频（TTS/ASR 转发）
  --allow-live-dispatch  显式允许真实 spawn「dsh headless」（覆盖 dispatch.dryRun=true）
  --print-config         打印生效配置（token 脱敏）后退出
  --list-pets            列出 DSH 里所有宠物实例，帮你挑 petId 后退出
  -h, --help             显示本帮助

安全：只绑一块网卡的具体 IPv4 + token 鉴权；DSH 的无鉴权路由永不经由 bridge 暴露。
文档：esp32/bridge/README.md；协议：esp32/docs/protocol.md。
`;

/**
 * `--list-pets`：列出 DSH 里所有宠物实例，供用户挑一个填进 `petId`。
 *
 * 为什么需要它：dsh-pet 允许配置多个宠物实例，而**只有出现在 `/state.pets` 里的实例
 * 才有状态**。用户的 `main` 主宠可以是 `display:"none"`（隐藏），那种情况下它根本
 * 不进 `/state.pets` —— 设备照 `main` 去取，就永远是空表情。所以先让人看清
 * "有哪些 id、哪只有状态"，再用 `petId` 钉住，比自动猜可靠。
 *
 * 只读：不写 DSH 配置，不改 `/pet-display`，不 spawn 任何子进程。
 *
 * @param {object} config - 生效配置。
 * @param {object} log - 日志器。
 * @returns {Promise<void>}
 */
async function printPetChoices(config, log) {
  const dsh = createDshPetClient({ baseUrl: config.dshBase, petId: '', logger: log });
  const cfg = await dsh.getConfig();
  const instances = listPetInstances(cfg);
  // getState() 立即返回全量快照（不带 since/timeout），不要为列清单挂 10 秒长轮询
  const state = await dsh.getState().catch(() => null);
  const statePets = state?.pets && typeof state.pets === 'object' ? state.pets : {};
  const present = new Set(Object.keys(statePets));

  if (instances.length === 0) {
    console.log('DSH 的 /config 里没有任何宠物实例（pets[] 为空）。');
    console.log('请先在 dsh-pet 里配置至少一只宠物。');
    return;
  }

  // choosePetId 的 statePets 要的是**数组**（内部再转 Set）；传 Set 会被当成"没有信息"，
  // 那它就会无脑返回 main —— 而 main 恰恰可能是 display:none 的那只，正是要避开的坑。
  const chosen = choosePetId(cfg, { preferred: config.petId, statePets: [...present] });

  console.log('DSH 里的宠物实例（* = 有实时状态，设备能显示表情）：\n');
  const rows = instances.map((p) => {
    const has = present.has(p.id);
    const leaves = has ? statePets[p.id] : null;
    const anim = leaves?.anim?.data?.name ?? leaves?.anim?.data?.url ?? '';
    const sayLen = typeof leaves?.say?.data?.text === 'string' ? leaves.say.data.text.length : 0;
    return {
      id: p.id,
      mark: has ? '*' : ' ',
      name: p.name,
      display: p.display || '(空)',
      anim: has ? (anim || '(无动画)') : '—',
      say: has ? (sayLen > 0 ? `气泡 ${sayLen} 字` : '无气泡') : '—',
      note: [
        p.display === 'none' ? 'display=none，设备拿不到它的状态' : '',
        chosen && chosen.id === p.id ? '← 当前会被选中' : '',
      ].filter(Boolean).join('；'),
    };
  });

  const w = (s, n) => String(s) + ' '.repeat(Math.max(0, n - [...String(s)].length));
  console.log(`${w('  id', 14)}${w('名称', 16)}${w('display', 10)}${w('状态', 12)}备注`);
  console.log('  ' + '─'.repeat(66));
  for (const r of rows) {
    console.log(`  ${w(r.id, 12)}${w(r.name, 16)}${w(r.display, 10)}${w(r.anim, 12)}${r.note}`);
    if (r.mark === '*') console.log(`  ${w('', 12)}${w('', 16)}${w('', 10)}${w(r.say, 12)}`);
  }

  console.log('');
  if (config.petId !== '') {
    if (chosen?.missingPreferred) {
      console.log(`⚠ 配置里的 petId="${config.petId}" 不存在，实际会回落到 "${chosen.id}"。`);
    } else {
      console.log(`当前配置 petId="${config.petId}"，已生效。`);
    }
  } else {
    console.log(`当前没有配 petId（自动选择模式）。现在会选中 "${chosen?.id ?? '(无)'}"。`);
  }
  const pick = instances.find((p) => present.has(p.id)) ?? instances[0];
  console.log('');
  console.log('想钉住某一只，把下面这行写进 esp32/bridge/config.local.json（顶层字段）：');
  console.log(`  "petId": ${JSON.stringify(pick.id)},`);
  console.log('改完重启 bridge 生效；写错 id 会回落到第一只并在日志里警告。');
}

/**
 * 主流程。
 *
 * @returns {Promise<void>}
 */
async function main() {
  let cli;
  try {
    cli = parseCliArgs(process.argv.slice(2));
  } catch (error) {
    console.error(`参数错误：${error instanceof Error ? error.message : String(error)}`);
    process.exit(2);
  }
  if (cli.help) {
    console.log(USAGE);
    return;
  }

  // 配置就绪前先用终端 logger 打印模板/报错；配置读出来后再按配置级别重建
  const bootstrapLogger = createLogger({ level: 'info' });
  let loaded;
  try {
    loaded = loadConfig({
      configPath: cli.configPath,
      overrides: cli.overrides,
      allowLiveDispatch: cli.allowLiveDispatch,
      logger: bootstrapLogger,
    });
  } catch (error) {
    if (error instanceof ConfigError) {
      bootstrapLogger.error(error.message);
      process.exit(2);
    }
    throw error;
  }
  let config = loaded.config;
  const logger = createLogger({ level: config.log.level });
  const log = logger.child('main');

  if (config.dshBaseAuto) {
    // dshBase="auto"：DSH 桌面端每次启动都换端口，启动时现扫一遍本机回环端口。
    // 失败不致命到静默 —— 直接抛出去让用户看到明确提示，比"连不上但不知道为啥"好。
    const resolved = await discoverDshBase({
      mount: config.dshMount,
      log: logger.child('discover'),
    });
    config = { ...config, dshBase: resolved, dshBaseAuto: false };
  }

  if (cli.printConfig) {
    console.log(JSON.stringify({ ...config, token: maskToken(config.token) }, null, 2));
    return;
  }
  if (cli.listPets) {
    await printPetChoices(config, logger.child('pets'));
    return;
  }

  // ────────────── DSH 客户端与目标宠物 ──────────────
  const dsh = createDshPetClient({ baseUrl: config.dshBase, petId: config.petId, logger: logger.child('dsh') });
  /** 当前宠物（来自 /config；/state 里没有名字，所以必须缓存一份）。 */
  let pet = { id: config.petId || 'main', name: config.petId || 'main', display: '(未知)' };
  /** 最近一次拿到的合并配置（cmd 的 pet/todo 等动作要用）。 */
  let cachedConfig = null;
  /** 当前投影（ws 的 welcome 随时取用，保证永不为 null）。 */
  let projection = projectState(null, { petId: pet.id, petName: pet.name, dshOk: false, rttMs: 0 });

  /**
   * 拉 /config 并更新目标宠物。
   *
   * @param {string} reason - 触发原因（连上 / 配置信号 / 启动）。
   * @returns {Promise<boolean>} 成功与否（DSH 不可达时抛错）。
   */
  async function refreshPetConfig(reason) {
    const cfg = await dsh.getConfig();
    cachedConfig = cfg;
    const chosen = choosePetId(cfg, { preferred: config.petId });
    if (!chosen) {
      log.warn('DSH 配置里没有任何宠物实例（pets[] 为空），设备只会显示离线状态');
      return false;
    }
    if (chosen.missingPreferred) {
      log.warn(`配置的 petId=${chosen.missingPreferred} 不存在，回落到 ${chosen.id}`, { available: undefined });
    }
    pet = { id: chosen.id, name: chosen.name, display: chosen.display || '(未知)', entry: chosen.entry };
    dsh.setPetId(chosen.id);
    log.info('目标宠物', {
      reason,
      id: pet.id,
      name: pet.name,
      display: pet.display,
      entry: chosen.entry,
      configuredPetId: config.petId || '(auto: main（有状态时）/ 有状态的实例 → 第一只)',
    });
    if (pet.display === 'none') {
      // 主宠被设成 display:none 是本项目已知的现实情况：
      // 动作路由的 ?surface= 校验会拒 web/desktop/both，但 any 是「我不看渲染结果」，一定放行。
      // bridge 不改用户配置（把 none 改成 web 会让用户桌面上重新冒出一只他故意藏起来的宠物），
      // 只在 autoFixPetDisplay=true 时按配置显式改，并且改完写日志。
      log.info('宠物 display=none：动作路由统一用 surface=any 调用，无需改你的 DSH 配置', {
        autoFixPetDisplay: config.autoFixPetDisplay,
      });
      if (config.autoFixPetDisplay) {
        try {
          await dsh.setPetDisplay({ id: pet.id, display: 'web' });
          log.warn('已把 display 改成 web（autoFixPetDisplay=true；可随时用 POST /pet-display 改回 none）', {
            petId: pet.id,
          });
          await refreshPetConfig('after-auto-fix-display');
          return true;
        } catch (error) {
          log.warn('autoFixPetDisplay 改显示位置失败', { error: error instanceof Error ? error.message : String(error) });
        }
      }
    }
    return true;
  }

  /**
   * 启动/重连对齐：没显式配 `petId` 时，若当前宠物在 `/state.pets` 里没有数据、而别的实例有，
   * 就换到有数据的那只（详见 `state-projector.choosePetId`）。
   *
   * 只在启动与重连时各做一次；运行期不跟随，避免设备上的气泡/动画随 PC 上另一只宠物来回跳。
   *
   * @param {object} state - 一份 PollState。
   */
  function reselectPetFromState(state) {
    if (config.petId !== '' || !cachedConfig) return;
    const present = Object.keys(state?.pets ?? {});
    if (present.length === 0) return;
    const pick = choosePetId(cachedConfig, { preferred: '', statePets: present });
    if (!pick || pick.id === pet.id) return;
    log.info('按 /state 数据改选宠物（原宠物没有状态）', {
      from: pet.id,
      to: pick.id,
      name: pick.name,
      display: pick.display,
    });
    pet = { id: pick.id, name: pick.name, display: pick.display || '(未知)', entry: pick.entry };
    dsh.setPetId(pick.id);
  }

  // ────────────── 帧 / 音频 / 派活 ──────────────
  const frames = createFrameService({ config, logger: logger.child('frames') });
  const assets = await frames.refresh();
  if (assets.count === 0) {
    log.warn('没有找到任何烘焙产物：长尾动画将无法推流（先跑 esp32/bake 再说），本地动画由设备自行播放', {
      assetsDir: assets.dir,
    });
  }

  const audio = createAudioService({ config, dsh, logger: logger.child('audio') });
  if (!audio.enabled) {
    const why = config.ffmpegOk ? '配置 audio.enabled=false' : 'ffmpeg 不可用';
    log.warn('音频功能关闭（TTS/ASR 转发不可用）', { why });
  } else {
    log.info('音频就绪', { ffmpeg: config.ffmpeg, cacheDir: audio.cacheDir, autoSpeak: config.audio.autoSpeak });
  }

  const dispatcher = createDispatcher({
    dispatchConfig: config.dispatch,
    logger: logger.child('dispatch'),
    dryRun: config.dispatch.dryRun,
    // 子进程工作目录：配置了就固定到专用目录，避免任务产物落进 bridge/仓库目录
    // （headless 的工具写文件是相对 cwd 的；留空 = 继承 bridge 目录，保持老行为）。
    cwd: config.dispatch.cwd,
  });
  const planned = dispatcher.plannedCommand();
  if (planned.ok) {
    log.info('派活命令（dry-run 展示）', { command: planned.display, dryRun: config.dispatch.dryRun });
  } else {
    log.warn('派活命令不可用（届时设备派活会直接报错）', { error: planned.error });
  }

  // 派活历史：内存最近 50 条 + 追加写 dispatch-history.jsonl（已 gitignore），面板与排障用。
  const history = createDispatchHistory({ logger: logger.child('history') });
  history.load();

  const projector = createStateProjector({ getPet: () => ({ id: pet.id, name: pet.name }) });

  // ────────────── 与 DSH 的运行态 ──────────────
  const runtime = {
    stopping: false,
    abort: new AbortController(),
    since: 0,
    baseline: false,
    dshOk: null, // null = 还没探过
    dshWarned: false,
    configSignal: -1,
    /**
     * 上报给设备的 `net.rtt`。
     *
     * 刻意**不用长轮询耗时**：`/state?since&timeout` 是挂起式接口，没变化时它故意等满 10s 才返回，
     * 把 10s 当成 RTT 报给设备会显示成"网络极差"。真实 RTT 用轻量的 `/state` 短请求（probe）测，
     * 每 30s 校准一次；两次校准之间沿用旧值。
     */
    rttMs: 0,
    lastProbeAt: 0,
    /** 重连后需要按最新 /state 重新对齐一次宠物（启动时已对齐过）。 */
    needsPetResync: false,
    /** 最近一份完整 PollState（离线投影要用宠物名与旧动画名）。 */
    lastState: null,
  };

  /** 用最近一份状态造一个「离线」投影（保留宠物名，net.ok=false）。 */
  function offlineProjection() {
    const lastState = runtime.lastState ?? null;
    return projectState(lastState, { petId: pet.id, petName: pet.name, dshOk: false, rttMs: 0 });
  }

  /** 收到一份新状态：投影 → 有变化才推。 */
  function onState(state, rttMs) {
    if (runtime.needsPetResync) {
      runtime.needsPetResync = false;
      try {
        reselectPetFromState(state);
      } catch (error) {
        log.debug('重连后对齐宠物失败', { error: error instanceof Error ? error.message : String(error) });
      }
    }
    runtime.lastState = state;
    let next;
    try {
      next = projector.project(state, { dshOk: true, rttMs });
    } catch (error) {
      log.debug('投影失败（还没有宠物配置）', { error: error instanceof Error ? error.message : String(error) });
      return;
    }
    const changed = next.meta.petKey !== projection.meta.petKey || projection.state.net.ok !== true;
    projection = next;
    if (changed) ws.pushProjection(projection);
  }

  /** 与 DSH 失联：只推一次离线态，别每轮刷设备。 */
  function onDshDown(error) {
    runtime.dshOk = false;
    log.warn('与 DSH 的轮询中断', { error: error instanceof Error ? error.message : String(error) });
    if (!runtime.dshWarned) {
      runtime.dshWarned = true;
      projection = offlineProjection();
      ws.pushProjection(projection);
      ws.broadcastError('dsh_unreachable', '电脑端没开或连接断了');
    }
  }

  // ────────────── 启动探测（必须在监听之前：设备的 welcome 要带真实状态）──────────────
  // 顺序理由：先开 WS 再探 DSH 会出现「设备握手成功但 welcome 里 net.ok=false、宠物名还是配置兜底值」
  // 的尴尬窗口，设备要等下一拍状态才知道真实情况。这里多花几十毫秒，换设备首帧就是真状态。
  const startupProbe = await dsh.probe(4000);
  if (startupProbe.ok) {
    runtime.dshOk = true;
    runtime.rttMs = startupProbe.rttMs;
    runtime.lastProbeAt = Date.now();
    log.info('DSH 可达', { baseUrl: config.dshBase, counter: startupProbe.counter, rttMs: startupProbe.rttMs });
    try {
      await refreshPetConfig('startup');
      const initialState = await dsh.getState({ timeoutMs: 20_000 });
      // 没显式配 petId 时，按"谁有状态"再对齐一次（见 reselectPetFromState）
      reselectPetFromState(initialState);
      runtime.baseline = true;
      runtime.lastState = initialState;
      const counter = Number(initialState?.counter);
      runtime.since = Number.isInteger(counter) && counter >= 0 ? counter : 0;
      runtime.configSignal = Number(initialState?.sections?.config?.counter ?? 0);
      projection = projector.project(initialState, { dshOk: true, rttMs: runtime.rttMs });
      log.info('初始状态已就绪', {
        counter: runtime.since,
        pet: projection.state.pet.name,
        say: projection.state.pet.say === null ? null : Array.from(projection.state.pet.say).length,
        anim: projection.state.pet.anim,
        work: projection.state.pet.work,
      });
    } catch (error) {
      log.warn('启动时拉配置/状态失败（设备先看到离线状态，后台会自动重试）', {
        error: error instanceof Error ? error.message : String(error),
      });
      projection = offlineProjection();
      runtime.dshOk = null;
    }
  } else {
    runtime.dshOk = false;
    runtime.dshWarned = true;
    log.warn('DSH 不可达：bridge 照常监听，设备会显示「电脑端没开」；后台每秒重试', {
      baseUrl: config.dshBase,
      error: startupProbe.error,
    });
    projection = projectState(null, { petId: pet.id, petName: pet.name, dshOk: false, rttMs: 0 });
  }

  // ────────────── WS 服务 ──────────────
  const ws = createBridgeWsServer({
    config,
    logger,
    dsh,
    audio,
    frames,
    dispatcher,
    history,
    getProjection: () => projection,
    getPetId: () => pet.id,
    getConfig: () => cachedConfig,
  });

  let listen;
  try {
    listen = await ws.start();
  } catch (error) {
    log.error('WS 服务启动失败', { error: error instanceof Error ? error.message : String(error), bindIp: config.bindIp, port: config.port });
    process.exit(1);
  }
  // 这一行是验收/排障用的固定格式，别改格式（测试脚本与 README 都按它 grep）
  log.info(`listening ${listen.url.replace('/?t=<token>', '')} (bindIp=${listen.address}, port=${listen.port}, wildcard=false)`);
  // 面板地址给用户抄（同一端口/同一 token；不打印 token 明文）
  log.info(
    `派活面板 http://${listen.address}:${listen.port}/panel?t=<token>（token 见 config.local.json；` +
      '手机/另一台电脑连同一 Wi-Fi 用浏览器打开）',
  );

  log.info('bridge 已就绪', {
    version: '0.1.0',
    configPath: config.configPath,
    token: maskToken(config.token),
    dshBase: config.dshBase,
    maxfps: config.maxfps,
    assets: assets.count,
    dispatch: {
      dryRun: config.dispatch.dryRun,
      permissionMode: config.dispatch.permissionMode,
      taskDelivery: config.dispatch.taskDelivery,
    },
  });

  // ────────────── 与 DSH 的长轮询循环 ──────────────
  /** 长轮询主循环。 */
  async function pollLoop() {
    let backoff = RECONNECT_MIN_MS;
    while (!runtime.stopping) {
      try {
        if (runtime.dshOk !== true) {
          const probe = await dsh.probe(4000);
          if (!probe.ok) {
            onDshDown(new Error(probe.error ?? 'probe failed'));
            await sleep(backoff, runtime.abort.signal);
            backoff = Math.min(backoff * 2, RECONNECT_MAX_MS);
            continue;
          }
          backoff = RECONNECT_MIN_MS;
          runtime.dshOk = true;
          runtime.rttMs = probe.rttMs;
          runtime.lastProbeAt = Date.now();
          log.info('DSH 已连上', { baseUrl: config.dshBase, counter: probe.counter, rttMs: probe.rttMs });
          try {
            await refreshPetConfig('reconnect');
            runtime.needsPetResync = true;
          } catch (error) {
            log.warn('连上后拉配置失败（下一拍重试）', { error: error instanceof Error ? error.message : String(error) });
            runtime.dshOk = null;
            await sleep(backoff, runtime.abort.signal);
            continue;
          }
          if (runtime.dshWarned) {
            runtime.dshWarned = false;
            ws.broadcastToast('电脑端已连上', 'info');
          }
        }

        // 每 30s 用一次轻量短请求校准 RTT（长轮询的"耗时"是挂起时间，不是 RTT，不能上报给设备）
        if (Date.now() - runtime.lastProbeAt > 30_000) {
          const probeNow = await dsh.probe(4000);
          runtime.lastProbeAt = Date.now();
          if (probeNow.ok) {
            runtime.rttMs = probeNow.rttMs;
          } else {
            onDshDown(new Error(probeNow.error ?? 'probe failed'));
            await sleep(1000, runtime.abort.signal);
            continue;
          }
        }

        const startedAt = Date.now();
        const state = runtime.baseline
          ? await dsh.pollState({ since: runtime.since, timeoutMs: POLL_TIMEOUT_MS, signal: runtime.abort.signal })
          : await dsh.getState({ timeoutMs: 20_000 });
        const pollWaitMs = Date.now() - startedAt;
        runtime.baseline = true;
        const counter = Number(state?.counter);
        if (Number.isInteger(counter) && counter >= 0) runtime.since = counter;
        log.debug('长轮询返回', { pollWaitMs, counter: runtime.since, rttMs: runtime.rttMs });
        onState(state, runtime.rttMs);

        // 配置信号：sections.config.counter 变了说明别处改过配置（如 /pet-display），重拉一次
        const signal = Number(state?.sections?.config?.counter ?? 0);
        if (runtime.configSignal === -1) {
          runtime.configSignal = signal;
        } else if (signal !== runtime.configSignal) {
          runtime.configSignal = signal;
          runtime.needsPetResync = true;
          void refreshPetConfig('config-signal').catch((error) => {
            log.warn('配置信号后重拉配置失败', { error: error instanceof Error ? error.message : String(error) });
          });
        }
      } catch (error) {
        if (runtime.stopping) break;
        if (error instanceof PetApiError && error.reason === 'bad-request') {
          // 这是我们自己参数写错的信号（不是 DSH 挂了），别进重连风暴
          log.error('长轮询参数被拒（bridge 自己的 bug）', { reason: error.reason, message: error.message });
          await sleep(2000, runtime.abort.signal);
          continue;
        }
        if (error instanceof DshUnreachableError || error instanceof DshTimeoutError) {
          onDshDown(error);
          await sleep(1000, runtime.abort.signal);
          continue;
        }
        log.error('长轮询循环未预期异常', { error: error instanceof Error ? error.stack ?? error.message : String(error) });
        await sleep(2000, runtime.abort.signal);
      }
    }
  }

  // ────────────── 优雅退出 ──────────────
  let shuttingDown = false;
  async function shutdown(signal) {
    if (shuttingDown) return;
    shuttingDown = true;
    runtime.stopping = true;
    runtime.abort.abort();
    log.info('开始优雅退出', { signal, sessions: ws.sessionCount() });
    const force = setTimeout(() => {
      log.warn('优雅退出超时，强制退出');
      process.exit(1);
    }, 5000);
    force.unref();
    try {
      dispatcher.cancel();
      await ws.shutdown();
    } catch (error) {
      log.warn('关服务时出错（继续退出）', { error: error instanceof Error ? error.message : String(error) });
    }
    clearTimeout(force);
    log.info('bridge 已停止');
    process.exit(0);
  }

  process.on('SIGINT', () => void shutdown('SIGINT'));
  process.on('SIGTERM', () => void shutdown('SIGTERM'));
  process.on('uncaughtException', (error) => {
    log.error('未捕获异常', { error: error instanceof Error ? error.stack ?? error.message : String(error) });
    void shutdown('uncaughtException');
  });
  process.on('unhandledRejection', (reason) => {
    log.error('未处理的 Promise 拒绝', { reason: reason instanceof Error ? reason.stack ?? reason.message : String(reason) });
  });

  // 每会话状态推送由轮询驱动；这里启动循环后就不再返回（由信号结束进程）
  await pollLoop();
}

main().catch((error) => {
  console.error('bridge 启动失败：', error instanceof Error ? error.stack ?? error.message : String(error));
  process.exit(1);
});
