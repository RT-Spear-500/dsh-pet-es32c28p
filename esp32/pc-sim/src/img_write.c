/**
 * @file img_write.c
 * @brief 最小 PNG / PPM 编码器（见 img_write.h 的说明）。
 */

#include "img_write.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*────────────────────────────────────────────────────────────────────────────
 * CRC32（PNG 每个 chunk 都要）
 *──────────────────────────────────────────────────────────────────────────*/

static uint32_t s_crc_table[256];
static bool s_crc_ready;

static void crc32_init_table(void)
{
    for (uint32_t n = 0; n < 256u; n++) {
        uint32_t c = n;
        for (int k = 0; k < 8; k++) {
            c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        }
        s_crc_table[n] = c;
    }
    s_crc_ready = true;
}

static uint32_t crc32_update(uint32_t crc, const uint8_t *buf, size_t len)
{
    if (!s_crc_ready) {
        crc32_init_table();
    }
    for (size_t i = 0; i < len; i++) {
        crc = s_crc_table[(crc ^ buf[i]) & 0xFFu] ^ (crc >> 8);
    }
    return crc;
}

/*────────────────────────────────────────────────────────────────────────────
 * 字节写入
 *──────────────────────────────────────────────────────────────────────────*/

static void put_be32(uint8_t out[4], uint32_t v)
{
    out[0] = (uint8_t)(v >> 24);
    out[1] = (uint8_t)(v >> 16);
    out[2] = (uint8_t)(v >> 8);
    out[3] = (uint8_t)v;
}

static bool write_bytes(FILE *f, const void *data, size_t len)
{
    return len == 0 || fwrite(data, 1, len, f) == len;
}

static bool write_chunk(FILE *f, const char type[4], const uint8_t *data, size_t len)
{
    uint8_t len_be[4];
    put_be32(len_be, (uint32_t)len);
    if (!write_bytes(f, len_be, 4) || !write_bytes(f, type, 4)) {
        return false;
    }
    if (len > 0 && !write_bytes(f, data, len)) {
        return false;
    }
    uint32_t crc = 0xFFFFFFFFu;
    crc = crc32_update(crc, (const uint8_t *)type, 4);
    if (len > 0) {
        crc = crc32_update(crc, data, len);
    }
    crc ^= 0xFFFFFFFFu;
    uint8_t crc_be[4];
    put_be32(crc_be, crc);
    return write_bytes(f, crc_be, 4);
}

/*────────────────────────────────────────────────────────────────────────────
 * 像素转换
 *──────────────────────────────────────────────────────────────────────────*/

static inline void rgb565_to_rgb888(uint16_t px, uint8_t *r, uint8_t *g, uint8_t *b)
{
    const uint8_t r5 = (uint8_t)((px >> 11) & 0x1F);
    const uint8_t g6 = (uint8_t)((px >> 5) & 0x3F);
    const uint8_t b5 = (uint8_t)(px & 0x1F);
    *r = (uint8_t)((r5 << 3) | (r5 >> 2));
    *g = (uint8_t)((g6 << 2) | (g6 >> 4));
    *b = (uint8_t)((b5 << 3) | (b5 >> 2));
}

/*────────────────────────────────────────────────────────────────────────────
 * PNG
 *──────────────────────────────────────────────────────────────────────────*/

static const uint8_t PNG_SIGNATURE[8] = { 0x89u, 'P', 'N', 'G', '\r', '\n', 0x1Au, '\n' };

