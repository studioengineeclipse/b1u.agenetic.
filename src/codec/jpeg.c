/*
 * Baseline JPEG encoder (ITU T.81): YCbCr 4:2:0, AAN float FDCT, Annex K Huffman tables.
 */
#include "b1u/codec.h"

#include <stdlib.h>
#include <string.h>

static const uint8_t zz[64] = {0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,
                               12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6,  7,  14, 21, 28,
                               35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
                               58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};

static const uint8_t std_lum_q[64] = {16, 11, 10, 16, 24,  40,  51,  61,  12, 12, 14, 19, 26,  58,  60,  55,
                                      14, 13, 16, 24, 40,  57,  69,  56,  14, 17, 22, 29, 51,  87,  80,  62,
                                      18, 22, 37, 56, 68,  109, 103, 77,  24, 35, 55, 64, 81,  104, 113, 92,
                                      49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99};
static const uint8_t std_chr_q[64] = {17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99,
                                      24, 26, 56, 99, 99, 99, 99, 99, 47, 66, 99, 99, 99, 99, 99, 99,
                                      99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
                                      99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99};

static const uint8_t dc_lum_bits[17] = {0, 0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0};
static const uint8_t dc_lum_val[12] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
static const uint8_t dc_chr_bits[17] = {0, 0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0};
static const uint8_t dc_chr_val[12] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
static const uint8_t ac_lum_bits[17] = {0, 0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d};
static const uint8_t ac_lum_val[162] = {
    0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71, 0x14, 0x32, 0x81,
    0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17, 0x18,
    0x19, 0x1a, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48,
    0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75,
    0x76, 0x77, 0x78, 0x79, 0x7a, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99,
    0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3,
    0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2, 0xe3, 0xe4, 0xe5,
    0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa};
static const uint8_t ac_chr_bits[17] = {0, 0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77};
static const uint8_t ac_chr_val[162] = {
    0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71, 0x13, 0x22, 0x32, 0x81, 0x08,
    0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0, 0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25,
    0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47,
    0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74,
    0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97,
    0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba,
    0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe2, 0xe3, 0xe4,
    0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa};

typedef struct {
    uint16_t code[256];
    uint8_t len[256];
} hcode;

static void build_huff(const uint8_t *bits, const uint8_t *val, hcode *h) {
    memset(h, 0, sizeof *h);
    int code = 0, k = 0;
    for (int l = 1; l <= 16; l++) {
        for (int i = 0; i < bits[l]; i++) {
            h->code[val[k]] = (uint16_t)code;
            h->len[val[k]] = (uint8_t)l;
            k++;
            code++;
        }
        code <<= 1;
    }
}

typedef struct {
    b1u_buf *out;
    uint32_t acc;
    int n;
} jbw;

static void jb_put(jbw *w, uint32_t v, int n) {
    w->acc = (w->acc << n) | (v & ((1u << n) - 1));
    w->n += n;
    while (w->n >= 8) {
        uint8_t byte = (uint8_t)(w->acc >> (w->n - 8));
        b1u_buf_u8(w->out, byte);
        if (byte == 0xFF) b1u_buf_u8(w->out, 0);
        w->n -= 8;
    }
}

static void jb_flush(jbw *w) {
    if (w->n > 0) jb_put(w, 0x7F, 7);
    w->n = 0;
    w->acc = 0;
}

static void fdct(float *d) {
    /* AAN forward DCT on 8x8 block (rows then columns) */
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < 8; i++) {
            float *p = pass == 0 ? d + i * 8 : d + i;
            int s = pass == 0 ? 1 : 8;
            float t0 = p[0 * s] + p[7 * s], t7 = p[0 * s] - p[7 * s];
            float t1 = p[1 * s] + p[6 * s], t6 = p[1 * s] - p[6 * s];
            float t2 = p[2 * s] + p[5 * s], t5 = p[2 * s] - p[5 * s];
            float t3 = p[3 * s] + p[4 * s], t4 = p[3 * s] - p[4 * s];
            float t10 = t0 + t3, t13 = t0 - t3, t11 = t1 + t2, t12 = t1 - t2;
            p[0 * s] = t10 + t11;
            p[4 * s] = t10 - t11;
            float z1 = (t12 + t13) * 0.707106781f;
            p[2 * s] = t13 + z1;
            p[6 * s] = t13 - z1;
            t10 = t4 + t5;
            t11 = t5 + t6;
            t12 = t6 + t7;
            float z5 = (t10 - t12) * 0.382683433f;
            float z2 = 0.541196100f * t10 + z5;
            float z4 = 1.306562965f * t12 + z5;
            float z3 = t11 * 0.707106781f;
            float z11 = t7 + z3, z13 = t7 - z3;
            p[5 * s] = z13 + z2;
            p[3 * s] = z13 - z2;
            p[1 * s] = z11 + z4;
            p[7 * s] = z11 - z4;
        }
    }
}

