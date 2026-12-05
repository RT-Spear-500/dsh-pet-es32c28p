/**
 * 单通道（灰度）baseline JPEG 编码器 —— 纯 Node 实现，零第三方依赖。
 *
 * 为什么不用 ffmpeg 的 mjpeg 编码器：
 *   本机 ffmpeg（n9.0）的 mjpeg 编码器只支持 yuvj420p / yuv422p / yuvj444p 这几种像素格式，
 *   **不支持 gray8**。即使 filter 里写了 format=gray、输出参数写了 -pix_fmt gray，
 *   ffmpeg 也会静默把画面提升成 yuvj444p（三通道）再编码，违反 frame-format.md 里
 *   「mask 必须是 1 channel 灰度 JPEG、解码后 A8」的契约（三通道 JPEG 解出来是 RGB888，
 *   设备侧按 A8 使用会错位/花屏）。
 *   所以 mask 平面由本模块自己编码：标准 JPEG 亮度量化表 + 标准 Huffman 表（ITU-T T.81
 *   Annex K），质量按 IJG 公式缩放。输出是标准 baseline（SOF0）单分量 JPEG，
 *   libjpeg-turbo（ESP-IDF 的 esp_jpeg 基于它）可以直接解码。
 *
 * 用法：
 *   import { encodeGrayJpeg } from './lib/jpeg-gray.mjs';
 *   const buf = encodeGrayJpeg(grayBytes, width, height, 70);  // grayBytes: Uint8Array，长度 w*h
 *
 * 性能：200×224 一帧约 1~2 ms（纯 JS FDCT + 熵编码），241 帧约 0.3~0.5 s，离线烘焙够用。
 */

/** JPEG 之字形（zigzag）顺序：zi 下标 → 自然（行优先）下标。 */
const ZIGZAG = new Uint8Array([
  0, 1, 8, 16, 9, 2, 3, 10,
  17, 24, 32, 25, 18, 11, 4, 5,
  12, 19, 26, 33, 40, 48, 41, 34,
  27, 20, 13, 6, 7, 14, 21, 28,
  35, 42, 49, 56, 57, 50, 43, 36,
  29, 22, 15, 23, 30, 37, 44, 51,
  58, 59, 52, 45, 38, 31, 39, 46,
  53, 60, 61, 54, 47, 55, 62, 63,
]);

/** 标准 JPEG 亮度量化表（Annex K，自然顺序）。 */
const STD_LUMA_QUANT = new Uint8Array([
  16, 11, 10, 16, 24, 40, 51, 61,
  12, 12, 14, 19, 26, 58, 60, 55,
  14, 13, 16, 24, 40, 57, 69, 56,
  14, 17, 22, 29, 51, 87, 80, 62,
  18, 22, 37, 56, 68, 109, 103, 77,
  24, 35, 55, 64, 81, 104, 113, 92,
  49, 64, 78, 87, 103, 121, 120, 101,
  72, 92, 95, 98, 112, 100, 103, 99,
]);

/** 标准 DC 亮度 Huffman 表：BITS 为各码长（1..16）的码字个数。 */
const DC_LUMA_BITS = new Uint8Array([0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0]);
const DC_LUMA_VALS = new Uint8Array([0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11]);

/** 标准 AC 亮度 Huffman 表。 */
const AC_LUMA_BITS = new Uint8Array([0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d]);
const AC_LUMA_VALS = new Uint8Array([
  0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07,
  0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0,
  0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28,
  0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49,
  0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69,
  0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89,
  0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7,
  0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5,
  0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2,
  0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
  0xf9, 0xfa,
]);

/**
 * 由 BITS/VALS 生成规范 Huffman 编码表。
 * @returns {{ code: Int32Array, size: Int8Array }} 按「符号值」索引；未出现的符号 size 为 0。
 */
function buildHuffmanTable(bits, vals) {
  const code = new Int32Array(256).fill(-1);
  const size = new Uint8Array(256);
  let c = 0;
  let k = 0;
  for (let len = 1; len <= 16; len++) {
    for (let i = 0; i < bits[len - 1]; i++) {
      const sym = vals[k++];
      code[sym] = c++;
      size[sym] = len;
    }
    c <<= 1;
  }
  return { code, size };
}

const DC_HUFF = buildHuffmanTable(DC_LUMA_BITS, DC_LUMA_VALS);
const AC_HUFF = buildHuffmanTable(AC_LUMA_BITS, AC_LUMA_VALS);

/** IJG 质量 → 量化表缩放因子（libjpeg jpeg_set_quality 同款公式）。 */
function qualityScale(quality) {
  const q = Math.min(100, Math.max(1, Math.round(quality)));
  return q < 50 ? Math.floor(5000 / q) : 200 - q * 2;
}

/** 按 IJG 公式生成量化表（自然顺序，int 值）。 */
function buildQuantTable(quality) {
  const scale = qualityScale(quality);
  const qt = new Int32Array(64);
  for (let i = 0; i < 64; i++) {
    let v = Math.floor((STD_LUMA_QUANT[i] * scale + 50) / 100);
    if (v < 1) v = 1;
    if (v > 255) v = 255;
    qt[i] = v;
  }
  return qt;
}

