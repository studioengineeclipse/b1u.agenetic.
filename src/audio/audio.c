/*
 * B1U deterministic audio synthesis.
 *
 * Everything is generated from (scene, seed): drum patterns, chord progression, bass,
 * plucked melody (Karplus-Strong), pads, fight SFX keyed to choreography contacts,
 * optional Japanese voice line. The music clock exported by b1u_music_state_at() is the
 * same one the arrangement uses, so visuals land on the actual hits.
 */
#include "b1u/audio.h"
#include "b1u/choreo.h"

#include <stdlib.h>
#include <string.h>

#define TAU 6.28318530718f

/* ------------------------------------------------------------------ song structure */

typedef struct {
    float bpm, step_len, bar_len;
    int key, mode, energy;
    int prog[8];
    int nprog;
    uint16_t kick[3], snare[3], hat[3], open_hat[3];
    int arp[16];
    int melody[64];
    int nbars;
    uint64_t seed;
    float duration;
} song_t;

static const int scales[5][7] = {
    {0, 2, 4, 5, 7, 9, 11},  /* major */
    {0, 2, 3, 5, 7, 8, 10},  /* minor */
    {0, 2, 3, 5, 7, 9, 10},  /* dorian */
    {0, 2, 4, 7, 9, 12, 14}, /* pentatonic (padded) */
    {0, 1, 3, 5, 7, 8, 10},  /* phrygian */
};

static int bits16(const char *s) {
    int v = 0;
    for (int i = 0; i < 16 && s[i]; i++)
        if (s[i] == 'x') v |= 1 << i;
    return v;
}

static void song_build(const b1u_scene *s, float duration, song_t *g) {
    memset(g, 0, sizeof *g);
    b1u_rng r;
    b1u_rng_seed(&r, s->seed ^ 0xA0D10ULL);
    g->seed = s->seed;
    g->bpm = s->tempo > 30 ? s->tempo : 112.0f;
    g->step_len = 60.0f / g->bpm / 4.0f;
    g->bar_len = g->step_len * 16.0f;
    g->key = b1u_rng_int(&r, 0, 11);
    g->mode = s->music_mode >= 0 && s->music_mode < 5 ? s->music_mode : 0;
    g->energy = s->music_energy;
    g->duration = duration;
    g->nbars = (int)(duration / g->bar_len) + 2;
    static const int prog_major[4][4] = {{0, 4, 5, 3}, {0, 5, 3, 4}, {5, 3, 0, 4}, {0, 3, 4, 3}};
    static const int prog_minor[4][4] = {{0, 5, 2, 6}, {0, 3, 4, 0}, {0, 6, 5, 4}, {0, 5, 3, 4}};
    int pi = b1u_rng_int(&r, 0, 3);
    g->nprog = 4;
    for (int i = 0; i < 4; i++) g->prog[i] = (g->mode == 0 || g->mode == 3) ? prog_major[pi][i] : prog_minor[pi][i];
    static const char *kicks[3][3] = {
        {"x.......x.......", "x.....x...x.....", "x.......x...x..."},
        {"x...x...x...x...", "x..x..x...x.x...", "x...x...x...x.x."},
        {"x...x...x...x...", "x.x.x...x..xx...", "x...x..xx...x.x."}};
    static const char *snares[3] = {"....x.......x...", "....x.......x..x", "....x..x....x.x."};
    static const char *hats[3] = {"x.x.x.x.x.x.x.x.", "xxxxxxxxxxxxxxxx", "x.xxx.xxx.xxx.xx"};
    int ek = g->energy >= 2 ? (g->energy >= 3 ? 2 : 1) : 0;
    for (int v = 0; v < 3; v++) {
        g->kick[v] = (uint16_t)bits16(kicks[ek][(v + b1u_rng_int(&r, 0, 2)) % 3]);
        g->snare[v] = (uint16_t)bits16(snares[(v + (int)(b1u_rng_next(&r) % 3)) % 3]);
        g->hat[v] = (uint16_t)bits16(hats[g->energy >= 2 ? (v % 2 ? 1 : 2) : 0]);
        g->open_hat[v] = (uint16_t)(1 << (b1u_rng_int(&r, 0, 3) * 4 + 2));
    }
    static const int arps[4][16] = {{0, 1, 2, 1, 0, 1, 2, 3, 0, 1, 2, 1, 3, 2, 1, 0},
                                    {0, 2, 1, 3, 0, 2, 1, 3, 2, 0, 3, 1, 2, 0, 3, 1},
                                    {0, -1, 1, -1, 2, -1, 1, -1, 0, -1, 1, -1, 3, -1, 2, -1},
                                    {0, 0, 2, -1, 1, 1, 3, -1, 2, 2, 1, -1, 0, -1, 3, 2}};
    memcpy(g->arp, arps[b1u_rng_int(&r, 0, 3)], sizeof g->arp);
    int deg = 0;
    for (int i = 0; i < 64; i++) {
        if (b1u_rng_unit(&r) < 0.3) g->melody[i] = -100;
        else {
            deg += b1u_rng_int(&r, -2, 2);
            if (deg < -3) deg = -2;
            if (deg > 9) deg = 7;
            g->melody[i] = deg;
        }
    }
}

