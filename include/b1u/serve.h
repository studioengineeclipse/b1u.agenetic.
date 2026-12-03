/*
 * B1U live server: renders on demand and streams MJPEG over HTTP so any browser can
 * watch generation live, plus endpoints for stills, video, audio, scene IR, atom assembly,
 * quantum circuits and an interactive game session.
 */
#ifndef B1U_SERVE_H
#define B1U_SERVE_H

#include "b1u/synth.h"
#ifdef __cplusplus
extern "C" {
#endif

int b1u_serve(const char *host, int port, int w, int h, int threads, int max_seconds);
/* optional, before b1u_serve: every render generates its final pixels from this learned
 * corpus (B1U SYNTH) with these options (NULL: defaults); a request can opt out with synth=0 */
int b1u_serve_set_corpus(const char *path, const b1u_synth_opts *opts, char *err, size_t errn);

#ifdef __cplusplus
}
#endif

#endif
