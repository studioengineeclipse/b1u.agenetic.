#include "b1u/b1u.h"

#include <stdlib.h>
#include <string.h>

struct b1u_engine {
    int w, h, threads;
    b1u_fabric *fab;
    b1u_scene scene;
    int has_scene;
    b1u_program prog;
    int has_prog;
    int raw_program;
    float input[4];
    b1u_post_fn post;
    void *post_user;
    void (*post_free)(void *);
};

const char *b1u_version(void) { return B1U_VERSION_STRING; }

b1u_engine *b1u_engine_new(int w, int h, int threads) {
    if (w < 8 || h < 8 || w > 8192 || h > 8192) return NULL;
    b1u_engine *e = b1u_xcalloc(1, sizeof *e);
    e->w = w;
    e->h = h;
    e->threads = threads;
    e->fab = b1u_fabric_new(w, h, B1U_ENGINE_PLANES, threads);
    b1u_program_init(&e->prog);
    return e;
}

void b1u_engine_free(b1u_engine *e) {
    if (!e) return;
    if (e->post_free) e->post_free(e->post_user);
    b1u_fabric_free(e->fab);
    b1u_program_free(&e->prog);
    free(e);
}

int b1u_engine_resize(b1u_engine *e, int w, int h) {
    if (w < 8 || h < 8 || w > 8192 || h > 8192) return -1;
    if (w == e->w && h == e->h) return 0;
    uint64_t seed = e->fab->seed;
    b1u_fabric_free(e->fab);
    e->fab = b1u_fabric_new(w, h, B1U_ENGINE_PLANES, e->threads);
    b1u_fabric_set_seed(e->fab, seed);
    e->w = w;
    e->h = h;
    return 0;
}

int b1u_engine_set_scene(b1u_engine *e, const b1u_scene *s, char *err, size_t errn) {
    b1u_program np;
    int rc = s->mode == B1U_MODE_MOTION  ? b1u_compile_motion(s, &np, err, errn)
             : s->mode == B1U_MODE_PAINT ? b1u_compile_paint(s, &np, err, errn)
                                         : b1u_compile_3d(s, &np, err, errn);
    if (rc == 0 && s->finish) rc = b1u_finish_append(s, &np, err, errn);
    if (rc != 0) {
        b1u_program_free(&np);
        return rc;
    }
    char verr[256];
    if (b1u_verify(&np, e->fab->nplanes, verr, sizeof verr) != 0) {
        snprintf(err, errn, "compiled program failed verification: %s", verr);
        b1u_program_free(&np);
        return -1;
    }
    b1u_program_free(&e->prog);
    e->prog = np;
    e->has_prog = 1;
    /* a program that places no subjects must not inherit the last scene's mask */
    memset(e->fab->planes[B1U_PL_SUBJECT], 0, sizeof(float) * (size_t)e->fab->w * e->fab->h);
    e->scene = *s;
    e->has_scene = 1;
    e->raw_program = 0;
    b1u_fabric_set_seed(e->fab, s->seed);
    return 0;
}

int b1u_engine_set_prompt(b1u_engine *e, const char *prompt, uint64_t seed, char *err, size_t errn) {
    b1u_scene *s = b1u_xmalloc(sizeof *s);
    b1u_scene_from_prompt(s, prompt, seed);
    b1u_scene_finalize(s);
    int rc = b1u_engine_set_scene(e, s, err, errn);
    free(s);
    return rc;
}

int b1u_engine_set_program(b1u_engine *e, const b1u_program *p, char *err, size_t errn) {
    char verr[256];
    if (b1u_verify(p, e->fab->nplanes, verr, sizeof verr) != 0) {
        snprintf(err, errn, "verify: %s", verr);
        return -1;
    }
    b1u_program_free(&e->prog);
    b1u_program_init(&e->prog);
    /* deep copy */
    for (int i = 0; i < p->ncode; i++) b1u_program_emit(&e->prog, p->code[i].op, p->code[i].dst, p->code[i].a, p->code[i].b, p->code[i].c);
    e->prog.consts = b1u_xmalloc(sizeof(float) * (size_t)(p->nconst ? p->nconst : 1));
    memcpy(e->prog.consts, p->consts, sizeof(float) * (size_t)p->nconst);
    e->prog.nconst = e->prog.capconst = p->nconst;
    e->prog.seed = p->seed;
    e->prog.nplanes = p->nplanes;
    for (int i = 0; i < p->nmeta; i++) b1u_program_meta(&e->prog, p->meta_k[i], p->meta_v[i]);
    e->has_prog = 1;
    e->raw_program = 1;
    b1u_fabric_set_seed(e->fab, p->seed);
    if (!e->has_scene) {
        b1u_scene_default(&e->scene, p->seed);
        e->has_scene = 1;
    }
    return 0;
}

