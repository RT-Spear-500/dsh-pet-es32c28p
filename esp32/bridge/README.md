# bridge —— ESP32 桌宠 ⇄ DeepSeek Harness 的 PC 侧桥

设备只做三件事：画、听、说。所有"聪明事"（连 DSH、转语音、转码动画、判断能不能派活）都在 PC 侧的
这个 Node 常驻进程里做。协议契约见 [`../docs/protocol.md`](../docs/protocol.md)，帧格式见
[`../docs/frame-format.md`](../docs/frame-format.md)，整体分工见 [`../docs/architecture.md`](../docs/architecture.md)。

```
┌──────────────┐   WLAN, ws://<PC 的 WLAN IP>:8790/?t=<token>   ┌──────────────────────────┐
│ ESP32-S3     │ ◀───────────────────────────────────────────▶ │ bridge（本目录，Node）    │
│ 320×240      │    文本 JSON {t} + 二进制帧/PCM 分片            │  · 鉴权 / 心跳 / 流控      │
│ 设备          │                                                │  · /state 长轮询 → 投影    │
└──────────────┘                                                │  · ffmpeg：mp3→PCM16      │
                                                                │  · dsh headless 派活       │
                                                                │        │ HTTP 127.0.0.1    │
                                                                │        ▼                   │
                                                                │  DeepSeek Harness（dsh-pet）│
                                                                └──────────────────────────┘
```

**为什么不让设备直连 DSH**：DSH 的 dsh-pet 路由是**本机回环、无鉴权**的（61 条路由，谁连上谁就能操作
桌宠、读配置、发聊天）。设备在局域网里，网线另一头可能是任何一台机器。bridge 是把"无鉴权的本机服务"
与"有鉴权的局域网设备"隔开的唯一一道墙：它只绑一块网卡、只要一个 32 位 hex token、HTTP 面只有 404
与两个 **token 保护的只读面板路由**（`/panel`、`/panel.json`，见 §7.5）。

> 派活回馈：设备屏小，`task{done}` 只显示 100 字摘要；**全文与历史**在 HTTP 面板
> `http://<电脑 IP>:8790/panel?t=<token>` 里看（同一端口、同一把 token，不新增端口）。

> 校时：`welcome.time` 在每次握手时下发 PC 墙钟；连接期间 `ws.mjs` 每 5 分钟再推一条
> `{"t":"time","time":<Unix ms>}`（`TIME_SYNC_INTERVAL_MS`，日志 `周期校时已下发`），
> 设备据此重定 RTC 墙钟基准（`protocol.md §2/§5`）。旧固件忽略未知 `t`，兼容。

---

## 1. 目录

| 文件 | 职责 |
|---|---|
| `index.mjs` | 装配入口：读配置 → 探 DSH/选宠物 → 扫烘焙产物 → **最后**才开 WS 监听 → 长轮询循环 → 优雅退出 |
| `config.mjs` | 配置模板/校验/CLI 覆盖；`assertBindIp`（拒绝通配）、`assertDshBase`（只许回环） |
| `log.mjs` | 单行结构化日志、token 脱敏、可中断 sleep |
| `dsh-pet.mjs` | dsh-pet HTTP 客户端：业务错误 `{ok:false}` 会转成异常，而不是当成功 |
| `state-projector.mjs` | 把 dsh-pet 的完整 `PollState` 压成 `protocol.md §7` 的 14 个字段 |
| `frames.mjs` | 扫描 `assets-out/`、组 `kind=0x01` 帧、最新覆盖式推流泵、fps 自适应 |
| `audio.mjs` | TTS：mp3/wav → ffmpeg → 16k mono PCM16（磁盘缓存）；ASR：上行 PCM → WAV |
| `image.mjs` | 桌面表情包 PNG → 设备能解的 JPEG（`kind=0x04` 静帧图片，`bridge/.cache/images/` 缓存）；`listMemeNames` 从合并配置 `main.memes` 取池 |
| `dispatch.mjs` | 确认闸 + `dsh headless --json` 子进程 + NDJSON 事件 → `task{phase}`；含进度节流与结果摘要 `summarizeTaskText` |
| `history.mjs` | 派活历史：内存最近 50 条 + `dispatch-history.jsonl` 追加写（启动回填，写盘失败不影响派活） |
| `panel.mjs` | 派活面板：自包含 HTML（内联 CSS/JS，无外网资源）+ 表格渲染纯函数 |
| `ws.mjs` | WS 服务端：upgrade 前鉴权、hello/welcome、心跳、限流、各 `t` 的分发、`/panel` HTTP 路由 |
| `test/` | 七个自测脚本（见 §11）；`config.test.json` 是公开假凭据夹具 |

