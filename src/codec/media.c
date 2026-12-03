/* GIF (median-cut palette + LZW), AVI/MJPEG+PCM writer, WAV, YUV4MPEG2, PPM. */
#include "b1u/codec.h"

#include <stdlib.h>
#include <string.h>

/* ================================================================== GIF */

struct b1u_gif {
    b1u_buf *out;
    int w, h;
    uint8_t *idx;
};

typedef struct {
    int lo[3], hi[3];
    int start, count;
} cbox;

/* order n 4-byte colours by channel ch: a stable counting sort (tmp holds n entries). It
 * replaces qsort with a comparator on one channel through a global, which raced between
 * concurrent encodes (two identical GIF requests to `b1u serve` came back different) and
 * left the order of ties to the C library, whose qsort differs between versions: the
 * palette depended on the platform. This order depends only on the input. */
static void sort_channel(uint8_t *cols, int n, int ch, uint8_t *tmp) {
    int at[257] = {0};
    for (int i = 0; i < n; i++) at[cols[(size_t)i * 4 + ch] + 1]++;
    for (int v = 0; v < 256; v++) at[v + 1] += at[v];
    for (int i = 0; i < n; i++) memcpy(tmp + (size_t)at[cols[(size_t)i * 4 + ch]]++ * 4, cols + (size_t)i * 4, 4);
    memcpy(cols, tmp, (size_t)n * 4);
}

static void box_bounds(uint8_t *cols, cbox *bx) {
    for (int c = 0; c < 3; c++) {
        bx->lo[c] = 255;
        bx->hi[c] = 0;
    }
    for (int i = 0; i < bx->count; i++) {
        const uint8_t *p = cols + (size_t)(bx->start + i) * 4;
        for (int c = 0; c < 3; c++) {
            if (p[c] < bx->lo[c]) bx->lo[c] = p[c];
            if (p[c] > bx->hi[c]) bx->hi[c] = p[c];
        }
    }
}

/* median cut on a subsample of the frame; returns palette size */
static int median_cut(const uint8_t *rgb, int npx, uint8_t pal[256][3]) {
    int step = npx > 65536 ? npx / 65536 : 1;
    int n = (npx + step - 1) / step;
    uint8_t *cols = malloc((size_t)n * 4), *tmp = malloc((size_t)n * 4);
    for (int i = 0, k = 0; i < npx && k < n; i += step, k++) {
        memcpy(cols + (size_t)k * 4, rgb + (size_t)i * 3, 3);
        cols[(size_t)k * 4 + 3] = 0;
    }
    cbox boxes[256];
    int nb = 1;
    boxes[0].start = 0;
    boxes[0].count = n;
    box_bounds(cols, &boxes[0]);
    while (nb < 256) {
        int best = -1, bestr = 0;
        for (int i = 0; i < nb; i++) {
            if (boxes[i].count < 2) continue;
            for (int c = 0; c < 3; c++) {
                int r = (boxes[i].hi[c] - boxes[i].lo[c]) * (c == 1 ? 3 : 2);
                if (r > bestr) {
                    bestr = r;
                    best = i;
                }
            }
        }
        if (best < 0 || bestr == 0) break;
        cbox *bx = &boxes[best];
        int ch = 0, rr = -1;
        for (int c = 0; c < 3; c++)
            if (bx->hi[c] - bx->lo[c] > rr) {
                rr = bx->hi[c] - bx->lo[c];
                ch = c;
            }
        sort_channel(cols + (size_t)bx->start * 4, bx->count, ch, tmp);
        int half = bx->count / 2;
        cbox nbx;
        nbx.start = bx->start + half;
        nbx.count = bx->count - half;
        bx->count = half;
        box_bounds(cols, bx);
        box_bounds(cols, &nbx);
        boxes[nb++] = nbx;
    }
    for (int i = 0; i < nb; i++) {
        long s[3] = {0, 0, 0};
        for (int k = 0; k < boxes[i].count; k++)
            for (int c = 0; c < 3; c++) s[c] += cols[(size_t)(boxes[i].start + k) * 4 + c];
        for (int c = 0; c < 3; c++) pal[i][c] = (uint8_t)(boxes[i].count ? s[c] / boxes[i].count : 0);
    }
    free(cols);
    free(tmp);
    return nb;
}