static void enc_block(jbw *w, float *blk, const float *qdiv, int *dcpred, const hcode *dch, const hcode *ach) {
    fdct(blk);
    int q[64];
    for (int i = 0; i < 64; i++) {
        float v = blk[zz[i]] * qdiv[zz[i]];
        q[i] = (int)(v < 0 ? v - 0.5f : v + 0.5f);
    }
    int diff = q[0] - *dcpred;
    *dcpred = q[0];
    int av = diff < 0 ? -diff : diff, nb = 0;
    while (av) { nb++; av >>= 1; }
    jb_put(w, dch->code[nb], dch->len[nb]);
    if (nb) jb_put(w, (uint32_t)(diff < 0 ? diff - 1 : diff), nb);
    int run = 0;
    for (int i = 1; i < 64; i++) {
        if (q[i] == 0) {
            run++;
            continue;
        }
        while (run > 15) {
            jb_put(w, ach->code[0xF0], ach->len[0xF0]);
            run -= 16;
        }
        int v = q[i];
        av = v < 0 ? -v : v;
        nb = 0;
        while (av) { nb++; av >>= 1; }
        int sym = (run << 4) | nb;
        jb_put(w, ach->code[sym], ach->len[sym]);
        jb_put(w, (uint32_t)(v < 0 ? v - 1 : v), nb);
        run = 0;
    }
    if (run) jb_put(w, ach->code[0], ach->len[0]);
}

static void put_marker_dht(b1u_buf *o, int cls, int id, const uint8_t *bits, const uint8_t *val) {
    int n = 0;
    for (int i = 1; i <= 16; i++) n += bits[i];
    b1u_buf_u16be(o, 0xFFC4);
    b1u_buf_u16be(o, (uint16_t)(2 + 1 + 16 + n));
    b1u_buf_u8(o, (uint8_t)((cls << 4) | id));
    b1u_buf_put(o, bits + 1, 16);
    b1u_buf_put(o, val, (size_t)n);
}

