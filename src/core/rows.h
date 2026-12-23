/*
 * Work on planes of floats: shared out by rows among threads, and done a register of neighbouring
 * places at a time. Internal to the library. Every thread gets a run of rows and a desk of its own
 * to write on. What is written depends neither on how many threads there are nor on how wide the
 * registers are, as long as each place is worked out on its own, in the same order.
 */
#ifndef B1U_ROWS_H
#define B1U_ROWS_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

#ifdef ROWS_LANES
enum { LANES = ROWS_LANES }; /* the tests: a width that is not the machine's */
#elif defined(__AVX512F__)
enum { LANES = 16 }; /* places at a time */
#elif defined(__AVX__)
enum { LANES = 8 };
#else
enum { LANES = 4 };
#endif
typedef float vf __attribute__((vector_size(4 * LANES), aligned(4), may_alias)); /* a register of floats, at any address */
typedef int32_t vi __attribute__((vector_size(4 * LANES), aligned(4), may_alias));

enum { ROWS_MOST = 64 }; /* threads */

typedef void (*rows_fn)(void *ctx, int lo, int hi, float *desk);
typedef struct {
    rows_fn fn;
    void *ctx;
    int lo, hi;
    float *desk;
} rows_piece;

static void *rows_main(void *a) {
    rows_piece *p = a;
    p->fn(p->ctx, p->lo, p->hi, p->desk);
    return NULL;
}

/* fn over rows 0 to n; desks: one for each thread, or NULL */
static inline void rows_share(int threads, float *const *desks, rows_fn fn, void *ctx, int n) {
    rows_piece q[ROWS_MOST];
    pthread_t id[ROWS_MOST];
    int on[ROWS_MOST] = {0}, t = threads < n ? threads : n;
    if (t > ROWS_MOST) t = ROWS_MOST;
    for (int i = 0; i < t; i++) {
        q[i] = (rows_piece){fn, ctx, (int)((long)n * i / t), (int)((long)n * (i + 1) / t), desks ? desks[i] : NULL};
        on[i] = i > 0 && !pthread_create(&id[i], NULL, rows_main, &q[i]);
    }
    for (int i = 0; i < t; i++)
        if (!on[i]) rows_main(&q[i]);
    for (int i = 1; i < t; i++)
        if (on[i]) pthread_join(id[i], NULL);
}

/* of the ones in a map of noughts and ones, those that lie in a window of seven places by seven full of them */
static inline void rows_full(uint8_t *map, uint8_t *room, int w, int h) {
    for (int k = 0; k < 6; k++) { /* three times drawn in by a place, three times let out again */
        for (int y = 0; y < h; y++) {
            const uint8_t *a = map + (size_t)y * (size_t)w;
            uint8_t *to = room + (size_t)y * (size_t)w;
            to[0] = k < 3 ? a[0] & a[1] : a[0] | a[1], to[w - 1] = k < 3 ? a[w - 1] & a[w - 2] : a[w - 1] | a[w - 2];
            if (k < 3)
                for (int x = 1; x < w - 1; x++) to[x] = a[x - 1] & a[x] & a[x + 1];
            else
                for (int x = 1; x < w - 1; x++) to[x] = a[x - 1] | a[x] | a[x + 1];
        }
        for (int y = 0; y < h; y++) {
            const uint8_t *b = room + (size_t)y * (size_t)w, *a = y ? b - w : b, *c = y + 1 < h ? b + w : b;
            uint8_t *to = map + (size_t)y * (size_t)w;
            if (k < 3)
                for (int x = 0; x < w; x++) to[x] = a[x] & b[x] & c[x];
            else
                for (int x = 0; x < w; x++) to[x] = a[x] | b[x] | c[x];
        }
    }
}

#endif