b1u_gif *b1u_gif_begin(b1u_buf *out, int w, int h, int loop) {
    b1u_gif *g = calloc(1, sizeof *g);
    g->out = out;
    g->w = w;
    g->h = h;
    g->idx = malloc((size_t)w * (size_t)h);
    b1u_buf_str(out, "GIF89a");
    b1u_buf_u16le(out, (uint16_t)w);
    b1u_buf_u16le(out, (uint16_t)h);
    b1u_buf_u8(out, 0x70); /* no global table, 8-bit colour resolution */
    b1u_buf_u8(out, 0);
    b1u_buf_u8(out, 0);
    if (loop) {
        static const uint8_t ext[] = {0x21, 0xFF, 0x0B, 'N', 'E', 'T', 'S', 'C', 'A', 'P', 'E', '2', '.', '0', 3, 1, 0, 0, 0};
        b1u_buf_put(out, ext, sizeof ext);
    }
    return g;
}

typedef struct {
    b1u_buf *out;
    uint8_t block[255];
    int bn;
    uint32_t acc;
    int nbits;
} lzw_w;

static void lw_byte(lzw_w *w, uint8_t b) {
    w->block[w->bn++] = b;
    if (w->bn == 255) {
        b1u_buf_u8(w->out, 255);
        b1u_buf_put(w->out, w->block, 255);
        w->bn = 0;
    }
}

static void lw_code(lzw_w *w, int code, int size) {
    w->acc |= (uint32_t)code << w->nbits;
    w->nbits += size;
    while (w->nbits >= 8) {
        lw_byte(w, (uint8_t)w->acc);
        w->acc >>= 8;
        w->nbits -= 8;
    }
}

static void lzw_encode(b1u_buf *out, const uint8_t *idx, size_t n) {
    const int min_code = 8, clear = 256, eoi = 257;
    b1u_buf_u8(out, (uint8_t)min_code);
    lzw_w w = {out, {0}, 0, 0, 0};
    /* dictionary: child table keyed by (prefix code, byte) via open hashing */
    const int HS = 8192;
    int32_t *hkey = malloc(sizeof(int32_t) * (size_t)HS);
    int16_t *hval = malloc(sizeof(int16_t) * (size_t)HS);
    for (int i = 0; i < HS; i++) hkey[i] = -1;
    int next = 258, size = 9;
    lw_code(&w, clear, size);
    int prefix = idx[0];
    for (size_t i = 1; i < n; i++) {
        int c = idx[i];
        int32_t key = (prefix << 8) | c;
        uint32_t hh = ((uint32_t)key * 2654435761u) >> 19;
        int found = -1;
        while (hkey[hh] != -1) {
            if (hkey[hh] == key) {
                found = hval[hh];
                break;
            }
            hh = (hh + 1) & (uint32_t)(HS - 1);
        }
        if (found >= 0) {
            prefix = found;
            continue;
        }
        /* same code-size schedule as the reference GIF encoder: grow after emitting a
         * code once the next free code no longer fits; clear when the table is full */
        lw_code(&w, prefix, size);
        if (next >= (1 << size) && size < 12) size++;
        if (next >= 4095) {
            lw_code(&w, clear, size);
            for (int k = 0; k < HS; k++) hkey[k] = -1;
            next = 258;
            size = 9;
        } else {
            hkey[hh] = key;
            hval[hh] = (int16_t)next++;
        }
        prefix = c;
    }
    lw_code(&w, prefix, size);
    if (next >= (1 << size) && size < 12) size++;
    lw_code(&w, eoi, size);
    if (w.nbits > 0) lw_byte(&w, (uint8_t)w.acc);
    if (w.bn) {
        b1u_buf_u8(out, (uint8_t)w.bn);
        b1u_buf_put(out, w.block, (size_t)w.bn);
    }
    b1u_buf_u8(out, 0);
    free(hkey);
    free(hval);
}

