/*
 * B1U flow: where everything in one picture goes on its way to another, found by a trained network.
 * Given two pictures and a time between them, it says for every pixel of the picture part-way
 * (which it does not need to draw) where in the first and where in the second the same thing is,
 * and how far to trust each: things that turn, bend and pass in front of one another. The
 * in-betweener of traced drawings carries its keys with it (b1u/svg.h).
 *
 * The network and its weights are not B1U's work: they are RIFE 4.25 (Practical-RIFE,
 * https://github.com/hzwer/Practical-RIFE, Copyright (c) 2021 hzwer, MIT; the notice is in
 * src/nn/LICENSE.rife), trained by its authors on video. The code that runs it is B1U's: plain C,
 * the same bits on any number of threads and for any vector width.
 */
#ifndef B1U_FLOW_H
#define B1U_FLOW_H

#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct b1u_flow_net b1u_flow_net;
typedef struct b1u_flow_pair b1u_flow_pair;

/* the network built into the library (path NULL), or one of the same make from a .b1w pack.
 * NULL with err when it cannot be read or is not such a network. */
b1u_flow_net *b1u_flow_open(const char *path, char *err, size_t errn);
void b1u_flow_close(b1u_flow_net *m);

/* a line on the network from its pack into out: "name", "source", "license", "author", "sha256" (of
 * the file the weights came from), or "" where the pack has none. Returns out. */
const char *b1u_flow_about(const b1u_flow_net *m, const char *key, char *out, size_t n);

/* two pictures of the same size (RGBA; over white where they are transparent), made ready.
 * threads: 0 for one per processor. NULL when out of memory or the size is not usable. The
 * network must stay open while the pair is in use; the pictures need not stay. */
b1u_flow_pair *b1u_flow_start(const b1u_flow_net *m, const uint8_t *a, const uint8_t *b, int w, int h, int threads);

/* The network works in steps: block (0 to 4, ever finer ones) sees the pictures, carried by the
 * motion found so far, shrunk by scale (1, 2, 4 ... 32), and corrects the motion. The first step, and
 * only the first, is block 0. Coarse steps find large moves, fine ones put lines on lines; the makers'
 * own order is 0:16 1:8 2:4 3:2 4:1 for pictures of about 1280 x 720. */
typedef struct {
    int block, scale;
} b1u_flow_step;

/* the motion at time t (0: a, 1: b), found in n steps. flow: four planes of w x h floats, in pixels:
 * what is at (x, y) at time t is in a at (x + flow[0], y + flow[1]) and in b at (x + flow[2],
 * y + flow[3]). share (w x h, may be NULL): how much the network would take from a there, the rest
 * from b; near 0 or 1 where only one of them shows what is there. Returns 0, or -1 when out of
 * memory or the steps are not such as above. */
int b1u_flow_at(b1u_flow_pair *p, float t, const b1u_flow_step *steps, int n, float *flow, float *share);
void b1u_flow_end(b1u_flow_pair *p);

#ifdef __cplusplus
}
#endif
#endif
