/*
 * In-betweens by carrying (src/svg/carried.c): both keys drawn large, the nearer carried to where it is
 * at each moment (b1u/carry.h), and the picture traced into a drawing again. Internal to the library.
 */
#ifndef B1U_CARRIED_H
#define B1U_CARRIED_H

#include "b1u/flow.h"
#include "b1u/svg.h"

#define carried_go b1u_carried_go
#define carried_size b1u_carried_size
#define carried_small b1u_carried_small
#define carried_trace b1u_carried_trace
#define carried_shot_open b1u_carried_shot_open
#define carried_shot_close b1u_carried_shot_close

/* how many pixels to a unit a drawing is drawn at, so that its longer side has `size` pixels, about (0: as many as is best),
 * and how large that is; 0 when the drawing has no size. inked: the keys are the ink tracer's drawings; else they are line art. */
double carried_size(const b1u_svg *s, int inked, int size, int *W, int *H);
/* a drawing (SVG text) as a picture of w x h on white: all of its red, then the green, then the blue. NULL: it cannot be read */
uint8_t *carried_small(const char *svg, size_t len, int w, int h);
/* the other way round: the drawing of a picture (RGBA) at z pixels to a unit, with a note in it. The caller frees it. */
char *carried_trace(const uint8_t *px, int W, int H, double z, int inked, const char *note, int threads, size_t *len);

typedef struct {
    float u;          /* when: 0 is the first key, 1 the second */
    const char *note; /* a line on the drawing, kept in it */
    char *svg;        /* the drawing (SVG text, which the caller frees), and its length */
    size_t len;
} carried;

/* a shot's n keys (SVG texts) drawn small, those near the two in hand, to tell the still ground from what moves over it */
typedef struct {
    const char *const *text;
    const size_t *len;
    int n, w, h;
    uint8_t **px; /* red, green and blue of each, one plane after the other; NULL while it is not drawn */
} carried_shot;

/* 0 when there are fewer than three keys, or no memory: then in-betweens are made without. inked, size: as below. */
int carried_shot_open(carried_shot *s, const char *const *text, const size_t *len, int n, int inked, int size);
void carried_shot_close(carried_shot *s);

/* the n drawings f between two keys (SVG texts), as many at a time as there are threads (0: one per
 * processor), in the first key's units. inked: the keys are the ink tracer's drawings, and so are
 * these; else they are line art. size: how many pixels the longer side of a key is drawn at, about
 * (0: as many as is best). s: the shot, of which these are the keys k and k + 1, or NULL. Returns 0,
 * or -1 with err and no drawings. */
int carried_go(const b1u_flow_net *m, const char *a, size_t na, const char *b, size_t nb, int inked, int size, carried_shot *s, int k, carried *f, int n,
               int threads, char *err, size_t errn);

#endif