int b1u_gif_frame(b1u_gif *g, const uint8_t *rgb, int delay) {
    int npx = g->w * g->h;
    uint8_t pal[256][3];
    memset(pal, 0, sizeof pal);
    int np = median_cut(rgb, npx, pal);
    (void)np;
    /* nearest-colour lookup with a 15-bit cache */
    int16_t *cache = malloc(sizeof(int16_t) * 32768);
    for (int i = 0; i < 32768; i++) cache[i] = -1;
    for (int i = 0; i < npx; i++) {
        const uint8_t *p = rgb + (size_t)i * 3;
        int key = ((p[0] >> 3) << 10) | ((p[1] >> 3) << 5) | (p[2] >> 3);
        if (cache[key] < 0) {
            int best = 0, bd = 1 << 30;
            int r = (p[0] & 0xF8) | 4, gg = (p[1] & 0xF8) | 4, b = (p[2] & 0xF8) | 4;
            for (int k = 0; k < np; k++) {
                int dr = r - pal[k][0], dg = gg - pal[k][1], db = b - pal[k][2];
                int d = 2 * dr * dr + 4 * dg * dg + 3 * db * db;
                if (d < bd) {
                    bd = d;
                    best = k;
                }
            }
            cache[key] = (int16_t)best;
        }
        g->idx[i] = (uint8_t)cache[key];
    }
    free(cache);
    b1u_buf *o = g->out;
    static const uint8_t gce_head[] = {0x21, 0xF9, 4, 0x04};
    b1u_buf_put(o, gce_head, 4);
    b1u_buf_u16le(o, (uint16_t)delay);
    b1u_buf_u8(o, 0);
    b1u_buf_u8(o, 0);
    b1u_buf_u8(o, 0x2C);
    b1u_buf_u16le(o, 0);
    b1u_buf_u16le(o, 0);
    b1u_buf_u16le(o, (uint16_t)g->w);
    b1u_buf_u16le(o, (uint16_t)g->h);
    b1u_buf_u8(o, 0x87); /* local table, 256 entries */
    b1u_buf_put(o, pal, 256 * 3);
    lzw_encode(o, g->idx, (size_t)npx);
    return 0;
}

void b1u_gif_end(b1u_gif *g) {
    b1u_buf_u8(g->out, 0x3B);
    free(g->idx);
    free(g);
}

/* ================================================================== AVI */

struct b1u_avi {
    FILE *f;
    int w, h, fps, arate, ach;
    long riff_size_at, movi_size_at, movi_start;
    long avih_frames_at, vstrh_len_at, astrh_len_at;
    uint32_t nframes, nsamples;
    uint32_t max_chunk;
    b1u_buf idx;
};

static void fput32(FILE *f, uint32_t v) {
    uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)};
    fwrite(b, 1, 4, f);
}
static void fput16(FILE *f, uint16_t v) {
    uint8_t b[2] = {(uint8_t)v, (uint8_t)(v >> 8)};
    fwrite(b, 1, 2, f);
}
static void fput4cc(FILE *f, const char *s) { fwrite(s, 1, 4, f); }
static void patch32(FILE *f, long at, uint32_t v) {
    long cur = ftell(f);
    fseek(f, at, SEEK_SET);
    fput32(f, v);
    fseek(f, cur, SEEK_SET);
}

