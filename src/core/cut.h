/*
 * The least cut of a grid: every place goes to one of two sides, the source's or the sink's, so that
 * what it costs is as little as can be. A place has a wish for one side, and two places side by side
 * a price for being parted. Found by sending as much as will go from the source to the sink through
 * the grid (Dinic's way, on whole numbers), so the answer is exact; of all the answers that cost the
 * least it is the one with the fewest places on the source's side, however it is found.
 * Internal to the library: src/svg/carry.c chooses with it which key drawing shows where.
 */
#ifndef B1U_CUT_H
#define B1U_CUT_H

#include <stdint.h>

typedef struct {
    int cap[4]; /* the price of being on the source's side while the place to the right, below, to the left, above is on the sink's */
    int e;      /* above 0: the price of being on the sink's side; below 0: minus that of being on the source's */
    int level, it;
} spot;

/* the n places list[] of a grid w wide, which must have no price towards places not in the list. On
 * return those on the source's side have a level of 0 or more. queue and path: room for n each;
 * cap and e are used up. */
static void cut(spot *g, int w, const int *list, int n, int *queue, uint8_t *path) {
    const int off[4] = {1, w, -1, -w};
    for (;;) {
        int head = 0, tail = 0, reach = 0, from;
        for (int i = 0; i < n; i++) {
            spot *a = g + list[i];
            a->level = a->e > 0 ? 0 : -1, a->it = 0;
            if (a->e > 0) queue[tail++] = list[i];
        }
        from = tail;
        while (head < tail) {
            int p = queue[head++];
            const spot *a = g + p;
            if (a->e < 0) reach = 1;
            for (int d = 0; d < 4; d++)
                if (a->cap[d] > 0 && g[p + off[d]].level < 0) g[p + off[d]].level = a->level + 1, queue[tail++] = p + off[d];
        }
        if (!reach) return;
        for (int i = 0; i < from; i++) {
            int s = queue[i], p = s, k = 0;
            while (g[s].e > 0) {
                spot *a = g + p;
                if (a->e < 0) { /* as much as fits goes down the path, which then starts again where it is full */
                    int f = g[s].e < -a->e ? g[s].e : -a->e, q = p, full = k, at = p;
                    for (int j = k; j-- > 0;) {
                        q -= off[path[j]];
                        if (g[q].cap[path[j]] < f) f = g[q].cap[path[j]];
                    }
                    q = p;
                    for (int j = k; j-- > 0;) {
                        int d = path[j];
                        g[q].cap[d ^ 2] += f, q -= off[d], g[q].cap[d] -= f;
                        if (!g[q].cap[d]) full = j, at = q;
                    }
                    a->e += f, g[s].e -= f, k = full, p = at;
                    continue;
                }
                int d = a->it;
                while (d < 4 && !(a->cap[d] > 0 && g[p + off[d]].level == a->level + 1)) d++;
                a->it = d;
                if (d < 4) {
                    path[k++] = (uint8_t)d, p += off[d];
                    continue;
                }
                if (!k) break;
                a->level = -1, p -= off[path[--k]], g[p].it++;
            }
        }
    }
}

#endif
