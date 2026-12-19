# WebSocket 协议 v1（bridge ⇄ 设备）

> 设备与 PC 之间**只有一条 WebSocket 连接**。控制、帧、音频全部在同一条连接上复用。
> 设计理由：固件只需一个网络任务、一套重连/心跳逻辑；RAM 与代码量最低。
> 帧的二进制布局见 `docs/frame-format.md` §4。

---

## 1. 连接

```
ws://<PC 的 WLAN IP>:8790/?t=<token>
```

- bridge **只监听 WLAN 网卡的一个具体 IP**（不绑 `0.0.0.0`），端口 8790。
- `token` 是 32 位十六进制随机串，写在 `bridge/config.local.json`（不入库），设备首次配网时由用户输入或由配网接口下发。
- token 不匹配：服务端在 upgrade 前直接回 401 并断开，**不进入 WebSocket**，也不返回任何版本/能力信息（不泄露服务指纹）。
- 设备侧 TLS：v1 不做（同一局域网、token 鉴权、DSH 那侧始终 loopback）。若以后要跨网，再上 `wss://` + 自签证书 + 证书指纹固定。
- 同一个端口另有 **给人在手机/电脑上看的只读 HTTP 面板**（`GET /panel?t=<token>`、`GET /panel.json?t=<token>`，
  复用同一把 token、非 GET 一律拒绝）；它不属于设备协议，设备不必实现，WebSocket upgrade 与普通 HTTP 完全分流。

---

## 2. 生命周期

```
设备                                          bridge
 │── TCP/WS 连接（带 token）──────────────────▶│
 │── {"t":"hello","fw":"0.1.0","w":320,"h":240,"caps":["frame","pcm","asr"]} ▶│
 │◀──────────── {"t":"welcome","srv":"0.1.0","tick":30,"maxfps":15,"time":1796731449465,
 │              "ui":{"pageHoldMs":12000,"pageHoldPerCharMs":220},"state":{…}} │
 │◀──────────── {"t":"state", …}   （之后每次 DSH 状态变化推一条）              │
 │── {"t":"ping","ts":123} ──────────────────▶│
 │◀──────────── {"t":"pong","ts":123}                                          │
```

- `hello` 必须在连接建立后 **2 秒内**发出，否则 bridge 关闭连接。
- `welcome` 里的 `state` 是**当前完整状态快照**，设备拿它做冷启动渲染，不必再拉一次。
- `maxfps` 由 bridge 下发（依据实测 WLAN 质量），设备不得自行超发 `frame_ack`。
- `welcome.ui` 下发设备端文字/页面的显示节奏（bridge 侧由 `config.ui` 钳制后下发，设备按此渲染即可）：
  - `pageHoldMs`：一屏文字的**保底停留时间/每页上限**（毫秒），bridge 钳制到 `[1500, 60000]`，缺省 `12000`（M7.16 实测语速标定）；
  - `pageHoldPerCharMs`：**每多一个字符**追加的停留时间（毫秒/字），bridge 钳制到 `[0, 2000]`，缺省 `190`（≈实测 5.3 字/秒）；
  - 设备可用 `pageHoldMs + pageHoldPerCharMs × 字数` 估算一页应停留多久；两个字段名是跨端契约，不要改名；
  - 旧固件忽略该对象即可（§3 的前向兼容）。
- 心跳：设备每 **5 秒**发 `ping`；bridge 连续 **15 秒**收不到任何消息即判死并关闭。设备侧同样在 15 秒无下行时主动重连（用于发现半开连接）。
- `welcome.time` 是 PC 侧墙钟（Unix epoch 毫秒）。设备没有 NTP，靠它在每次握手时校准一次；
  墙钟基准存 RTC 慢速内存（`RTC_NOINIT` + `esp_rtc_get_time_us`），深度睡眠/软件重启后仍能保留，
  bridge 连接后再次以 `welcome.time` 校准。桥接每 5 分钟还会主动发一条 `time`（见 §5）压住 RTC 慢时钟漂移；
  没有该字段的旧 bridge 直接跳过（UI 继续显示 `--:--`，不会显示 1970）。

---

## 3. 统一信封

所有**文本**消息都是 UTF-8 JSON 对象，顶层必有 `t`（type）字段。未知 `t` 必须被忽略（前向兼容），不得报错断开。

```jsonc
{ "t": "state", "…": "…" }
```

---

## 4. 设备 → bridge