b1u_avi *b1u_avi_open(const char *path, int w, int h, int fps, int arate, int ach) {
    FILE *f = fopen(path, "wb");
    if (!f) return NULL;
    b1u_avi *a = calloc(1, sizeof *a);
    a->f = f;
    a->w = w;
    a->h = h;
    a->fps = fps;
    a->arate = arate;
    a->ach = ach;
    b1u_buf_init(&a->idx);
    int has_audio = arate > 0 && ach > 0;
    fput4cc(f, "RIFF");
    a->riff_size_at = ftell(f);
    fput32(f, 0);
    fput4cc(f, "AVI ");
    /* hdrl */
    fput4cc(f, "LIST");
    long hdrl_size_at = ftell(f);
    fput32(f, 0);
    long hdrl_start = ftell(f);
    fput4cc(f, "hdrl");
    fput4cc(f, "avih");
    fput32(f, 56);
    fput32(f, (uint32_t)(1000000 / (fps > 0 ? fps : 30)));
    fput32(f, 0);        /* max bytes/sec */
    fput32(f, 0);        /* padding */
    fput32(f, 0x10);     /* AVIF_HASINDEX */
    a->avih_frames_at = ftell(f);
    fput32(f, 0);        /* total frames */
    fput32(f, 0);
    fput32(f, has_audio ? 2 : 1);
    fput32(f, 0);        /* suggested buffer */
    fput32(f, (uint32_t)w);
    fput32(f, (uint32_t)h);
    for (int i = 0; i < 4; i++) fput32(f, 0);
    /* video strl */
    fput4cc(f, "LIST");
    fput32(f, 4 + 8 + 56 + 8 + 40);
    fput4cc(f, "strl");
    fput4cc(f, "strh");
    fput32(f, 56);
    fput4cc(f, "vids");
    fput4cc(f, "MJPG");
    fput32(f, 0);
    fput16(f, 0);
    fput16(f, 0);
    fput32(f, 0);
    fput32(f, 1);
    fput32(f, (uint32_t)fps);
    fput32(f, 0);
    a->vstrh_len_at = ftell(f);
    fput32(f, 0);
    fput32(f, 0);
    fput32(f, 0xFFFFFFFF);
    fput32(f, 0);
    fput16(f, 0);
    fput16(f, 0);
    fput16(f, (uint16_t)w);
    fput16(f, (uint16_t)h);
    fput4cc(f, "strf");
    fput32(f, 40);
    fput32(f, 40);
    fput32(f, (uint32_t)w);
    fput32(f, (uint32_t)h);
    fput16(f, 1);
    fput16(f, 24);
    fput4cc(f, "MJPG");
    fput32(f, (uint32_t)(w * h * 3));
    for (int i = 0; i < 4; i++) fput32(f, 0);
    if (has_audio) {
        fput4cc(f, "LIST");
        fput32(f, 4 + 8 + 56 + 8 + 18);
        fput4cc(f, "strl");
        fput4cc(f, "strh");
        fput32(f, 56);
        fput4cc(f, "auds");
        fput32(f, 0);
        fput32(f, 0);
        fput16(f, 0);
        fput16(f, 0);
        fput32(f, 0);
        fput32(f, 1);
        fput32(f, (uint32_t)arate);
        fput32(f, 0);
        a->astrh_len_at = ftell(f);
        fput32(f, 0);
        fput32(f, 0);
        fput32(f, 0xFFFFFFFF);
        fput32(f, (uint32_t)(2 * ach));
        for (int i = 0; i < 4; i++) fput16(f, 0);
        fput4cc(f, "strf");
        fput32(f, 18);
        fput16(f, 1);
        fput16(f, (uint16_t)ach);
        fput32(f, (uint32_t)arate);
        fput32(f, (uint32_t)(arate * 2 * ach));
        fput16(f, (uint16_t)(2 * ach));
        fput16(f, 16);
        fput16(f, 0);
    }
    long hdrl_end = ftell(f);
    patch32(f, hdrl_size_at, (uint32_t)(hdrl_end - hdrl_start));
    fput4cc(f, "LIST");
    a->movi_size_at = ftell(f);
    fput32(f, 0);
    a->movi_start = ftell(f);
    fput4cc(f, "movi");
    return a;
}

static int avi_chunk(b1u_avi *a, const char *id, const void *data, uint32_t n) {
    long off = ftell(a->f) - a->movi_start;
    fput4cc(a->f, id);
    fput32(a->f, n);
    if (fwrite(data, 1, n, a->f) != n) return -1;
    if (n & 1) fputc(0, a->f);
    b1u_buf_put(&a->idx, id, 4);
    b1u_buf_u32le(&a->idx, id[2] == 'd' ? 0x10 : 0);
    b1u_buf_u32le(&a->idx, (uint32_t)off);
    b1u_buf_u32le(&a->idx, n);
    if (n > a->max_chunk) a->max_chunk = n;
    return 0;
}

int b1u_avi_video(b1u_avi *a, const uint8_t *jpeg, size_t n) {
    a->nframes++;
    return avi_chunk(a, "00dc", jpeg, (uint32_t)n);
}

int b1u_avi_audio(b1u_avi *a, const int16_t *pcm, size_t frames) {
    if (a->arate <= 0) return -1;
    b1u_buf b;
    b1u_buf_init(&b);
    for (size_t i = 0; i < frames * (size_t)a->ach; i++) b1u_buf_u16le(&b, (uint16_t)pcm[i]);
    a->nsamples += (uint32_t)frames;
    int rc = avi_chunk(a, "01wb", b.data, (uint32_t)b.len);
    b1u_buf_free(&b);
    return rc;
}

int b1u_avi_close(b1u_avi *a) {
    FILE *f = a->f;
    long movi_end = ftell(f);
    patch32(f, a->movi_size_at, (uint32_t)(movi_end - a->movi_start));
    fput4cc(f, "idx1");
    fput32(f, (uint32_t)a->idx.len);
    fwrite(a->idx.data, 1, a->idx.len, f);
    long end = ftell(f);
    patch32(f, a->riff_size_at, (uint32_t)(end - 8));
    patch32(f, a->avih_frames_at, a->nframes);
    patch32(f, a->avih_frames_at + 12, a->max_chunk);
    patch32(f, a->vstrh_len_at, a->nframes);
    patch32(f, a->vstrh_len_at + 4, a->max_chunk);
    if (a->astrh_len_at) patch32(f, a->astrh_len_at, a->nsamples);
    int rc = fclose(f);
    b1u_buf_free(&a->idx);
    free(a);
    return rc == 0 ? 0 : -1;
}

