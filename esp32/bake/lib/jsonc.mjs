/**
 * 极简 JSONC（带注释的 JSON）解析器 —— 纯 Node 实现，零第三方依赖。
 *
 * 为什么需要它：动画名单在 `dsh-pet/assets/config.jsonc` 里，该文件带 `//` 行注释
 * （可能还有块注释与尾逗号），标准 JSON.parse 会直接报错，而烘焙脚本只需要读取
 * `animations` 段的名字集合、用它来核对名单与磁盘 webm 是否 1:1。
 *
 * 支持范围：`//` 行注释、`/* *\/` 块注释、对象/数组尾逗号；字符串里的 `//`、`/*`
 * 不会被误删（按字符状态扫描，而非朴素正则）。不支持 JSON5 的其它扩展。
 */

/**
 * 去掉 JSONC 里的注释与尾逗号，返回可被 JSON.parse 的文本。
 * @param {string} text
 * @returns {string}
 */
export function stripJsonc(text) {
  let out = '';
  let inString = false;
  let escaped = false;
  for (let i = 0; i < text.length; i++) {
    const c = text[i];
    const next = text[i + 1];
    if (inString) {
      out += c;
      if (escaped) escaped = false;
      else if (c === '\\') escaped = true;
      else if (c === '"') inString = false;
      continue;
    }
    if (c === '"') {
      inString = true;
      out += c;
      continue;
    }
    if (c === '/' && next === '/') {
      while (i < text.length && text[i] !== '\n') i++;
      out += '\n'; // 保留换行，行号不变，方便报错定位
      continue;
    }
    if (c === '/' && next === '*') {
      i += 2;
      while (i < text.length && !(text[i] === '*' && text[i + 1] === '/')) i++;
      i += 1;
      continue;
    }
    out += c;
  }
  // 去掉 `,]` / `,}` 形式的尾逗号（此时字符串里的逗号不受影响，因为已排除字符串？
  // 不能完全排除：若字符串内容恰好是 ",}" 会被误删。上面扫描时字符串已原样写回，
  // 这里再做一次带状态扫描更稳妥）
  let cleaned = '';
  inString = false;
  escaped = false;
  for (let i = 0; i < out.length; i++) {
    const c = out[i];
    if (inString) {
      cleaned += c;
      if (escaped) escaped = false;
      else if (c === '\\') escaped = true;
      else if (c === '"') inString = false;
      continue;
    }
    if (c === '"') {
      inString = true;
      cleaned += c;
      continue;
    }
    if (c === ',') {
      // 向后找第一个非空白字符，若是 } 或 ] 则丢弃该逗号
      let j = i + 1;
      while (j < out.length && /\s/.test(out[j])) j++;
      if (out[j] === '}' || out[j] === ']') continue;
    }
    cleaned += c;
  }
  return cleaned;
}

/**
 * 解析 JSONC 文本。
 * @param {string} text
 */
export function parseJsonc(text) {
  return JSON.parse(stripJsonc(text));
}