| t | 字段 | 说明 |
|---|---|---|
| `hello` | `fw`, `w`, `h`, `caps[]` | 见 §2，连接后第一帧 |
| `ping` | `ts` | 心跳，`ts` 为设备毫秒时钟 |
| `chat` | `text` | 用户在设备上输入/说出的**一句话**，转给 DSH 聊天（不需要派活授权） |
| `dispatch` | `task`, `confirm`(bool) | 派活。`confirm` 是用户是否在屏幕上按了 ✓。**bridge 必须校验 `confirm === true` 才真正启动子进程**，否则只回一个 `task{phase:"need_confirm"}` |
| `cmd` | `op`, `args` | 调 dsh-pet 的菜单动作。`op` ∈ `pet`/`anim`/`sleep`/`wake`/`work-status`/`whisper`/`balance`/`weather`/`todo`/`display`/`home`/`image`（`args.name` 可选，缺省随机） |
| `frame_ack` | `seq`, `decode_ms` | 帧解码完成回报，bridge 用它做自适应降档 |
| `audio_ack` | `seq` | PCM 分片播完 |
| `asr_begin` | `utt` | **开始一次新录音**（设备每次开录先发）。`utt` 是设备给每次录音编的递增序号（从 1 开始）；bridge 必须丢弃上一句未提交的录音器/音频，并把 `asrLatest` 设为该序号（旧 `utt` 的在途识别结果一律丢弃） |
| `asr_cancel` | `utt` | **放弃当前录音**（没听到人声 / 太短 / 新一句开始前清理）：bridge 丢弃当前录音器与在途结果，不发 `asr_text` |
| `asr_commit` | `dur_ms`, `utt` | 录音结束，bridge 把**本次 `asr_begin` 之后**累计的 PCM 合并成 WAV 送 `/voice/hear`。`utt` 与最近一次 `asr_begin` 相同，bridge 必须原样带回 `asr_text`/`error` |
| `log` | `level`, `msg` | 设备异常上报，bridge 落盘 |

设备 → bridge 的**二进制**消息：`kind = 0x03`，内容是**裸 PCM16 分片**（16kHz 单声道，小端），用于录音上行。分片大小由设备决定，bridge 只把分片拼到当前 `asr_begin` 对应的录音器里，直到 `asr_commit` 或 `asr_cancel`。

---

## 5. bridge → 设备

| t | 字段 | 说明 |
|---|---|---|
| `welcome` | `srv`, `tick`, `maxfps`, `ui`, `time`, `state` | §2。`ui: {pageHoldMs, pageHoldPerCharMs}` 是设备端 UI 节奏（钳制后的值，见 §2）；`time` 是 PC 墙钟 Unix ms，用于校准设备时钟（可选，见 §2） |
| `time` | `time` | PC 墙钟 Unix ms。连接期间每 5 分钟一条（`TIME_SYNC_INTERVAL_MS`）；设备收到后重定 RTC 墙钟基准，与 `welcome.time` 行为相同。旧固件忽略未知 `t`，兼容 |
| `pong` | `ts` | 心跳回应 |
| `state` | `state` | 完整状态快照（结构见 §7）。**变化即推，不限频率**，设备自行丢弃过期的 |
| `anim` | `name`, `fps`, `loop`(bool), `source` | 指示设备播某个动画。`source:"local"` = 本地已有帧，直接从 TF 卡播；`source:"stream"` = bridge 随后会推帧 |
| `say` | `text`, `ttl_ms` | 气泡文字（可带打字机效果） |
| `toast` | `text`, `level` | 一闪而过的提示（如"已派活"、"网络抖了"） |
| `task` | `phase`, `text`, 以及 done/error 上的扩展字段 | 派活进度。`phase` ∈ `need_confirm`/`started`/`working`/`done`/`error`。见下方 §5.1 |
| `asr_text` | `text`, `final`(bool), `utt` | 语音识别结果；`final:false` 是中间结果（v1 只有 final）。`utt` 回显 `asr_commit` 的序号：**设备只接受等于"当前这一句"的结果，迟到的旧结果丢弃** |
| `error` | `code`, `msg`, `utt` | 协议级错误，设备应显示并记录；`code` 以 `asr_` 开头时同样带 `utt` |

> **识别是异步的**：上一句的 `asr_text` 完全可能在用户已经开始说下一句时才回来。
> 设备每次开始录音就分配新 `utt`、只期待新序号的结果；bridge 在收到 `asr_begin`
> 时重置录音器并更新 `asrLatest`，旧结果回来时直接丢弃、不下发。设备作废的录音
> 必须发 `asr_cancel`（或由下一次 `asr_begin` 覆盖），否则它的分片会被拼进下一句。
> 两层一起保证屏幕上永远不会出现"上一次的识别内容"或"多次说话拼成一段"。
> 旧 bridge 不识别 `asr_begin`/`asr_cancel`、不带 `utt` 时设备按"无序号"放行
> （前向兼容），但那时没有这层保护；旧设备不发 `asr_begin` 时 bridge 在首个分片
> 或 `asr_commit` 处仍兼容创建录音器。

