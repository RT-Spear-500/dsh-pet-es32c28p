/**
 * 派活记录面板：给 `GET /panel?t=<token>` 用的**自包含 HTML**（内联 CSS/JS，不引任何外网资源），
 * 外加 `GET /panel.json?t=<token>` 的数据形状说明。
 *
 * 为什么放在独立模块：渲染是纯函数（输入 = 状态 + 记录），可以脱离网络单测；
 * HTTP 路由与鉴权在 `ws.mjs` 里，两者职责分开。
 *
 * 刷新策略：页面每 3 秒 `fetch('/panel.json?t=…')`，用服务端给的 `rev`（记录内容版本号）
 * 判断要不要重绘表格 —— 没新记录时**不重绘**，用户展开的 `<details>` 不会被每 3 秒收起。
 *
 * 样式只求"能在 320px 宽的手机上歪着看"：统计项自动换行、表格横向滚动、小字号。
 *
 * @module bridge/panel
 */

/** 面板自动刷新间隔（毫秒）。 */
export const PANEL_REFRESH_MS = 3000;

const HTML_ESCAPE = { '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' };

/**
 * HTML 转义：面板里所有来自"任务原文/结果全文"的文本都必须过这里。
 *
 * @param {unknown} value
 * @returns {string}
 */
export function escapeHtml(value) {
  return String(value ?? '').replace(/[&<>"']/g, (ch) => HTML_ESCAPE[ch]);
}

/**
 * 按码点截断（面板表格里的任务名用；全文放 `title` 与 `<details>` 里）。
 *
 * @param {string} text
 * @param {number} maxCp
 * @returns {string}
 */
export function clipCodePoints(text, maxCp) {
  const points = Array.from(String(text ?? ''));
  const cap = Number.isFinite(maxCp) ? Math.max(0, Math.floor(maxCp)) : points.length;
  return points.length > cap ? `${points.slice(0, cap).join('')}…` : points.join('');
}

/**
 * ISO 时间 → 本地 `MM-DD HH:mm:ss`（解析失败原样返回，面板不能因为一条坏记录整页崩）。
 *
 * @param {string} iso
 * @returns {string}
 */
export function formatLocalTime(iso) {
  const text = String(iso ?? '');
  const date = new Date(text);
  if (Number.isNaN(date.getTime())) return text;
  const pad = (n) => String(n).padStart(2, '0');
  return `${pad(date.getMonth() + 1)}-${pad(date.getDate())} ${pad(date.getHours())}:${pad(date.getMinutes())}:${pad(date.getSeconds())}`;
}

/**
 * 耗时 → 人话：`860ms` / `20.4s` / `1m20s`。
 *
 * @param {number} ms
 * @returns {string}
 */
export function formatDuration(ms) {
  if (ms === null || ms === undefined || ms === '') return '—';
  const n = Number(ms);
  if (!Number.isFinite(n) || n < 0) return '—';
  if (n < 1000) return `${Math.round(n)}ms`;
  const seconds = n / 1000;
  if (seconds < 60) return `${seconds.toFixed(1)}s`;
  const minutes = Math.floor(seconds / 60);
  const rest = Math.round(seconds % 60);
  return `${minutes}m${rest}s`;
}

/** 顶部统计项（服务端渲染一版，客户端 render() 再照着渲染一版）。 */
function renderStatsHtml(bridge, now) {
  const dispatch = bridge.dispatch && typeof bridge.dispatch === 'object' ? bridge.dispatch : {};
  const dshOk = bridge.dshOk === true;
  const items = [
    ['版本', `v${escapeHtml(bridge.version ?? '?')}`],
    ['DSH', dshOk ? '✅ 可达' : '❌ 不可达', dshOk ? 'ok' : 'bad'],
    ['设备', `${escapeHtml(bridge.devices ?? 0)} 台`],
    [
      '派活',
      dispatch.running === true ? '进行中' : dispatch.dryRun === true ? '空闲（dry-run）' : '空闲',
    ],
    ['当前 say', bridge.say ? escapeHtml(clipCodePoints(bridge.say, 40)) : '（无）'],
    ['刷新于', escapeHtml(formatLocalTime(now))],
  ];
  return items
    .map(
      ([key, value, cls]) =>
        `<span class="stat"><span class="k">${escapeHtml(key)}</span><b class="${cls ?? ''}">${value}</b></span>`,
    )
    .join('');
}

/** 表格一行（服务端渲染版）。 */
function renderRowHtml(record) {
  const task = String(record.task ?? '');
  const resultText = String(record.resultText ?? '');
  const detail = resultText === ''
    ? '<span class="muted">—</span>'
    : `<details><summary>全文</summary><pre>${escapeHtml(resultText)}</pre></details>`;
  const code = record.code ? `<div class="muted small">${escapeHtml(record.code)}</div>` : '';
  return (
    '<tr>' +
    `<td class="nowrap">${escapeHtml(formatLocalTime(record.startedAt))}</td>` +
    `<td><span title="${escapeHtml(task)}">${escapeHtml(clipCodePoints(task, 40))}</span></td>` +
    `<td class="nowrap ${record.ok ? 'ok' : 'bad'}">${record.ok ? '✅' : '❌'}${code}</td>` +
    `<td class="nowrap">${escapeHtml(formatDuration(record.durationMs))}</td>` +
    `<td>${escapeHtml(record.toolCalls ?? 0)}</td>` +
    `<td>${escapeHtml(record.textChars ?? 0)}</td>` +
    `<td>${detail}</td>` +
    '</tr>'
  );
}

/** 空表占位行。 */
function renderEmptyRowHtml(colspan) {
  return `<tr><td colspan="${colspan}" class="muted">还没有派活记录（设备派活后这里会出现）</td></tr>`;
}

/**
 * 渲染整个面板页（自包含：无外链 CSS/JS/图片）。
 *
 * @param {object} o
 * @param {string} o.token - 访问 token（页面内 `fetch` 刷新时带上；页面本身已被 token 保护）。
 * @param {Array<object>} [o.dispatches] - 派活记录（新 → 旧，最多 50 条）。
 * @param {object} [o.bridge] - bridge 状态（见 ws.mjs 的 buildPanelBridgeStatus）。
 * @param {string} [o.now] - 当前时间 ISO。
 * @returns {string} 完整 HTML 文档。
 */
export function renderPanelHtml({ token = '', dispatches = [], bridge = {}, now = new Date().toISOString() } = {}) {
  const list = Array.isArray(dispatches) ? dispatches : [];
  const rows = list.length > 0 ? list.map(renderRowHtml).join('') : renderEmptyRowHtml(7);
  // token 是配置里的 32 位 hex；仍然 JSON 序列化并转义 `<`，防止将来放宽格式时戳穿 <script>
  const tokenJson = JSON.stringify(String(token)).replace(/</g, '\\u003c');
  const refreshMs = PANEL_REFRESH_MS;

  return `<!doctype html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>派活记录 · dsh-pet bridge</title>
<style>
:root { color-scheme: light dark; }
* { box-sizing: border-box; }
body { margin: 0; background: #0f1115; color: #e6e6e6; font: 14px/1.5 system-ui, -apple-system, "Segoe UI", "Microsoft YaHei", sans-serif; }
.wrap { max-width: 1100px; margin: 0 auto; padding: 12px; }
h1 { font-size: 18px; margin: 4px 0 10px; }
h1 .hint { font-size: 12px; color: #9aa4b2; font-weight: 400; margin-left: 8px; }
.stats { display: flex; flex-wrap: wrap; gap: 6px 16px; padding: 8px 10px; border: 1px solid #2a2f3a; border-radius: 8px; margin-bottom: 12px; }
.stat { white-space: nowrap; }
.stat .k { color: #9aa4b2; margin-right: 4px; }
.stat b { font-weight: 600; }
.ok { color: #6ee7a8; }
.bad { color: #f28b82; }
.table-wrap { overflow-x: auto; border: 1px solid #2a2f3a; border-radius: 8px; -webkit-overflow-scrolling: touch; }
table { width: 100%; border-collapse: collapse; font-size: 13px; }
th, td { padding: 6px 8px; text-align: left; vertical-align: top; border-bottom: 1px solid #232833; }
th { position: sticky; top: 0; background: #161a21; white-space: nowrap; }
tr:last-child td { border-bottom: none; }
.nowrap { white-space: nowrap; }
.muted { color: #9aa4b2; }
.small { font-size: 11px; }
pre { margin: 6px 0 0; padding: 8px; max-height: 320px; overflow: auto; white-space: pre-wrap; word-break: break-word; background: #0b0d11; border-radius: 6px; font-size: 12px; }
summary { cursor: pointer; color: #8ab4f8; }
.foot { color: #9aa4b2; font-size: 12px; margin-top: 8px; }
@media (max-width: 480px) {
  .wrap { padding: 8px; }
  h1 { font-size: 16px; }
  th, td { padding: 4px 5px; font-size: 12px; }
}
</style>
</head>
<body>
<main class="wrap">
<h1>派活记录<span class="hint">最近 50 条 · 每 ${refreshMs / 1000} 秒自动刷新</span></h1>
<div class="stats" id="stats">${renderStatsHtml(bridge, now)}</div>
<div class="table-wrap">
<table>
<thead><tr><th>时间</th><th>任务</th><th>结果</th><th>耗时</th><th>步数</th><th>字数</th><th>详情</th></tr></thead>
<tbody id="rows">${rows}</tbody>
</table>
</div>
<p class="foot">共 <span id="count">${list.length}</span> 条 · 数据来自 <code>dispatch-history.jsonl</code> · token 错误会返回 401</p>
<noscript><p class="foot">浏览器没有启用 JS：本页不会自动刷新，手动刷新即可。</p></noscript>
</main>
<script>
(function () {
  var TOKEN = ${tokenJson};
  var REFRESH_MS = ${refreshMs};
  var DATA_URL = '/panel.json?t=' + encodeURIComponent(TOKEN);

  function pad(n) { return String(n).padStart(2, '0'); }
  function fmtTime(iso) {
    var d = new Date(String(iso || ''));
    if (isNaN(d.getTime())) return String(iso || '');
    return pad(d.getMonth() + 1) + '-' + pad(d.getDate()) + ' ' + pad(d.getHours()) + ':' + pad(d.getMinutes()) + ':' + pad(d.getSeconds());
  }
  function fmtDuration(ms) {
    if (ms === null || ms === undefined || ms === '') return '—';
    var n = Number(ms);
    if (!isFinite(n) || n < 0) return '—';
    if (n < 1000) return Math.round(n) + 'ms';
    var s = n / 1000;
    if (s < 60) return s.toFixed(1) + 's';
    return Math.floor(s / 60) + 'm' + Math.round(s % 60) + 's';
  }
  function clip(text, max) {
    var points = Array.from(String(text == null ? '' : text));
    return points.length > max ? points.slice(0, max).join('') + '…' : points.join('');
  }
  function addStat(parent, key, value, cls) {
    var span = document.createElement('span');
    span.className = 'stat';
    var k = document.createElement('span');
    k.className = 'k';
    k.textContent = key;
    var b = document.createElement('b');
    if (cls) b.className = cls;
    b.textContent = value;
    span.appendChild(k);
    span.appendChild(b);
    parent.appendChild(span);
  }

  function row(record) {
    var tr = document.createElement('tr');
    function cell(text, className) {
      var td = document.createElement('td');
      if (className) td.className = className;
      td.textContent = String(text == null ? '' : text);
      return td;
    }
    tr.appendChild(cell(fmtTime(record.startedAt), 'nowrap'));
    var task = String(record.task || '');
    var taskTd = document.createElement('td');
    var taskSpan = document.createElement('span');
    taskSpan.title = task;
    taskSpan.textContent = clip(task, 40);
    taskTd.appendChild(taskSpan);
    tr.appendChild(taskTd);
    var resultTd = document.createElement('td');
    resultTd.className = 'nowrap ' + (record.ok ? 'ok' : 'bad');
    resultTd.appendChild(document.createTextNode(record.ok ? '✅' : '❌'));
    if (record.code) {
      var codeDiv = document.createElement('div');
      codeDiv.className = 'muted small';
      codeDiv.textContent = String(record.code);
      resultTd.appendChild(codeDiv);
    }
    tr.appendChild(resultTd);
    tr.appendChild(cell(fmtDuration(record.durationMs), 'nowrap'));
    tr.appendChild(cell(record.toolCalls || 0));
    tr.appendChild(cell(record.textChars || 0));
    var detailTd = document.createElement('td');
    var fullText = String(record.resultText || '');
    if (fullText === '') {
      var dash = document.createElement('span');
      dash.className = 'muted';
      dash.textContent = '—';
      detailTd.appendChild(dash);
    } else {
      var details = document.createElement('details');
      var summary = document.createElement('summary');
      summary.textContent = '全文';
      var pre = document.createElement('pre');
      pre.textContent = fullText;
      details.appendChild(summary);
      details.appendChild(pre);
      detailTd.appendChild(details);
    }
    tr.appendChild(detailTd);
    return tr;
  }

  function render(data) {
    var bridge = data.bridge || {};
    var dispatch = bridge.dispatch || {};
    var stats = document.getElementById('stats');
    stats.textContent = '';
    addStat(stats, '版本', 'v' + (bridge.version || '?'));
    addStat(stats, 'DSH', bridge.dshOk ? '✅ 可达' : '❌ 不可达', bridge.dshOk ? 'ok' : 'bad');
    addStat(stats, '设备', (bridge.devices || 0) + ' 台');
    addStat(stats, '派活', dispatch.running ? '进行中' : (dispatch.dryRun ? '空闲（dry-run）' : '空闲'));
    addStat(stats, '当前 say', bridge.say ? clip(bridge.say, 40) : '（无）');
    addStat(stats, '刷新于', fmtTime(data.now));
    var list = data.dispatches || [];
    var tbody = document.getElementById('rows');
    tbody.textContent = '';
    document.getElementById('count').textContent = String(list.length);
    if (!list.length) {
      var tr = document.createElement('tr');
      var td = document.createElement('td');
      td.colSpan = 7;
      td.className = 'muted';
      td.textContent = '还没有派活记录（设备派活后这里会出现）';
      tr.appendChild(td);
      tbody.appendChild(tr);
      return;
    }
    list.forEach(function (record) { tbody.appendChild(row(record)); });
  }

  var lastKey = '';
  function tick() {
    fetch(DATA_URL, { cache: 'no-store' })
      .then(function (res) {
        if (!res.ok) throw new Error('HTTP ' + res.status);
        return res.json();
      })
      .then(function (data) {
        var bridge = data.bridge || {};
        var stats = document.getElementById('stats');
        var timeStat = stats.querySelector('.stat:last-child b');
        if (timeStat) timeStat.textContent = fmtTime(data.now);
        // 只用"会显示的内容"做重绘判断：rtt/uptime 这类每拍都变的字段不进 key，
        // 否则每 3 秒重绘一次，用户展开的 <details> 会被收起。
        var key = String(data.rev) + '|' + JSON.stringify({
          version: bridge.version,
          dshOk: bridge.dshOk,
          devices: bridge.devices,
          say: bridge.say,
          dispatch: bridge.dispatch
        });
        if (key === lastKey) return;
        lastKey = key;
        render(data);
      })
      .catch(function (error) {
        var timeStat = document.querySelector('#stats .stat:last-child b');
        if (timeStat) timeStat.textContent = '刷新失败：' + (error && error.message ? error.message : '未知错误');
      });
  }
  tick();
  setInterval(tick, REFRESH_MS);
})();
</script>
</body>
</html>
`;
}
