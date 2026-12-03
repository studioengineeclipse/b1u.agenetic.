/*
 * B1U codecs — every encoder/decoder is implemented inside B1U.
 */
#ifndef B1U_CODEC_H
#define B1U_CODEC_H

#include "b1u/core.h"
#ifdef __cplusplus
extern "C" {
#endif

/* DEFLATE / zlib (RFC 1951 / 1950). level 0 = stored, 1..9 = LZ77 effort. */
int b1u_deflate(const uint8_t *in, size_t n, b1u_buf *out, int level);
int b1u_inflate(const uint8_t *in, size_t n, b1u_buf *out, size_t *consumed);
int b1u_zlib_compress(const uint8_t *in, size_t n, b1u_buf *out, int level);
int b1u_zlib_decompress(const uint8_t *in, size_t n, b1u_buf *out);

/* PNG. channels = 3 (RGB) or 4 (RGBA). Optional tEXt chunks via key/value arrays. */
int b1u_png_encode(const uint8_t *px, int w, int h, int channels, int level, const char **text_kv, int ntext,
                   b1u_buf *out);
/* Decodes non-interlaced 8-bit PNGs (gray, gray+alpha, RGB, RGBA, palette) to RGBA8. */
int b1u_png_decode(const uint8_t *data, size_t n, uint8_t **rgba, int *w, int *h);

/* Baseline JPEG (JFIF, 4:2:0, quality 1..100). */
int b1u_jpeg_encode(const uint8_t *rgb, int w, int h, int quality, b1u_buf *out);

/* Animated GIF with per-frame median-cut palettes. */
typedef struct b1u_gif b1u_gif;
b1u_gif *b1u_gif_begin(b1u_buf *out, int w, int h, int loop_forever);
int b1u_gif_frame(b1u_gif *g, const uint8_t *rgb, int delay_centis);
void b1u_gif_end(b1u_gif *g);

/* AVI (RIFF) with MJPEG video and optional 16-bit PCM audio, streamed to disk. */
typedef struct b1u_avi b1u_avi;
b1u_avi *b1u_avi_open(const char *path, int w, int h, int fps, int audio_rate, int audio_channels);
int b1u_avi_video(b1u_avi *a, const uint8_t *jpeg, size_t n);
int b1u_avi_audio(b1u_avi *a, const int16_t *pcm, size_t frames);
int b1u_avi_close(b1u_avi *a);

/* PCM WAV. */
int b1u_wav_encode(const int16_t *pcm, size_t frames, int channels, int rate, b1u_buf *out);

/* YUV4MPEG2 stream writer (raw 4:2:0) and binary PPM. */
typedef struct b1u_y4m b1u_y4m;
b1u_y4m *b1u_y4m_open(const char *path, int w, int h, int fps);
int b1u_y4m_frame(b1u_y4m *y, const uint8_t *rgb);
int b1u_y4m_close(b1u_y4m *y);
int b1u_ppm_encode(const uint8_t *rgb, int w, int h, b1u_buf *out);

#ifdef __cplusplus
}
#endif

#endif
