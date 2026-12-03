/*
 * B1U abstract motion-design renderer (KAGENASHI JMV grammar).
 *
 * The subject is the graphic system itself: circles, bars, grids, stairs, rings,
 * checkerboards and lines that keep transforming (morph, split, fold, flip, slide,
 * stagger) on a music-driven timeline. No characters, no text unless supplied, no game UI.
 *
 * One atom program draws B1U_MOTION_SLOTS shape slots; the host-side director writes
 * each slot's parameters into the uniform bank every frame.
 */
#ifndef B1U_MOTION_H
#define B1U_MOTION_H

#include "b1u/scene.h"
#ifdef __cplusplus
extern "C" {
#endif

#define B1U_MOTION_SLOTS 40
#define B1U_MOTION_STRIDE 16
#define B1U_MOTION_BASE (B1U_U_P0 + 8)

/* per-slot parameter layout */
enum {
    MS_X = 0, MS_Y, MS_W, MS_H, MS_ROT, MS_ROUND, MS_R, MS_G, MS_B, MS_A, MS_STROKE, MS_PATTERN, MS_PSCALE,
    MS_DEPTH, MS_FLIP, MS_PHASE
};

/* global motion uniforms (in the p-bank before the slots) */
enum {
    MG_BGR = B1U_U_P0, MG_BGG, MG_BGB, MG_INKR, MG_INKG, MG_INKB, MG_LIGHTX, MG_LIGHTY
};

int  b1u_compile_motion(const b1u_scene *s, b1u_program *out, char *err, size_t errn);
void b1u_animate_motion(const b1u_scene *s, b1u_fabric *f, float t, int frame);

#ifdef __cplusplus
}
#endif

#endif
