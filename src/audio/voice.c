/*
 * B1U formant voice: romaji -> morae -> phoneme events -> source-filter synthesis.
 *
 * Source: band-limited glottal pulse train (Rosenberg-style open/closed phases) with
 * jitter/shimmer and aspiration noise. Filter: parallel 2-pole formant resonators
 * (F1..F4) interpolated between targets; fricatives and bursts are shaped noise.
 * Japanese is a mora-timed CV language, which keeps the phonology compact:
 * 5 vowels, CV syllables, moraic nasal N, geminate (small tsu) and long vowels.
 */
#include "b1u/audio.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

typedef struct { float f[4], bw[4], amp[4]; } formants;

/* vowel targets (adult, mid register) */
static const formants V_A = {{800, 1250, 2600, 3500}, {90, 110, 160, 250}, {1.0f, 0.6f, 0.25f, 0.12f}};
static const formants V_I = {{300, 2300, 3000, 3700}, {60, 120, 200, 250}, {1.0f, 0.35f, 0.3f, 0.15f}};
static const formants V_U = {{340, 1400, 2400, 3500}, {70, 120, 180, 250}, {1.0f, 0.4f, 0.2f, 0.1f}};
static const formants V_E = {{500, 1900, 2600, 3600}, {70, 120, 180, 250}, {1.0f, 0.5f, 0.3f, 0.12f}};
static const formants V_O = {{500, 850, 2500, 3500}, {80, 100, 170, 250}, {1.0f, 0.65f, 0.15f, 0.08f}};
static const formants V_N = {{260, 1100, 2400, 3400}, {60, 250, 300, 300}, {1.0f, 0.12f, 0.06f, 0.04f}};

static const formants *vowel(char v) {
    switch (v) {
    case 'a': return &V_A;
    case 'i': return &V_I;
    case 'u': return &V_U;
    case 'e': return &V_E;
    case 'o': return &V_O;
    default: return &V_N;
    }
}

typedef struct {
    char cons[4];  /* consonant cluster: k g s z t d n h b p m y r w f j ch sh ts */
    char vow;      /* a i u e o, or 'N' moraic nasal, 'Q' geminate, '-' long */
    int accent;    /* 1 = high */
} mora;

static int is_vowel(char c) { return c == 'a' || c == 'i' || c == 'u' || c == 'e' || c == 'o'; }

static int parse_romaji(const char *s, mora *m, int maxm) {
    int n = 0;
    char buf[512];
    int k = 0;
    for (const char *p = s; *p && k < 510; p++) {
        char c = (char)tolower((unsigned char)*p);
        if (isalpha((unsigned char)c) || c == ' ' || c == '-' || c == '\'') buf[k++] = c;
    }
    buf[k] = 0;
    for (int i = 0; buf[i] && n < maxm;) {
        if (buf[i] == ' ') {
            /* word gap: short pause mora */
            memset(&m[n], 0, sizeof m[n]);
            m[n].vow = ' ';
            n++;
            i++;
            continue;
        }
        if (buf[i] == '-') {
            memset(&m[n], 0, sizeof m[n]);
            m[n].vow = '-';
            n++;
            i++;
            continue;
        }
        if (is_vowel(buf[i])) {
            memset(&m[n], 0, sizeof m[n]);
            m[n].vow = buf[i];
            n++;
            i++;
            continue;
        }
        /* geminate: doubled consonant (not n) */
        if (buf[i] != 'n' && buf[i + 1] == buf[i] && !is_vowel(buf[i])) {
            memset(&m[n], 0, sizeof m[n]);
            m[n].vow = 'Q';
            n++;
            i++;
            continue;
        }
        /* moraic n: n not followed by a vowel or y */
        if (buf[i] == 'n' && !is_vowel(buf[i + 1]) && buf[i + 1] != 'y') {
            memset(&m[n], 0, sizeof m[n]);
            m[n].vow = 'N';
            n++;
            i += (buf[i + 1] == '\'') ? 2 : 1;
            continue;
        }
        /* consonant cluster up to the vowel */
        int j = i, cl = 0;
        char cons[4] = {0};
        while (buf[j] && !is_vowel(buf[j]) && buf[j] != ' ' && cl < 3) cons[cl++] = buf[j++];
        if (!is_vowel(buf[j])) {
            i = j > i ? j : i + 1;
            continue;
        }
        memset(&m[n], 0, sizeof m[n]);
        memcpy(m[n].cons, cons, 4);
        m[n].vow = buf[j];
        n++;
        i = j + 1;
    }
    return n;
}

typedef struct { float a1, a2, b0, y1, y2; } reson;

static void reson_set(reson *r, float f, float bw, float rate) {
    float R = expf(-B1U_PI * bw / rate);
    r->a1 = 2 * R * cosf(2 * B1U_PI * f / rate);
    r->a2 = -R * R;
    r->b0 = 1 - R;
}