/* 0 intro, 1 groove, 2 lift, 3 peak, 4 break */
static int section_of(const song_t *g, int bar) {
    int total = (int)(g->duration / g->bar_len + 0.5f);
    if (total < 1) total = 1;
    if (total <= 3) return bar == 0 ? 1 : 3;
    if (bar == 0) return 0;
    float u = (float)bar / (float)total;
    if (u < 0.35f) return 1;
    if (u < 0.55f) return 2;
    if (total >= 8 && u >= 0.55f && u < 0.65f) return 4;
    return 3;
}

static float section_energy(int sec) {
    static const float e[5] = {0.35f, 0.6f, 0.75f, 1.0f, 0.3f};
    return e[sec];
}

static int has_hit(uint16_t pat, int step) { return (pat >> step) & 1; }

static int inst_on(const song_t *g, int bar, int step, int inst) {
    int sec = section_of(g, bar);
    int v = bar % 3;
    switch (inst) {
    case 0: return sec != 4 && has_hit(g->kick[v], step);
    case 1: return sec >= 1 && sec != 4 && has_hit(g->snare[v], step);
    case 2: return (sec >= 1 || (step % 4 == 0)) && has_hit(g->hat[v], step);
    case 3: return sec >= 2 && sec != 4 && has_hit(g->open_hat[v], step);
    default: return 0;
    }
}

static float last_hit_env(const song_t *g, float t, int inst, float decay) {
    int gstep = (int)floorf(t / g->step_len);
    for (int k = 0; k < 32; k++) {
        int st = gstep - k;
        if (st < 0) break;
        if (inst_on(g, st / 16, st % 16, inst)) {
            float dt = t - (float)st * g->step_len;
            return expf(-dt * decay);
        }
    }
    return 0.0f;
}

void b1u_music_state_at(const b1u_scene *s, float t, b1u_music_state *ms) {
    song_t g;
    song_build(s, s->duration > 0 ? s->duration : 10.0f, &g);
    float beats = t * g.bpm / 60.0f;
    ms->bpm = g.bpm;
    ms->beat = beats - floorf(beats);
    ms->bar = beats / 4.0f - floorf(beats / 4.0f);
    int bar = (int)floorf(beats / 4.0f);
    ms->section = section_of(&g, bar < 0 ? 0 : bar);
    ms->step = (int)floorf(t / g.step_len) % 16;
    ms->kick = t >= 0 ? last_hit_env(&g, t, 0, 9.0f) : 0;
    ms->snare = t >= 0 ? last_hit_env(&g, t, 1, 7.0f) : 0;
    ms->hat = t >= 0 ? last_hit_env(&g, t, 2, 25.0f) : 0;
    /* smooth energy across section boundaries */
    float u = beats / 4.0f - (float)bar;
    int nb = bar + 1;
    float e0 = section_energy(ms->section), e1 = section_energy(section_of(&g, nb));
    ms->energy = e0 + (e1 - e0) * b1u_smoothstep(0.75f, 1.0f, u);
}

/* ------------------------------------------------------------------ DSP primitives */

typedef struct { float b0, b1, b2, a1, a2, x1, x2, y1, y2; } biquad;