bridge → 设备的**二进制**消息：
- `kind = 0x01` 帧（布局见 `docs/frame-format.md` §4）
- `kind = 0x02` PCM 播放分片：`[u8 kind][u32 seq][u16 rate][u8 ch][u8 bits][u32 len][int16 pcm…]`
- `kind = 0x04` **静帧图片**（M7.15：聊天/碎碎念的配图、菜单「图片」的桌面表情包），小端：

  ```
  偏移  类型   字段
  0     u8     kind = 0x04
  1     u32    len           // 彩色 JPEG 字节数（设备上限 140 KB）
  5     u32    show_ms       // 设备自动收起时长；0 = 设备默认 6000 ms
  9     …      colorJpeg[len]
  ```

  设备收下后解到**独立**的 RGB565A8 缓冲（上限 300×220，不缩放、不参与动画双缓冲），
  以全屏浮层展示：点一下立刻收起，到 `show_ms` 自动收起。**不透明 JPEG**（无 A8 遮罩），
  bridge 侧先把表情包 PNG 等比缩进 300×220 并强制 `yuvj420p` 再发 —— 设备 ROM tjpgd
  不支持 4:4:4，PNG 直转 JPEG 默认会选 4:4:4，表现为 `jd_prepare` 失败（见 bring-up §25.3）。
  静帧图片是低频一次性操作，**不进 fps 自适应、不与动画帧共享解码池并发**。

### 5.1 `task` 的进度与结果（派活回馈契约）

设备屏小，bridge 对派活回馈做了两层收敛（**字段名是跨端契约**）：

| phase | `text` 语义 |
|---|---|
| `need_confirm` | 待确认的任务摘要（≤60 码点） |
| `started` | 任务摘要（≤80 码点） |
| `working` | **真实进度，最多每 2 秒一条**：刚启动 `干活中…`；运行中 `干活中… 12s`；**正在用工具** `干活中… 12s·读文件`（只保留最近一次工具；工具名不可知时才退回 `干活中… 12s·3步`，步数 = 已发生的工具调用数）。文案总长 ≤ **16 码点**（46px 气泡两行内不截断）。节流规则：距上次发送 ≥2000ms 或粗粒度阶段变化（工具名变了）且距上次 ≥500ms，事件再多也不会刷屏 |
| `done` | 结果摘要：清洗 markdown、压缩空白、第一段优先、按码点截断到 **100**（含 `…`），尽量断在句号/逗号后，**不再出现半句话** |
| `error` | 错误摘要（同上规则，错误信息也清 markdown） |

`working.text` 里的工具名来自 `tool_call` 事件的 `tool` 字段（DSH headless 的 NDJSON 事件流，
形状见 `bridge/README.md` §7.3），由 bridge 映射成 **2~4 个汉字**的短标签：`read`→`读文件`、
`write/edit`→`改文件`、`glob`→`找文件`、`grep`→`搜索`、`bash/pwsh`→`跑命令`、`web_search`→`联网查`、
`web_fetch`→`抓网页`…

- **只改 `text`，不新增 `working` 字段**：设备回显 `text` 即可，不需要解析工具名；
- 未知工具名退化成 ≤6 个 ASCII 字符（如 `todo_write`→`todowr`）；连名字都没有（只有 `callId`）时
  进度文案显示 `调用工具 #N`；
- 映射表与"为什么必须短"见 `bridge/README.md` §7.3（**字段名是跨端契约，设备侧不要自己映射**）。

`done` / `error` 消息可额外带四个**设备可忽略**的扩展字段（面板与排障用）：

```jsonc
{
  "t": "task", "phase": "done", "text": "…摘要…",
  "fullChars": 887, "durationMs": 20400, "steps": 5,
  "tools": ["读文件", "改文件", "搜索"]   // 去重、按首次出现顺序、最多 4 个；没调用过工具 = []
}
```

- `fullChars`：原始结果字数（码点，未截断）；
- `durationMs`：本次派活耗时；
- `steps`：工具调用步数；
- `tools`：本次用过的工具短标签（与 `working.text` 里同一个映射）。**它不会让 `text` 摘要变长** ——
  设备只显示 `text`，工具清单是给 bridge 面板（`/panel.json`）和以后的功能用的。

