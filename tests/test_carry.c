/*
 * The rule that lines keep their shape (settle and spread in src/svg/carry.c), tried on motions made
 * up for it: from outside it cannot be had alone, since what the network says is never this plain.
 * The carrying step is built in here under other names, and for registers of another width than the
 * library's: what it makes of two keys must be the same (carry_wide).
 */
#ifdef __AVX__
#define ROWS_LANES 4
#else
#define ROWS_LANES 16
#endif
#define b1u_carry_start in_carry_start
#define b1u_carry_at in_carry_at
#define b1u_carry_seen in_carry_seen
#define b1u_carry_end in_carry_end
#include "../src/svg/carry.c"

#include "test_carry.h"

enum { W = 480, H = 320 };

static float apart(float x, float y, const float *s) { /* how far (x, y) is from the line s0,s1 -> s2,s3 */
    float dx = s[2] - s[0], dy = s[3] - s[1], t = clamp(((x - s[0]) * dx + (y - s[1]) * dy) / (dx * dx + dy * dy), 0, 1), a = s[0] + t * dx - x, b = s[1] + t * dy - y;
    return sqrtf(a * a + b * b);
}

/* flat colour, a long line of ink across it, and above its middle a spark: a triangle of three more */
static const float LINES_[4][4] = {{-20, 226, 500, 122}, {190, 60, 300, 40}, {300, 40, 236, 118}, {236, 118, 190, 60}};

/* The line goes 16 pixels up and the spark 14 to the side, and the motion says so, but for the stretch of the line below
 * the spark: that is said to stay behind by a share dent of the way. What comes of it: how much of the dent is left, and
 * how far the rest of the line and the spark are from where they belong, at the most and in places (2 pixels each). */
int carry_dent(const b1u_flow_net *m, float dent, float *left, float *line, float *spark) {
    uint8_t *px = malloc(4 * W * H);
    if (!px) return -1;
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            float d = 1e9f;
            for (int i = 0; i < 4; i++) {
                float e = apart((float)x + 0.5f, (float)y + 0.5f, LINES_[i]);
                d = e < d ? e : d;
            }
            float ink = clamp(3.5f - d, 0, 1);
            uint8_t *p = px + 4 * (y * W + x);
            p[0] = (uint8_t)(236 - 200 * ink), p[1] = (uint8_t)(188 - 160 * ink), p[2] = (uint8_t)(70 - 50 * ink), p[3] = 255;
        }
    b1u_carry *c = b1u_carry_start(m, px, px, W, H, 1);
    if (!c) return free(px), -1;
    view *v = &c->v[0];
    int w = c->w, h = c->h, n = w * h;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int p = y * w + x;
            float X = 2 * (float)x + 1, Y = 2 * (float)y + 1, u = (X - 240) / 30, back = dent * 8 / (1 + u * u * u * u);
            int its = apart(X, Y + 16, LINES_[0]) > 40 || Y < 120; /* the spark's motion, in its part of the picture */
            v->flow[p] = its ? -7.0f : 0, v->flow[n + p] = its ? 0 : 8 - back;
            v->flow[2 * n + p] = its ? -7.0f : 0, v->flow[3 * n + p] = its ? 0 : 8;
        }
    make(c, v, 0, 0.3f);
    *left = *line = *spark = 0;
    for (int y = 0; y < h; y++)
        for (int x = 4; x < w - 4; x++) {
            int p = y * w + x;
            float X = 2 * (float)x + 1, Y = 2 * (float)y + 1, a = v->flow[p], b = v->flow[n + p], u = (X - 240) / 30, off;
            if (apart(X, Y + 16, LINES_[0]) < 3) {
                off = sqrtf(a * a + (b - 8) * (b - 8));
                float *to = u > -2 && u < 2 ? left : line;
                *to = off > *to ? off : *to;
            }
            for (int i = 1; i < 4; i++)
                if (apart(X - 14, Y, LINES_[i]) < 3) off = sqrtf((a + 7) * (a + 7) + b * b), *spark = off > *spark ? off : *spark;
        }
    b1u_carry_end(c), free(px);
    return 0;
}

/* a key carried, as by b1u_carry_at; seen, unless it is NULL: what of the two keys other drawings show too, and others: how many there are */
int carry_wide(const b1u_flow_net *m, const uint8_t *a, const uint8_t *b, int w, int h, uint8_t *const seen[2], int others, float t, uint8_t *out) {
    b1u_carry *c = b1u_carry_start(m, a, b, w, h, 2);
    int bad = !c || (seen && b1u_carry_seen(c, seen[0], seen[1], others)) || b1u_carry_at(c, t, out);
    b1u_carry_end(c);
    return bad ? -1 : 0;
}

/* How bent a long line is taken to be, sharply and widely, when the motion turns all of the picture by a few degrees and
 * sinks a stretch of the line, 60 pixels long or so, by deep pixels. */
int carry_notch(const b1u_flow_net *m, float deep, double *sharp, double *wide) {
    uint8_t *px = malloc(4 * W * H);
    if (!px) return -1;
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            float ink = clamp(3.5f - apart((float)x + 0.5f, (float)y + 0.5f, LINES_[0]), 0, 1);
            uint8_t *p = px + 4 * (y * W + x);
            p[0] = (uint8_t)(236 - 200 * ink), p[1] = (uint8_t)(188 - 160 * ink), p[2] = (uint8_t)(70 - 50 * ink), p[3] = 255;
        }
    b1u_carry *c = b1u_carry_start(m, px, px, W, H, 1);
    if (!c) return free(px), -1;
    view *v = &c->v[0];
    int w = c->w, h = c->h, n = w * h;
    const float si = 0.0697565f, co = 0.9975641f; /* four degrees */
    memset(v->far, 0, (size_t)n), v->near = 0, v->nfar = 0;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int p = y * w + x;
            float X = (float)(x - w / 2), Y = (float)(y - h / 2), u = X / 15, up = deep / 2 / (1 + u * u * u * u);
            v->flow[p] = co * X - si * Y - X, v->flow[n + p] = si * X + co * Y - Y - up;
        }
    job S = {.c = c, .v = v};
    share(c, lay_rows, &S, h), share(c, sure_rows, &S, h), share(c, real_rows, &S, h), share(c, runs_rows, &S, h), share(c, bent_rows, &S, h);
    *sharp = *wide = 0;
    for (int p = 0; p < n; p++) {
        int x = p % w;
        if (x < 30 || x >= w - 30 || c->tmp[3][p] < 0.9f) continue; /* on the line, away from the picture's edges */
        *sharp = c->tmp[0][p] > *sharp ? c->tmp[0][p] : *sharp, *wide = c->tmp[4][p] > *wide ? c->tmp[4][p] : *wide;
    }
    b1u_carry_end(c), free(px);
    return 0;
}