static void bq_set(biquad *q, int type, float rate, float f, float Q) {
    float w = TAU * f / rate, cw = cosf(w), sw = sinf(w), al = sw / (2 * Q);
    float b0, b1, b2, a0, a1, a2;
    if (type == 0) { b0 = (1 - cw) / 2; b1 = 1 - cw; b2 = (1 - cw) / 2; }       /* lowpass */
    else if (type == 1) { b0 = (1 + cw) / 2; b1 = -(1 + cw); b2 = (1 + cw) / 2; } /* highpass */
    else { b0 = al; b1 = 0; b2 = -al; }                                          /* bandpass */
    a0 = 1 + al; a1 = -2 * cw; a2 = 1 - al;
    q->b0 = b0 / a0; q->b1 = b1 / a0; q->b2 = b2 / a0; q->a1 = a1 / a0; q->a2 = a2 / a0;
}

static float bq_run(biquad *q, float x) {
    float y = q->b0 * x + q->b1 * q->x1 + q->b2 * q->x2 - q->a1 * q->y1 - q->a2 * q->y2;
    q->x2 = q->x1; q->x1 = x; q->y2 = q->y1; q->y1 = y;
    return y;
}

static float note_hz(int midi) { return 440.0f * powf(2.0f, (float)(midi - 69) / 12.0f); }

static int degree_midi(const song_t *g, int base, int deg) {
    const int *sc = scales[g->mode];
    int oct = deg >= 0 ? deg / 7 : -((-deg + 6) / 7);
    int d = deg - oct * 7;
    return base + g->key + sc[d] + 12 * oct;
}

typedef struct {
    float *L, *R;
    size_t n;
    int rate;
} mixbuf;

static void mix_add(mixbuf *m, size_t at, const float *mono, size_t n, float gain, float pan) {
    float gl = gain * sqrtf(0.5f * (1.0f - pan)), gr = gain * sqrtf(0.5f * (1.0f + pan));
    for (size_t i = 0; i < n && at + i < m->n; i++) {
        m->L[at + i] += mono[i] * gl;
        m->R[at + i] += mono[i] * gr;
    }
}

/* ------------------------------------------------------------------ instruments */

static size_t syn_kick(float *o, int rate, float vel) {
    size_t n = (size_t)(rate * 0.45f);
    float ph = 0;
    for (size_t i = 0; i < n; i++) {
        float t = (float)i / rate;
        float f = 45.0f + 120.0f * expf(-t * 28.0f);
        ph += TAU * f / rate;
        float a = expf(-t * 7.5f);
        float click = expf(-t * 400.0f) * 0.6f;
        o[i] = (sinf(ph) * a + click) * vel;
    }
    return n;
}

static size_t syn_snare(float *o, int rate, float vel, b1u_rng *r) {
    size_t n = (size_t)(rate * 0.3f);
    biquad bp;
    memset(&bp, 0, sizeof bp);
    bq_set(&bp, 2, (float)rate, 3200.0f, 0.7f);
    float ph = 0;
    for (size_t i = 0; i < n; i++) {
        float t = (float)i / rate;
        float nz = bq_run(&bp, (float)b1u_rng_unit(r) * 2 - 1) * expf(-t * 16.0f) * 1.6f;
        ph += TAU * 185.0f / rate;
        float tone = sinf(ph) * expf(-t * 30.0f) * 0.5f;
        o[i] = (nz + tone) * vel;
    }
    return n;
}

static size_t syn_hat(float *o, int rate, float vel, float decay, b1u_rng *r) {
    size_t n = (size_t)(rate * (decay > 30 ? 0.08f : 0.3f));
    biquad hp;
    memset(&hp, 0, sizeof hp);
    bq_set(&hp, 1, (float)rate, 7500.0f, 0.7f);
    for (size_t i = 0; i < n; i++) {
        float t = (float)i / rate;
        o[i] = bq_run(&hp, (float)b1u_rng_unit(r) * 2 - 1) * expf(-t * decay) * vel;
    }
    return n;
}

static size_t syn_bass(float *o, int rate, float hz, float dur, float vel) {
    size_t n = (size_t)(rate * dur);
    biquad lp;
    memset(&lp, 0, sizeof lp);
    float ph = 0;
    for (size_t i = 0; i < n; i++) {
        float t = (float)i / rate;
        if ((i & 31) == 0) bq_set(&lp, 0, (float)rate, 180.0f + 1400.0f * expf(-t * 12.0f), 1.1f);
        ph += hz / rate;
        ph -= floorf(ph);
        float saw = 2.0f * ph - 1.0f;
        float sub = sinf(TAU * ph * 0.5f + 0.0f);
        float a = fminf(t * 200.0f, 1.0f) * expf(-t * 3.0f) * (t < dur - 0.02f ? 1.0f : (dur - t) * 50.0f);
        o[i] = (bq_run(&lp, saw) * 0.8f + sub * 0.35f) * a * vel;
    }
    return n;
}

