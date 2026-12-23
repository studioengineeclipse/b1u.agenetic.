/*
 * B1U carry: the drawing part-way between two key drawings, as a picture. Not a blend: all of it
 * is the nearer key, carried whole to where it is at that moment by the motion between the two
 * (b1u/flow.h), as a cel is moved under the camera, so its lines keep their weight and its shapes
 * stay closed; only where that key cannot know what is there, since something in it was in front or
 * its frame ended, does the other key show, cut in where the cut is not seen.
 * src/svg/inbetween.c traces what comes out, so that the in-between is a drawing again.
 */
#ifndef B1U_CARRY_H
#define B1U_CARRY_H

#include "b1u/flow.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct b1u_carry b1u_carry;

/* two keys drawn at w x h (RGBA, over white where they are transparent; both even), about four times
 * the size at which one sees them, made ready. threads: 0 for one per processor. NULL when out of
 * memory or the size is not usable. The network must stay open and the pictures in place while the
 * pair is in use. */
b1u_carry *b1u_carry_start(const b1u_flow_net *m, const uint8_t *a, const uint8_t *b, int w, int h, int threads);

/* Tells the still ground from what moves over it, with the help of the other drawings of the shot; then only what moves is
 * carried, and the ground stays as it is. a, b: for each place of the keys (w / 2 x h / 2 of them), how many of those
 * `others` drawings look there as the key does, 0 for none to 255 for all. To be given before the first drawing is asked
 * for. 0, or -1 when out of memory. */
int b1u_carry_seen(b1u_carry *c, const uint8_t *a, const uint8_t *b, int others);

/* the drawing at time t (0: a, 1: b) into out (w x h RGBA, opaque). Before 0 the first key goes back a
 * little the way it will come, as a wind-up; after 1 the second goes on past its place. 0, or -1 when
 * out of memory. */
int b1u_carry_at(b1u_carry *c, float t, uint8_t *out);
void b1u_carry_end(b1u_carry *c);

#ifdef __cplusplus
}
#endif
#endif
