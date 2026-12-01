/*
 * DEFLATE (RFC 1951) encoder + decoder and zlib (RFC 1950) wrapper.
 * Encoder: LZ77 with hash chains + dynamic Huffman blocks (length-limited to 15 bits),
 * falling back to fixed Huffman or stored blocks when smaller.
 */
#include "b1u/codec.h"

#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ bit writer */
typedef struct {
    b1u_buf *out;
    uint32_t acc;
    int nbits;
} bitw;

static void bw_put(bitw *w, uint32_t v, int n) {
    w->acc |= v << w->nbits;
    w->nbits += n;
    while (w->nbits >= 8) {
        b1u_buf_u8(w->out, (uint8_t)w->acc);
        w->acc >>= 8;
        w->nbits -= 8;
    }
}

static void bw_flush(bitw *w) {
    if (w->nbits > 0) b1u_buf_u8(w->out, (uint8_t)w->acc);
    w->acc = 0;
    w->nbits = 0;
}

static uint32_t rev_bits(uint32_t c, int n) {
    uint32_t r = 0;
    for (int i = 0; i < n; i++) {
        r = (r << 1) | (c & 1);
        c >>= 1;
    }
    return r;
}

/* ------------------------------------------------------------------ tables */
static const uint16_t len_base[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
                                      35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const uint8_t len_extra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
static const uint16_t dist_base[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
                                       257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
static const uint8_t dist_extra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
static const uint8_t clen_order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};

static int len_code(int len) {
    for (int i = 28; i >= 0; i--)
        if (len >= len_base[i]) return i;
    return 0;
}

static int dist_code(int d) {
    for (int i = 29; i >= 0; i--)
        if (d >= dist_base[i]) return i;
    return 0;
}

/* ------------------------------------------------------------------ LZ77 */
/* token stream: lit (0..255) or match encoded as 256 + ... stored as separate arrays */
typedef struct {
    uint16_t sym;   /* literal 0..255, or 257..285 length symbol */
    uint16_t len;   /* match length (0 for literal) */
    uint16_t dist;
} token;

#define WSIZE 32768
#define HBITS 15
#define HSIZE (1 << HBITS)

static size_t lz77(const uint8_t *in, size_t n, token *toks, int level) {
    int max_chain = level <= 1 ? 4 : (level <= 3 ? 16 : (level <= 6 ? 64 : 256));
    int32_t *head = malloc(sizeof(int32_t) * HSIZE);
    int32_t *prev = malloc(sizeof(int32_t) * WSIZE);
    for (int i = 0; i < HSIZE; i++) head[i] = -1;
    size_t nt = 0, i = 0;
    while (i < n) {
        int best_len = 0, best_dist = 0;
        if (i + 2 < n) {
            uint32_t h = ((uint32_t)in[i] << 10 ^ (uint32_t)in[i + 1] << 5 ^ in[i + 2]) & (HSIZE - 1);
            int32_t cand = head[h];
            int chain = max_chain;
            size_t maxl = n - i < 258 ? n - i : 258;
            while (cand >= 0 && chain-- > 0 && i - (size_t)cand <= WSIZE - 1) {
                const uint8_t *a = in + cand, *b = in + i;
                if (a[best_len] == b[best_len]) {
                    size_t l = 0;
                    while (l < maxl && a[l] == b[l]) l++;
                    if ((int)l > best_len) {
                        best_len = (int)l;
                        best_dist = (int)(i - (size_t)cand);
                        if (l == maxl) break;
                    }
                }
                cand = prev[cand & (WSIZE - 1)];
            }
            prev[i & (WSIZE - 1)] = head[h];
            head[h] = (int32_t)i;
        }
        if (best_len >= 3) {
            toks[nt].sym = (uint16_t)(257 + len_code(best_len));
            toks[nt].len = (uint16_t)best_len;
            toks[nt].dist = (uint16_t)best_dist;
            nt++;
            for (int k = 1; k < best_len; k++) {
                size_t j = i + (size_t)k;
                if (j + 2 < n) {
                    uint32_t h = ((uint32_t)in[j] << 10 ^ (uint32_t)in[j + 1] << 5 ^ in[j + 2]) & (HSIZE - 1);
                    prev[j & (WSIZE - 1)] = head[h];
                    head[h] = (int32_t)j;
                }
            }
            i += (size_t)best_len;
        } else {
            toks[nt].sym = in[i];
            toks[nt].len = 0;
            toks[nt].dist = 0;
            nt++;
            i++;
        }
    }
    free(head);
    free(prev);
    return nt;
}

/* ------------------------------------------------------------------ Huffman construction */
/* Build length-limited code lengths from frequencies (simple heuristic: Huffman, then
 * enforce limit by redistributing via the classic "overflow" fix used by zlib). */
typedef struct { uint32_t f; int sym; } hnode;

static void build_lengths(const uint32_t *freq, int nsym, int maxbits, uint8_t *lens) {
    memset(lens, 0, (size_t)nsym);
    int nz = 0;
    for (int i = 0; i < nsym; i++)
        if (freq[i]) nz++;
    if (nz == 0) return;
    if (nz == 1) {
        for (int i = 0; i < nsym; i++)
            if (freq[i]) lens[i] = 1;
        return;
    }
    /* Huffman via two-queue method on sorted leaves */
    int n = nz;
    hnode *leaves = malloc(sizeof(hnode) * (size_t)n);
    int k = 0;
    for (int i = 0; i < nsym; i++)
        if (freq[i]) {
            leaves[k].f = freq[i];
            leaves[k].sym = i;
            k++;
        }
    /* insertion sort by freq (n <= 286) */
    for (int i = 1; i < n; i++) {
        hnode t = leaves[i];
        int j = i - 1;
        while (j >= 0 && leaves[j].f > t.f) {
            leaves[j + 1] = leaves[j];
            j--;
        }
        leaves[j + 1] = t;
    }
    int total = 2 * n - 1;
    size_t tsz = (size_t)(total > 1 ? total : 1);
    uint32_t *wt = malloc(sizeof(uint32_t) * tsz);
    int *parent = malloc(sizeof(int) * tsz);
    for (int i = 0; i < n; i++) wt[i] = leaves[i].f;
    int li = 0, qi = n, qn = n;
    for (int m = n; m < total; m++) {
        int pick[2];
        for (int t = 0; t < 2; t++) {
            if (li < n && (qi >= qn || wt[li] <= wt[qi])) pick[t] = li++;
            else pick[t] = qi++;
        }
        wt[m] = wt[pick[0]] + wt[pick[1]];
        parent[pick[0]] = m;
        parent[pick[1]] = m;
        qn = m + 1;
    }
    int *depth = calloc(tsz, sizeof(int));
    depth[total - 1] = 0;
    for (int m = total - 2; m >= 0; m--) depth[m] = depth[parent[m]] + 1;
    /* count lengths, limit */
    int bl_count[64] = {0};
    for (int i = 0; i < n; i++) {
        int d = depth[i];
        if (d > maxbits) d = maxbits;
        bl_count[d]++;
    }
    /* fix Kraft inequality overflow */
    for (;;) {
        uint64_t kraft = 0;
        for (int b = 1; b <= maxbits; b++) kraft += (uint64_t)bl_count[b] << (maxbits - b);
        if (kraft <= (1ULL << maxbits)) break;
        /* move one leaf from the longest level up: take a leaf at maxbits, and split a shorter one */
        int b = maxbits - 1;
        while (b > 0 && bl_count[b] == 0) b--;
        bl_count[b]--;
        bl_count[b + 1] += 2;
        bl_count[maxbits]--;
    }
    /* assign lengths: least frequent leaves get longest codes */
    int idx = 0;
    for (int b = maxbits; b >= 1; b--)
        for (int c = 0; c < bl_count[b]; c++) lens[leaves[idx++].sym] = (uint8_t)b;
    free(leaves);
    free(wt);
    free(parent);
    free(depth);
}

static void canon_codes(const uint8_t *lens, int nsym, uint16_t *codes) {
    int bl_count[16] = {0};
    for (int i = 0; i < nsym; i++) bl_count[lens[i]]++;
    bl_count[0] = 0;
    int next[16] = {0};
    int code = 0;
    for (int b = 1; b < 16; b++) {
        code = (code + bl_count[b - 1]) << 1;
        next[b] = code;
    }
    for (int i = 0; i < nsym; i++)
        if (lens[i]) codes[i] = (uint16_t)rev_bits((uint32_t)next[lens[i]]++, lens[i]);
}

static void fixed_lengths(uint8_t *ll, uint8_t *dl) {
    for (int i = 0; i < 288; i++) ll[i] = i < 144 ? 8 : (i < 256 ? 9 : (i < 280 ? 7 : 8));
    for (int i = 0; i < 30; i++) dl[i] = 5;
}

static void emit_tokens(bitw *w, const token *t, size_t nt, const uint8_t *ll, const uint16_t *lc, const uint8_t *dl,
                        const uint16_t *dc) {
    for (size_t i = 0; i < nt; i++) {
        int s = t[i].sym;
        bw_put(w, lc[s], ll[s]);
        if (s > 256) {
            int li = s - 257;
            if (len_extra[li]) bw_put(w, (uint32_t)(t[i].len - len_base[li]), len_extra[li]);
            int d = dist_code(t[i].dist);
            bw_put(w, dc[d], dl[d]);
            if (dist_extra[d]) bw_put(w, (uint32_t)(t[i].dist - dist_base[d]), dist_extra[d]);
        }
    }
    bw_put(w, lc[256], ll[256]);
}

static uint64_t cost_tokens(const token *t, size_t nt, const uint8_t *ll, const uint8_t *dl) {
    uint64_t bits = 0;
    for (size_t i = 0; i < nt; i++) {
        int s = t[i].sym;
        bits += ll[s];
        if (s > 256) {
            bits += len_extra[s - 257];
            int d = dist_code(t[i].dist);
            bits += dl[d] + dist_extra[d];
        }
    }
    return bits + ll[256];
}

/* run-length encode code lengths into the code-length alphabet */
static int rle_lengths(const uint8_t *lens, int n, uint8_t *sym, uint8_t *extra) {
    int ns = 0;
    for (int i = 0; i < n;) {
        int v = lens[i], run = 1;
        while (i + run < n && lens[i + run] == v) run++;
        if (v == 0 && run >= 3) {
            int r = run > 138 ? 138 : run;
            if (r >= 11) { sym[ns] = 18; extra[ns++] = (uint8_t)(r - 11); }
            else { sym[ns] = 17; extra[ns++] = (uint8_t)(r - 3); }
            i += r;
        } else if (v != 0 && run >= 4) {
            sym[ns] = (uint8_t)v; extra[ns++] = 0;
            int r = run - 1;
            if (r > 6) r = 6;
            sym[ns] = 16; extra[ns++] = (uint8_t)(r - 3);
            i += 1 + r;
        } else {
            sym[ns] = (uint8_t)v; extra[ns++] = 0;
            i++;
        }
    }
    return ns;
}

static void write_block(bitw *w, const token *t, size_t nt, const uint8_t *raw, size_t rawlen, int last) {
    uint32_t lf[286] = {0}, df[30] = {0};
    for (size_t i = 0; i < nt; i++) {
        lf[t[i].sym]++;
        if (t[i].sym > 256) df[dist_code(t[i].dist)]++;
    }
    lf[256]++;
    uint8_t ll[288], dl[30];
    build_lengths(lf, 286, 15, ll);
    build_lengths(df, 30, 15, dl);
    int any_d = 0;
    for (int i = 0; i < 30; i++) any_d |= dl[i];
    if (!any_d) dl[0] = 1;
    int hlit = 286;
    while (hlit > 257 && ll[hlit - 1] == 0) hlit--;
    int hdist = 30;
    while (hdist > 1 && dl[hdist - 1] == 0) hdist--;
    uint8_t all[316];
    memcpy(all, ll, (size_t)hlit);
    memcpy(all + hlit, dl, (size_t)hdist);
    uint8_t rsym[316], rext[316];
    int nr = rle_lengths(all, hlit + hdist, rsym, rext);
    uint32_t cf[19] = {0};
    for (int i = 0; i < nr; i++) cf[rsym[i]]++;
    uint8_t cl[19];
    build_lengths(cf, 19, 7, cl);
    int hclen = 19;
    while (hclen > 4 && cl[clen_order[hclen - 1]] == 0) hclen--;
    uint64_t dyn_bits = 3 + 5 + 5 + 4 + (uint64_t)hclen * 3;
    for (int i = 0; i < nr; i++) {
        dyn_bits += cl[rsym[i]];
        dyn_bits += rsym[i] == 16 ? 2 : (rsym[i] == 17 ? 3 : (rsym[i] == 18 ? 7 : 0));
    }
    dyn_bits += cost_tokens(t, nt, ll, dl);
    uint8_t fll[288], fdl[30];
    fixed_lengths(fll, fdl);
    uint64_t fix_bits = 3 + cost_tokens(t, nt, fll, fdl);
    uint64_t stored_bits = 3 + 7 + 32 + (uint64_t)rawlen * 8 + 32 * (rawlen / 65535);

    if (stored_bits <= dyn_bits && stored_bits <= fix_bits) {
        size_t off = 0;
        do {
            size_t chunk = rawlen - off > 65535 ? 65535 : rawlen - off;
            int lst = last && off + chunk == rawlen;
            bw_put(w, (uint32_t)lst, 1);
            bw_put(w, 0, 2);
            bw_flush(w);
            b1u_buf_u16le(w->out, (uint16_t)chunk);
            b1u_buf_u16le(w->out, (uint16_t)~chunk);
            b1u_buf_put(w->out, raw + off, chunk);
            off += chunk;
        } while (off < rawlen);
        return;
    }
    if (fix_bits <= dyn_bits) {
        uint16_t lc[288], dc[30];
        canon_codes(fll, 288, lc);
        canon_codes(fdl, 30, dc);
        bw_put(w, (uint32_t)last, 1);
        bw_put(w, 1, 2);
        emit_tokens(w, t, nt, fll, lc, fdl, dc);
        return;
    }
    uint16_t lc[288] = {0}, dc[30] = {0}, cc[19] = {0};
    canon_codes(ll, 286, lc);
    canon_codes(dl, 30, dc);
    canon_codes(cl, 19, cc);
    bw_put(w, (uint32_t)last, 1);
    bw_put(w, 2, 2);
    bw_put(w, (uint32_t)(hlit - 257), 5);
    bw_put(w, (uint32_t)(hdist - 1), 5);
    bw_put(w, (uint32_t)(hclen - 4), 4);
    for (int i = 0; i < hclen; i++) bw_put(w, cl[clen_order[i]], 3);
    for (int i = 0; i < nr; i++) {
        bw_put(w, cc[rsym[i]], cl[rsym[i]]);
        if (rsym[i] == 16) bw_put(w, rext[i], 2);
        else if (rsym[i] == 17) bw_put(w, rext[i], 3);
        else if (rsym[i] == 18) bw_put(w, rext[i], 7);
    }
    emit_tokens(w, t, nt, ll, lc, dl, dc);
}

int b1u_deflate(const uint8_t *in, size_t n, b1u_buf *out, int level) {
    bitw w = {out, 0, 0};
    if (level <= 0 || n == 0) {
        size_t off = 0;
        do {
            size_t chunk = n - off > 65535 ? 65535 : n - off;
            int last = off + chunk == n;
            bw_put(&w, (uint32_t)last, 1);
            bw_put(&w, 0, 2);
            bw_flush(&w);
            b1u_buf_u16le(out, (uint16_t)chunk);
            b1u_buf_u16le(out, (uint16_t)~chunk);
            b1u_buf_put(out, in + off, chunk);
            off += chunk;
        } while (off < n);
        return 0;
    }
    token *toks = malloc(sizeof(token) * (n + 1));
    size_t nt = lz77(in, n, toks, level);
    /* split into blocks of ~32k tokens */
    size_t ti = 0, raw_off = 0;
    const size_t BLK = 32768;
    while (ti < nt) {
        size_t cnt = nt - ti > BLK ? BLK : nt - ti;
        size_t rawlen = 0;
        for (size_t k = ti; k < ti + cnt; k++) rawlen += toks[k].len ? toks[k].len : 1;
        write_block(&w, toks + ti, cnt, in + raw_off, rawlen, ti + cnt == nt);
        ti += cnt;
        raw_off += rawlen;
    }
    bw_flush(&w);
    free(toks);
    return 0;
}

int b1u_zlib_compress(const uint8_t *in, size_t n, b1u_buf *out, int level) {
    b1u_buf_u8(out, 0x78);
    b1u_buf_u8(out, 0xDA);
    b1u_deflate(in, n, out, level);
    b1u_buf_u32be(out, b1u_adler32(1, in, n));
    return 0;
}

/* ------------------------------------------------------------------ inflate */
typedef struct {
    const uint8_t *in;
    size_t n, pos;
    uint32_t acc;
    int nbits;
    int err;
} bitr;

static int br_need(bitr *r, int n) {
    while (r->nbits < n) {
        if (r->pos >= r->n) {
            r->err = 1;
            return -1;
        }
        r->acc |= (uint32_t)r->in[r->pos++] << r->nbits;
        r->nbits += 8;
    }
    return 0;
}

static uint32_t br_get(bitr *r, int n) {
    if (n == 0) return 0;
    if (br_need(r, n)) return 0;
    uint32_t v = r->acc & ((1u << n) - 1);
    r->acc >>= n;
    r->nbits -= n;
    return v;
}

typedef struct {
    uint16_t count[16];
    uint16_t sym[320];
} huff;

static int huff_build(huff *h, const uint8_t *lens, int n) {
    memset(h->count, 0, sizeof h->count);
    for (int i = 0; i < n; i++) h->count[lens[i]]++;
    h->count[0] = 0;
    int left = 1;
    for (int b = 1; b < 16; b++) {
        left <<= 1;
        left -= h->count[b];
        if (left < 0) return -1;
    }
    uint16_t offs[16];
    offs[1] = 0;
    for (int b = 1; b < 15; b++) offs[b + 1] = (uint16_t)(offs[b] + h->count[b]);
    for (int i = 0; i < n; i++)
        if (lens[i]) h->sym[offs[lens[i]]++] = (uint16_t)i;
    return 0;
}

static int huff_decode(bitr *r, const huff *h) {
    int code = 0, first = 0, index = 0;
    for (int len = 1; len < 16; len++) {
        code |= (int)br_get(r, 1);
        if (r->err) return -1;
        int count = h->count[len];
        if (code - count < first) return h->sym[index + (code - first)];
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    return -1;
}

static int inflate_codes(bitr *r, b1u_buf *out, const huff *lh, const huff *dh) {
    for (;;) {
        int s = huff_decode(r, lh);
        if (s < 0) return -1;
        if (s < 256) b1u_buf_u8(out, (uint8_t)s);
        else if (s == 256) return 0;
        else {
            s -= 257;
            if (s >= 29) return -1;
            int len = len_base[s] + (int)br_get(r, len_extra[s]);
            int ds = huff_decode(r, dh);
            if (ds < 0 || ds >= 30) return -1;
            size_t dist = dist_base[ds] + br_get(r, dist_extra[ds]);
            if (r->err || dist > out->len) return -1;
            b1u_buf_reserve(out, (size_t)len);
            for (int k = 0; k < len; k++) {
                out->data[out->len] = out->data[out->len - dist];
                out->len++;
            }
        }
    }
}

int b1u_inflate(const uint8_t *in, size_t n, b1u_buf *out, size_t *consumed) {
    bitr r = {in, n, 0, 0, 0, 0};
    int last;
    do {
        last = (int)br_get(&r, 1);
        int type = (int)br_get(&r, 2);
        if (r.err) return -1;
        if (type == 0) {
            r.acc = 0;
            r.nbits = 0;
            if (r.pos + 4 > n) return -1;
            uint16_t len = (uint16_t)(in[r.pos] | (in[r.pos + 1] << 8));
            uint16_t nlen = (uint16_t)(in[r.pos + 2] | (in[r.pos + 3] << 8));
            r.pos += 4;
            if ((uint16_t)~nlen != len || r.pos + len > n) return -1;
            b1u_buf_put(out, in + r.pos, len);
            r.pos += len;
        } else if (type == 1) {
            uint8_t ll[288], dl[30];
            fixed_lengths(ll, dl);
            huff lh, dh;
            huff_build(&lh, ll, 288);
            huff_build(&dh, dl, 30);
            if (inflate_codes(&r, out, &lh, &dh)) return -1;
        } else if (type == 2) {
            int hlit = (int)br_get(&r, 5) + 257, hdist = (int)br_get(&r, 5) + 1, hclen = (int)br_get(&r, 4) + 4;
            uint8_t cl[19] = {0};
            for (int i = 0; i < hclen; i++) cl[clen_order[i]] = (uint8_t)br_get(&r, 3);
            huff ch;
            if (huff_build(&ch, cl, 19)) return -1;
            uint8_t lens[320];
            int idx = 0;
            while (idx < hlit + hdist) {
                int s = huff_decode(&r, &ch);
                if (s < 0) return -1;
                if (s < 16) lens[idx++] = (uint8_t)s;
                else {
                    int rep, val = 0;
                    if (s == 16) {
                        if (idx == 0) return -1;
                        val = lens[idx - 1];
                        rep = 3 + (int)br_get(&r, 2);
                    } else if (s == 17) rep = 3 + (int)br_get(&r, 3);
                    else rep = 11 + (int)br_get(&r, 7);
                    if (idx + rep > hlit + hdist) return -1;
                    while (rep--) lens[idx++] = (uint8_t)val;
                }
            }
            huff lh, dh;
            if (huff_build(&lh, lens, hlit)) return -1;
            if (huff_build(&dh, lens + hlit, hdist)) return -1;
            if (inflate_codes(&r, out, &lh, &dh)) return -1;
        } else return -1;
    } while (!last);
    if (consumed) *consumed = r.pos;
    return 0;
}

int b1u_zlib_decompress(const uint8_t *in, size_t n, b1u_buf *out) {
    if (n < 6 || (in[0] & 0x0F) != 8 || ((in[0] << 8) | in[1]) % 31 != 0) return -1;
    size_t used = 0;
    size_t start = out->len;
    if (b1u_inflate(in + 2, n - 2, out, &used)) return -1;
    if (2 + used + 4 > n) return -1;
    const uint8_t *a = in + 2 + used;
    uint32_t want = ((uint32_t)a[0] << 24) | ((uint32_t)a[1] << 16) | ((uint32_t)a[2] << 8) | a[3];
    if (b1u_adler32(1, out->data + start, out->len - start) != want) return -1;
    return 0;
}
