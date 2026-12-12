/**
 * 状态投影：把 dsh-pet 的 `PollState` 压成 protocol.md §7 的设备状态。
 *
 * 为什么必须投影：dsh-pet 的 `/state` 里有 7 个全局段、多宠物、每个叶子还带 counter，
 * 设备侧只有一个"固定偏移的极简 JSON 扫描器"，塞不下也不该塞。这里只留十几个字段。
 *
 * 设计约束：
 * - **小**：目标 < 400 字节；
 * - **平**：没有嵌套数组、没有多宠物（设备只显示一只）；
 * - **幂等**：同一份输入重复投影得到同一份输出（`ts`/`net.rtt` 除外），断线重连直接对齐全量；
 * - **纯函数**：不读文件、不发请求，单测直接喂构造的 PollState。
 *
 * 宠物选择（见 `choosePetId`）：配置里显式 `petId` > `main` 条目里的 `main` > 配置第一只。
 *
 * @module bridge/state-projector
 */

/** 气泡文本上限（码点）：设备气泡就那么大，长文本只会把 UI 撑坏。 */
export const SAY_MAX_CHARS = 120;
/** 动画名上限（码点）：极端脏数据兜底。 */
export const ANIM_NAME_MAX_CHARS = 40;

/**
 * 台词默认展示时长（ms）。
 *
 * dsh-pet 的 `say` 叶子**不会自己过期**：它只记"最近说过什么"，web 端靠前端计时
 * 把气泡藏起来。设备端没有这个计时器，投影层必须替它收尾，否则最后一句会永远
 * 挂在设备气泡上（"空闲时对话框一直被占用"）。
 * 缺省值与 dsh-pet 的 web 端一致（10 s）；`duration: 0` 在 dsh-pet 语义里是"不显示"。
 */
export const SAY_DEFAULT_MS = 10_000;
/** 台词时长的下/上限：太短来不及读，太长又变成"永久占用"。 */
const SAY_MIN_MS = 3_000;
const SAY_MAX_MS = 120_000;

/**
 * 读台词的展示时长（ms）。
 * @param {unknown} data - say 叶子的 data。
 * @returns {number} 0 表示"不显示"。
 */
export function readSayDuration(data) {
  if (!data || typeof data !== 'object') return SAY_DEFAULT_MS;
  const d = data.duration;
  if (d === 0) return 0;
  if (typeof d !== 'number' || !Number.isFinite(d) || d <= 0) return SAY_DEFAULT_MS;
  return Math.min(Math.max(d, SAY_MIN_MS), SAY_MAX_MS);
}

/** dsh-pet 的六档工作状态（顺序与 shared/work-status 一致）。 */
const WORK_STATES = new Set(['thinking', 'working', 'result', 'waiting', 'success', 'error']);

/** 按码点截断（不会把 emoji 代理对切一半）。 */
function clip(text, max) {
  const points = Array.from(text);
  return points.length > max ? `${points.slice(0, max).join('')}…` : text;
}

/**
 * 从 `pets.<id>.say.data` 读出「当前气泡文字」。
 *
 * 两种形态（见 openapi.yaml#SayLeaf）：`{text,...}` 与 `{clear:true}`；`clear` 表示收起气泡。
 * 换行/多空白压成单个空格：设备气泡是单行展示，保留换行没有意义还会被当成非法字符。
 *
 * @param {unknown} data - say 叶子的 data。
 * @returns {string|null} 清理后的文本；无气泡时 null。
 */
export function readSayText(data) {
  if (!data || typeof data !== 'object') return null;
  if (data.clear === true) return null;
  if (typeof data.text !== 'string') return null;
  const flat = data.text.replace(/\s+/g, ' ').trim();
  return flat === '' ? null : clip(flat, SAY_MAX_CHARS);
}

/**
 * 从 `pets.<id>.anim.data` 读出动画名。
 *
 * 只认 `name` 形态：`url` 是第三方自带的 webm 地址，设备没有 VP9 解码器，bridge 也不代理网络素材，
 * 因此投影层直接当「没有可播动画」（写进 state 只会让设备去拉一个不存在的本地文件）。
 *
 * @param {unknown} data - anim 叶子的 data。
 * @returns {string|null}
 */
export function readAnimName(data) {
  if (!data || typeof data !== 'object') return null;
  if (typeof data.name !== 'string') return null;
  const name = data.name.trim();
  return name === '' ? null : clip(name, ANIM_NAME_MAX_CHARS);
}

/**
 * 从 `pets.<id>.sleep.data` 读睡觉状态。
 *
 * @param {unknown} data - sleep 叶子的 data。
 * @returns {boolean}
 */
export function readSleeping(data) {
  return Boolean(data && typeof data === 'object' && data.sleeping === true);
}