static size_t syn_pluck(float *o, int rate, float hz, float dur, float vel, float bright, b1u_rng *r) {
    size_t n = (size_t)(rate * dur);
    int period = (int)((float)rate / hz);
    if (period < 2) period = 2;
    float *ring = calloc((size_t)period, sizeof(float));
    for (int i = 0; i < period; i++) ring[i] = (float)b1u_rng_unit(r) * 2 - 1;
    int idx = 0;
    float prev = 0;
    for (size_t i = 0; i < n; i++) {
        float v = ring[idx];
        float nv = (v * (0.5f + bright * 0.49f) + prev * (0.5f - bright * 0.49f)) * 0.996f;
        prev = v;
        ring[idx] = nv;
        idx = (idx + 1) % period;
        float t = (float)i / rate;
        o[i] = v * vel * (t < dur - 0.03f ? 1.0f : fmaxf(0, (dur - t) * 33.0f));
    }
    free(ring);
    return n;
}

static size_t syn_pad(float *o, int rate, const float *hz, int nh, float dur, float vel) {
    size_t n = (size_t)(rate * dur);
    biquad lp;
    memset(&lp, 0, sizeof lp);
    bq_set(&lp, 0, (float)rate, 1600.0f, 0.6f);
    float ph[16] = {0};
    static const float det[4] = {-0.006f, 0.0f, 0.0045f, 0.011f};
    for (size_t i = 0; i < n; i++) {
        float t = (float)i / rate;
        float acc = 0;
        for (int k = 0; k < nh && k < 4; k++)
            for (int d = 0; d < 2; d++) {
                int j = k * 2 + d;
                ph[j] += hz[k] * (1.0f + det[(k + d) & 3]) / rate;
                ph[j] -= floorf(ph[j]);
                acc += 2.0f * ph[j] - 1.0f;
            }
        float a = fminf(t / 0.35f, 1.0f) * fminf((dur - t) / 0.4f, 1.0f);
        if (a < 0) a = 0;
        o[i] = bq_run(&lp, acc / (float)(nh * 2)) * a * vel;
    }
    return n;
}

/* ------------------------------------------------------------------ fight SFX */

static size_t sfx_impact(float *o, int rate, int kind, b1u_rng *r) {
    /* kinds: 0 blocked (thud+slap), 1 hit (heavy thump + cloth snap + crackle),
     *        2 miss (cut-air whoosh), 3 parry (slap + short scrape) */
    size_t n = (size_t)(rate * (kind == 2 ? 0.32f : 0.42f));
    biquad bp, lp, hp;
    memset(&bp, 0, sizeof bp);
    memset(&lp, 0, sizeof lp);
    memset(&hp, 0, sizeof hp);
    bq_set(&lp, 0, (float)rate, 220.0f, 0.9f);
    bq_set(&hp, 1, (float)rate, 2500.0f, 0.7f);
    float ph = 0;
    for (size_t i = 0; i < n; i++) {
        float t = (float)i / rate;
        float nz = (float)b1u_rng_unit(r) * 2 - 1;
        float v = 0;
        if (kind == 2) {
            float fc = 400.0f + 3600.0f * b1u_smoothstep(0.0f, 0.22f, t) * (1.0f - b1u_smoothstep(0.22f, 0.32f, t));
            if ((i & 15) == 0) bq_set(&bp, 2, (float)rate, fc, 1.4f);
            v = bq_run(&bp, nz) * sinf(B1U_PI * fminf(t / 0.3f, 1.0f)) * 1.4f;
        } else {
            float f = (kind == 1 ? 60.0f : 95.0f) + 140.0f * expf(-t * 40.0f);
            ph += TAU * f / rate;
            float thump = sinf(ph) * expf(-t * (kind == 1 ? 11.0f : 18.0f)) * (kind == 1 ? 1.2f : 0.7f);
            float body = bq_run(&lp, nz) * expf(-t * 20.0f) * 2.5f;
            float slap = bq_run(&hp, nz) * expf(-t * (kind == 3 ? 35.0f : 60.0f)) * (kind == 1 ? 0.9f : 0.6f);
            float crackle = 0;
            if (kind == 1 && t > 0.01f && t < 0.15f && b1u_rng_unit(r) < 0.012) crackle = (float)(b1u_rng_unit(r) - 0.5) * 1.6f;
            float scrape = 0;
            if (kind == 3) {
                float stick = sinf(t * 2.0f * B1U_PI * 37.0f) > 0.6f ? 1.0f : 0.25f;
                scrape = bq_run(&bp, nz) * stick * expf(-t * 9.0f) * 0.5f;
                if ((i & 31) == 0) bq_set(&bp, 2, (float)rate, 2100.0f + 600.0f * sinf(t * 40.0f), 3.0f);
            }
            v = thump + body + slap + crackle + scrape;
        }
        o[i] = v;
    }
    return n;
}