void b1u_engine_set_input(b1u_engine *e, int ch, float v) {
    if (ch >= 0 && ch < 4) e->input[ch] = v;
}

int b1u_engine_render(b1u_engine *e, float t, int frame, uint8_t *rgb, char *err, size_t errn) {
    if (!e->has_prog) {
        snprintf(err, errn, "no program loaded");
        return -1;
    }
    b1u_fabric *f = e->fab;
    if (e->raw_program) {
        f->uniforms[B1U_U_TIME] = t;
        f->uniforms[B1U_U_FRAME] = (float)frame;
        b1u_music_state ms;
        b1u_music_state_at(&e->scene, t, &ms);
        f->uniforms[B1U_U_BEAT] = ms.beat;
        f->uniforms[B1U_U_BAR] = ms.bar;
        f->uniforms[B1U_U_KICK] = ms.kick;
        f->uniforms[B1U_U_SNARE] = ms.snare;
        f->uniforms[B1U_U_HAT] = ms.hat;
        f->uniforms[B1U_U_ENERGY] = ms.energy;
    } else if (e->scene.mode == B1U_MODE_MOTION) {
        b1u_animate_motion(&e->scene, f, t, frame);
    } else if (e->scene.mode == B1U_MODE_PAINT) {
        b1u_animate_paint(&e->scene, f, t, frame);
    } else {
        b1u_animate_3d(&e->scene, f, t, frame);
        b1u_music_state ms;
        b1u_music_state_at(&e->scene, t, &ms);
        f->uniforms[B1U_U_SNARE] = ms.snare;
        f->uniforms[B1U_U_HAT] = ms.hat;
        f->uniforms[B1U_U_ENERGY] = ms.energy;
    }
    for (int i = 0; i < 4; i++) f->uniforms[B1U_U_IN0 + i] = e->input[i];
    f->uniforms[B1U_U_WIDTH] = (float)f->w;
    f->uniforms[B1U_U_HEIGHT] = (float)f->h;
    f->uniforms[B1U_U_ASPECT] = (float)f->w / (float)f->h;
    if (b1u_fabric_run(f, &e->prog, err, errn) != 0) return -1;
    if (rgb) {
        b1u_fabric_read_rgb8(f, rgb, (uint32_t)frame);
        if (e->post && e->post(e->post_user, rgb, f->planes[B1U_PL_SUBJECT], f->w, f->h, t, frame, err, errn)) return -1;
    }
    return 0;
}

void b1u_engine_set_post(b1u_engine *e, b1u_post_fn fn, void *user) { b1u_engine_set_post_owned(e, fn, user, NULL); }

void b1u_engine_set_post_owned(b1u_engine *e, b1u_post_fn fn, void *user, void (*free_user)(void *)) {
    if (e->post_free && e->post_user != user) e->post_free(e->post_user);
    e->post = fn;
    e->post_user = user;
    e->post_free = free_user;
}