/** 预计算 8×8 DCT-II 变换矩阵：DCT[u*8+x] = c(u)/2 * cos((2x+1)uπ/16)。 */
const DCT = new Float64Array(64);
for (let u = 0; u < 8; u++) {
  const cu = u === 0 ? Math.SQRT1_2 : 1;
  for (let x = 0; x < 8; x++) {
    DCT[u * 8 + x] = 0.5 * cu * Math.cos(((2 * x + 1) * u * Math.PI) / 16);
  }
}

/** 整数取绝对值后的位长（JPEG 的 category）。 */
function bitLength(v) {
  return v === 0 ? 0 : 32 - Math.clz32(v);
}

/** 逐位写出的比特流，负责 0xFF 后的 0x00 填充（JPEG 熵编码字节填充规则）。 */
class BitWriter {
  constructor(capacity) {
    this.buf = Buffer.allocUnsafe(capacity);
    this.pos = 0;
    this.acc = 0; // 待写出的比特（低位对齐）
    this.nbits = 0; // acc 中有效比特数
  }

  ensure(extra) {
    if (this.pos + extra <= this.buf.length) return;
    const next = Buffer.allocUnsafe(Math.max(this.buf.length * 2, this.pos + extra));
    this.buf.copy(next, 0, 0, this.pos);
    this.buf = next;
  }

  /** 写出 len 位（MSB 先），len ≤ 24。 */
  writeBits(code, len) {
    this.accumulate(code, len);
    this.drain();
  }

  accumulate(code, len) {
    // acc 在 drain 后恒 < 2^7，这里最多再左移 24 位，不会溢出 32 位整数
    this.acc = (this.acc << len) | (code & ((1 << len) - 1));
    this.nbits += len;
  }

  drain() {
    this.ensure(16);
    while (this.nbits >= 8) {
      const b = (this.acc >>> (this.nbits - 8)) & 0xff;
      this.buf[this.pos++] = b;
      if (b === 0xff) this.buf[this.pos++] = 0x00; // 字节填充，防止误判为标记
      this.nbits -= 8;
      this.acc &= (1 << this.nbits) - 1;
    }
  }

  flush() {
    if (this.nbits > 0) {
      this.ensure(2);
      const b = (this.acc << (8 - this.nbits)) & 0xff;
      this.buf[this.pos++] = b;
      if (b === 0xff) this.buf[this.pos++] = 0x00;
      this.nbits = 0;
      this.acc = 0;
    }
  }

  toBuffer() {
    return this.buf.subarray(0, this.pos);
  }
}

/** 把位移取模8后取最近的（负数远离零，与 libjpeg 的 rounding 一致）。 */
function quantRound(x) {
  return x < 0 ? -Math.round(-x) : Math.round(x);
}

/** 写一段大端 16 位。 */
function pushU16(out, v) {
  out.push((v >> 8) & 0xff, v & 0xff);
}

/**
 * 编码一帧 8bit 灰度图为 baseline JPEG。
 * @param {Uint8Array|Buffer} gray  灰度像素，行优先，长度必须为 width*height
 * @param {number} width
 * @param {number} height
 * @param {number} quality  1..100（IJG 口径）
 * @returns {Buffer} 完整 JPEG 文件字节
 */