/* a blade's sounds: kind 0 steel meeting steel (a block or a parry rings: inharmonic partials
 * over a sharp transient), 1 a cut that lands (a hiss and a bite; on a machine it also rings),
 * 2 a cut through the air (a high, quick swish) */
static size_t sfx_blade(float *o, int rate, int kind, int metal, b1u_rng *r) {
    const int ring = kind == 0 || metal;
    size_t n = (size_t)(rate * (kind == 2 ? 0.24f : ring ? 1.1f : 0.4f));
    biquad bp, hp;
    memset(&bp, 0, sizeof bp);
    memset(&hp, 0, sizeof hp);
    bq_set(&hp, 1, (float)rate, 3000.0f, 0.7f);
    static const float part[5] = {1.0f, 2.32f, 3.86f, 5.4f, 8.12f}, amp[5] = {0.5f, 0.42f, 0.33f, 0.22f, 0.14f},
                       dec[5] = {3.2f, 4.5f, 6.5f, 9.0f, 14.0f};
    float f0 = b1u_rng_range(r, 620.0f, 880.0f), ph[5] = {0, 0, 0, 0, 0};
    for (size_t i = 0; i < n; i++) {
        float t = (float)i / rate;
        float nz = (float)b1u_rng_unit(r) * 2 - 1;
        float v = 0;
        if (kind == 2) {
            if ((i & 15) == 0) bq_set(&bp, 2, (float)rate, 1500.0f + 5000.0f * b1u_smoothstep(0.0f, 0.12f, t), 2.0f);
            v = bq_run(&bp, nz) * sinf(B1U_PI * fminf(t / 0.22f, 1.0f)) * 1.3f;
        } else {
            if (ring)
                for (int k = 0; k < 5; k++) {
                    ph[k] += TAU * f0 * part[k] / rate;
                    if (ph[k] > TAU) ph[k] -= TAU;
                    v += sinf(ph[k]) * amp[k] * expf(-t * dec[k] * (kind == 1 ? 1.6f : 1.0f));
                }
            v += bq_run(&hp, nz) * expf(-t * 70.0f) * 0.9f;
            if (kind == 1) {
                if ((i & 15) == 0) bq_set(&bp, 2, (float)rate, 2600.0f + 1800.0f * expf(-t * 20.0f), 1.2f);
                v += bq_run(&bp, nz) * expf(-t * 14.0f) * 0.9f;
            }
        }
        o[i] = v;
    }
    return n;
}

static size_t sfx_step(float *o, int rate, b1u_rng *r) {
    size_t n = (size_t)(rate * 0.12f);
    biquad lp;
    memset(&lp, 0, sizeof lp);
    bq_set(&lp, 0, (float)rate, 900.0f, 0.8f);
    for (size_t i = 0; i < n; i++) {
        float t = (float)i / rate;
        o[i] = bq_run(&lp, (float)b1u_rng_unit(r) * 2 - 1) * expf(-t * 35.0f) * 0.9f;
    }
    return n;
}

/* ------------------------------------------------------------------ reverb (Schroeder) */