/**
 * 从 `sections.workStatus.data` 读六档工作状态（全局段，与哪只宠物无关）。
 *
 * @param {object} pollState - 完整 PollState。
 * @returns {string|null}
 */
export function readWorkState(pollState) {
  const data = pollState?.sections?.workStatus?.data;
  const state = data && typeof data === 'object' ? data.state : null;
  return typeof state === 'string' && WORK_STATES.has(state) ? state : null;
}

/**
 * 列出合并配置里的全部宠物实例（跨条目）。
 *
 * 配置形状：`{ <条目名>: { pets: [{id, name, display, size, balanceEnabled, ...}], ... } }`。
 * 条目顺序与 `pets[]` 顺序都保留：选默认宠物要按配置书写顺序，不能靠对象键排序。
 *
 * @param {object} config - `GET /config` 的响应体。
 * @returns {Array<{id: string, name: string, display: string, entry: string, size: number|undefined, balanceEnabled: boolean|undefined}>}
 */
export function listPetInstances(config) {
  const out = [];
  if (!config || typeof config !== 'object') return out;
  for (const [entry, value] of Object.entries(config)) {
    if (!value || typeof value !== 'object' || Array.isArray(value)) continue;
    const pets = Array.isArray(value.pets) ? value.pets : [];
    for (const pet of pets) {
      if (!pet || typeof pet !== 'object') continue;
      const id = typeof pet.id === 'string' ? pet.id.trim() : '';
      if (id === '') continue;
      out.push({
        id,
        name: typeof pet.name === 'string' && pet.name.trim() !== '' ? pet.name.trim() : id,
        display: typeof pet.display === 'string' ? pet.display : '',
        entry,
        size: typeof pet.size === 'number' ? pet.size : undefined,
        balanceEnabled: typeof pet.balanceEnabled === 'boolean' ? pet.balanceEnabled : undefined,
      });
    }
  }
  return out;
}

/**
 * 选设备要显示的那只宠物。
 *
 * 规则（按优先级）：
 * 1. 配置里显式 `petId` 且存在（用户说了算，即使它没有数据）；
 * 2. 有 `/state` 宠物清单时：`main` 且它在清单里 → `main`；
 * 3. 有清单时：清单里第一只「配置中存在的」实例（= 当前真正有状态的宠物）；
 * 4. 没有清单时：`main`；
 * 5. 配置里第一只实例。
 *
 * 为什么 2/3 要区分：实测主宠可能是 `display:"none"` 的隐藏宠物，`/state.pets` 里根本没有它，
 * 而有气泡/动画的是另一只。此时仍死认 `main` 会得到一只"永远没表情"的宠物；
 * 先看谁有数据更符合"设备镜像 PC 上正在活动的桌宠"的直觉。
 *
 * 运行期**不**做自动跟随：选定后本会话不再切换（切换只发生在启动/重连时对齐），
 * 否则设备上的气泡与动画会随 PC 上另一只宠物的活动来回跳。
 *
 * @param {object} config - `GET /config` 响应体。
 * @param {object} [o]
 * @param {string} [o.preferred] - 配置里的 `petId`。
 * @param {string[]|null} [o.statePets] - `GET /state` 里 `pets` 的键（当前有状态的宠物 id）。
 * @returns {{id: string, name: string, display: string, entry: string, size?: number}|null} 找不到实例时 null。
 */
export function choosePetId(config, o = {}) {
  const instances = listPetInstances(config);
  if (instances.length === 0) return null;
  const preferred = typeof o.preferred === 'string' ? o.preferred.trim() : '';
  if (preferred !== '') {
    const hit = instances.find((p) => p.id === preferred);
    if (hit) return hit;
    return { ...instances[0], missingPreferred: preferred };
  }
  const present = Array.isArray(o.statePets) ? new Set(o.statePets) : null;
  const main = instances.find((p) => p.id === 'main');
  if (main && (present === null || present.has(main.id))) return main;
  if (present !== null) {
    const active = instances.find((p) => present.has(p.id));
    if (active) return active;
  }
  return main ?? instances[0];
}

/**
 * 纯函数：投影一份设备状态。
 *
 * @param {object} pollState - `GET /state` 的响应体（PollState）。
 * @param {object} o
 * @param {string} o.petId - 要投影哪只宠物。
 * @param {string} [o.petName] - 显示名（来自 /config 的 pets[].name；缺省退化用 petId）。
 * @param {boolean} [o.dshOk=true] - bridge 与 DSH 是否通。
 * @param {number} [o.rttMs=0] - 最近一次轻量探测测得的 RTT（不是长轮询的挂起时长）。
 * @param {number} [o.now=Date.now()] - 注入时钟，便于单测。
 * @returns {{state: object, meta: object}} `state` 是上线形状；`meta` 只给 bridge 内部用（不下发）。
 */