设备按 §3 忽略不认识的字段即可；**不要**用 `text` 做"完整答案"假设 —— 全文在 bridge 的 HTTP 面板
（`GET /panel?t=<token>`，非设备协议）与 `dispatch-history.jsonl` 里。派活成功时 bridge 还可能把这段摘要
念一遍（TTS，取决于 `audio.autoSpeak` 配置），设备无需额外处理。

---

## 6. 流控与降级

设备是弱端，bridge 必须像对小孩说话一样对待它：

1. **最新覆盖**：帧不排队。bridge 只保留"每个动画的当前最新一帧"待发；设备 `frame_ack` 慢时直接丢中间帧。
2. **序号单调**：设备只解码 `seq` 大于当前显示帧的帧。
3. **自适应**：bridge 依据 `frame_ack.decode_ms` 和 WLAN 的 RTT 动态调 `maxfps`（候选档 15/12/8），并在 `state` 里告知。
4. **本地优先**：设备 `hello.caps` 里声明本地已有的动画名（或 bridge 侧维护一份"设备已装载清单"），命中本地就走 `source:"local"` 只发 `anim` 指令，**一个字节的像素都不发**。这是本项目省带宽的主要手段。
5. 断连期间的状态变更不补发；重连后 `welcome.state` 一次性对齐（状态是幂等快照，天然可丢）。

---

## 7. `state` 结构（bridge 对 dsh-pet `/state` 的压缩投影）

设备不直接消费 dsh-pet 的原始 `/state`（那里面有 61 条路由的完整状态树、多人宠物、菜单树等，设备用不上且太大）。bridge 做投影：

```jsonc
{
  "pet": {
    "name": "蓝毛小女仆",
    "say": "主人的活干完了",          // 当前气泡文字，可能为 null
    "sayCounter": 1796706938778,       // say 叶子的 counter（新增，用于去重；老设备忽略即可）
    "anim": "工作状态-忙碌点按",       // 当前动画名
    "sleep": false,
    "work": "working"                  // thinking|working|result|waiting|success|error|null
  },
  "battery": null,                     // 设备自己测，bridge 不回填（null 表示设备自管）
  "net": { "ok": true, "rtt": 12 },
  "ts": 1733374800123
}
```

字段刻意少而平：设备侧解析用固定偏移的极简 JSON 扫描器即可，不必引入完整的 JSON 库到热路径（`json_generator` 只在调试构建里用）。

### 7.1 `say` 的生命周期由 bridge 负责收敛（重要）

dsh-pet 的 `say` 叶子**不会自己过期**：它只记"最近说过什么"，web 端靠前端计时把气泡藏起来，
叶子里的文本还在。所以 bridge 必须替设备做收尾，规则是：

- 台词停留时长取 say 叶子的 `duration`（ms），缺省 **10 s**，钳制在 3 s~120 s；`duration: 0` = 不显示；
- 到点后 bridge 在 `state.pet.say` 里发 **`null`**，设备据此**收起气泡**；
- 换新台词（文本或 `counter` 变化）重新计时。

`state.pet.sayCounter`（新增，可选的向后兼容字段）= `say` 叶子的 `counter`。`state` 是整段投影，
**动画一变就会把同一句 `say` 连同整段 state 重推一次**；设备若只看文本，会把同一句气泡重新打字、
说话表情也跟着重启（用户实测的"动作定时重置"来源之一）。设备用它判"这是不是新的一句"。
注意 counter 是毫秒级大数（~1.8e12），**32 位 `int` 会饱和成 `INT_MAX`**，设备侧必须用
`double`（cJSON 的 `valuedouble`）比较，否则所有台词会被当成同一句。

设备侧语义：`state.pet.say` 为空/`null` = "收起气泡"，**不是"没有变化"**。
如果把空值当"无事发生"，最后一句会永远挂在屏幕上（空闲时气泡一直被占用）。

设备还有一层自己的兜底（`main.c` 的 bubble 归属机制）：本地提示（录音/识别/派活进度）
15 s 后自动收起；网络台词在"这一句还在打字/翻页"时延迟到放完再收，避免半句话突然消失。

---

## 8. 错误码