static void reverb(float *L, float *R, size_t n, int rate, float wet) {
    static const int comb_ms[4] = {29, 37, 41, 43};
    static const int ap_ms[2] = {5, 2};
    float *in = malloc(sizeof(float) * n);
    for (size_t i = 0; i < n; i++) in[i] = (L[i] + R[i]) * 0.5f;
    float *out = calloc(n, sizeof(float));
    for (int c = 0; c < 4; c++) {
        int d = comb_ms[c] * rate / 1000;
        float *buf = calloc((size_t)d, sizeof(float));
        int k = 0;
        float lpz = 0;
        for (size_t i = 0; i < n; i++) {
            float y = buf[k];
            lpz = y * 0.7f + lpz * 0.3f;
            buf[k] = in[i] + lpz * 0.78f;
            k = (k + 1) % d;
            out[i] += y * 0.25f;
        }
        free(buf);
    }
    for (int a = 0; a < 2; a++) {
        int d = ap_ms[a] * rate / 1000;
        float *buf = calloc((size_t)d, sizeof(float));
        int k = 0;
        for (size_t i = 0; i < n; i++) {
            float b = buf[k];
            float y = -out[i] * 0.6f + b;
            buf[k] = out[i] + b * 0.6f;
            k = (k + 1) % d;
            out[i] = y;
        }
        free(buf);
    }
    int sp = rate / 1000 * 7;
    for (size_t i = 0; i < n; i++) {
        L[i] += out[i] * wet;
        R[i] += (i >= (size_t)sp ? out[i - (size_t)sp] : 0) * wet;
    }
    free(in);
    free(out);
}

/* ------------------------------------------------------------------ render */

