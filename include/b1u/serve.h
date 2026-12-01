/*
 * B1U live server: renders on demand and streams MJPEG over HTTP so any browser can
 * watch generation live, plus endpoints for stills, video, audio, scene IR, atom assembly,
 * quantum circuits and an interactive game session.
 */
#ifndef B1U_SERVE_H
#define B1U_SERVE_H

int b1u_serve(const char *host, int port, int w, int h, int threads, int max_seconds);

#endif