| code | 含义 | 设备应对 |
|---|---|---|
| `token_invalid` | token 不匹配 | 显示"配对失败"，进配网流程 |
| `dsh_unreachable` | bridge 连不上 DSH | 显示"电脑端没开"，5 秒后重试 |
| `dsh_busy` | DSH 正在处理别的任务 | toast 提示，不重试 |
| `asr_failed` | 语音识别失败 | 气泡显示"没听清，再说一次" |
| `confirm_required` | 未确认就派活 | 回到确认界面 |
| `rate_limited` | 请求过频 | 静默退避 |
| `no_credential` | **bridge 侧**缺少 `DEEPSEEK_API_KEY`，无法起模型回合 | 提示"请到电脑上配置 Key"；**不要**当成任务失败 |
| `dry_run` | bridge 处于演练模式，未真正派活 | 显示"演练模式"，不当成失败 |
| `bad_request` | 请求字段不合法 | 记录日志 |
| `dispatch_failed` | 子进程启动失败 | 播报"派活失败" |
| `recording_full` | 录音超过上限被截断 | 正常提交已录部分 |

---

## 9. 实现现状与偏差记录（bridge v0.1.0 落地后回填）

> 这一节是**契约与实现对齐的记录**。改协议时两边都要看。

| # | 偏差 | 原因 | 定论 |
|---|---|---|---|
| 1 | `maxfps` 只在 `welcome` 里下发，**不进 `state`** | §6.3 与 §7 自相矛盾（§7 的 state 结构没有该字段） | 以 §7 为准，`state` 保持小；自适应档位随 `welcome` 与重连更新 |
| 2 | `anim.loop` 由动画名启发式判断（`/循环|待机|呼吸|idle/`） | manifest 里没有 loop 字段 | 暂定；后续在 manifest 加 `loop` 字段再改严格判断 |
| 3 | 设备声明本地动画用 `caps: ["anim:<动画名>"]` | §6.4 只说"声明本地已有"，没规定格式 | 固定为这个前缀形式 |
| 4 | `welcome` 之后再补发一条同内容的 `state` | 让设备首帧与后续更新走**同一条解析路径** | 保留，幂等无害 |
| 5 | 错误码在 §8 之外有扩展 | 实现需要 | 设备必须**忽略未知 code**，不得报错断开 |
| 6 | 不单独下发 `say`，气泡文本只走 `state.pet.say` | 两个来源会闪两次 | 以 `state` 为唯一气泡真源；`say` 类型保留但不用 |
| 7 | `pet`/`home` 命令为近似实现 | dsh-pet 的点击回应/回家是渲染端本地行为，**没有 HTTP 路由** | `pet` → 随机点播 `animations.clicks`；`home` → 走 `position` 回角落 |
| 8 | 派活任务文本经 **stdin** 传入（`dsh headless ... -`），不走命令行参数 | Windows 上 `dsh` 是 `.cmd` 垫片：Node 24 用 `shell:false` 直接 spawn 会 `EINVAL`；而经 `cmd.exe` 传任务文本时，`& | % "` 都是注入面 | 定论：**任务文本永不上命令行**；`taskDelivery:"argv"` 模式在 `.cmd` 垫片下主动拒绝 |
| 9 | `welcome` 新增 `ui: {pageHoldMs, pageHoldPerCharMs}` | 设备端文字页需要按字数估算停留时间，原协议没有下发渠道 | 定论：随 `welcome` 下发（bridge 侧 `config.ui` 钳制），字段名是跨端契约；旧固件忽略即可 |
| 10 | `task{working}` 有真实进度（≤2s 一条、带秒数/**当前工具名**/步数）；`task{done\|error}` 的 `text` 是 100 码点摘要，另带 `fullChars`/`durationMs`/`steps`/`tools` 扩展字段 | 原实现只有一句"干活中…" + 160 字硬截断，设备干等且看不到全文、也看不到"在用什么工具" | 定论：进度节流 + 摘要化 + 工具名短标签；扩展字段设备可忽略，全文走 bridge 面板/JSONL |
| 11 | 同端口新增 `GET /panel`、`GET /panel.json`（token 保护、只读） | 设备屏太小，派活全文没地方看 | 定论：非设备协议；复用同一把 token，WS upgrade 与普通 HTTP 分流，不新增端口 |

### 两条实现层面的经验（值得写进契约）

1. **`net.rtt` 不能用长轮询耗时测**。稳态下长轮询本来就会挂满 10 秒超时，
   拿它当 RTT 会让设备误判"网络极差"而降档。必须用独立轻量短请求测量（bridge 每 30 秒校准一次）。
2. **默认宠物不能死认 `main`**。实测用户的 `main` 是 `display:"none"` 的隐藏宠物，
   **根本不出现在 `/state.pets` 里**，死认它会导致设备永远没有表情。
   bridge 的选择优先级：显式 `petId` > 出现在 `pets` 里的 `main` > 有状态的实例 > `main` > 第一个。