int b1u_jpeg_encode(const uint8_t *rgb, int w, int h, int quality, b1u_buf *out) {
    if (w <= 0 || h <= 0 || w > 65535 || h > 65535) return -1;
    if (quality < 1) quality = 1;
    if (quality > 100) quality = 100;
    int scale = quality < 50 ? 5000 / quality : 200 - quality * 2;
    uint8_t ql[64], qc[64];
    for (int i = 0; i < 64; i++) {
        int a = (std_lum_q[i] * scale + 50) / 100, b = (std_chr_q[i] * scale + 50) / 100;
        ql[i] = (uint8_t)(a < 1 ? 1 : (a > 255 ? 255 : a));
        qc[i] = (uint8_t)(b < 1 ? 1 : (b > 255 ? 255 : b));
    }
    static const float aan[8] = {1.0f, 1.387039845f, 1.306562965f, 1.175875602f, 1.0f, 0.785694958f, 0.541196100f, 0.275899379f};
    float fl[64], fc[64];
    for (int r = 0; r < 8; r++)
        for (int c = 0; c < 8; c++) {
            fl[r * 8 + c] = 1.0f / (aan[r] * aan[c] * 8.0f * (float)ql[r * 8 + c]);
            fc[r * 8 + c] = 1.0f / (aan[r] * aan[c] * 8.0f * (float)qc[r * 8 + c]);
        }
    b1u_buf_u16be(out, 0xFFD8);
    static const uint8_t app0[] = {0xFF, 0xE0, 0, 16, 'J', 'F', 'I', 'F', 0, 1, 1, 0, 0, 1, 0, 1, 0, 0};
    b1u_buf_put(out, app0, sizeof app0);
    b1u_buf_u16be(out, 0xFFDB);
    b1u_buf_u16be(out, 2 + 65 * 2);
    b1u_buf_u8(out, 0);
    for (int i = 0; i < 64; i++) b1u_buf_u8(out, ql[zz[i]]);
    b1u_buf_u8(out, 1);
    for (int i = 0; i < 64; i++) b1u_buf_u8(out, qc[zz[i]]);
    b1u_buf_u16be(out, 0xFFC0);
    b1u_buf_u16be(out, 17);
    b1u_buf_u8(out, 8);
    b1u_buf_u16be(out, (uint16_t)h);
    b1u_buf_u16be(out, (uint16_t)w);
    b1u_buf_u8(out, 3);
    static const uint8_t comps[9] = {1, 0x22, 0, 2, 0x11, 1, 3, 0x11, 1};
    b1u_buf_put(out, comps, 9);
    put_marker_dht(out, 0, 0, dc_lum_bits, dc_lum_val);
    put_marker_dht(out, 1, 0, ac_lum_bits, ac_lum_val);
    put_marker_dht(out, 0, 1, dc_chr_bits, dc_chr_val);
    put_marker_dht(out, 1, 1, ac_chr_bits, ac_chr_val);
    b1u_buf_u16be(out, 0xFFDA);
    b1u_buf_u16be(out, 12);
    b1u_buf_u8(out, 3);
    static const uint8_t sos[9] = {1, 0x00, 2, 0x11, 3, 0x11, 0, 63, 0};
    b1u_buf_put(out, sos, 9);

    hcode hdl, hal, hdc, hac;
    build_huff(dc_lum_bits, dc_lum_val, &hdl);
    build_huff(ac_lum_bits, ac_lum_val, &hal);
    build_huff(dc_chr_bits, dc_chr_val, &hdc);
    build_huff(ac_chr_bits, ac_chr_val, &hac);
    jbw bw = {out, 0, 0};
    int dy = 0, dcb = 0, dcr = 0;
    float Y[4][64], Cb[64], Cr[64];
    for (int my = 0; my < h; my += 16)
        for (int mx = 0; mx < w; mx += 16) {
            float cbs[256], crs[256];
            for (int yy = 0; yy < 16; yy++)
                for (int xx = 0; xx < 16; xx++) {
                    int sx = mx + xx < w ? mx + xx : w - 1, sy = my + yy < h ? my + yy : h - 1;
                    const uint8_t *p = rgb + ((size_t)sy * (size_t)w + (size_t)sx) * 3;
                    float r = p[0], g = p[1], b = p[2];
                    float yv = 0.299f * r + 0.587f * g + 0.114f * b - 128.0f;
                    int bi = (yy >= 8) * 2 + (xx >= 8);
                    Y[bi][(yy & 7) * 8 + (xx & 7)] = yv;
                    cbs[yy * 16 + xx] = -0.168736f * r - 0.331264f * g + 0.5f * b;
                    crs[yy * 16 + xx] = 0.5f * r - 0.418688f * g - 0.081312f * b;
                }
            for (int yy = 0; yy < 8; yy++)
                for (int xx = 0; xx < 8; xx++) {
                    int a = (2 * yy) * 16 + 2 * xx;
                    Cb[yy * 8 + xx] = (cbs[a] + cbs[a + 1] + cbs[a + 16] + cbs[a + 17]) * 0.25f;
                    Cr[yy * 8 + xx] = (crs[a] + crs[a + 1] + crs[a + 16] + crs[a + 17]) * 0.25f;
                }
            for (int i = 0; i < 4; i++) enc_block(&bw, Y[i], fl, &dy, &hdl, &hal);
            enc_block(&bw, Cb, fc, &dcb, &hdc, &hac);
            enc_block(&bw, Cr, fc, &dcr, &hdc, &hac);
        }
    jb_flush(&bw);
    b1u_buf_u16be(out, 0xFFD9);
    return 0;
}
