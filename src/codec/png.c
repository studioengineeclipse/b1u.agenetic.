#include "b1u/codec.h"

#include <stdlib.h>
#include <string.h>

static void png_chunk(b1u_buf *out, const char *type, const uint8_t *data, size_t n) {
    b1u_buf_u32be(out, (uint32_t)n);
    size_t at = out->len;
    b1u_buf_put(out, type, 4);
    if (n) b1u_buf_put(out, data, n);
    uint32_t crc = b1u_crc32(0, out->data + at, n + 4);
    b1u_buf_u32be(out, crc);
}

static inline int paeth(int a, int b, int c) {
    int p = a + b - c;
    int pa = abs(p - a), pb = abs(p - b), pc = abs(p - c);
    if (pa <= pb && pa <= pc) return a;
    if (pb <= pc) return b;
    return c;
}

int b1u_png_encode(const uint8_t *px, int w, int h, int ch, int level, const char **text_kv, int ntext, b1u_buf *out) {
    if (w <= 0 || h <= 0 || (ch != 3 && ch != 4)) return -1;
    static const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    b1u_buf_put(out, sig, 8);
    uint8_t ihdr[13];
    ihdr[0] = (uint8_t)(w >> 24); ihdr[1] = (uint8_t)(w >> 16); ihdr[2] = (uint8_t)(w >> 8); ihdr[3] = (uint8_t)w;
    ihdr[4] = (uint8_t)(h >> 24); ihdr[5] = (uint8_t)(h >> 16); ihdr[6] = (uint8_t)(h >> 8); ihdr[7] = (uint8_t)h;
    ihdr[8] = 8;
    ihdr[9] = ch == 4 ? 6 : 2;
    ihdr[10] = ihdr[11] = ihdr[12] = 0;
    png_chunk(out, "IHDR", ihdr, 13);
    for (int i = 0; i + 1 < 2 * ntext; i += 2) {
        b1u_buf t;
        b1u_buf_init(&t);
        b1u_buf_str(&t, text_kv[i]);
        b1u_buf_u8(&t, 0);
        b1u_buf_str(&t, text_kv[i + 1]);
        png_chunk(out, "tEXt", t.data, t.len);
        b1u_buf_free(&t);
    }
    size_t stride = (size_t)w * (size_t)ch;
    uint8_t *raw = malloc((stride + 1) * (size_t)h);
    uint8_t *cand = malloc(stride * 5);
    for (int y = 0; y < h; y++) {
        const uint8_t *row = px + (size_t)y * stride;
        const uint8_t *up = y ? row - stride : NULL;
        long best = -1;
        int bestf = 0;
        for (int f = 0; f < 5; f++) {
            uint8_t *c = cand + (size_t)f * stride;
            long sum = 0;
            for (size_t i = 0; i < stride; i++) {
                int a = i >= (size_t)ch ? row[i - (size_t)ch] : 0;
                int b = up ? up[i] : 0;
                int cc = (up && i >= (size_t)ch) ? up[i - (size_t)ch] : 0;
                int v = row[i];
                int r;
                switch (f) {
                case 0: r = v; break;
                case 1: r = v - a; break;
                case 2: r = v - b; break;
                case 3: r = v - ((a + b) >> 1); break;
                default: r = v - paeth(a, b, cc); break;
                }
                c[i] = (uint8_t)r;
                int sr = (int8_t)c[i];
                sum += sr < 0 ? -sr : sr;
            }
            if (best < 0 || sum < best) {
                best = sum;
                bestf = f;
            }
        }
        uint8_t *dst = raw + (size_t)y * (stride + 1);
        dst[0] = (uint8_t)bestf;
        memcpy(dst + 1, cand + (size_t)bestf * stride, stride);
    }
    b1u_buf z;
    b1u_buf_init(&z);
    b1u_zlib_compress(raw, (stride + 1) * (size_t)h, &z, level);
    for (size_t off = 0; off < z.len; off += 1 << 20) {
        size_t n = z.len - off < (1u << 20) ? z.len - off : (1u << 20);
        png_chunk(out, "IDAT", z.data + off, n);
    }
    png_chunk(out, "IEND", NULL, 0);
    b1u_buf_free(&z);
    free(raw);
    free(cand);
    return 0;
}

static uint32_t be32(const uint8_t *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }

