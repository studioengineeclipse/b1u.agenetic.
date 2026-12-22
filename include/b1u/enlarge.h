/*
 * B1U enlarger: a picture at four times its size, drawn sharp by a small trained network. Frames
 * taken from compressed video have soft, smeared line work; enlarged this way their lines, eyes
 * and solid blacks come out clean, and the tracer (b1u/svg.h) finds them as they were drawn.
 *
 * The network and its weights are not B1U's work: they are realesr-animevideov3 from Real-ESRGAN
 * (https://github.com/xinntao/Real-ESRGAN, Copyright (c) 2021, Xintao Wang, BSD 3-Clause; the
 * notice is in src/nn/LICENSE.realesrgan), an SRVGGNetCompact of 18 small convolutions trained
 * on anime video. It is the one trained model in the library. The code that runs it is B1U's:
 * plain C, the same bits on any number of threads and for any vector width.
 *
 * It redraws: detail finer than the picture holds is the network's guess, not a record.
 */
#ifndef B1U_ENLARGE_H
#define B1U_ENLARGE_H

#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define B1U_ENLARGE_SCALE 4

typedef struct b1u_enlarger b1u_enlarger;

/* the network built into the library (path NULL), or one of the same make from a .b1w pack.
 * NULL with err when it cannot be read or is not such a network. */
b1u_enlarger *b1u_enlarger_open(const char *path, char *err, size_t errn);
void b1u_enlarger_close(b1u_enlarger *m);

/* a line on the network from its pack into out: "name", "source", "license", "author", "sha256" (of
 * the file the weights came from), or "" where the pack has none. Returns out. */
const char *b1u_enlarger_about(const b1u_enlarger *m, const char *key, char *out, size_t n);

/* rgba (w x h; over white where it is transparent) at four times its size into *out, RGBA and
 * opaque, which the caller frees. threads: 0 for one per processor. Returns 0, or -1 when out of
 * memory or the size is not usable. */
int b1u_enlarge(const b1u_enlarger *m, const uint8_t *rgba, int w, int h, int threads, uint8_t **out);

#ifdef __cplusplus
}
#endif
#endif