int b1u_engine_snapshot(b1u_engine *e, float t, int frame, b1u_tpack *out, char *err, size_t errn) {
    b1u_fabric *f = e->fab;
    uint32_t sh3[3] = {(uint32_t)f->h, (uint32_t)f->w, 3};
    b1u_tensor *rgb = b1u_tpack_add(out, "frame.rgb", B1U_DT_U8, 3, sh3);
    if (b1u_engine_render(e, t, frame, rgb->data, err, errn)) return -1;
    snprintf(rgb->meta, sizeof rgb->meta, "layout=HWC\ncolor=sRGB8\n");
    uint32_t sh2[2] = {(uint32_t)f->h, (uint32_t)f->w};
    for (int k = 0; k < f->nplanes; k++) {
        char nm[32];
        snprintf(nm, sizeof nm, "plane.%02d", k);
        b1u_tensor *pt = b1u_tpack_add(out, nm, B1U_DT_F32, 2, sh2);
        b1u_fabric_read_plane(f, k, pt->data);
    }
    uint32_t nu[1] = {B1U_NUNIFORM};
    b1u_tensor *ut = b1u_tpack_add(out, "uniforms", B1U_DT_F32, 1, nu);
    memcpy(ut->data, f->uniforms, sizeof(float) * B1U_NUNIFORM);
    b1u_buf pb;
    b1u_buf_init(&pb);
    b1u_program_save(&e->prog, &pb);
    uint32_t np[1] = {(uint32_t)pb.len};
    b1u_tensor *prt = b1u_tpack_add(out, "program.b1x", B1U_DT_U8, 1, np);
    memcpy(prt->data, pb.data, pb.len);
    b1u_buf_free(&pb);
    uint8_t d[32];
    char hx[65], tmp[64];
    b1u_program_digest(&e->prog, d);
    b1u_hex(d, 32, hx);
    if (e->has_scene && e->scene.mode == B1U_MODE_PAINT) {
        b1u_param ps[96];
        int n = b1u_paint_params(&e->scene, ps, 96);
        for (int i = 0; i < n; i++) {
            char nm[64];
            snprintf(nm, sizeof nm, "param.%s", ps[i].name);
            b1u_tpack_add_f32(out, nm, ps[i].v, ps[i].n);
        }
    }
    b1u_tpack_meta(out, "generator", "b1u " B1U_VERSION_STRING);
    b1u_tpack_meta(out, "kind", "frame-snapshot");
    if (e->has_scene) {
        b1u_tpack_meta(out, "prompt", e->scene.prompt);
        snprintf(tmp, sizeof tmp, "%llu", (unsigned long long)e->scene.seed);
        b1u_tpack_meta(out, "seed", tmp);
    }
    b1u_tpack_meta(out, "program_sha256", hx);
    snprintf(tmp, sizeof tmp, "%.9g", (double)t);
    b1u_tpack_meta(out, "t", tmp);
    snprintf(tmp, sizeof tmp, "%d", frame);
    b1u_tpack_meta(out, "frame", tmp);
    snprintf(tmp, sizeof tmp, "%dx%d", f->w, f->h);
    b1u_tpack_meta(out, "size", tmp);
    return 0;
}

const b1u_scene *b1u_engine_scene(const b1u_engine *e) { return e->has_scene ? &e->scene : NULL; }
const b1u_program *b1u_engine_program(const b1u_engine *e) { return e->has_prog ? &e->prog : NULL; }
b1u_fabric *b1u_engine_fabric(b1u_engine *e) { return e->fab; }
int b1u_engine_width(const b1u_engine *e) { return e->w; }
int b1u_engine_height(const b1u_engine *e) { return e->h; }

void b1u_resize_rgb(const uint8_t *src, int sw, int sh, uint8_t *dst, int dw, int dh) {
    if (sw == dw && sh == dh) {
        memcpy(dst, src, (size_t)sw * sh * 3);
        return;
    }
    for (int y = 0; y < dh; y++) {
        float fy = ((float)y + 0.5f) * (float)sh / (float)dh - 0.5f;
        int y0 = (int)floorf(fy);
        float ay = fy - (float)y0;
        int y1 = y0 + 1;
        if (y0 < 0) y0 = 0;
        if (y1 >= sh) y1 = sh - 1;
        if (y0 >= sh) y0 = sh - 1;
        for (int x = 0; x < dw; x++) {
            float fx = ((float)x + 0.5f) * (float)sw / (float)dw - 0.5f;
            int x0 = (int)floorf(fx);
            float ax = fx - (float)x0;
            int x1 = x0 + 1;
            if (x0 < 0) x0 = 0;
            if (x1 >= sw) x1 = sw - 1;
            if (x0 >= sw) x0 = sw - 1;
            const uint8_t *a = src + ((size_t)y0 * sw + x0) * 3, *b = src + ((size_t)y0 * sw + x1) * 3;
            const uint8_t *c = src + ((size_t)y1 * sw + x0) * 3, *d = src + ((size_t)y1 * sw + x1) * 3;
            uint8_t *o = dst + ((size_t)y * dw + x) * 3;
            for (int k = 0; k < 3; k++) {
                float top = a[k] + (b[k] - a[k]) * ax, bot = c[k] + (d[k] - c[k]) * ax;
                o[k] = (uint8_t)(top + (bot - top) * ay + 0.5f);
            }
        }
    }
}