export function projectState(pollState, o) {
  const petId = o.petId;
  const leaves = pollState?.pets?.[petId] ?? null;
  const sayData = leaves?.say?.data ?? null;
  const animData = leaves?.anim?.data ?? null;
  const sleepData = leaves?.sleep?.data ?? null;

  const say = readSayText(sayData);
  const anim = readAnimName(animData);
  const sleeping = readSleeping(sleepData);
  const work = readWorkState(pollState);

  const state = {
    pet: {
      name: typeof o.petName === 'string' && o.petName.trim() !== '' ? o.petName.trim() : petId,
      say,
      /* say 的计数器：设备用它判"是不是同一句台词被 state 每拍重发"。
       * state 是整段投影，动画一变就会重推整段；没有这个字段的话设备会把同一句
       * 气泡重新打字、说话表情也跟着重启（用户实测的"动作被重置"来源之一）。 */
      sayCounter: leaves?.say?.counter ?? 0,
      /* 这句台词的展示时长（毫秒）。设备用它在本地兜底收起：
       * 正常路径是 bridge 到期把 say 收敛成 null（设备据此清气泡），但那次 null
       * 若在 WS 重连/丢包时没送到，设备就永远停在最后一句。带上下发后设备可以
       * "到点自己收"，不依赖链路状态。 */
      sayDurMs: readSayDuration(sayData),
      anim,
      sleep: sleeping,
      work,
    },
    // 电量由设备自己测（板子上是 GPIO9 分压，没有电量计），bridge 不回填。
    battery: null,
    net: { ok: o.dshOk !== false, rtt: Number.isFinite(o.rttMs) ? Math.max(0, Math.round(o.rttMs)) : 0 },
    ts: Number.isFinite(o.now) ? o.now : Date.now(),
  };

  // meta：bridge 内部用来判断"该不该推动画/该不该念"，不下发。
  const meta = {
    petId,
    animName: anim,
    animCounter: leaves?.anim?.counter ?? 0,
    sayText: say,
    sayCounter: leaves?.say?.counter ?? 0,
    sleeping,
    workState: work,
    // 只比 pet 段：net.rtt/ts 每拍都变，拿它们判"变了没有"会永远认为变了。
    petKey: JSON.stringify(state.pet),
  };

  return { state, meta };
}

/**
 * 投影器：给装配层用的一层薄包装，负责把"当前宠物名"缓存进来（名称来自 /config，不在 /state 里）。
 *
 * @param {object} opts
 * @param {() => {id: string, name: string}|null} opts.getPet - 当前宠物（由 index.mjs 在配置会话中维护）。
 * @returns {{project: Function}}
 */
export function createStateProjector(opts) {
  /**
   * 上一次看到的台词叶子：{ text, durMs, since }。
   *
   * 为什么要跨调用记状态：`duration` 是**从写叶子那一刻**开始算的，而投影是纯函数、
   * 每拍拿到的只是"叶子现在是什么"。用 `since` 记住第一次见到这句的时间，
   * 才能算出"还剩多久"，到点把 say 收敛成 null（设备据此收起气泡）。
   */
  let seen = { text: null, counter: null, durMs: SAY_DEFAULT_MS, since: 0 };

  return {
    /**
     * @param {object} pollState - PollState。
     * @param {object} [extra]
     * @param {boolean} [extra.dshOk]
     * @param {number} [extra.rttMs]
     * @returns {{state: object, meta: object}}
     */
    project(pollState, extra = {}) {
      const pet = opts.getPet();
      if (!pet) throw new Error('投影器尚未拿到宠物配置：请先 GET /config');
      const projection = projectState(pollState, {
        petId: pet.id,
        petName: pet.name,
        dshOk: extra.dshOk !== false,
        rttMs: extra.rttMs ?? 0,
      });

      // 台词到期收敛：没到新台词就一直用 seen.since 计时，到点让 say 变 null。
      const leaf = pollState?.pets?.[pet.id]?.say;
      const rawText = projection.meta.sayText;
      const counter = leaf?.counter ?? null;
      const now = Date.now();
      // 用 counter 判"换了一句"而不是只看文本：同一句台词被再写一次（重复提醒）
      // 也应当重新计时，否则它会因为"文本没变"而永远显示不出来。
      if (rawText !== seen.text || counter !== seen.counter) {
        seen = { text: rawText, counter, durMs: readSayDuration(leaf?.data), since: now };
      }
      if (rawText !== null) {
        const expired = seen.durMs === 0 || now - seen.since > seen.durMs;
        if (expired) {
          projection.state.pet.say = null;
          projection.meta.sayText = null;
          // petKey 变了才会推给设备（index.mjs 用它对"有没有变化"做判定）
          projection.meta.petKey = JSON.stringify(projection.state.pet);
        }
      }
      return projection;
    },
  };
}