int b1u_audio_render(const b1u_scene *s, float duration, int rate, b1u_audio *out) {
    if (duration <= 0) duration = s->duration > 0 ? s->duration : 6.0f;
    if (rate <= 0) rate = 44100;
    song_t g;
    song_build(s, duration, &g);
    size_t N = (size_t)(duration * rate) + 1;
    mixbuf m;
    m.n = N;
    m.rate = rate;
    m.L = calloc(N, sizeof(float));
    m.R = calloc(N, sizeof(float));
    float *tmp = malloc(sizeof(float) * (size_t)rate * 4);
    float *reverb_L = calloc(N, sizeof(float)), *reverb_R = calloc(N, sizeof(float));
    mixbuf rv = {reverb_L, reverb_R, N, rate};
    b1u_rng r;
    b1u_rng_seed(&r, s->seed ^ 0x50D0ULL);
    int fight = s->nfigures == 2 && s->fig_mode == 0; /* the fight choreography, not a lone character */
    int talk = s->fig_mode == B1U_SOLO_TALK && s->nfigures >= 1;
    float music_gain = fight ? 0.55f : talk ? 0.5f : 1.0f; /* under dialogue the music steps back */
    int total_steps = (int)(duration / g.step_len) + 1;
    for (int st = 0; st < total_steps; st++) {
        int bar = st / 16, step = st % 16;
        size_t at = (size_t)((float)st * g.step_len * rate);
        int sec = section_of(&g, bar);
        float en = section_energy(sec);
        /* swing on off-16ths for groove */
        if (step & 1) at += (size_t)(g.step_len * rate * 0.08f);
        if (inst_on(&g, bar, step, 0)) {
            size_t n = syn_kick(tmp, rate, 0.95f);
            mix_add(&m, at, tmp, n, 0.85f * music_gain, 0);
        }
        if (inst_on(&g, bar, step, 1)) {
            size_t n = syn_snare(tmp, rate, 0.8f, &r);
            mix_add(&m, at, tmp, n, 0.5f * music_gain, 0.05f);
            mix_add(&rv, at, tmp, n, 0.2f * music_gain, 0);
        }
        if (inst_on(&g, bar, step, 2)) {
            size_t n = syn_hat(tmp, rate, 0.5f + 0.2f * (step % 4 == 2), 45.0f, &r);
            mix_add(&m, at, tmp, n, 0.22f * music_gain * (0.6f + en * 0.4f), 0.3f);
        }
        if (inst_on(&g, bar, step, 3)) {
            size_t n = syn_hat(tmp, rate, 0.5f, 9.0f, &r);
            mix_add(&m, at, tmp, n, 0.15f * music_gain, -0.25f);
        }
        int chord = g.prog[bar % g.nprog];
        /* bass on 8ths following the chord root */
        if (sec != 0 && (step % 2 == 0) && (step % 4 == 0 || g.energy >= 2 || (b1u_rng_next(&r) & 1))) {
            int midi = degree_midi(&g, 36, chord);
            size_t n = syn_bass(tmp, rate, note_hz(midi), g.step_len * 1.8f, 0.8f);
            mix_add(&m, at, tmp, n, 0.42f * music_gain, 0);
        }
        /* pad: once per bar */
        if (step == 0 && sec != 1) {
            float hz[4];
            for (int k = 0; k < 4; k++) hz[k] = note_hz(degree_midi(&g, 60, chord + (k == 3 ? 7 : k * 2)));
            float dur = fminf(g.bar_len, 3.9f);
            size_t n = syn_pad(tmp, rate, hz, 4, dur, 0.5f);
            mix_add(&m, at, tmp, n, 0.22f * music_gain * en, 0);
            mix_add(&rv, at, tmp, n, 0.25f * music_gain * en, 0);
        }
        /* arpeggio / melody plucks */
        int a = g.arp[step];
        if (a >= 0 && sec >= 1) {
            int deg = chord + a * 2;
            if (sec >= 3 && (step % 4) == 3) deg = chord + g.melody[(bar * 4 + step / 4) % 64];
            int midi = degree_midi(&g, 72, deg);
            size_t n = syn_pluck(tmp, rate, note_hz(midi), g.step_len * 2.5f, 0.55f, 0.35f + 0.4f * en, &r);
            float pan = (step % 4 < 2) ? -0.35f : 0.35f;
            mix_add(&m, at, tmp, n, 0.3f * music_gain, pan);
            mix_add(&rv, at, tmp, n, 0.35f * music_gain, 0);
        }
    }
    /* fight foley keyed to the choreography */
    if (fight) {
        b1u_choreo ch;
        b1u_choreo_plan(&ch, s->seed, duration, s->music_energy / 3.0f, s->arena_center);
        for (int i = 0; i < ch.ncontact; i++) {
            const b1u_contact *c = &ch.contact[i];
            if (c->t < 0 || c->t >= duration) continue;
            int kind = c->kind == B1U_CONTACT_HIT ? 1 : (c->kind == B1U_CONTACT_MISS ? 2 : (c->kind == B1U_CONTACT_PARRY ? 3 : 0));
            float pan = c->attacker ? 0.25f : -0.25f;
            /* a cut with a blade (the hand attacks of an armed fighter): it swishes, bites, or
             * rings on a blade or a machine that stops it */
            const int aw = s->figs[c->attacker].weapon, dw = s->figs[1 - c->attacker].weapon;
            const int hand = c->action <= B1U_ACT_UPPER || c->action == B1U_ACT_ELBOW;
            if (hand && aw > B1U_WPN_NONE && aw != B1U_WPN_DAGGER && aw != B1U_WPN_STAFF) {
                int metal = s->figs[1 - c->attacker].outfit == B1U_OUTFIT_ROBOT;
                int steel = dw > B1U_WPN_NONE || metal;
                if (kind == 0 || kind == 3) {
                    if (steel) {
                        float t0 = c->t;
                        size_t n = sfx_blade(tmp, rate, 0, metal, &r);
                        mix_add(&m, (size_t)(t0 * rate), tmp, n, 0.55f, pan);
                        mix_add(&rv, (size_t)(t0 * rate), tmp, n, 0.3f, 0);
                        continue;
                    }
                } else {
                    float t0 = c->t - (kind == 2 ? 0.1f : 0.0f);
                    if (t0 < 0) t0 = 0;
                    size_t n = sfx_blade(tmp, rate, kind, metal, &r);
                    mix_add(&m, (size_t)(t0 * rate), tmp, n, kind == 1 ? 0.8f : 0.5f, pan);
                    mix_add(&rv, (size_t)(t0 * rate), tmp, n, 0.2f, 0);
                    continue;
                }
            }
            float lead = kind == 2 ? 0.16f : 0.0f;
            float t0 = c->t - lead;
            if (t0 < 0) t0 = 0;
            size_t n = sfx_impact(tmp, rate, kind, &r);
            mix_add(&m, (size_t)(t0 * rate), tmp, n, kind == 1 ? 0.9f : 0.6f, pan);
            mix_add(&rv, (size_t)(t0 * rate), tmp, n, 0.15f, 0);
        }
        for (int i = 0; i < ch.nev; i++) {
            const b1u_cevent *e = &ch.ev[i];
            if (e->who > 1 || e->t0 < 0 || e->t0 >= duration) continue;
            size_t n = sfx_step(tmp, rate, &r);
            mix_add(&m, (size_t)(e->t0 * rate), tmp, n, 0.3f, e->who ? 0.3f : -0.3f);
        }
    }
    /* a conversation: each turn's words in its speaker's voice, from where it stands, on the
     * schedule the mouths follow */
    if (talk) {
        b1u_talk_turn tt[256];
        int nt = b1u_talk_turns(s->seed, s->nfigures, duration, tt, 256);
        for (int i = 0; i < nt; i++) {
            char words[512];
            if (b1u_talk_phrase(s->seed, tt[i].turn, tt[i].dur, words, sizeof words) <= 0) continue;
            int w = tt[i].who;
            const b1u_figure_look *L = &s->figs[w < s->nfigures ? w : 0];
            const int robot = L->outfit == B1U_OUTFIT_ROBOT;
            float hz = robot ? (L->fem == 1 ? 230.0f : 118.0f) : L->fem == 2 ? 150.0f : 245.0f;
            float *vb = NULL;
            size_t vn = b1u_voice_render(words, hz, rate, s->seed + 31u * (uint64_t)tt[i].turn, &vb);
            if (!vb) continue;
            if (robot) {
                /* a machine's voice: ring-modulated against a low carrier, coarsely quantised */
                float fc = L->fem == 1 ? 92.0f : 61.0f;
                for (size_t k = 0; k < vn; k++) {
                    float v = vb[k] * (0.45f + 0.75f * sinf(6.2831853f * fc * (float)k / (float)rate));
                    vb[k] = roundf(v * 20.0f) / 20.0f;
                }
            }
            /* a turn already under way at t = 0 starts mid-phrase */
            size_t skip = tt[i].t0 < 0 ? (size_t)(-tt[i].t0 * rate) : 0;
            size_t at = tt[i].t0 > 0 ? (size_t)(tt[i].t0 * rate) : 0;
            if (skip < vn) {
                float pan = s->nfigures >= 2 ? (w ? 0.3f : -0.3f) : 0.0f;
                mix_add(&m, at, vb + skip, vn - skip, 0.62f, pan);
                mix_add(&rv, at, vb + skip, vn - skip, 0.12f, pan);
            }
            free(vb);
        }
    }
    /* optional voice line */
    if (s->voice) {
        const char *txt = s->voice_text[0] ? s->voice_text : "sora ni hikari ga nagareru";
        float *vb = NULL;
        size_t vn = b1u_voice_render(txt, fight ? 190.0f : 220.0f, rate, s->seed, &vb);
        if (vb) {
            size_t at = (size_t)(fminf(1.0f, duration * 0.1f) * rate);
            mix_add(&m, at, vb, vn, 0.7f, 0);
            mix_add(&rv, at, vb, vn, 0.25f, 0);
            free(vb);
        }
    }
    reverb(reverb_L, reverb_R, N, rate, 1.0f);
    for (size_t i = 0; i < N; i++) {
        m.L[i] += reverb_L[i] * 0.5f;
        m.R[i] += reverb_R[i] * 0.5f;
    }
    /* master: soft clip + normalise to -1 dBFS, short fades */
    float peak = 1e-6f;
    for (size_t i = 0; i < N; i++) {
        m.L[i] = tanhf(m.L[i] * 0.9f);
        m.R[i] = tanhf(m.R[i] * 0.9f);
        peak = fmaxf(peak, fmaxf(fabsf(m.L[i]), fabsf(m.R[i])));
    }
    float gain = 0.89f / peak;
    out->rate = rate;
    out->channels = 2;
    out->frames = N;
    out->pcm = malloc(sizeof(int16_t) * N * 2);
    size_t fade = (size_t)(rate * 0.01f);
    for (size_t i = 0; i < N; i++) {
        float f = 1.0f;
        if (i < fade) f = (float)i / (float)fade;
        if (N - i < fade) f = (float)(N - i) / (float)fade;
        out->pcm[2 * i] = (int16_t)lrintf(b1u_clampf(m.L[i] * gain * f, -1, 1) * 32767.0f);
        out->pcm[2 * i + 1] = (int16_t)lrintf(b1u_clampf(m.R[i] * gain * f, -1, 1) * 32767.0f);
    }
    free(m.L);
    free(m.R);
    free(reverb_L);
    free(reverb_R);
    free(tmp);
    return 0;
}

void b1u_audio_free(b1u_audio *a) {
    free(a->pcm);
    memset(a, 0, sizeof *a);
}