/* ------------------------------------------------------------------ export */

static void provenance_kv(b1u_engine *e, char *seedbuf, char *dg, const char **kv) {
    uint8_t d[32];
    b1u_program_digest(&e->prog, d);
    b1u_hex(d, 32, dg);
    snprintf(seedbuf, 32, "%llu", (unsigned long long)e->scene.seed);
    kv[0] = "Software";
    kv[1] = "B1U " B1U_VERSION_STRING " (Atom Fabric, deterministic)";
    kv[2] = "B1U-Program-SHA256";
    kv[3] = dg;
    kv[4] = "B1U-Seed";
    kv[5] = seedbuf;
    kv[6] = "B1U-Prompt";
    kv[7] = e->scene.prompt;
}

int b1u_engine_frame_at(const b1u_engine *e, float t) {
    return (int)(t * (e->has_scene && e->scene.fps > 0 ? e->scene.fps : 30));
}

int b1u_export_png(b1u_engine *e, const char *path, float t, char *err, size_t errn) {
    uint8_t *rgb = b1u_xmalloc((size_t)e->w * e->h * 3);
    if (b1u_engine_render(e, t, b1u_engine_frame_at(e, t), rgb, err, errn)) {
        free(rgb);
        return -1;
    }
    b1u_buf png;
    b1u_buf_init(&png);
    char seedbuf[32], dg[65];
    const char *kv[8];
    provenance_kv(e, seedbuf, dg, kv);
    b1u_png_encode(rgb, e->w, e->h, 3, 6, kv, 4, &png);
    int rc = b1u_write_file(path, png.data, png.len);
    if (rc) snprintf(err, errn, "cannot write %s", path);
    b1u_buf_free(&png);
    free(rgb);
    return rc;
}

int b1u_export_audio(b1u_engine *e, const char *path, float duration, char *err, size_t errn) {
    b1u_audio a;
    if (b1u_audio_render(&e->scene, duration, 44100, &a) != 0) {
        snprintf(err, errn, "audio render failed");
        return -1;
    }
    b1u_buf w;
    b1u_buf_init(&w);
    b1u_wav_encode(a.pcm, a.frames, a.channels, a.rate, &w);
    int rc = b1u_write_file(path, w.data, w.len);
    if (rc) snprintf(err, errn, "cannot write %s", path);
    b1u_buf_free(&w);
    b1u_audio_free(&a);
    return rc;
}

int b1u_video_frames(float duration, float fps) {
    if (fps <= 0) fps = 30;
    int n = (int)(duration * fps + 0.5f);
    return n < 1 ? 1 : n;
}

float b1u_video_time(int frame, float fps) {
    if (fps <= 0) fps = 30;
    return (float)frame / fps;
}

int b1u_export_frames(b1u_engine *e, const char *prefix, float duration, float fps, int from, int to, b1u_progress_fn cb,
                      void *user, char *err, size_t errn) {
    if (fps <= 0) fps = 30;
    int nframes = b1u_video_frames(duration, fps);
    if (from < 0) from = 0;
    if (to < 0 || to > nframes) to = nframes;
    if (from >= to) {
        snprintf(err, errn, "empty frame range [%d, %d) of %d frames", from, to, nframes);
        return -1;
    }
    uint8_t *rgb = b1u_xmalloc((size_t)e->w * e->h * 3);
    int rc = 0;
    for (int fr = from; fr < to && rc == 0; fr++) {
        /* the same instant and frame number a full run gives this frame */
        float t = b1u_video_time(fr, fps);
        double t0 = b1u_now_ms();
        if (b1u_engine_render(e, t, fr, rgb, err, errn)) { rc = -1; break; }
        b1u_buf pb;
        b1u_buf_init(&pb);
        b1u_png_encode(rgb, e->w, e->h, 3, 6, NULL, 0, &pb);
        char fn[1100];
        snprintf(fn, sizeof fn, "%s_%05d.png", prefix, fr);
        if (b1u_write_file(fn, pb.data, pb.len)) {
            snprintf(err, errn, "cannot write %s", fn);
            rc = -1;
        }
        b1u_buf_free(&pb);
        if (cb) cb(user, fr - from, to - from, b1u_now_ms() - t0);
    }
    free(rgb);
    return rc;
}

