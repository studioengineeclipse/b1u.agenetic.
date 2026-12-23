/*
 * The least cut of a grid: every place goes to one of two sides, the source's or the sink's, so that
 * what it costs is as little as can be. A place has a wish for one side, and two places side by side
 * a price for being parted. Found by sending as much as will go from the source to the sink through
 * the grid, on whole numbers, so the answer is exact; of all the answers that cost the least it is
 * the one with the fewest places on the source's side, however it is found. The way here is Boykov
 * and Kolmogorov's (2004): a tree grows from each side; where they meet, what fits goes down the
 * path between them; and branches that this cuts off look for a new hold in their tree, instead of
 * being grown anew.
 * Internal to the library: src/svg/carry.c chooses with it which key drawing shows where.
 */
#ifndef B1U_CUT_H
#define B1U_CUT_H

#include <stdint.h>

typedef struct {
    int cap[4]; /* the price of being on the source's side while the place to the right, below, to the left, above is on the sink's */
    int e;      /* above 0: the price of being on the sink's side; below 0: minus that of being on the source's */
    int level;  /* how far it is from the foot of its tree */
    int seen;   /* when that was last looked up */
    uint8_t side;  /* its tree: 1 the source's, 2 the sink's, 0 none */
    uint8_t up;    /* the way to what it holds to (0..3 as in cap), or CUT_FOOT, CUT_LOOSE */
    uint8_t waits; /* 1: in the queue of those that may grow */
    uint8_t link;  /* the ways that have a price at all, there or back (bit 0..3); 0 on entry */
} spot;

enum { CUT_FOOT = 4, CUT_LOOSE = 5 }; /* holds to its side itself; has lost its hold */

/* the places waiting in a ring of n */
typedef struct {
    int *at, n, head, count;
} cut_ring;

static inline void cut_put(cut_ring *r, int p) {
    int i = r->head + r->count++;
    r->at[i < r->n ? i : i - r->n] = p;
}

static inline int cut_take(cut_ring *r) {
    int p = r->at[r->head];
    r->head = r->head + 1 < r->n ? r->head + 1 : 0, r->count--;
    return p;
}

/* how far y is from the foot of its tree, or 0 when it hangs on something loose; now: marks what was looked up in this turn */
static inline int cut_far(spot *g, const int *off, int y, int now) {
    int far = 0, z = y;
    while (g[z].seen != now) {
        if (g[z].up == CUT_LOOSE) return 0;
        far++;
        if (g[z].up == CUT_FOOT) {
            g[z].seen = now, g[z].level = 1;
            far--;
            break;
        }
        z += off[g[z].up];
    }
    far += g[z].level;
    for (int k = far, q = y; g[q].seen != now; q += off[g[q].up]) g[q].seen = now, g[q].level = k--;
    return far;
}

/* the n places list[] of a grid w wide, which must have no price towards places not in the list. On
 * return those on the source's side have a level of 0, the others -1. queue and loose: room for n
 * each; cap and e are used up. */
static void cut(spot *g, int w, const int *list, int n, int *queue, int *loose) {
    const int off[4] = {1, w, -1, -w};
    cut_ring grow = {queue, n, 0, 0}, lost = {loose, n, 0, 0};
    int now = 0;
    for (int i = 0; i < n; i++) {
        spot *a = g + list[i];
        a->level = 1, a->seen = 0, a->waits = a->e != 0, a->up = CUT_FOOT, a->side = a->e > 0 ? 1 : a->e < 0 ? 2 : 0;
        if (a->e) cut_put(&grow, list[i]);
        for (int d = 0; d < 4; d++)
            if (a->cap[d] > 0) a->link |= (uint8_t)(1 << d), g[list[i] + off[d]].link |= (uint8_t)(1 << (d ^ 2));
    }
    while (grow.count) {
        int p = grow.at[grow.head], met = -1;
        spot *a = g + p;
        for (int d = 0; a->side && d < 4; d++) {
            if (!(a->link >> d & 1)) continue;
            spot *b = a + off[d];
            if (!(a->side == 1 ? a->cap[d] : b->cap[d ^ 2])) continue;
            if (b->side && b->side != a->side) {
                met = d;
                break;
            }
            if (!b->side) {
                b->side = a->side;
                if (!b->waits) b->waits = 1, cut_put(&grow, p + off[d]);
            } else if (b->seen > a->seen || b->level <= a->level)
                continue;
            b->up = (uint8_t)(d ^ 2), b->level = a->level + 1, b->seen = a->seen; /* new in the tree, or nearer to its foot this way */
        }
        if (met < 0) {
            a->waits = 0, cut_take(&grow);
            continue;
        }
        /* the trees meet: as much as fits goes from the foot of s to that of t, over the step d between them */
        int s = a->side == 1 ? p : p + off[met], t = a->side == 1 ? p + off[met] : p, d = a->side == 1 ? met : met ^ 2, f = g[s].cap[d], q, k = 0;
        for (q = s; g[q].up != CUT_FOOT; q += off[g[q].up]) {
            int r = g[q + off[g[q].up]].cap[g[q].up ^ 2];
            if (r < f) f = r;
        }
        if (g[q].e < f) f = g[q].e;
        for (q = t; g[q].up != CUT_FOOT; q += off[g[q].up])
            if (g[q].cap[g[q].up] < f) f = g[q].cap[g[q].up];
        if (-g[q].e < f) f = -g[q].e;
        g[s].cap[d] -= f, g[t].cap[d ^ 2] += f;
        for (int side = 0; side < 2; side++) {
            int from = k;
            for (q = side ? t : s; g[q].up != CUT_FOOT;) {
                int u = g[q].up, b = q + off[u];
                int *down = side ? &g[q].cap[u] : &g[b].cap[u ^ 2], *back = side ? &g[b].cap[u ^ 2] : &g[q].cap[u];
                *back += f, *down -= f;
                if (!*down) g[q].up = CUT_LOOSE, loose[k++] = q;
                q = b;
            }
            g[q].e += side ? f : -f;
            if (!g[q].e) g[q].up = CUT_LOOSE, loose[k++] = q;
            for (int i = from, j = k - 1; i < j; i++, j--) q = loose[i], loose[i] = loose[j], loose[j] = q; /* those near the foot first */
        }
        lost.head = 0, lost.count = k, now++;
        /* what is loose takes the nearest hold there is in its own tree, or leaves it, and what hung on it is loose then */
        while (lost.count) {
            int x = cut_take(&lost), best = -1, least = 0;
            spot *o = g + x;
            for (k = 0; k < 4; k++) {
                if (!(o->link >> k & 1)) continue;
                const spot *y = o + off[k];
                if (y->side != o->side || !(o->side == 1 ? y->cap[k ^ 2] : o->cap[k])) continue;
                int far = cut_far(g, off, x + off[k], now);
                if (far && (best < 0 || far < least)) best = k, least = far;
            }
            if (best >= 0) {
                o->up = (uint8_t)best, o->level = least + 1, o->seen = now;
                continue;
            }
            for (k = 0; k < 4; k++) {
                if (!(o->link >> k & 1)) continue;
                spot *y = o + off[k];
                if (y->side != o->side) continue;
                if (!y->waits && (o->side == 1 ? y->cap[k ^ 2] : o->cap[k])) y->waits = 1, cut_put(&grow, x + off[k]);
                if (y->up == (k ^ 2)) y->up = CUT_LOOSE, cut_put(&lost, x + off[k]);
            }
            o->side = 0;
        }
    }
    for (int i = 0; i < n; i++) g[list[i]].level = g[list[i]].side == 1 ? 0 : -1;
}

#endif