static float reson_run(reson *r, float x) {
    float y = r->b0 * x + r->a1 * r->y1 + r->a2 * r->y2;
    r->y2 = r->y1;
    r->y1 = y;
    return y;
}

typedef enum { CK_NONE, CK_STOP, CK_FRIC, CK_AFFR, CK_NASAL, CK_FLAP, CK_GLIDE, CK_ASP } ckind;

static void cons_info(const char *c, ckind *k, float *noise_f, float *noise_bw, int *voiced, char *glide) {
    *k = CK_NONE; *noise_f = 4000; *noise_bw = 2000; *voiced = 0; *glide = 0;
    if (!c[0]) return;
    if (!strcmp(c, "sh")) { *k = CK_FRIC; *noise_f = 3200; *noise_bw = 1600; return; }
    if (!strcmp(c, "ch")) { *k = CK_AFFR; *noise_f = 3400; *noise_bw = 1600; return; }
    if (!strcmp(c, "ts")) { *k = CK_AFFR; *noise_f = 5500; *noise_bw = 2500; return; }
    if (!strcmp(c, "j")) { *k = CK_AFFR; *noise_f = 3000; *noise_bw = 1500; *voiced = 1; return; }
    if (c[1] == 'y') *glide = 'i';
    switch (c[0]) {
    case 'k': *k = CK_STOP; *noise_f = 2200; *noise_bw = 1200; break;
    case 'g': *k = CK_STOP; *noise_f = 2000; *noise_bw = 1200; *voiced = 1; break;
    case 't': *k = CK_STOP; *noise_f = 4200; *noise_bw = 2200; break;
    case 'd': *k = CK_STOP; *noise_f = 3800; *noise_bw = 2000; *voiced = 1; break;
    case 'p': *k = CK_STOP; *noise_f = 1000; *noise_bw = 1500; break;
    case 'b': *k = CK_STOP; *noise_f = 900; *noise_bw = 1200; *voiced = 1; break;
    case 's': *k = CK_FRIC; *noise_f = 6000; *noise_bw = 2500; break;
    case 'z': *k = CK_FRIC; *noise_f = 5500; *noise_bw = 2500; *voiced = 1; break;
    case 'h': *k = CK_ASP; break;
    case 'f': *k = CK_ASP; *noise_f = 1800; break;
    case 'n': *k = CK_NASAL; *voiced = 1; break;
    case 'm': *k = CK_NASAL; *voiced = 1; break;
    case 'r': *k = CK_FLAP; *voiced = 1; break;
    case 'y': *k = CK_GLIDE; *voiced = 1; *glide = 'i'; break;
    case 'w': *k = CK_GLIDE; *voiced = 1; *glide = 'u'; break;
    default: break;
    }
}

