/* B1U's flat C ABI, for foreign-function interfaces: C# (P/Invoke), Dart (dart:ffi), Swift,
 * Python ctypes, PHP FFI, Ruby FFI, and anything else that can call C.
 *
 * Only opaque handles, integers, floats, NUL-terminated UTF-8 text and byte buffers cross it.
 * No struct does, so a binding never mirrors a struct layout, and the library's structs can
 * change without breaking one. A function that can fail returns 0, or -1 with the library's
 * message in err (err may be NULL; errn is its size).
 *
 * Same inputs, same pixels. An engine given a prompt and seed renders what
 * `b1u render PROMPT --seed SEED -t T -w W -h H` renders. With a corpus attached, it renders
 * what the same command renders with `--corpus FILE OPTIONS`. Link build/libb1u.so
 * (`make shared`). */
#ifndef B1U_FFI_H
#define B1U_FFI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define B1U_FFI_ABI 1

int b1u_ffi_abi(void);              /* B1U_FFI_ABI of the library actually loaded */
const char *b1u_ffi_version(void);  /* "1.0.0": what `b1u version` prints after "b1u " */

/* memory for a binding's text and pixel buffers, and for what this ABI returns */
void *b1u_ffi_alloc(size_t n);      /* zeroed; NULL on failure */
void b1u_ffi_free(void *p);

/* ---- engines. An engine belongs to one thread at a time; engines are independent. */
typedef struct b1u_ffi_engine b1u_ffi_engine;

/* threads 0: all cores. The thread count never changes the pixels. */
b1u_ffi_engine *b1u_ffi_engine_new(int w, int h, int threads, char *err, size_t errn);
void b1u_ffi_engine_free(b1u_ffi_engine *e);  /* also detaches its corpus; NULL is allowed */
int b1u_ffi_engine_width(const b1u_ffi_engine *e);
int b1u_ffi_engine_height(const b1u_ffi_engine *e);
/* content from a prompt, as `b1u render PROMPT --seed SEED` */
int b1u_ffi_engine_prompt(b1u_ffi_engine *e, const char *prompt, uint64_t seed, char *err, size_t errn);
/* content from .b1s scene text (what `b1u scene` writes), as `b1u render --scene file.b1s` */
int b1u_ffi_engine_scene(b1u_ffi_engine *e, const char *b1s, char *err, size_t errn);
/* the engine's scene as .b1s text, NULL before any content; free it with b1u_ffi_free */
char *b1u_ffi_engine_scene_text(const b1u_ffi_engine *e);
/* the frame number of the still at time t, on the scene's own timeline */
int b1u_ffi_engine_frame_at(const b1u_ffi_engine *e, float t);
/* frame `frame` at time t into rgb, which must hold exactly width*height*3 bytes (rgb_len).
 * Consecutive frame numbers continue a video; with frame_at(t) it is the still at t. */
int b1u_ffi_engine_render(b1u_ffi_engine *e, float t, int frame, uint8_t *rgb, size_t rgb_len, char *err,
                          size_t errn);

/* ---- video: the timeline of `b1u video` (b1u_video_frames, b1u_video_time). Frame i of a
 * video of `duration` seconds is render(video_time(i, fps), i) for i < video_frames. */
int b1u_ffi_video_frames(float duration, float fps);
float b1u_ffi_video_time(int frame, float fps);

/* ---- corpora: a learned .b1w pack and its synth options, read-only and shared */
typedef struct b1u_ffi_corpus b1u_ffi_corpus;

/* options as the CLI spells them, e.g. "--k 2 --grade 0 --plate auto --fill-holes", or NULL
 * for the defaults; "--threads N" sets the synthesiser's own threads (default: all cores) */
b1u_ffi_corpus *b1u_ffi_corpus_load(const char *path, const char *options, char *err, size_t errn);
/* drops the caller's reference. An engine attached to the corpus holds its own, so the
 * corpus lives until the last such engine detaches or is freed. NULL is allowed. */
void b1u_ffi_corpus_release(b1u_ffi_corpus *c);

/* generate the engine's final pixels from the corpus, as --corpus does. Any number of
 * engines, on any threads, may attach one corpus: each gets a synthesiser of its own over it,
 * ranked by the engine's prompt and seeded by its seed. A later prompt or scene re-targets it. */
int b1u_ffi_engine_attach(b1u_ffi_engine *e, b1u_ffi_corpus *c, char *err, size_t errn);
void b1u_ffi_engine_detach(b1u_ffi_engine *e);
/* statistics of the engine's last synthesised frame: out[0] mean patch error, out[1]
 * coherence (0..1), out[2] coherence among atoms with drawn detail, out[3] milliseconds.
 * Returns -1 without an attached corpus. */
int b1u_ffi_engine_synth_stats(const b1u_ffi_engine *e, double out[4]);

/* ---- images: RGB8 pixels as a PNG in memory (*png: free with b1u_ffi_free) */
int b1u_ffi_png(const uint8_t *rgb, int w, int h, uint8_t **png, size_t *png_len, char *err, size_t errn);

#ifdef __cplusplus
}
#endif
#endif