export function encodeGrayJpeg(gray, width, height, quality = 70) {
  if (!Number.isInteger(width) || !Number.isInteger(height) || width <= 0 || height <= 0) {
    throw new Error(`encodeGrayJpeg: 非法尺寸 ${width}x${height}`);
  }
  if (gray.length !== width * height) {
    throw new Error(`encodeGrayJpeg: 像素长度 ${gray.length} != ${width}x${height}`);
  }

  const qt = buildQuantTable(quality);
  // DQT 段里的量化表按 zigzag 顺序写
  const qtZigzag = new Uint8Array(64);
  for (let i = 0; i < 64; i++) qtZigzag[i] = qt[ZIGZAG[i]];

  // ---- 文件头 ----
  const header = [];
  header.push(0xff, 0xd8); // SOI
  // APP0/JFIF
  header.push(0xff, 0xe0);
  header.push(0x00, 0x10, 0x4a, 0x46, 0x49, 0x46, 0x00, 0x01, 0x01, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00);
  // DQT
  header.push(0xff, 0xdb);
  pushU16(header, 67);
  header.push(0x00); // Pq=0（8bit 精度）, Tq=0
  for (const v of qtZigzag) header.push(v);
  // SOF0（baseline, 8bit, 1 分量, 1x1 采样, 表 0）
  header.push(0xff, 0xc0);
  pushU16(header, 11);
  header.push(0x08);
  pushU16(header, height);
  pushU16(header, width);
  header.push(0x01, 0x01, 0x11, 0x00);
  // DHT：DC 表（class 0 / id 0）
  header.push(0xff, 0xc4);
  pushU16(header, 2 + 1 + 16 + DC_LUMA_VALS.length);
  header.push(0x00);
  for (const b of DC_LUMA_BITS) header.push(b);
  for (const v of DC_LUMA_VALS) header.push(v);
  // DHT：AC 表（class 1 / id 0）
  header.push(0xff, 0xc4);
  pushU16(header, 2 + 1 + 16 + AC_LUMA_VALS.length);
  header.push(0x10);
  for (const b of AC_LUMA_BITS) header.push(b);
  for (const v of AC_LUMA_VALS) header.push(v);
  // SOS（1 分量，DC/AC 都用表 0，Ss=0 Se=63 Ah/Al=0）
  header.push(0xff, 0xda);
  pushU16(header, 8);
  header.push(0x01, 0x01, 0x00, 0x00, 0x3f, 0x00);

  const headerBuf = Buffer.from(header);
  // 熵编码最坏情况约 2×像素数，给 3× + 4KB 足够
  const bw = new BitWriter(width * height * 3 + 4096);
  // 先写文件头，熵数据直接接在后面
  bw.buf.set(headerBuf, 0);
  bw.pos = headerBuf.length;

  const blocksX = Math.ceil(width / 8);
  const blocksY = Math.ceil(height / 8);
  const block = new Float64Array(64); // 像素 - 128 后的临时块
  const tmp = new Float64Array(64); // 行变换中间结果
  const coeff = new Float64Array(64); // DCT 系数（自然顺序）

  let prevDc = 0;
  for (let by = 0; by < blocksY; by++) {
    for (let bx = 0; bx < blocksX; bx++) {
      // 取 8×8 块，越界像素复制最近的边缘像素（JPEG 标准填充做法）
      const x0 = bx * 8;
      const y0 = by * 8;
      for (let y = 0; y < 8; y++) {
        const sy = Math.min(y0 + y, height - 1);
        const rowBase = sy * width;
        for (let x = 0; x < 8; x++) {
          const sx = Math.min(x0 + x, width - 1);
          block[y * 8 + x] = gray[rowBase + sx] - 128;
        }
      }
      // 快路径：整块同色（遮罩图绝大部分是纯透明 / 纯不透明块），只需 DC 系数，
      // 常数块经 DCT 后除 F(0,0)=8*(v-128) 外全为 0，省掉 1024 次乘加。
      let flat = true;
      const first = block[0];
      for (let i = 1; i < 64; i++) {
        if (block[i] !== first) {
          flat = false;
          break;
        }
      }
      let qdc;
      if (flat) {
        qdc = quantRound(first * 8 / qt[0]);
      } else {
        // 2D FDCT：先对每行做 1D，再对每列做 1D
        for (let y = 0; y < 8; y++) {
          for (let u = 0; u < 8; u++) {
            let s = 0;
            const cu = u * 8;
            const ry = y * 8;
            for (let x = 0; x < 8; x++) s += block[ry + x] * DCT[cu + x];
            tmp[ry + u] = s;
          }
        }
        for (let u = 0; u < 8; u++) {
          for (let v = 0; v < 8; v++) {
            let s = 0;
            const cv = v * 8;
            for (let y = 0; y < 8; y++) s += tmp[y * 8 + u] * DCT[cv + y];
            coeff[v * 8 + u] = s;
          }
        }
        qdc = quantRound(coeff[0] / qt[0]);
      }
      // 熵编码（zigzag 顺序）
      const diff = qdc - prevDc;
      prevDc = qdc;
      const dcCat = bitLength(Math.abs(diff));
      bw.writeBits(DC_HUFF.code[dcCat], DC_HUFF.size[dcCat]);
      if (dcCat > 0) bw.writeBits(diff < 0 ? diff + (1 << dcCat) - 1 : diff, dcCat);
      if (flat) {
        bw.writeBits(AC_HUFF.code[0x00], AC_HUFF.size[0x00]); // EOB
        continue;
      }

      let run = 0;
      for (let zi = 1; zi < 64; zi++) {
        const n = ZIGZAG[zi];
        const q = quantRound(coeff[n] / qt[n]);
        if (q === 0) {
          run++;
          continue;
        }
        while (run > 15) {
          bw.writeBits(AC_HUFF.code[0xf0], AC_HUFF.size[0xf0]); // ZRL
          run -= 16;
        }
        const cat = bitLength(Math.abs(q));
        const sym = (run << 4) | cat;
        bw.writeBits(AC_HUFF.code[sym], AC_HUFF.size[sym]);
        bw.writeBits(q < 0 ? q + (1 << cat) - 1 : q, cat);
        run = 0;
      }
      if (run > 0) bw.writeBits(AC_HUFF.code[0x00], AC_HUFF.size[0x00]); // EOB
    }
  }
  bw.flush();

  // 末尾 EOI
  bw.ensure(2);
  bw.buf[bw.pos++] = 0xff;
  bw.buf[bw.pos++] = 0xd9;
  return Buffer.from(bw.toBuffer());
}