size_t b1u_voice_render(const char *romaji, float base_hz, int rate, uint64_t seed, float **out) {
    mora m[256];
    int nm = parse_romaji(romaji, m, 256);
    *out = NULL;
    if (nm == 0) return 0;
    b1u_rng r;
    b1u_rng_seed(&r, seed ^ 0x701CEULL);
    /* pitch accent: high from mora 2 until a seeded drop per word */
    int word_start = 1;
    int drop = b1u_rng_int(&r, 1, 3), pos = 0;
    for (int i = 0; i < nm; i++) {
        if (m[i].vow == ' ') { word_start = 1; pos = 0; drop = b1u_rng_int(&r, 1, 3); continue; }
        m[i].accent = (pos >= 1 && pos <= drop) || (word_start && pos == 0 && drop == 0) ? 1 : 0;
        pos++;
        word_start = 0;
    }
    const float mora_len = 0.155f;
    size_t total = (size_t)((float)nm * mora_len * rate) + (size_t)rate / 2;
    float *o = calloc(total, sizeof(float));
    reson fr[4];
    memset(fr, 0, sizeof fr);
    reson nz;
    memset(&nz, 0, sizeof nz);
    float glot_ph = 0;
    float cur_f[4] = {500, 1500, 2500, 3500}, cur_bw[4] = {80, 120, 180, 250}, cur_amp[4] = {1, 0.5f, 0.2f, 0.1f};
    float f0 = base_hz;
    size_t at = (size_t)(0.05f * rate);
    char prev_vow = 'a';
    int nmor = 0;
    for (int i = 0; i < nm; i++) nmor += m[i].vow != ' ';
    int mi = 0;
    for (int i = 0; i < nm; i++) {
        const mora *M = &m[i];
        size_t len = (size_t)(mora_len * rate);
        if (M->vow == ' ') { at += len / 2; continue; }
        if (M->vow == 'Q') { at += (size_t)(len * 0.8f); continue; }
        char v = M->vow == '-' ? prev_vow : M->vow;
        const formants *T = M->vow == 'N' ? &V_N : vowel(v);
        ckind ck; float nf, nbw; int voiced; char glide;
        cons_info(M->cons, &ck, &nf, &nbw, &voiced, &glide);
        reson_set(&nz, nf, nbw, (float)rate);
        float decl = 1.0f - 0.18f * (float)mi / (float)(nmor > 1 ? nmor - 1 : 1);
        float target_f0 = base_hz * decl * (M->accent ? 1.18f : 0.94f);
        size_t cons_len = (ck == CK_FRIC || ck == CK_AFFR) ? (size_t)(len * 0.35f) : (ck == CK_STOP ? (size_t)(len * 0.18f) : (size_t)(len * 0.12f));
        if (ck == CK_NONE) cons_len = 0;
        for (size_t k = 0; k < len && at + k < total; k++) {
            float u = (float)k / (float)len;
            /* formant glide toward the target (faster for glides) */
            float glide_t = ck == CK_GLIDE ? b1u_smoothstep(0.0f, 0.45f, u) : b1u_smoothstep(0.0f, 0.25f, u);
            const formants *G = glide ? vowel(glide) : T;
            for (int q = 0; q < 4; q++) {
                float tf = G->f[q] + (T->f[q] - G->f[q]) * glide_t;
                if (ck == CK_FLAP && u < 0.2f && q == 2) tf *= 0.82f;
                if (ck == CK_NASAL && u < 0.25f) tf = V_N.f[q];
                cur_f[q] += (tf - cur_f[q]) * 0.0025f * 44100.0f / rate;
                cur_bw[q] += (T->bw[q] - cur_bw[q]) * 0.002f;
                cur_amp[q] += (T->amp[q] - cur_amp[q]) * 0.002f;
            }
            if ((k & 7) == 0)
                for (int q = 0; q < 4; q++) reson_set(&fr[q], cur_f[q], cur_bw[q], (float)rate);
            f0 += (target_f0 - f0) * 0.0008f;
            float jitter = 1.0f + 0.006f * b1u_rng_gauss(&r) * 0.3f;
            float vib = 1.0f + 0.012f * sinf((float)(at + k) / rate * 2 * B1U_PI * 5.5f) * b1u_smoothstep(0.3f, 0.8f, u);
            glot_ph += f0 * jitter * vib / rate;
            if (glot_ph >= 1) glot_ph -= 1;
            /* Rosenberg pulse: open phase 0..0.6 */
            float g = glot_ph < 0.4f ? 0.5f * (1 - cosf(B1U_PI * glot_ph / 0.4f))
                                     : (glot_ph < 0.6f ? cosf(B1U_PI * (glot_ph - 0.4f) / 0.4f) : 0.0f);
            float dg = g - (k ? o[at + k - 1] * 0.0f : 0);
            (void)dg;
            float noise = (float)b1u_rng_unit(&r) * 2 - 1;
            /* voicing envelope */
            float voice_amp = 1.0f;
            float fric = 0;
            if (k < cons_len) {
                float cu = (float)k / (float)cons_len;
                switch (ck) {
                case CK_STOP: voice_amp = voiced ? 0.25f : 0.0f; fric = cu > 0.75f ? 1.2f : 0.0f; break;
                case CK_FRIC: voice_amp = voiced ? 0.35f : 0.0f; fric = 0.9f * sinf(B1U_PI * cu); break;
                case CK_AFFR: voice_amp = voiced ? 0.3f : 0.0f; fric = cu < 0.3f ? 0.0f : 0.9f * (1 - cu); break;
                case CK_ASP: voice_amp = 0.0f; fric = 0.0f; break;
                case CK_NASAL: voice_amp = 0.55f; break;
                case CK_FLAP: voice_amp = cu < 0.5f ? 0.45f : 1.0f; break;
                default: break;
                }
            }
            float tail = u > 0.85f ? 1.0f - (u - 0.85f) / 0.15f * 0.35f : 1.0f;
            float src = (g - 0.3f) * voice_amp * tail;
            float asp = noise * (ck == CK_ASP && k < cons_len ? 0.5f : 0.03f);
            float y = 0;
            for (int q = 0; q < 4; q++) y += reson_run(&fr[q], src + asp) * cur_amp[q];
            y += reson_run(&nz, noise) * fric * 0.6f;
            /* devoicing of i/u between voiceless consonants is approximated by aspiration */
            o[at + k] += y * 0.9f;
        }
        prev_vow = v;
        at += len;
        mi++;
    }
    /* normalise */
    float peak = 1e-6f;
    for (size_t i = 0; i < total; i++) peak = fmaxf(peak, fabsf(o[i]));
    for (size_t i = 0; i < total; i++) o[i] = o[i] / peak * 0.8f;
    *out = o;
    return total;
}