static bool write_png(FILE *f, const uint16_t *fb, int32_t w, int32_t h)
{
    const size_t row_bytes = (size_t)w * 3u;
    const size_t raw_len = (size_t)h * (1u + row_bytes);
    uint8_t *raw = (uint8_t *)malloc(raw_len);
    if (raw == NULL) {
        return false;
    }

    /* 每行前面一个 filter 字节（0 = None），后面 RGB888。 */
    size_t off = 0;
    for (int32_t y = 0; y < h; y++) {
        raw[off++] = 0;
        for (int32_t x = 0; x < w; x++) {
            rgb565_to_rgb888(fb[(size_t)y * (size_t)w + (size_t)x], &raw[off], &raw[off + 1],
                             &raw[off + 2]);
            off += 3;
        }
    }

    /* zlib：2 字节头 + deflate stored 块 + 4 字节 Adler32。 */
    const size_t max_blocks = raw_len / 65535u + 1u;
    const size_t idat_cap = 2u + raw_len + max_blocks * 5u + 4u;
    uint8_t *idat = (uint8_t *)malloc(idat_cap);
    if (idat == NULL) {
        free(raw);
        return false;
    }
    size_t io = 0;
    idat[io++] = 0x78; /* CMF */
    idat[io++] = 0x01; /* FLG：无预置字典，压缩级别最低（stored） */
    size_t pos = 0;
    while (pos < raw_len) {
        size_t chunk = raw_len - pos;
        if (chunk > 65535u) {
            chunk = 65535u;
        }
        const bool last = (pos + chunk == raw_len);
        idat[io++] = last ? 0x01 : 0x00; /* BFINAL + BTYPE=00 */
        idat[io++] = (uint8_t)(chunk & 0xFFu);
        idat[io++] = (uint8_t)((chunk >> 8) & 0xFFu);
        const uint16_t nlen = (uint16_t)~(uint16_t)chunk;
        idat[io++] = (uint8_t)(nlen & 0xFFu);
        idat[io++] = (uint8_t)((nlen >> 8) & 0xFFu);
        memcpy(idat + io, raw + pos, chunk);
        io += chunk;
        pos += chunk;
    }
    {
        uint32_t a = 1;
        uint32_t b = 0;
        for (size_t i = 0; i < raw_len; i++) {
            a = (a + raw[i]) % 65521u;
            b = (b + a) % 65521u;
        }
        const uint32_t adler = (b << 16) | a;
        idat[io++] = (uint8_t)(adler >> 24);
        idat[io++] = (uint8_t)(adler >> 16);
        idat[io++] = (uint8_t)(adler >> 8);
        idat[io++] = (uint8_t)adler;
    }

    uint8_t ihdr[13];
    put_be32(&ihdr[0], (uint32_t)w);
    put_be32(&ihdr[4], (uint32_t)h);
    ihdr[8] = 8;  /* bit depth */
    ihdr[9] = 2;  /* color type: truecolor RGB */
    ihdr[10] = 0; /* compression */
    ihdr[11] = 0; /* filter */
    ihdr[12] = 0; /* interlace */

    bool ok = write_bytes(f, PNG_SIGNATURE, sizeof(PNG_SIGNATURE));
    ok = ok && write_chunk(f, "IHDR", ihdr, sizeof(ihdr));
    ok = ok && write_chunk(f, "IDAT", idat, io);
    ok = ok && write_chunk(f, "IEND", NULL, 0);

    free(raw);
    free(idat);
    return ok;
}

/*────────────────────────────────────────────────────────────────────────────
 * PPM (P6)
 *──────────────────────────────────────────────────────────────────────────*/

static bool write_ppm(FILE *f, const uint16_t *fb, int32_t w, int32_t h)
{
    if (fprintf(f, "P6\n%d %d\n255\n", (int)w, (int)h) < 0) {
        return false;
    }
    uint8_t *row = (uint8_t *)malloc((size_t)w * 3u);
    if (row == NULL) {
        return false;
    }
    bool ok = true;
    for (int32_t y = 0; y < h && ok; y++) {
        for (int32_t x = 0; x < w; x++) {
            rgb565_to_rgb888(fb[(size_t)y * (size_t)w + (size_t)x], &row[x * 3], &row[x * 3 + 1],
                             &row[x * 3 + 2]);
        }
        ok = write_bytes(f, row, (size_t)w * 3u);
    }
    free(row);
    return ok;
}

/*────────────────────────────────────────────────────────────────────────────
 * 公共入口
 *──────────────────────────────────────────────────────────────────────────*/

static bool has_extension_ci(const char *path, const char *ext)
{
    const size_t path_len = strlen(path);
    const size_t ext_len = strlen(ext);
    if (path_len < ext_len) {
        return false;
    }
    const char *tail = path + (path_len - ext_len);
    for (size_t i = 0; i < ext_len; i++) {
        char a = tail[i];
        char b = ext[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b) {
            return false;
        }
    }
    return true;
}

bool img_write_file(const char *path, const uint16_t *framebuffer, int32_t width, int32_t height)
{
    if (path == NULL || framebuffer == NULL || width <= 0 || height <= 0) {
        return false;
    }

    const bool png = has_extension_ci(path, ".png");
    const bool ppm = has_extension_ci(path, ".ppm");
    if (!png && !ppm) {
        fprintf(stderr, "[img] unsupported extension (use .png or .ppm): %s\n", path);
        return false;
    }

    FILE *f = fopen(path, "wb");
    if (f == NULL) {
        fprintf(stderr, "[img] cannot open for writing: %s\n", path);
        return false;
    }
    const bool ok = png ? write_png(f, framebuffer, width, height)
                        : write_ppm(f, framebuffer, width, height);
    if (fclose(f) != 0) {
        return false;
    }
    return ok;
}
