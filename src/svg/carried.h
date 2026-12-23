/*
 * In-betweens by carrying (src/svg/carried.c): both keys drawn large, the nearer carried to where it is
 * at each moment (b1u/carry.h), and the picture traced into a drawing again. Internal to the library.
 */
#ifndef B1U_CARRIED_H
#define B1U_CARRIED_H

#include "b1u/flow.h"
#include "b1u/svg.h"

#define carried_go b1u_carried_go

typedef struct {
    float u;          /* when: 0 is the first key, 1 the second */
    const char *note; /* a line on the drawing, kept in it */
    char *svg;        /* the drawing (SVG text, which the caller frees), and its length */
    size_t len;
} carried;

/* the n drawings f between two keys (SVG texts), as many at a time as there are threads (0: one per
 * processor), in the first key's units. inked: the keys are the ink tracer's drawings, and so are
 * these; else they are line art. size: how many pixels the longer side of a key is drawn at, about
 * (0: as many as is best). Returns 0, or -1 with err and no drawings. */
int carried_go(const b1u_flow_net *m, const char *a, size_t na, const char *b, size_t nb, int inked, int size, carried *f, int n, int threads,
               char *err, size_t errn);

#endif
