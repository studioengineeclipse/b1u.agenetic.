/*
 * B1U vector scenes: SVG layers animated into frames and video (src/svg/vscene.c).
 *
 * A .b1v scene is a list of SVG layers drawn in order over a background, each placed in
 * the frame and animated by keys (position, scale, rotation, opacity), an idle sway,
 * and a camera (pan, zoom, roll) that moves each layer by its depth (parallax). A layer
 * can be a sequence: a directory of SVGs, such as `b1u vectorize` makes from a video,
 * shown at the times in its frames.txt with optional cross-fades. Audio comes from the
 * engine's music for a prompt. The frames are drawn by the native SVG rasterizer, so
 * any output size is sharp, and the same scene renders the same bytes.
 *
 *   size 1280 720
 *   fps 24
 *   duration 8
 *   background #0b0d18
 *   audio "quiet night forest, soft piano"
 *   layer sky   night.svg   fit=slice depth=0.2
 *   layer girl  girl.svg    fit=meet x=0.62 y=0.56 scale=0.8 depth=1
 *   key girl 0 opacity=0 x=0.66
 *   key girl 1.5 opacity=1 x=0.62
 *   sway girl amp=0.004 rate=0.3 rot=0.5
 *   camera 0 zoom=1
 *   camera 8 zoom=1.12 x=0.03
 *   layer clip  traced/      fit=meet fade=0.15     (a frames.txt directory)
 *
 * Layer properties: fit=meet|slice|fill, x, y (centre, frame fractions; 0.5 0.5),
 * scale, rot (degrees), opacity, depth (camera parallax; 1 moves with the camera, 0
 * stays), flip=1, start, end (seconds shown), hold (seconds per SVG of a sequence
 * without times), fade (cross-fade seconds), loop=1. Keys animate x y scale rot
 * opacity with an eased curve between them. Times may be written 2 or 2s.
 */
#ifndef B1U_VSCENE_H
#define B1U_VSCENE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct b1u_vscene b1u_vscene;

/* base_dir resolves relative layer paths (NULL: the working directory) */
b1u_vscene *b1u_vscene_parse(const char *text, const char *base_dir, char *err, size_t errn);
b1u_vscene *b1u_vscene_load(const char *path, char *err, size_t errn);
void b1u_vscene_free(b1u_vscene *v);

typedef struct {
    int w, h, layers, svgs, shapes;
    float fps, duration;
    uint32_t background;
    char audio[256]; /* the music prompt, or "" */
    uint64_t seed;
} b1u_vscene_info;
void b1u_vscene_stats(const b1u_vscene *v, b1u_vscene_info *info);

/* one frame at time t, w x h RGB */
int b1u_vscene_render(const b1u_vscene *v, float t, uint8_t *rgb, int w, int h);

/* fmt: B1U_FMT_AVI (MJPEG, with the music when with_audio), _GIF, _PNGSEQ (path is a
 * prefix), _Y4M. w, h, fps, duration <= 0 take the scene's values. */
typedef void (*b1u_vscene_progress)(void *user, int frame, int nframes, double ms);
int b1u_vscene_export(const b1u_vscene *v, const char *path, int fmt, int w, int h, float fps, float duration, int with_audio,
                      b1u_vscene_progress cb, void *user, char *err, size_t errn);

#ifdef __cplusplus
}
#endif

#endif