/* ================================================================== WAV */

int b1u_wav_encode(const int16_t *pcm, size_t frames, int ch, int rate, b1u_buf *out) {
    uint32_t data_bytes = (uint32_t)(frames * (size_t)ch * 2);
    b1u_buf_str(out, "RIFF");
    b1u_buf_u32le(out, 36 + data_bytes);
    b1u_buf_str(out, "WAVEfmt ");
    b1u_buf_u32le(out, 16);
    b1u_buf_u16le(out, 1);
    b1u_buf_u16le(out, (uint16_t)ch);
    b1u_buf_u32le(out, (uint32_t)rate);
    b1u_buf_u32le(out, (uint32_t)(rate * ch * 2));
    b1u_buf_u16le(out, (uint16_t)(ch * 2));
    b1u_buf_u16le(out, 16);
    b1u_buf_str(out, "data");
    b1u_buf_u32le(out, data_bytes);
    for (size_t i = 0; i < frames * (size_t)ch; i++) b1u_buf_u16le(out, (uint16_t)pcm[i]);
    return 0;
}

/* ================================================================== Y4M / PPM */

struct b1u_y4m {
    FILE *f;
    int w, h;
    uint8_t *plane;
};

b1u_y4m *b1u_y4m_open(const char *path, int w, int h, int fps) {
    FILE *f = fopen(path, "wb");
    if (!f) return NULL;
    b1u_y4m *y = calloc(1, sizeof *y);
    y->f = f;
    y->w = w;
    y->h = h;
    y->plane = malloc((size_t)w * (size_t)h * 3 / 2 + 16);
    fprintf(f, "YUV4MPEG2 W%d H%d F%d:1 Ip A1:1 C420jpeg\n", w, h, fps);
    return y;
}

int b1u_y4m_frame(b1u_y4m *y, const uint8_t *rgb) {
    int w = y->w, h = y->h;
    uint8_t *Y = y->plane, *U = Y + (size_t)w * h, *V = U + (size_t)((w + 1) / 2) * ((h + 1) / 2);
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++) {
            const uint8_t *p = rgb + ((size_t)j * w + i) * 3;
            float v = 0.299f * p[0] + 0.587f * p[1] + 0.114f * p[2];
            Y[(size_t)j * w + i] = (uint8_t)(v + 0.5f);
        }
    int cw = (w + 1) / 2, chh = (h + 1) / 2;
    for (int j = 0; j < chh; j++)
        for (int i = 0; i < cw; i++) {
            float r = 0, g = 0, b = 0;
            int n = 0;
            for (int dy = 0; dy < 2; dy++)
                for (int dx = 0; dx < 2; dx++) {
                    int x = 2 * i + dx, yy = 2 * j + dy;
                    if (x >= w || yy >= h) continue;
                    const uint8_t *p = rgb + ((size_t)yy * w + x) * 3;
                    r += p[0];
                    g += p[1];
                    b += p[2];
                    n++;
                }
            r /= (float)n;
            g /= (float)n;
            b /= (float)n;
            U[(size_t)j * cw + i] = (uint8_t)b1u_clampf(128.0f - 0.168736f * r - 0.331264f * g + 0.5f * b + 0.5f, 0, 255);
            V[(size_t)j * cw + i] = (uint8_t)b1u_clampf(128.0f + 0.5f * r - 0.418688f * g - 0.081312f * b + 0.5f, 0, 255);
        }
    fputs("FRAME\n", y->f);
    size_t n = (size_t)w * h + 2 * (size_t)cw * chh;
    return fwrite(y->plane, 1, n, y->f) == n ? 0 : -1;
}

int b1u_y4m_close(b1u_y4m *y) {
    int rc = fclose(y->f);
    free(y->plane);
    free(y);
    return rc;
}

int b1u_ppm_encode(const uint8_t *rgb, int w, int h, b1u_buf *out) {
    b1u_buf_printf(out, "P6\n%d %d\n255\n", w, h);
    b1u_buf_put(out, rgb, (size_t)w * h * 3);
    return 0;
}