int b1u_png_decode(const uint8_t *d, size_t n, uint8_t **rgba_out, int *wo, int *ho) {
    static const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    if (n < 8 || memcmp(d, sig, 8) != 0) return -1;
    size_t pos = 8;
    uint32_t w = 0, h = 0;
    int depth = 0, ctype = 0, interlace = 0;
    uint8_t pal[256][4];
    int npal = 0;
    for (int i = 0; i < 256; i++) pal[i][3] = 255;
    b1u_buf idat;
    b1u_buf_init(&idat);
    int rc = -1;
    while (pos + 12 <= n) {
        uint32_t len = be32(d + pos);
        const uint8_t *type = d + pos + 4;
        const uint8_t *data = d + pos + 8;
        if (pos + 12 + (size_t)len > n) goto done;
        if (b1u_crc32(0, type, (size_t)len + 4) != be32(data + len)) goto done;
        if (!memcmp(type, "IHDR", 4) && len >= 13) {
            w = be32(data);
            h = be32(data + 4);
            depth = data[8];
            ctype = data[9];
            interlace = data[12];
        } else if (!memcmp(type, "PLTE", 4)) {
            npal = (int)(len / 3);
            if (npal > 256) npal = 256;
            for (int i = 0; i < npal; i++) {
                pal[i][0] = data[3 * i];
                pal[i][1] = data[3 * i + 1];
                pal[i][2] = data[3 * i + 2];
            }
        } else if (!memcmp(type, "tRNS", 4) && ctype == 3) {
            for (uint32_t i = 0; i < len && i < 256; i++) pal[i][3] = data[i];
        } else if (!memcmp(type, "IDAT", 4)) {
            b1u_buf_put(&idat, data, len);
        } else if (!memcmp(type, "IEND", 4)) {
            break;
        }
        pos += 12 + (size_t)len;
    }
    if (!w || !h || w > 32768 || h > 32768 || depth != 8 || interlace) goto done;
    int ch;
    switch (ctype) {
    case 0: ch = 1; break;
    case 2: ch = 3; break;
    case 3: ch = 1; break;
    case 4: ch = 2; break;
    case 6: ch = 4; break;
    default: goto done;
    }
    {
        b1u_buf raw;
        b1u_buf_init(&raw);
        if (b1u_zlib_decompress(idat.data, idat.len, &raw)) {
            b1u_buf_free(&raw);
            goto done;
        }
        size_t stride = (size_t)w * (size_t)ch;
        if (raw.len < (stride + 1) * h) {
            b1u_buf_free(&raw);
            goto done;
        }
        uint8_t *img = malloc(stride * h);
        for (uint32_t y = 0; y < h; y++) {
            const uint8_t *src = raw.data + (size_t)y * (stride + 1);
            int f = src[0];
            src++;
            uint8_t *row = img + (size_t)y * stride;
            const uint8_t *up = y ? row - stride : NULL;
            for (size_t i = 0; i < stride; i++) {
                int a = i >= (size_t)ch ? row[i - (size_t)ch] : 0;
                int b = up ? up[i] : 0;
                int c = (up && i >= (size_t)ch) ? up[i - (size_t)ch] : 0;
                int v = src[i];
                switch (f) {
                case 0: break;
                case 1: v += a; break;
                case 2: v += b; break;
                case 3: v += (a + b) >> 1; break;
                case 4: v += paeth(a, b, c); break;
                default: v = 0;
                }
                row[i] = (uint8_t)v;
            }
        }
        uint8_t *rgba = malloc((size_t)w * h * 4);
        for (size_t i = 0; i < (size_t)w * h; i++) {
            uint8_t *o = rgba + i * 4;
            const uint8_t *s = img + i * (size_t)ch;
            switch (ctype) {
            case 0: o[0] = o[1] = o[2] = s[0]; o[3] = 255; break;
            case 2: o[0] = s[0]; o[1] = s[1]; o[2] = s[2]; o[3] = 255; break;
            case 3: memcpy(o, pal[s[0]], 4); break;
            case 4: o[0] = o[1] = o[2] = s[0]; o[3] = s[1]; break;
            default: memcpy(o, s, 4); break;
            }
        }
        free(img);
        b1u_buf_free(&raw);
        *rgba_out = rgba;
        *wo = (int)w;
        *ho = (int)h;
        rc = 0;
    }
done:
    b1u_buf_free(&idat);
    return rc;
}
