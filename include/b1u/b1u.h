/*
 * B1U — deterministic generative media engine on the B1U Atom Fabric.
 *
 * Public umbrella header + high-level engine API.
 *
 *   b1u_engine *e = b1u_engine_new(1280, 720, 0);
 *   b1u_engine_set_prompt(e, "red glass spheres floating over a misty lake at sunset", 7, err, sizeof err);
 *   b1u_engine_render(e, t, frame, rgb, err, sizeof err);   // any t: random access
 */
#ifndef B1U_H
#define B1U_H

#include "b1u/core.h"
#include "b1u/fabric.h"
#include "b1u/codec.h"
#include "b1u/scene.h"
#include "b1u/choreo.h"
#include "b1u/motion.h"
#include "b1u/audio.h"
#include "b1u/quantum.h"
#include "b1u/tensor.h"
#include "b1u/synth.h"
#include "b1u/svg.h"
#include "b1u/enlarge.h"
#include "b1u/vscene.h"
#ifdef __cplusplus
extern "C" {
#endif

typedef struct b1u_engine b1u_engine;

b1u_engine *b1u_engine_new(int w, int h, int threads);
void b1u_engine_free(b1u_engine *e);
int  b1u_engine_resize(b1u_engine *e, int w, int h);

/* content sources (each compiles to an atom program) */
int b1u_engine_set_prompt(b1u_engine *e, const char *prompt, uint64_t seed, char *err, size_t errn);
int b1u_engine_set_scene(b1u_engine *e, const b1u_scene *s, char *err, size_t errn);
int b1u_engine_set_program(b1u_engine *e, const b1u_program *p, char *err, size_t errn);

/* render one frame (RGB8, w*h*3) at time t */
int b1u_engine_render(b1u_engine *e, float t, int frame, uint8_t *rgb, char *err, size_t errn);

/* a video's timeline, as every exporter and binding computes it: round(duration x fps)
 * frames, at least 1; frame i is rendered at time i / fps, as frame number i. fps <= 0
 * means 30. Single-precision arithmetic, so a binding in a language without floats (Dart,
 * JavaScript) calls these rather than re-deriving the rounding. */
int b1u_video_frames(float duration, float fps);
float b1u_video_time(int frame, float fps);

/* the frame number of time t on the scene's own timeline (t x the scene's fps; 30 without a
 * scene). A still at time t renders this frame wherever it is asked for (CLI, HTTP, tensor
 * snapshot, trace, SDK), so the same request gives the same pixels on every path. */
int b1u_engine_frame_at(const b1u_engine *e, float t);

/* render and capture the frame at t as exact tensors: every fabric plane as f32 [H,W]
 * ("plane.NN"), the display frame as u8 [H,W,3] ("frame.rgb"), the atom program's .b1x
 * bytes ("program.b1x"), the uniforms ("uniforms") and the scene's resolved parameters
 * ("param.<name>"), with provenance metadata. out must be initialised. */
int b1u_engine_snapshot(b1u_engine *e, float t, int frame, b1u_tpack *out, char *err, size_t errn);

/* post stage: called on every rendered RGB8 frame before it is returned (in place), with
 * the subject mask the program left in plane B1U_PL_SUBJECT (0 scenery .. 1 character).
 * B1U SYNTH installs itself here (b1u_synth_post) to generate the final pixels from a
 * learned corpus, guided by the frame the atom program rendered. */
typedef int (*b1u_post_fn)(void *user, uint8_t *rgb, const float *subject, int w, int h, float t, int frame, char *err,
                           size_t errn);
void b1u_engine_set_post(b1u_engine *e, b1u_post_fn fn, void *user);
/* the same, and the engine owns user: free_user(user) runs when the engine is freed or the
 * post stage is replaced */
void b1u_engine_set_post_owned(b1u_engine *e, b1u_post_fn fn, void *user, void (*free_user)(void *));

/* game / host input channels (uniforms in0..in3) */
void b1u_engine_set_input(b1u_engine *e, int ch, float v);

const b1u_scene *b1u_engine_scene(const b1u_engine *e);
const b1u_program *b1u_engine_program(const b1u_engine *e);
b1u_fabric *b1u_engine_fabric(b1u_engine *e);
int b1u_engine_width(const b1u_engine *e);
int b1u_engine_height(const b1u_engine *e);

/* export helpers */
enum { B1U_FMT_AVI = 0, B1U_FMT_GIF, B1U_FMT_PNGSEQ, B1U_FMT_Y4M };
typedef void (*b1u_progress_fn)(void *user, int frame, int nframes, double ms);
int b1u_export_video(b1u_engine *e, const char *path, int fmt, float duration, float fps, int with_audio,
                     b1u_progress_fn cb, void *user, char *err, size_t errn);
int b1u_export_png(b1u_engine *e, const char *path, float t, char *err, size_t errn);
/* frames [from, to) of a duration x fps timeline as prefix_NNNNN.png (frame numbers and times
 * as in a full run), for splitting a render across processes or machines. to < 0: to the end */
int b1u_export_frames(b1u_engine *e, const char *prefix, float duration, float fps, int from, int to, b1u_progress_fn cb,
                      void *user, char *err, size_t errn);
int b1u_export_audio(b1u_engine *e, const char *path, float duration, char *err, size_t errn);

/* bilinear RGB8 resample (used for dynamic-resolution live streaming) */
void b1u_resize_rgb(const uint8_t *src, int sw, int sh, uint8_t *dst, int dw, int dh);

const char *b1u_version(void);

#ifdef __cplusplus
}
#endif

#endif