依赖只有 [`ws`](https://github.com/websockets/ws) 一个；运行需要 **Node ≥ 20**（实测 24.21.0），
不需要构建步骤。

---

## 2. 快速开始

```bash
cd esp32/bridge
npm install            # 只装 ws；国内可先 export HTTPS_PROXY=http://127.0.0.1:7897
node index.mjs         # 或 npm start
```

### 2.1 第一次运行：填 `bindIp`

第一次运行**一定失败**，这是设计：

```
已生成配置模板：.../esp32/bridge/config.local.json
它包含随机 token，且 bindIp 故意留空 —— 请先填写再启动。
本机网卡 IPv4：WLAN=192.168.1.23、以太网=10.0.0.5
```

打开 `config.local.json`：

```jsonc
{
  "token": "4f9c…（自动生成的 32 位 hex，设备配对凭据）",
  "bindIp": "",        // ← 填上面列出的、和设备同一个 WLAN 的那块网卡的 IPv4
  "port": 8790,
  "dshBase": "http://127.0.0.1:58428/dsh-pet-7340"
}
```

`bindIp` 为什么不能是 `0.0.0.0`：那会把 8790 暴露给本机所有网卡（含 VPN、虚拟网卡、热点）。
bridge 只认"本机某块网卡上的具体 IPv4"，写错/写通配直接拒绝启动，不会先绑后报错。

#### 懒人选项：`"bindIp": "auto"`（推荐）

笔记本一换网络 WLAN 的 IPv4 就变，写死的值第二天就启动不了 —— 本项目实测撞上过：
配置里是 `10.217.235.36`，第二天网卡变成 `10.193.3.106`，bridge 直接拒绝启动。

填 `"auto"` 就不用手改：

```jsonc
"bindIp": "auto"
```

bridge 会按这个顺序挑一块网卡：**排除虚拟/隧道网卡**（VMware、Hyper-V vEthernet、
Radmin、Tailscale、WSL…这些也能 bind 但设备永远连不上）→ 名字像无线的优先
（WLAN/Wi-Fi/无线）→ 私有网段优先（192.168 > 10 > 172.16-31）→ 最后按网卡名兜底。

启动日志会明确告诉你选了谁：

```
INFO [bridge] bindIp=auto → 本次绑定 10.193.3.106（仍然只绑一块网卡，不是通配；换网后重启会自动重选）
```

**`auto` 不等于放开通配**：它解析出来的仍然是一个具体单播地址，安全检查的语义不变
（`test/security-check.mjs` 里有专门断言盯着这一点）。想看它选了哪块又不想启动服务，
用 `node index.mjs --print-config`。

### 2.2 设备侧要填什么

- 服务器：`ws://<bindIp>:<port>/?t=<token>`（设备固件会自己拼 `?t=`，界面上只填 IP/端口/token）；
- 端口默认 `8790`；token 就是 `config.local.json` 里的 32 位 hex；
- token 错了服务端在 upgrade 阶段回 401，设备侧表现为"配对失败"。

### 2.3 正常启动后看什么

```
INFO [bridge/main] DSH 可达 {"baseUrl":"http://127.0.0.1:58428/dsh-pet-7340","counter":179645…,"rttMs":28}
INFO [bridge/main] 目标宠物 {"reason":"startup","id":"main","name":"蓝毛小女仆","display":"none",…}
INFO [bridge/main] 初始状态已就绪 {"counter":179645…,"pet":"蓝毛小女仆","say":null,"anim":null,"work":"working"}
INFO [bridge/history] 派活历史已加载 {"filePath":"…\\esp32\\bridge\\dispatch-history.jsonl","lines":0,"kept":0,"max":50,"created":true}
INFO [bridge/main] listening ws://192.168.1.23:8790 (bindIp=192.168.1.23, port=8790, wildcard=false)
INFO [bridge/main] 派活面板 http://192.168.1.23:8790/panel?t=<token>（token 见 config.local.json；…）
INFO [bridge/ws]   设备连接 {"session":"7fa4d9cd","remote":"192.168.1.50","total":1}
INFO [bridge/ws]   设备已握手 {"fw":"0.1.0","screen":"320x240","caps":["frame","pcm","asr"],"localAnims":12}
```

`listening …` 这一行是固定格式（验收脚本/排障都 grep 它），`wildcard=false` 是第二道自检的结果。
`派活面板 …` 一行给出面板地址（token 是占位符，不会打印明文）。

DSH 没开也能启动：日志会写 `DSH 不可达`，设备连上来看到 `net.ok=false`，bridge 每秒重探，连上后自动补配置与状态。

---

## 3. 配置参考

`config.local.json` 由首次运行生成（在 `.gitignore` 里，不入库）。所有字段都有默认值，缺省即可跑；
改完重启生效（配置不做热加载，避免半改状态）。

| 字段 | 默认 | 说明 |
|---|---|---|
| `token` | 随机 32 hex | **设备配对凭据**。改它等于把所有已配对设备踢下线。日志里只会出现 `abcd…ef01` 形式 |
| `bindIp` | `""`（必填） | 本机某块网卡的具体 IPv4；通配地址一律拒绝启动；`127.0.0.1` 仅用于本机自测 |
| `port` | `8790` | `0` = 系统分配端口，只建议配合 `bindIp=127.0.0.1` 自测 |
| `dshBase` | `http://127.0.0.1:58428/dsh-pet-7340` | dsh-pet 的基址，**必须回环**（防把无鉴权路由挂到外网） |
| `maxfps` | `15` | 推流 fps 上限；实际档位在 15/12/8 里按 `frame_ack.decode_ms` 自适应 |
| `ui.pageHoldMs` | `12000` | 设备端文字页的**保底停留时间/上限**（ms）。随 `welcome.ui` 下发，钳制 `[1500,60000]`；字段名是固件契约 |
| `ui.pageHoldPerCharMs` | `190` | 设备端**每字追加**停留时间（ms/字，按实测语速标定：约 5.3 字/秒）。随 `welcome.ui` 下发，钳制 `[0,2000]`；字段名是固件契约 |
| `petId` | `""`（自动） | 想固定显示哪只宠物就填它的 id；空 = `main` → 配置里第一只 |
| `assetsDir` | `esp32/assets-out` | 烘焙产物目录（相对 `esp32/bridge/`） |
| `ffmpeg` | 本机绝对路径 | TTS 转码用；不存在时音频功能自动关闭且启动时 WARN |
| `autoFixPetDisplay` | `false` | `true` = 启动时若宠物 `display:"none"` 就 POST `/pet-display` 改成 `web`（**写用户配置**，默认关闭） |
| `dispatch.bin` | `"dsh"` | dsh 可执行名/路径；Windows 上会自动按 `PATHEXT` 找到 `dsh.cmd` |
| `dispatch.permissionMode` | `"workspace-write"` | 传给 `--permission-mode`；必须是本机 DSH 已注册的预设（`read-only`/`workspace-write`/`danger-full-access`/`auto`） |
| `dispatch.approvalPolicy` | `"never"` | `ask` 或 `never`（无人值守场景必须 `never`，否则子进程会挂起等审批） |
| `dispatch.timeoutMs` | `300000` | 单次派活超时；到点杀**整棵进程树** |
| `dispatch.taskDelivery` | `"stdin"` | 任务投递方式：`stdin`（默认，安全）或 `argv`（见 §7.2） |
| `dispatch.dryRun` | `false` | **本机已关**（真派活已验证）。默认模板仍是 `true`：只打印将要执行的命令，不真跑。见 §7.1 |
| `audio.enabled` | `true` | ffmpeg 缺失时会被强制关掉（`config.audio.enabled` 实际值看日志） |
| `audio.autoSpeak` | `true` | 状态里 `pet.say` 变化时自动 TTS 念出来 |
| `audio.voice` / `audio.rate` | `""` / `"+0%"` | 透传给 dsh-pet `/voice/speak` 的音色/语速 |
| `audio.maxRecordSeconds` | `60` | 单次录音上限，超出丢弃并回 `recording_full` |
| `audio.cacheDir` | `%LOCALAPPDATA%\dsh-pet-bridge\tts-cache` | PCM 缓存目录（按 `text+voice+rate` 哈希），刻意放仓库外 |
| `log.level` | `"info"` | `debug`/`info`/`warn`/`error`/`silent` |

CLI 覆盖（只影响本次进程，不改文件）：

```
node index.mjs --config <path> --bindIp <ipv4> --port <n> --assets <dir> --dsh-base <url>
               --log-level <level> --no-audio --allow-live-dispatch --print-config --help
```

`--print-config` 打印生效配置（token 脱敏）后退出，排障时很有用。

---

## 4. 安全模型（这是本模块的核心，不是附录）

| 风险 | 处理 |
|---|---|
| 监听面过大 | `assertBindIp` 只接受本机网卡上的具体 IPv4；`0.0.0.0`/`::`/`*`/空串全部拒绝启动；`listen()` 之后再断言一次实际地址，不一致就退出 |
| 无鉴权访问 | WS 在 **upgrade 之前**校验 `?t=`：sha256 后 `timingSafeEqual`（长度不泄漏、不短路）；不匹配回裸 `HTTP/1.1 401` 并断开，**不进入 WebSocket、不回任何版本/能力信息** |
| 日志泄露凭据 | 启动横幅只打 `token: abcd…ef01`；401 日志只记"有没有带 token"（`hadToken`），不记 token 本身 |
| DSH 路由外泄 | HTTP 面只有 404 + 两个 **token 保护的只读面板路由**（`/panel`、`/panel.json`，见 §7.5）。不反代、不转发、没有静态目录、没有 `/state` 透传 |
| 面板泄露任务内容 | 面板复用同一把 `config.token`（`tokenMatches`：sha256 + `timingSafeEqual`，长度不泄漏）；token 错回 **401 纯文本**；只读（非 GET 直接 405/404，不做事）；面板 HTML 自包含、不引外网资源 |
| 任务注入 | 派活的任务文本只走 **stdin**，命令行上只有白名单校验过的固定参数（见 §7.2） |
| 误派活 | 设备不带 `confirm:true` 时 bridge 只回 `task{phase:"need_confirm"}`，不 spawn；首次真跑还要显式关 `dryRun` |
| 强杀 | 超时/取消用 `taskkill /T /F` 杀整棵进程树，避免 dsh 拉起的工具进程变孤儿 |

不做 TLS（`wss://`）：v1 就是同一局域网 + token + 本机回环 DSH，上自签证书的复杂度换不来对应收益；
跨网部署再上 `wss://` + 证书指纹固定。

---

## 5. 与 DSH（dsh-pet）的对接

### 5.1 选哪只宠物

`/config` 的顶层是「条目名 → 条目配置」，条目里的 `pets[]` 才是实例。选择顺序：

1. 配置里显式 `petId` 且存在（用户说了算，即使它当前没有状态）；
2. `/state.pets` 里有 `main` → `main`；
3. `/state.pets` 里有配置中的实例 → 配置顺序第一只（= PC 上真正有气泡/动画的那只）；
4. 没有 `/state` 信息时：`main`；
5. 配置里第一只实例。

**为什么不是死认 `main`**：实测主宠可能是 `display:"none"` 的隐藏宠物，`/state.pets` 里根本没有它，
有气泡/动画的是另一只。此时死认 `main` 会让设备变成一只"永远没表情"的宠物。

**运行期不跟随**：选定后本会话不再切换，只在启动/重连/配置信号时重新对齐，否则设备上的气泡与动画
会随 PC 上另一只宠物的活动来回跳。想固定看哪只就直接配 `petId`。

`/state` 里没有宠物名（只有 id），所以名字从 `/config` 缓存，`sections.config.counter` 变化时重拉。

#### 用 `--list-pets` 先看清有哪些 id（推荐）

别猜 id，直接让 bridge 列出来：

```bash
node index.mjs --list-pets
```

本机实测输出（2026-12-05）：

```
DSH 里的宠物实例（* = 有实时状态，设备能显示表情）：

  id          名称              display   状态          备注
  ──────────────────────────────────────────────────────────────────
  main        蓝毛小女仆           none      —           display=none，设备拿不到它的状态
  pet-2       Claude          web       待机呼吸休闲      ← 当前会被选中
                                        气泡 81 字

当前没有配 petId（自动选择模式）。现在会选中 "pet-2"。

想钉住某一只，把下面这行写进 esp32/bridge/config.local.json（顶层字段）：
  "petId": "pet-2",
```

这张表把本项目的核心取舍暴露得很清楚：

| 你钉住谁 | 设备上看到什么 |
|---|---|
| `"petId": "main"`（蓝毛小女仆，`display:"none"`） | 造型是你要的那只，但**没有气泡、没有动画更新** —— 因为 `display:none` 的宠物不进 `/state.pets`，压根没有状态可读 |
| `"petId": "pet-2"`（Claude，`display:"web"`） | 完整体验：气泡、动画、工作状态都在 |
| 不配（自动） | 启动时选"有状态的那只"，即 `pet-2` |

想让**女仆也活起来**，只能在 dsh-pet 配置里把 `main` 的 `display` 从 `none` 改成 `web`
（`autoFixPetDisplay:true` 可以让 bridge 帮你改，但那是**改用户的 DSH 配置**，默认关闭；
也可以随时用 `POST /pet-display` 改回去）。这是产品决定，不是技术限制。

`--list-pets` 是**纯只读**的：只发 `/config` 与 `/state` 两个 GET，不写 DSH 配置、不碰 `/pet-display`、
不 spawn 任何子进程。

### 5.2 `surface=any`：为什么所有动作路由都带它

dsh-pet 的很多动作路由（`/anim`、`/chat`、`/whisper`…）会校验 `?surface=`：宠物 `display:none` 时，
`web`/`desktop`/`both` 都会被 `pet-not-displayed` 拒掉。实测主宠就是 `display:"none"`。

`any` 的语义是"我不关心渲染结果在哪"，一定放行。所以 bridge 统一用 `surface=any`：
**动作照发（桌宠该动还是动），但不替用户改显示配置**。想让桌宠在桌面上真的出现，那是用户在 DSH 里
自己的选择；确实需要自动化时把 `autoFixPetDisplay` 设为 `true`（会写配置，日志里有 WARN）。

### 5.3 状态投影（`state-projector.mjs` → `protocol.md §7`）

`GET /state` 返回的是 7 个 section 的完整树 + 多宠物 + 每叶子 `{counter,data}`，设备用不上也放不下。
投影只留：

```jsonc
{
  "pet": { "name": "蓝毛小女仆", "say": null, "anim": null, "sleep": false, "work": "working" },
  "battery": null,
  "net": { "ok": true, "rtt": 28 },
  "ts": 1796455106382
}
```

- `say`：`pets.<id>.say.data`，`clear:true` → `null`；换行/多空白压成单空格；≤120 码点（超出截断加 `…`）；
- `anim`：只认 `{name}`。`{url}` 是 webm 网络素材，设备没有 VP9 解码器、bridge 也不代理网络素材，
  所以投影成 `null`（详见 §12 偏差）；
- `sleep`：`pets.<id>.sleep.data.sleeping`；
- `work`：`sections.workStatus.data.state`，六档 `thinking|working|result|waiting|success|error` 或 `null`；
- `battery`：恒 `null`（设备自己测，见 §7 注释）；
- `net.rtt`：轻量短请求测得的真实 RTT（每 30s 校准；**不是**长轮询的挂起时长）；`ts`：bridge 当前时间。

投影器是纯函数（时钟可注入），同一输入永远同一输出 → 断线重连直接全量对齐。

### 5.4 长轮询

`GET /state?since=&timeout=` 是 dsh-pet 的推送方式（`since` 与 `timeout` 要么都给要么都不给，
`timeout` ≤ 10000）。bridge 的行为：

- 启动时先 `GET /state` 拿基线，然后进 `since=counter` 的长轮询；
- 只有 `pet` 段变化或 `net.ok` 变化才推 `state`（否则每次 10s 超时都会白推一条）；
- 与 DSH 失联时推一次 `net.ok=false` 的离线投影 + `error{code:"dsh_unreachable"}`，之后退避重探；
- 重连后重拉 `/config`（宠物可能被改名/改 display），再继续长轮询。

---

## 6. 动画帧推流（`frames.mjs`）

烘焙产物布局（`frame-format.md §2`）：

```
esp32/assets-out/<动画名>/manifest.json
                        color/0000.jpg 0001.jpg …
                        mask/0000.jpg 0001.jpg …      // 灰度遮罩，设备做透明/描边
```

线上帧 = `[u8 kind=0x01][u32 seq][u16 w][u16 h][u32 colorLen][u32 maskLen][colorJpeg][maskJpeg]`
（小端，17 字节头）。

推流策略：

1. **本地优先**：设备 `hello.caps` 里声明 `anim:<动画名>` 的，只发一条 `anim{source:"local"}`，
   一个像素都不发（省带宽的主要手段）；
2. **最新覆盖**：每会话一个泵，只允许一帧在途；没 ack 就丢中间帧，不排队（延迟优先于完整）；
3. **自适应**：`frame_ack.decode_ms` 的 EMA > 60ms 降档、< 25ms 连续 30 帧升档，候选 15/12/8；
4. **播完即停**：非循环动画（名字不含 `循环|待机|呼吸|idle`）播完停在最后一帧，下一拍状态变化再换；
5. 读帧失败/缺失 → `toast` 提示 + 停泵，不影响其他功能。

### 6.1 静帧图片（`image.mjs`，`kind=0x04`）

聊天/碎碎念回复里的配图、以及设备菜单「图片」请求的桌面表情包，走**独立的二进制类型**，
不进动画推流泵（原因见 `frame-format.md §4`）：

```
线上消息 = [u8 kind=0x04][u32 len][u32 show_ms][colorJpeg]   // 9 字节头，小端
```

转换要点（都是踩过坑的）：

1. **必须显式 `-pix_fmt yuvj420p`**：PNG 输入时 ffmpeg 默认选 `yuvj444p`（4:4:4），而设备
   ROM tjpgd 不解 4:4:4 —— 表现为 `jd_prepare 失败: 8`、设备只显示"图片解不开"。烘焙动画帧
   本来就是 4:2:0，这里与动画对齐。
2. **缩放必须烘焙时做完**（`scale=300:220:force_original_aspect_ratio=decrease:force_divisible_by=2`）：
   设备端不做缩放（每帧重采样会掉帧），尺寸上限 `300×220` 与固件 `FRAME_IMAGE_MAX_*` 一致；
   宽高都要偶数（4:2:0 的 MCU 对齐）。
3. **体积上限 140 KB**（固件 `NET_IMAGE_BUF_SIZE`）：超限整帧丢弃；实测表情包转完 11~25 KB。
4. **缓存键带转换版本**：改了 ffmpeg 参数要 bump `IMAGE_CACHE_VERSION`，否则会命中旧的坏格式；
   `bridge/.cache/` 已在 `.gitignore` 里（可再生，不入库）。
5. 设备上一张图还在展示时新图会被丢弃（不排队），日志 `上一张图还在展示，静帧图片 N B 丢弃`。

---

## 7. 派活（`dispatch.mjs`）

### 7.0 前提：子进程必须能拿到模型凭证（**实测踩到过，必看**）

`dsh headless` 是一个**独立子进程**，它**不会**继承桌面应用存在凭据服务里的 API Key，
只认环境变量。2026-12-05 在本机真跑一次，事件流结构与预期完全一致，但结论是失败：

```
{"type":"session","sessionId":"session-ab8100fa-…","cwd":"D:\\Custom_Programs\\ESP32"}
{"type":"status","phase":"turn_start","turn":1}
{"type":"status","phase":"step_start","turn":1,"step":1}
{"type":"status","phase":"step_end","turn":1,"step":1}
{"type":"status","phase":"turn_end","turn":1,"reason":{"kind":"error","error":{
   "message":"llm-deepseek: no API key for provider route \"deepseek-official\"; …",
   "code":"MISSING_CREDENTIAL"}}}
{"type":"final","sessionId":"…","reason":{"kind":"error",…},"text":""}
```

所以：

- **启动 bridge 的那个环境**里要有 `DEEPSEEK_API_KEY`，例如 PowerShell：
  ```powershell
  $env:DEEPSEEK_API_KEY = 'sk-…'
  node index.mjs --allow-live-dispatch
  ```
- bridge 会把这种情况转成设备错误码 **`no_credential`**（而不是笼统的 `dispatch_failed`），
  文案是"桥接缺少 DEEPSEEK_API_KEY"，设备据此提示去电脑上配置，不会误导成"任务失败"。
- 好消息：这条链路的结构是完全正确的 —— `session` → `status turn_start/step_start/step_end/turn_end`
  → `final`，`final.reason.kind` 三态可直接用于判定成功/失败/无凭证。
  也就是说剩下的只是**配一个环境变量**，协议与解析逻辑不用改。

### 7.1 两道闸

1. **确认闸**：设备 `dispatch.confirm !== true` → 只回 `task{phase:"need_confirm"}`，**绝不 spawn**；
2. **dryRun（默认开）**：即使确认了，也只打印命令并回 `error{code:"dry_run"}` + `task{phase:"error"}`。
   因为它真的跑一次会在用户 DSH 里创建 `headless` profile——那是**用户环境的状态变更**，必须由用户显式放行。

第一次真跑（确认本机 dsh 版本/预设没问题之后）：

```bash
.\start-bridge.ps1 -Kill                      # 推荐：自动注入 DEEPSEEK_API_KEY 并重启（本机已关 dryRun）
```

然后在设备上派一个小任务验证。要做"命令长什么样"的 dry-run，看启动日志的
`派活命令（dry-run 展示）` 一行，或跑 `npm run test:dispatch` 的尾部输出。

### 7.2 命令怎么拼、任务怎么送

```bash
dsh --profile headless --json --permission-mode workspace-write --approval-policy never -   # 任务从 stdin 读
```

- `-` 是 DSH headless 文档里的"从 stdin 读任务"位置参数，任务文本**逐字**从管道进；
- **任务绝不拼进命令行**：任务来自语音/输入，含 `& | % " <` 时在 Windows 经 `cmd.exe` 就是注入面；
- Windows 的 `dsh` 是 `.cmd` 垫片，Node 从 20.12 起禁止 `shell:false` 直接 spawn `.cmd`（`EINVAL`），
  所以由 bridge 在 PATH 里按 `PATHEXT` 解析出 `dsh.CMD` 路径，再用 `cmd.exe /d /s /c "<path> <固定参数>"`
  启动（`windowsVerbatimArguments:true`，路径单独加引号；其余参数过白名单校验）；
- `dispatch.taskDelivery: "argv"` 只为逐字复现文档示例/测试而留：**只允许在 bin 解析到真 `.exe`、不经
  cmd 垫片时使用**，否则直接报错（宁可不支持，也不给注入留口）。

**工作目录（`dispatch.cwd`）——任务用到的工具会以它为 cwd**

headless 里的工具（读文件/写文件/跑命令）全是**相对子进程 cwd** 的。bridge 默认继承自己的目录，
也就是 `esp32/bridge/` —— 任务写出来的文件会直接落进仓库（真实踩过：一次"整理财经新闻"的派活
把 `财经新闻日报-2026-12-07.md` 写进了 `esp32/bridge/`）。

```jsonc
"dispatch": { "cwd": "C:\\Users\\<你>\\dsh-pet-workspace" }
```

- 填了 → 子进程固定在该目录（启动时校验"必须是已存在目录"，不存在直接拒绝启动，避免跑起来才失败）；
- 留空（`""`）→ 继承 bridge 目录（老行为，兼容用）；
- 建议单独建一个工作目录，并把它当成"桌宠派活的黑板"：任务产物集中一处，也方便事后翻。


### 7.3 事件流 → 设备进度（working 有真实进度，结果不再硬截断）

`--json` 把 stdout 换成 NDJSON，事件类型：`session` / `status` / `text` / `thinking` / `tool_call` /
`tool_result` / `final`，外加回合外失败的 `error`（这种流没有 `final`）。

`tool_call` 的**真实形状**（DSH 安装包内 `@deepseek-ai/dsh-headless/src/json-stream.ts` 的
`projectJsonRun`，`case 'tool/call'`）是：

```jsonc
{ "type": "tool_call", "callId": "c1", "tool": "read", "input": { "path": "README.md" } }
```

—— **工具名在 `tool` 字段**（不是 `name`/`title`），`callId` 只是调用 id。bridge 的映射：

| 时机 | 发给设备的 `task` |
|---|---|
| 子进程起来后 | 立刻 `phase:"working", text:"干活中…"`（不等到第一行事件） |
| 运行期间（有事件时 / 1s 兜底节拍） | **最多每 2 秒**一条 `working`：刚启动 `干活中…`；运行中 `干活中… 12s`；**正在用工具** `干活中… 12s·读文件`（只保留**最近一次**工具，旧标签被替换）。工具名不可知时才退回 `干活中… 12s·3步`。节流规则 = **距上次发送 ≥ 2000ms**，**或**粗粒度阶段变化（`run`→`tool:<标签>`、工具名变了）且距上次 ≥ 500ms，事件再多也不刷屏 |
| `final` 且 `reason.kind === "completed"` 且进程 exit 0 | `phase:"done"`，`text = summarizeTaskText(final.text, 100)` |
| `final` 且 `reason.kind === "error"`、只有 `error` 事件、非 0 退出、空输出 | `phase:"error"`，`text` 同样先过 `summarizeTaskText`（错误信息也清 markdown） |
| 超时 / 取消 | 杀进程树 → `phase:"error"` |
| 派活真正结束（done 或 error 分支） | 若 `audio.autoSpeak`：把**摘要**交 TTS 念一遍（`void` 异步、不 await；失败只 WARN，不影响 `task` 消息顺序与派活结论；dry-run 不念） |

#### 工具名 → 设备短标签（`toolLabel()`，纯函数、有单测）

为什么要映射：设备气泡是 320×240 上的 **46px 高**气泡，14px 字两行约 **34 个汉字**；`tool_call.tool`
是 `read` / `web_search` / `mcp__xxx__foo` 这种英文名，直接塞进去既长又看不懂。所以 bridge 把它压成
**2~4 个汉字**，`working.text` 硬上限 **16 码点**（`WORKING_TEXT_MAX_CP`）—— 宁可退回步数文案，
也不能让设备气泡换行/截断。

| `tool_call.tool`（归一化后） | 设备文案 | 说明 |
|---|---|---|
| `read` / `read_file` / `Read` / `readFile` | `读文件` | 读文件 |
| `read_image` | `看图片` | 看图 |
| `write` / `edit` / `apply_patch` / `str_replace_editor` | `改文件` | 写/改文件 |
| `list` / `ls` / `glob` / `find` | `找文件` | 按名字找文件 |
| `grep` / `search` / `codebase_search` | `搜索` | 按内容搜 |
| `shell` / `bash` / `exec` / `terminal` / `pwsh` | `跑命令` | 跑命令/终端（`terminal_*` 等族前缀也归这里） |
| `web_search` | `联网查` | 联网搜索 |
| `web_fetch` / `fetch` / `curl` | `抓网页` | 抓取网页 |
| 其他（含未知 MCP 工具） | 原名拆开后的 ASCII，**≤6 字符** | 如 `todo_write`→`todowr`、`someReallyLongToolName`→`somere` |
| 纯中文 / 空值 / 非字符串 | `""`（空串 = 不知道） | 进度退回 `…·3步` 老文案 |
| 事件里只有 `callId` 没有工具名 | 进度显示 `调用工具 #N` | 退化文案，**不进** `done.tools` |

归一化细节：

- **`mcp__server__tool` 取最后一段**（server 名不是工具名），再匹配；大小写不敏感；
- 驼峰先拆成下划线（`readFile` → `read_file`、`webSearch` → `web_search`），`namespace.tool` 取点号后；
- 前缀族只给"看见前缀就能确认语义"的用（`terminal_*`、`bash_*`、`read_*`、`web_search*`…）：
  **不给 `list` 加前缀** —— `list_agents` 是查子代理，不是找文件。

设备端实际收到示例：

```
干活中…                  // 刚启动
干活中… 12s              // 纯思考，还没调工具
干活中… 12s·读文件       // 最近一次 tool_call 是 read
干活中… 12s·改文件       // 随后 edit 了文件：旧标签被替换
干活中… 12s·3步          // 工具名不可知，退回步数（老文案）
```

`done` 额外带 `tools`（去重、按首次出现顺序、最多 4 个；没调用过工具 = `[]`），**`text` 摘要不因它变长**：

```jsonc
{ "t":"task", "phase":"done", "text":"…摘要…", "fullChars":887, "durationMs":20400, "steps":5,
  "tools":["读文件","改文件","搜索"] }
```

**摘要规则（`summarizeTaskText(text, maxCp=100)`，纯函数、有单测）**：

1. 连续空白/换行压成单个空格；去掉 markdown 装饰（`#` 标题、`**`/`__` 粗体、`` ` `` 行内代码、
   行首 `- ` 列表、`>` 引用、分隔线、链接只留文字）——**保留文字**；
2. **第一段优先**（第一个空行前；纯标题行 `## 总结` 会跳过取第一段正文）；第一段太长或没有实际内容时退回整段；
3. 按**码点**截断到 `maxCp`（含 `…`，emoji 不会被切成半个），尽量切在 `。！？；，,.;!? ` 之后，
   找不到再硬切 —— 不再出现"半句话"。

**成功判定严格按文档**：`exit 0` **且** `final.reason.kind === 'completed'` 才算成功；只有 `text` 事件
不算（模型可能中途失败/被截断）。`stderr` 只留尾部 8KB，其余写 WARN 日志。完整结果（不截断）见 §7.5 面板。

### 7.4 失败码

`confirm_required`（未确认）、`dry_run`（安全默认）、`dsh_busy`（已有任务在跑）、`dispatch_timeout`、
`spawn_failed`、`dispatch_config`（PATH 找不到 dsh / 参数非法）、`dispatch_failed`（模型/runner 失败）、
`cancelled`。设备侧统一按 `task{phase:"error"}` 展示。

### 7.5 看派活记录：HTTP 面板 + `dispatch-history.jsonl`（**看全文就靠它**）

![派活面板](../docs/panel.png)


设备只有 320×240，派活结果只能显示 100 字摘要。**完整历史与全文（不截断）** 在 bridge 的 HTTP 面板里看：

```
http://<电脑的局域网 IP>:8790/panel?t=<token>
```

**怎么找 IP / token：**

- **局域网 IP**：在电脑上跑 `ipconfig`，看「无线局域网适配器 WLAN」下的 **IPv4 地址**（如 `192.168.1.23`）；
  或者直接看 bridge 启动日志的 `listening ws://192.168.1.23:8790 …` 一行 —— `ws://` 与 `:8790` 之间就是。
  也可以由 `config.local.json` 的 `"bindIp": "auto"` 自动选，日志会打出实际绑定的地址。
- **token**：`esp32/bridge/config.local.json` 里的 `token`（32 位 hex）—— 就是设备配对用的那一把，别外传。
- **怎么看**：手机（或另一台电脑）连**同一个 Wi-Fi**，浏览器打开上面的地址即可。端口和 WS 一样是 8790，
  **不新增端口**；面板每 3 秒自动刷新，320px 宽的手机屏也能看（统计项自动换行、表格横向滚动）。

**面板内容：**

- 顶部：bridge 版本 / DSH 是否可达 / 已连接设备数 / 当前 `say` / 派活是否在跑 / 刷新时间；
- 表格：时间、任务（截断到 40 字，`title` 里有全文）、结果 ✅/❌（失败带错误码）、耗时、工具步数、字数；
  每行的「全文」可以展开看 `resultText` **原始全文**（`<details>`）；
- `GET /panel.json?t=<token>`：给脚本/curl 用，返回
  `{ok, now, rev, bridge:{version,dshOk,devices,say,dispatch,…}, dispatches:[{id,startedAt,finishedAt,task,ok,code,durationMs,toolCalls,tools,textChars,resultText,summary}]}`
  （`tools` = 本次用过的工具短标签，如 `["读文件","搜索"]`；面板 HTML 暂未展示，字段先给脚本/以后用）；
- **鉴权**：与 WS 共用 `config.token`（`tokenMatches` 恒定时间比较），token 不对直接 **401 纯文本**；
  只读（不做 POST）；除这两个路由外仍是 404，WebSocket upgrade 路径不受影响。

**也可以直接看文件**（面板打不开 / 想 grep 原始数据时）：

```powershell
# 最新一条记录（每行一条 JSON，追加写）
Get-Content esp32\bridge\dispatch-history.jsonl | Select-Object -Last 1
```

- 路径：`esp32/bridge/dispatch-history.jsonl`（**已加进仓库根 `.gitignore`**：任务原文与结果属于本地数据，不入库）；
- 启动时读**最后 50 条**回填内存（面板只显示这 50 条），文件本身是**追加写、保留全部历史**；
- 字段：`id` / `startedAt` / `finishedAt`（ISO）/ `task` / `ok` / `code` / `durationMs` / `toolCalls` /
  `tools`（工具短标签数组，如 `["读文件","搜索"]`；旧记录没有这个字段，读的时候按 `[]` 处理）/
  `textChars` / `resultText`（全文，不截断）/ `summary`（发给设备的摘要）；
- 想清空历史：停 bridge 后删掉这个文件即可（下次启动自动重建空文件）。dry-run、失败、超时也会记一行，
  方便事后排查"上次派活到底怎么了"。

---

## 8. 音频（`audio.mjs`）

### 8.1 TTS（文字 → 设备喇叭）

```
pet.say 变化 / bridge 自己的提示
   └─ dsh-pet POST /voice/speak → mp3|wav 字节
        └─ ffmpeg -i pipe:0 -f s16le -ac 1 -ar 16000 pipe:1 → PCM16
             └─ 按 100ms 切片（kind=0x02，滑动窗口 3 片 + audio_ack）
                  └─ 设备 I2S 直写（设备不解 MP3）
```

- 缓存：`<sha256(text|voice|rate)>.pcm` 落在 `%LOCALAPPDATA%\dsh-pet-bridge\tts-cache`（仓库外），
  原子写（先 `.tmp` 再 rename），同文本并发只合成一次；
- 同一时刻只播一段（新语音到达时上一段没播完则丢弃新段，日志 debug）；
- **派活结束也会念摘要**：`task{done|error}` 发完之后，若 `audio.autoSpeak` 开着，把摘要走同一条 TTS 路径念
  一遍（`void` 异步、不 await；dry-run 不念；失败只 WARN 且失败计数与自动朗读共用，连续 3 次失败关闭本会话朗读）；
- 连续失败 3 次 → 本会话关闭自动朗读，避免每拍都报错；
- 设备 ack 超时 5s 视为播不出来，中止本段。

### 8.2 ASR（设备麦克风 → 文字）

```
设备按住说话 → 16k mono PCM16 分片（kind=0x03）→ bridge 按序累积
   └─ asr_commit{dur_ms} → 加 44 字节 WAV 头 → POST /voice/hear → asr_text{text,final:true}
```

失败回 `error{code:"asr_failed", msg:"没听清，再说一次"}`。录音超过 `audio.maxRecordSeconds` 丢弃后续分片。

---

## 9. 设备菜单命令（`cmd.op`）映射

| `op` | 参数 | bridge 做什么 | 设备看到什么 |
|---|---|---|---|
| `anim` | `name`, `facing?` | `POST /anim`（`surface=any`） | `state.pet.anim` 更新 → 推流或 `anim{source:"local"}` |
| `sleep` / `wake` | — | `POST /sleep` / `/wake?pet=` | `state.pet.sleep` 变化 |
| `work-status` | `state`（六档）或 `clear:true`；`task?` | `POST /work-status` / `DELETE` | `state.pet.work` 变化 |
| `whisper` | `image?` | `POST /whisper` | 气泡写 `say` → 自动朗读；回复带配图时额外下发 `kind=0x04` 静帧图片 |
| `image` | `name?` | 从 `main.memes` 池挑一张（指定 `name` 或随机），PNG → JPEG | `kind=0x04` 全屏图片浮层（`show_ms=7000`，点一下收起） |
| `balance` | — | `POST /balance` | `toast`（余额数值不在 §7 里，设备不展示） |
| `weather` | — | `POST /environment?fresh=1` | `toast`：`城市 天气 温度℃` |
| `todo` | `action: list/add/done/remove`，`text?`/`id?` | `/todos` GET/POST/PATCH/DELETE | `toast` 结果摘要 |
| `display` | `display: web/desktop/both/none` | `POST /pet-display`（**写配置**） | 下一次配置信号后 `state` 更新 |
| `pet`（摸摸头） | — | 从配置 `animations.clicks` 随机点播一个 | 与 PC 端点击反应一致 |
| `home`（回家） | — | 按配置 `position.corner` 折算归一化坐标 → `POST /position` | 桌宠走回角落 |

`pet`/`home` 是判断调用：dsh-pet 的"点击反应/回家"是**渲染端本地行为**，没有对应 HTTP 路由；
bridge 用最接近的公开路由做到"PC 端有同样反应"，而不是假装成功。未知 `op` 回 `error{code:"bad_request"}`。

**配图链路（M7.15）**：`chat`/`whisper` 的回复里若带 `image`（dsh-pet 的 `chatImageEnabled` /
`whisperImageEnabled`），文字气泡照旧走 `say`，图片另外下发一条 `kind=0x04` 二进制消息。
设备「图片」菜单同理：先本地展示内置演示图（离线可用），再发 `cmd{op:"image"}` 要一张桌面表情包，
到达后覆盖演示图。表情包在桌面端是 384×384 PNG（100~270 KB），bridge 用 ffmpeg 等比缩进
**300×220**、强制 `yuvj420p`、q3 转成 JPEG（约 11~25 KB），按名字缓存在 `bridge/.cache/images/`，
第二次直接命中缓存（首转 100~300 ms）。

---

## 10. 心跳与流控参数

| 参数 | 值 | 位置 |
|---|---|---|
| hello 期限 | 2s（超时 → `error` + 关闭 4001） | `ws.mjs` |
| 判死 | 15s 收不到任何消息 → `terminate` | `ws.mjs` |
| 心跳巡检 | 1s | `ws.mjs` |
| 上行消息上限 | 64 KiB（WS `maxPayload`） | `ws.mjs` |
| 下行缓冲高水位 | 256 KiB，超过丢帧 | `ws.mjs` |
| 帧在途 ack 超时 | 2s（超时按丢帧继续） | `frames.mjs` |
| 音频窗口 | 3 片；ack 超时 5s | `ws.mjs` |
| 限流 | chat 0.5/s（burst 2）、dispatch 0.1/s、cmd 5/s、asr_commit 0.5/s | `ws.mjs` |

---

## 11. 自测与验收

七个脚本互相独立，全部**不需要真实硬件**；只有 `fake-device` 会起一个真 bridge 进程并连真 DSH
（DSH 没开也能过：welcome 里 `net.ok=false`）。`audio-selfcheck` 会调本机 ffmpeg（不出声、不碰 DSH）。

```bash
cd esp32/bridge
npm install

node test/dispatch-dry-run.mjs   # 派活：命令拼装/确认闸/dryRun/NDJSON/超时/并发（假 spawn，不真跑 dsh）
node test/dispatch-feedback.mjs  # 派活回馈：结果摘要/派活历史/面板 HTML 转义/config.ui 钳制（纯函数）
node test/tool-label.mjs         # 设备气泡工具名：toolLabel 映射/working 文案/done.tools（假 spawn）
node test/frames-selfcheck.mjs   # 帧：临时目录造动画，校验 manifest 与逐字节布局、丢帧、循环、缺帧
node test/audio-selfcheck.mjs    # 音频：WAV 头/分片布局/录音封包/真 ffmpeg 转码 + 磁盘缓存命中
node test/security-check.mjs     # 安全：通配绑定拒绝、401、HTTP 404、日志脱敏
node test/fake-device.mjs        # 端到端：拉起 bridge，走 hello→welcome→state→ping→pong
npm test                         # 七连跑
```

`test/config.test.json` 是夹具：token 是公开假值、`bindIp: "127.0.0.1"`、`port: 0`（系统分配）、
`dispatch.dryRun: true`、音频关闭。**不要**把它当生产配置。

---

## 12. 与 `docs/protocol.md` 的偏差与扩展（明账）

实现时严格按文档，但文档没写死的地方有几处判断，列出来供评审：

1. **`maxfps` 不写进 `state`（§6.3 vs §7）**：§6.3 说"动态调 `maxfps` 并在 `state` 里告知"，
   但 §7 的 `state` 结构里没有 `maxfps` 字段。为了不改设备侧的定长扫描器，选择**只在 `welcome.maxfps`
   与发送端生效**（自适应降档/升档在 bridge 内部完成），`state` 保持 §7 原样。
2. **`anim.loop` 靠名字启发式**：`manifest.json` 没有 `loop` 字段（`frame-format.md §2`），
   bridge 用 `/循环|待机|呼吸|idle/i` 判断；命中的按循环播，其余播完即停。
3. **设备本地动画清单的声明格式**：§6.4 说"设备 `hello.caps` 里声明本地已有的动画名"，没规定写法。
   bridge 约定为 `anim:<动画名>`（例如 `"caps":["frame","pcm","asr","anim:待机呼吸休闲"]`）。
   未命中的动画一律走推流；两边都没有则 `toast` 提示"缺少动画"。
4. **多推一条 `state`**：`welcome` 之后立刻再推一条同内容的 `state`，让设备把"首帧"和"后续更新"
   走同一条解析路径（§3 允许未知/重复消息被幂等处理；§7 状态本身就是快照）。
5. **错误码扩展**：§8 只列了 6 个码，不足以表达全部菜单失败。bridge 在保留这 6 个的基础上扩展了
   `pet_not_displayed` / `sleeping` / `locked` / `bad_request` / `dry_run` / `dispatch_failed` /
   `recording_full` / `tts_failed` / `frame_error` / `hello_required` / `bad_json` / `internal` 等。
   设备按 §8 的约定只显示 `msg`、忽略不认识的码即可。
6. **`say` 不下发**：dsh-pet 的气泡走 `state.pet.say` + 可选 TTS，bridge 不再额外发 `say{text,ttl_ms}`
   （重复会让气泡闪两次）。`say` 消息保留给以后桥侧一次性提示用。
7. **`pet` / `home` 的近似实现**（见 §9）：文档要求"调 dsh-pet 的菜单动作"，但这两个在 dsh-pet 里
   没有 HTTP 路由，只能按公开路由做等价反应。
8. **`welcome.ui` 下发设备端 UI 节奏**：`docs/protocol.md §2` 原本没有该字段；固件需要
   `pageHoldMs` / `pageHoldPerCharMs` 两个值（字段名是**固件契约**），bridge 从 `config.ui` 钳制后放进
   `welcome.ui`。属于 v1 的向后兼容扩展（设备旧固件忽略未知字段即可）。
9. **派活进度与结果摘要**：`working` 从"只有一句干活中…"改成**最多每 2 秒**带秒数/工具名/步数
   （最近一次 `tool_call` 映射成 2~4 汉字短标签，文案 ≤16 码点；工具名不可知才退回步数）；`done`/`error`
   的 `text` 从 160 字硬截断改成 `summarizeTaskText(..., 100)` 的摘要，并带
   `fullChars`/`durationMs`/`steps`/`tools` 扩展字段（设备端按 §3 忽略未知字段）。
10. **HTTP 面板**：新增 `GET /panel`、`GET /panel.json`（token 保护、只读）。§4 安全模型里"HTTP 面只有
    404"据此更新；WS upgrade 走 `'upgrade'` 事件，与普通 HTTP 完全分流。

---

## 13. 故障排查

| 现象 | 先看什么 |
|---|---|
| 启动即退出，日志 `bindIp` | 填的是不是本机某块网卡的具体 IPv4；`--print-config` 看实际生效值 |
| 设备连不上（超时） | PC 防火墙是否放行 8790/TCP；设备与 PC 是否同一网段；`bindIp` 是否是**和 WLAN 同一个**网卡的地址 |
| 设备显示"配对失败"/401 | token 不一致；设备侧是不是输成了带空格/大小写错；重启 bridge 后 token 不会变（除非删配置） |
| 设备 welcome 后 `net.ok=false` | DSH 没开 / 端口不对 / `dshBase` 写错；日志里 `DSH 不可达` 带原因 |
| 桌宠动作不生效 | 八成是 `display:none` + 某条路由要 `surface`：bridge 已统一用 `any`；若日志有 `pet_not_displayed`，把 `autoFixPetDisplay` 开一次或去 DSH 改显示位置 |
| 设备黑屏/不动 | `assets-out` 里有没有该动画（日志 `扫描烘焙产物 {"animations":N}`）；`缺少动画：<名字>` 的 WARN；先跑 `esp32/bake` |
| 派活回 `dry_run` | 预期行为：加 `--allow-live-dispatch` 或改 `dispatch.dryRun:false` |
| 派活回 `dispatch_config` | PATH 里找不到 `dsh`；日志里有解析出的命令与报错 |
| 派活回 `dsh_busy` | 上一个任务还在跑；等它结束，或别在设备上连点 |
| 面板打不开 / 401 | token 是不是 `config.local.json` 里那把（URL 里要有 `?t=`）；手机是否同一 Wi-Fi；防火墙放行 8790/TCP。`/panel.json?t=` 可先用电脑本机 `curl http://127.0.0.1:8790/panel.json?t=<token>` 验证 |
| 面板没有记录 / 看不到全文 | 设备派活后才有记录（dry-run/失败也记）；文件 `esp32/bridge/dispatch-history.jsonl` 是否有新行；面板只显示最近 50 条，更早的看文件 |
| 没有声音 | 日志 `音频功能关闭`（ffmpeg 路径/`audio.enabled`）；DSH 侧语音服务未配置会回 `provider-missing` |
| 声音卡顿 | 看 `朗读完成 {"outcome":"timeout"}`：设备 ack 慢，考虑降 `maxfps`、检查 WLAN 信号 |

加 `--log-level debug` 能看到帧丢/ack、401 计数、投影变化、设备二进制 kind 等细节。

---

## 14. 已知限制

- 只支持一块网卡的一个 IPv4；多网卡/双栈场景请用配置值显式指定，bridge 不会替你猜；
- 不做配置热加载（改完重启）；不做多设备状态隔离（多台设备看到同一只宠物，这是产品选择）；
- TTS 缓存只增不减（按 `text|voice|rate` 哈希，条目很小；需要时手动清 `audio.cacheDir`）；
- 派活记录文件 `dispatch-history.jsonl` **只增不减**（内存只留 50 条，文件保留全部历史；需要时手动删）；
- 面板一次最多显示最近 50 条；更早的记录只能直接看 JSONL 文件；
- `anim` 的 `url` 形态（webm 网络素材）不支持（设备解不了 VP9，bridge 不代理外网素材）；
- 派活的 `permissionMode` 由配置写死，不随任务变化（避免设备侧能提权）；
- 设备 `frame_ack` 长时间不来只丢帧、不重连（重连由设备侧 15s 无下行逻辑负责）。
