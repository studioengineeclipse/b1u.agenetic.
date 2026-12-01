/*
 * ORB DRIFT headless test: a game whose world is rendered by the B1U Atom Fabric.
 *
 * Plays with the built-in autopilot, records an AVI, and verifies deterministic replay:
 * two independent runs with the same seed must produce bit-identical frames.
 */
#include <stdlib.h>
#include <string.h>

#include "b1u/b1u.h"
#include "b1u/game.h"

static int play(uint64_t seed, int frames, int w, int h, const char *avi_path, uint8_t final_digest[32], b1u_game_status *st_out) {
    char err[256];
    b1u_game *g = b1u_game_new(seed, w, h, 0, err, sizeof err);
    if (!g) { fprintf(stderr, "game: %s\n", err); return -1; }
    b1u_game_autopilot(g, 1);
    uint8_t *rgb = malloc((size_t)w * h * 3);
    b1u_sha256 chain;
    b1u_sha256_init(&chain);
    b1u_avi *avi = avi_path ? b1u_avi_open(avi_path, w, h, 30, 0, 0) : NULL;
    double t0 = b1u_now_ms();
    for (int f = 0; f < frames; f++) {
        b1u_game_step(g, 1.0f / 30.0f);
        if (b1u_game_render(g, rgb, err, sizeof err)) { fprintf(stderr, "render: %s\n", err); return -1; }
        b1u_sha256_update(&chain, rgb, (size_t)w * h * 3);
        if (avi) {
            b1u_buf j;
            b1u_buf_init(&j);
            b1u_jpeg_encode(rgb, w, h, 85, &j);
            b1u_avi_video(avi, j.data, j.len);
            b1u_buf_free(&j);
        }
    }
    double ms = (b1u_now_ms() - t0) / frames;
    if (avi) b1u_avi_close(avi);
    b1u_sha256_final(&chain, final_digest);
    b1u_game_status_get(g, st_out);
    fprintf(stderr, "  %d frames at %dx%d: %.1f ms/frame (%.1f fps) | distance %.0f, score %d, gems %d, crashes %d\n",
            frames, w, h, ms, 1000.0 / ms, st_out->z, st_out->score, st_out->gems, st_out->deaths);
    free(rgb);
    b1u_game_free(g);
    return 0;
}

int main(int argc, char **argv) {
    uint64_t seed = argc > 1 ? strtoull(argv[1], NULL, 0) : 42;
    int frames = argc > 2 ? atoi(argv[2]) : 240;
    const char *avi = argc > 3 ? argv[3] : NULL;
    int w = 480, h = 270;
    uint8_t d1[32], d2[32];
    b1u_game_status s1, s2;
    fprintf(stderr, "ORB DRIFT (seed %llu) — run 1%s\n", (unsigned long long)seed, avi ? " (recording)" : "");
    if (play(seed, frames, w, h, avi, d1, &s1)) return 1;
    fprintf(stderr, "ORB DRIFT (seed %llu) — run 2 (replay check)\n", (unsigned long long)seed);
    if (play(seed, frames, w, h, NULL, d2, &s2)) return 1;
    char h1[65], h2[65];
    b1u_hex(d1, 32, h1);
    b1u_hex(d2, 32, h2);
    int same = !memcmp(d1, d2, 32) && s1.score == s2.score;
    printf("frame-chain sha256 run1 %s\nframe-chain sha256 run2 %s\ndeterministic replay: %s\n", h1, h2, same ? "PASS" : "FAIL");
    return same ? 0 : 1;
}
