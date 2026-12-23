/*
 * Where two drawings of a shot look the same. Internal to the library.
 * Pictures are planes of bytes: all of the red, then all of the green, then all of the blue.
 */
#ifndef B1U_ALIKE_H
#define B1U_ALIKE_H

#include "../core/rows.h"

#include <string.h>

enum { ALIKE = 12 }; /* colours that differ by no more than this are the same: a painted ground is not traced quite alike twice */

/* the least and the most of row y of a plane, over all places at most r from each both ways; up is a row of room */
static inline void row_range(const uint8_t *p, int w, int h, int y, int r, uint8_t *lo, uint8_t *hi, uint8_t *up) {
    for (int k = 0; k < 2; k++) {
        uint8_t *to = k ? hi : lo;
        const uint8_t no = k ? 255 : 0; /* the most of p is 255 less the least of 255 - p */
        memset(up, 255, (size_t)w);
        for (int j = y < r ? 0 : y - r; j <= y + r && j < h; j++) {
            const uint8_t *q = p + (size_t)j * (size_t)w;
            for (int x = 0; x < w; x++) {
                uint8_t v = q[x] ^ no;
                up[x] = up[x] < v ? up[x] : v;
            }
        }
        for (int x = 0; x < w; x++) {
            if (x == r && w > 2 * r) { /* away from the sides, many at a time */
                for (; x < w - r; x++) to[x] = up[x];
                for (int i = 1; i <= r; i++)
                    for (x = r; x < w - r; x++) {
                        uint8_t v = up[x - i] < up[x + i] ? up[x - i] : up[x + i];
                        to[x] = to[x] < v ? to[x] : v;
                    }
                for (x = r; x < w - r; x++) to[x] ^= no;
            }
            uint8_t v = up[x];
            for (int i = x < r ? 0 : x - r; i <= x + r && i < w; i++) v = up[i] < v ? up[i] : v;
            to[x] = v ^ no;
        }
    }
}

/* ok: 1 where the pictures a and b look the same: a step of the drawing may lie `reach` places beside. But a window of
 * seven places by seven must look the same all over: lines that only cross do not count. With a reach of more than one place
 * a step may also differ by a quarter in how strong it is, as an edge does that is traced twice. Two places are less than
 * half the window: what comes over an edge from elsewhere is seen beside it. room: ALIKE_ROOM bytes of it */
#define ALIKE_ROOM(w, h) ((size_t)(w) * ((size_t)(h) + 5))
static inline void rows_alike(const uint8_t *a, const uint8_t *b, int w, int h, int reach, uint8_t *ok, uint8_t *room) {
    size_t n = (size_t)w * (size_t)h;
    uint8_t *r = room + n, *al = r, *ah = r + w, *bl = r + 2 * w, *bh = r + 3 * w;
    memset(ok, 1, n);
    for (int c = 0; c < 3; c++, a += n, b += n)
        for (int y = 0; y < h; y++) {
            const uint8_t *p = a + (size_t)y * (size_t)w, *q = b + (size_t)y * (size_t)w;
            uint8_t *to = ok + (size_t)y * (size_t)w;
            row_range(a, w, h, y, reach, al, ah, r + 4 * w), row_range(b, w, h, y, reach, bl, bh, r + 4 * w);
            for (int x = 0; x < w; x++) {
                int s = ALIKE + (reach > 1 ? (ah[x] - al[x]) >> 2 : 0), t = ALIKE + (reach > 1 ? (bh[x] - bl[x]) >> 2 : 0);
                to[x] &= (p[x] <= bh[x] + t) & (p[x] + t >= bl[x]) & (q[x] <= ah[x] + s) & (q[x] + s >= al[x]);
            }
        }
    rows_full(ok, room, w, h);
}

#endif
