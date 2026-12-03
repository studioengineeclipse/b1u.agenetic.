/*
 * B1U game integration: ORB DRIFT, a lane-runner whose entire world is rendered by the
 * Atom Fabric from a B1U scene, while game logic queries the SAME seeded hash functions
 * the atom program uses — so collisions match the pixels exactly and every run replays
 * bit-identically from (seed, input log).
 */
#ifndef B1U_GAME_H
#define B1U_GAME_H

#include "b1u/core.h"
#ifdef __cplusplus
extern "C" {
#endif

enum { B1U_KEY_LEFT = 1, B1U_KEY_RIGHT = 2, B1U_KEY_JUMP = 3, B1U_KEY_RESTART = 4 };

typedef struct b1u_game b1u_game;

typedef struct {
    float t, x, y, z, speed;
    int score, gems, alive, deaths, frame;
} b1u_game_status;

b1u_game *b1u_game_new(uint64_t seed, int w, int h, int threads, char *err, size_t errn);
void b1u_game_free(b1u_game *g);
void b1u_game_key(b1u_game *g, int key, int down);
void b1u_game_autopilot(b1u_game *g, int on);
void b1u_game_step(b1u_game *g, float dt);
int  b1u_game_render(b1u_game *g, uint8_t *rgb, char *err, size_t errn);
void b1u_game_status_get(const b1u_game *g, b1u_game_status *st);
int  b1u_game_width(const b1u_game *g);
int  b1u_game_height(const b1u_game *g);

#ifdef __cplusplus
}
#endif

#endif