int b1u_export_video(b1u_engine *e, const char *path, int fmt, float duration, float fps, int with_audio,
                     b1u_progress_fn cb, void *user, char *err, size_t errn) {
    if (fps <= 0) fps = 30;
    int nframes = b1u_video_frames(duration, fps);
    uint8_t *rgb = b1u_xmalloc((size_t)e->w * e->h * 3);
    b1u_audio au = {0};
    int has_audio = 0;
    if (with_audio && fmt == B1U_FMT_AVI) {
        if (b1u_audio_render(&e->scene, duration, 44100, &au) == 0) has_audio = 1;
    }
    b1u_avi *avi = NULL;
    b1u_y4m *y4m = NULL;
    b1u_gif *gif = NULL;
    b1u_buf gifbuf;
    b1u_buf_init(&gifbuf);
    int rc = 0;
    if (fmt == B1U_FMT_AVI) {
        avi = b1u_avi_open(path, e->w, e->h, (int)(fps + 0.5f), has_audio ? au.rate : 0, has_audio ? au.channels : 0);
        if (!avi) { snprintf(err, errn, "cannot open %s", path); rc = -1; }
    } else if (fmt == B1U_FMT_Y4M) {
        y4m = b1u_y4m_open(path, e->w, e->h, (int)(fps + 0.5f));
        if (!y4m) { snprintf(err, errn, "cannot open %s", path); rc = -1; }
    } else if (fmt == B1U_FMT_GIF) {
        gif = b1u_gif_begin(&gifbuf, e->w, e->h, 1);
    }
    size_t audio_pos = 0;
    for (int fr = 0; fr < nframes && rc == 0; fr++) {
        float t = b1u_video_time(fr, fps);
        double t0 = b1u_now_ms();
        if (b1u_engine_render(e, t, fr, rgb, err, errn)) { rc = -1; break; }
        if (avi) {
            b1u_buf j;
            b1u_buf_init(&j);
            b1u_jpeg_encode(rgb, e->w, e->h, 88, &j);
            b1u_avi_video(avi, j.data, j.len);
            b1u_buf_free(&j);
            if (has_audio) {
                size_t end = (size_t)((double)(fr + 1) / fps * au.rate);
                if (end > au.frames) end = au.frames;
                if (end > audio_pos) {
                    b1u_avi_audio(avi, au.pcm + audio_pos * (size_t)au.channels, end - audio_pos);
                    audio_pos = end;
                }
            }
        } else if (y4m) {
            b1u_y4m_frame(y4m, rgb);
        } else if (gif) {
            /* GIF delays are whole centiseconds: frame k ends at round(100 (k+1) / fps), so the
             * clip keeps the requested rate on average (30 fps: 3, 3, 4, 3, 3, 4 ...) */
            long e0 = lround(100.0 * fr / fps), e1 = lround(100.0 * (fr + 1) / fps);
            b1u_gif_frame(gif, rgb, (int)(e1 - e0 > 1 ? e1 - e0 : 1));
        } else {
            char fn[1024];
            snprintf(fn, sizeof fn, "%s_%05d.png", path, fr);
            b1u_buf png;
            b1u_buf_init(&png);
            b1u_png_encode(rgb, e->w, e->h, 3, 4, NULL, 0, &png);
            if (b1u_write_file(fn, png.data, png.len)) { snprintf(err, errn, "cannot write %s", fn); rc = -1; }
            b1u_buf_free(&png);
        }
        if (cb) cb(user, fr, nframes, b1u_now_ms() - t0);
    }
    if (avi) b1u_avi_close(avi);
    if (y4m) b1u_y4m_close(y4m);
    if (gif) {
        b1u_gif_end(gif);
        if (rc == 0 && b1u_write_file(path, gifbuf.data, gifbuf.len)) { snprintf(err, errn, "cannot write %s", path); rc = -1; }
    }
    b1u_buf_free(&gifbuf);
    if (has_audio) b1u_audio_free(&au);
    free(rgb);
    return rc;
}
