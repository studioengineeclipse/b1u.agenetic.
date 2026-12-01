/*
 * b1u — command line interface for the B1U engine.
 */
#include <stdlib.h>
#include <string.h>

#include "b1u/b1u.h"
#include "b1u/serve.h"

/* lexicon access for `b1u lexicon` */
typedef struct { const char *w; int cat; int a; float f0, f1, f2; } lexrow;
int b1u_lex_count(void);
const lexrow *b1u_lex_at(int i);

typedef struct {
    const char *prompt;
    const char *out;
    const char *scene_file;
    const char *asm_out;
    int w, h, threads;
    uint64_t seed;
    float t, dur, fps;
    int audio;
    int json;
    int port;
    const char *host;
    int quality;
    int max_seconds;
    const char *dump_planes;
    const char *program;
} opts;

static void usage(void) {
    fprintf(stderr,
            "B1U %s — deterministic generative media engine on the B1U Atom Fabric\n\n"
            "usage: b1u <command> [args]\n\n"
            "  render  \"<prompt>\" [-o out.png] [-t sec]        render a still\n"
            "  video   \"<prompt>\" [-o out.avi|.gif|.y4m|dir/prefix] [-d sec] [--fps N] [--no-audio]\n"
            "  audio   \"<prompt>\" [-o out.wav] [-d sec]         music + foley for the prompt\n"
            "  voice   \"<romaji>\" [-o out.wav]                  Japanese formant voice\n"
            "  scene   \"<prompt>\" [-o out.b1s]                  print the compiled scene IR\n"
            "  compile \"<prompt>\" [-o out.b1x] [--asm out.b1a]  emit the atom program\n"
            "  asm     in.b1a [-o out.b1x]                        assemble\n"
            "  disasm  in.b1x                                     disassemble\n"
            "  verify  in.b1x|in.b1a                              static verification\n"
            "  run     in.b1x|in.b1a [-o out.png] [-t sec]        execute a raw atom program\n"
            "  quantum circuit.b1q [--json]                       quantum circuit on the fabric\n"
            "  serve   [--port 8080] [--host 127.0.0.1]           live server (MJPEG streaming)\n"
            "  inspect image.png                                  image analysis on the fabric\n"
            "  bench                                              fabric throughput\n"
            "  lexicon                                            list bound concepts\n"
            "  version\n\n"
            "common: -w W -h H --seed N --threads N --scene file.b1s --program file.b1a|.b1x --quality 0|1|2\n"
            "debug:  --dump-planes prefix (render), B1U_PROFILE=1, B1U_POISON=1, B1U_DEBUG_REGS=1\n",
            b1u_version());
}

static int parse(int argc, char **argv, int start, opts *o) {
    for (int i = start; i < argc; i++) {
        const char *a = argv[i];
#define NEXT() (i + 1 < argc ? argv[++i] : (fprintf(stderr, "missing value for %s\n", a), exit(2), (char *)0))
        if (!strcmp(a, "-o")) o->out = NEXT();
        else if (!strcmp(a, "-w")) o->w = atoi(NEXT());
        else if (!strcmp(a, "-h")) o->h = atoi(NEXT());
        else if (!strcmp(a, "--seed")) o->seed = strtoull(NEXT(), NULL, 0);
        else if (!strcmp(a, "-t")) o->t = strtof(NEXT(), NULL);
        else if (!strcmp(a, "-d")) o->dur = strtof(NEXT(), NULL);
        else if (!strcmp(a, "--fps")) o->fps = strtof(NEXT(), NULL);
        else if (!strcmp(a, "--threads")) o->threads = atoi(NEXT());
        else if (!strcmp(a, "--scene")) o->scene_file = NEXT();
        else if (!strcmp(a, "--asm")) o->asm_out = NEXT();
        else if (!strcmp(a, "--no-audio")) o->audio = 0;
        else if (!strcmp(a, "--json")) o->json = 1;
        else if (!strcmp(a, "--port")) o->port = atoi(NEXT());
        else if (!strcmp(a, "--host")) o->host = NEXT();
        else if (!strcmp(a, "--quality")) o->quality = atoi(NEXT());
        else if (!strcmp(a, "--max-seconds")) o->max_seconds = atoi(NEXT());
        else if (!strcmp(a, "--dump-planes")) o->dump_planes = NEXT();
        else if (!strcmp(a, "--program")) o->program = NEXT();
        else if (a[0] == '-' && a[1]) { fprintf(stderr, "unknown option %s\n", a); return -1; }
        else if (!o->prompt) o->prompt = a;
        else { fprintf(stderr, "unexpected argument %s\n", a); return -1; }
#undef NEXT
    }
    return 0;
}

static int ends_with(const char *s, const char *suf) {
    size_t a = strlen(s), b = strlen(suf);
    return a >= b && !strcmp(s + a - b, suf);
}

static int load_program_file(const char *path, b1u_program *p, char *err, size_t errn) {
    size_t n;
    uint8_t *d = b1u_read_file(path, &n);
    if (!d) { snprintf(err, errn, "cannot read %s", path); return -1; }
    int rc;
    if (n >= 4 && !memcmp(d, "B1UX", 4)) rc = b1u_program_load(p, d, n, err, errn);
    else rc = b1u_assemble((const char *)d, p, err, errn);
    free(d);
    return rc;
}

static b1u_engine *make_engine(opts *o, char *err, size_t errn) {
    b1u_engine *e = b1u_engine_new(o->w, o->h, o->threads);
    if (!e) { snprintf(err, errn, "invalid resolution %dx%d", o->w, o->h); return NULL; }
    if (o->program) {
        /* raw atom program as the content source; a prompt (if given) only seeds the music */
        b1u_program p;
        if (load_program_file(o->program, &p, err, errn)) { b1u_engine_free(e); return NULL; }
        if (o->prompt) {
            b1u_scene *s = malloc(sizeof *s);
            b1u_scene_from_prompt(s, o->prompt, o->seed);
            b1u_scene_finalize(s);
            b1u_engine_set_scene(e, s, err, errn);
            free(s);
        }
        int rc = b1u_engine_set_program(e, &p, err, errn);
        b1u_program_free(&p);
        if (rc) { b1u_engine_free(e); return NULL; }
        return e;
    }
    if (o->scene_file) {
        size_t n;
        uint8_t *d = b1u_read_file(o->scene_file, &n);
        if (!d) { snprintf(err, errn, "cannot read %s", o->scene_file); b1u_engine_free(e); return NULL; }
        b1u_scene *s = malloc(sizeof *s);
        int rc = b1u_scene_read(s, (const char *)d, err, errn);
        free(d);
        if (rc == 0) rc = b1u_engine_set_scene(e, s, err, errn);
        free(s);
        if (rc) { b1u_engine_free(e); return NULL; }
        return e;
    }
    if (!o->prompt) { snprintf(err, errn, "a prompt (or --scene) is required"); b1u_engine_free(e); return NULL; }
    b1u_scene *s = malloc(sizeof *s);
    b1u_scene_from_prompt(s, o->prompt, o->seed);
    if (o->quality >= 0) s->quality = o->quality;
    if (o->dur > 0) s->duration = o->dur;
    b1u_scene_finalize(s);
    int rc = b1u_engine_set_scene(e, s, err, errn);
    free(s);
    if (rc) { b1u_engine_free(e); return NULL; }
    return e;
}

static void progress(void *user, int fr, int n, double ms) {
    (void)user;
    if (fr % 10 == 0 || fr == n - 1) fprintf(stderr, "\r  frame %d/%d  (%.1f ms/frame)   ", fr + 1, n, ms);
    if (fr == n - 1) fputc('\n', stderr);
}

static void report_scene(const b1u_engine *e) {
    const b1u_scene *s = b1u_engine_scene(e);
    if (!s) return;
    const b1u_program *p = b1u_engine_program(e);
    uint8_t d[32];
    char hx[65];
    b1u_program_digest(p, d);
    b1u_hex(d, 32, hx);
    fprintf(stderr, "  seed %llu | %s | %d objects, %d materials, %d figures | program %d instr, sha256 %.16s…\n",
            (unsigned long long)s->seed, s->mode == B1U_MODE_MOTION ? "motion-design" : s->mode == B1U_MODE_PAINT ? (s->paint_tmpl == B1U_PT_CORRIDOR ? "paint/corridor" : "paint/forest") : "3d", s->nobjs, s->nmats,
            s->nfigures, p->ncode, hx);
    if (s->bound[0]) fprintf(stderr, "  bound concepts: %s\n", s->bound);
    if (s->unbound[0]) fprintf(stderr, "  unbound words (seeded, no dedicated model): %s\n", s->unbound);
}

static int cmd_inspect(const char *path) {
    size_t n;
    uint8_t *d = b1u_read_file(path, &n);
    if (!d) { fprintf(stderr, "cannot read %s\n", path); return 1; }
    uint8_t *rgba;
    int w, h;
    if (b1u_png_decode(d, n, &rgba, &w, &h)) { fprintf(stderr, "not a supported PNG (8-bit, non-interlaced)\n"); free(d); return 1; }
    free(d);
    /* load into fabric planes and run an analysis program: luminance + Sobel edges */
    b1u_fabric *f = b1u_fabric_new(w, h, 6, 0);
    float *pl = malloc(sizeof(float) * (size_t)w * h);
    for (int c = 0; c < 3; c++) {
        for (int i = 0; i < w * h; i++) pl[i] = rgba[i * 4 + c] / 255.0f;
        b1u_fabric_write_plane(f, c, pl);
    }
    const char *src =
        ".planes 6\n"
        "  ldp r0, 0\n ldp r1, 1\n ldp r2, 2\n"
        "  mul r3, r0, #0.2126\n mad r3, r1, #0.7152, r3\n mad r3, r2, #0.0722, r3\n stp 3, r3\n"
        "  barrier\n"
        "  ldn r4, 3, -1, -1\n ldn r5, 3, 1, -1\n ldn r6, 3, -1, 1\n ldn r7, 3, 1, 1\n"
        "  ldn r8, 3, -1, 0\n ldn r9, 3, 1, 0\n ldn r10, 3, 0, -1\n ldn r11, 3, 0, 1\n"
        "  sub r12, r5, r4\n add r12, r12, r7\n sub r12, r12, r6\n sub r13, r9, r8\n mad r12, r13, #2, r12\n"
        "  sub r14, r6, r4\n add r14, r14, r7\n sub r14, r14, r5\n sub r13, r11, r10\n mad r14, r13, #2, r14\n"
        "  len2 r15, r12, r14\n stp 4, r15\n";
    b1u_program p;
    char err[256];
    if (b1u_assemble(src, &p, err, sizeof err) || b1u_fabric_run(f, &p, err, sizeof err)) {
        fprintf(stderr, "analysis failed: %s\n", err);
        return 1;
    }
    float *lum = malloc(sizeof(float) * (size_t)w * h), *edge = malloc(sizeof(float) * (size_t)w * h);
    b1u_fabric_read_plane(f, 3, lum);
    b1u_fabric_read_plane(f, 4, edge);
    double ml = 0, ms2 = 0, me = 0;
    int hist[8] = {0};
    for (int i = 0; i < w * h; i++) {
        ml += lum[i];
        ms2 += lum[i] * lum[i];
        me += edge[i];
        int b = (int)(lum[i] * 8);
        hist[b < 0 ? 0 : (b > 7 ? 7 : b)]++;
    }
    ml /= w * h;
    ms2 = ms2 / (w * h) - ml * ml;
    me /= w * h;
    /* dominant colours: 4x4x4 histogram */
    int bins[64] = {0};
    for (int i = 0; i < w * h; i++) bins[(rgba[i * 4] >> 6) * 16 + (rgba[i * 4 + 1] >> 6) * 4 + (rgba[i * 4 + 2] >> 6)]++;
    printf("image %s: %dx%d\n", path, w, h);
    printf("  mean luminance %.3f, contrast (std) %.3f, edge density %.4f (fabric Sobel)\n", ml, sqrt(ms2 > 0 ? ms2 : 0), me);
    printf("  luminance histogram:");
    for (int i = 0; i < 8; i++) printf(" %4.1f%%", 100.0 * hist[i] / (w * h));
    printf("\n  dominant colours:");
    for (int k = 0; k < 5; k++) {
        int best = 0;
        for (int i = 1; i < 64; i++) if (bins[i] > bins[best]) best = i;
        if (!bins[best]) break;
        printf(" #%02x%02x%02x(%.1f%%)", ((best >> 4) & 3) * 85, ((best >> 2) & 3) * 85, (best & 3) * 85, 100.0 * bins[best] / (w * h));
        bins[best] = 0;
    }
    printf("\n");
    free(lum); free(edge); free(pl); free(rgba);
    b1u_program_free(&p);
    b1u_fabric_free(f);
    return 0;
}

static int cmd_bench(opts *o) {
    const char *src =
        ".seed 7\n"
        "  attr r0, 5\n attr r1, 6\n mul r2, r0, #4\n mul r3, r1, #4\n"
        "  fbm2 r4, r2, r3, #6\n sin r5, r4\n mad r6, r5, r5, r4\n len2 r7, r0, r1\n"
        "  mul r8, r7, r6\n sat r8, r8\n stp 0, r8\n stp 1, r6\n stp 2, r5\n";
    b1u_program p;
    char err[256];
    b1u_assemble(src, &p, err, sizeof err);
    int sizes[3][2] = {{640, 360}, {1280, 720}, {1920, 1080}};
    for (int k = 0; k < 3; k++) {
        b1u_fabric *f = b1u_fabric_new(sizes[k][0], sizes[k][1], 4, o->threads);
        double best = 1e9;
        uint64_t ops = 0;
        for (int it = 0; it < 5; it++) {
            f->uniforms[B1U_U_TIME] = (float)it;
            b1u_fabric_run(f, &p, err, sizeof err);
            if (f->stat_ms < best) best = f->stat_ms;
            ops = f->stat_lane_ops;
        }
        printf("fabric %dx%d (%d atoms, %d tiles, %d threads): %.2f ms/pass, %.2f G lane-ops/s\n", f->w, f->h, f->w * f->h,
               f->tiles_x * f->tiles_y, f->nthreads, best, (double)ops / best / 1e6);
        b1u_fabric_free(f);
    }
    b1u_engine *e = b1u_engine_new(640, 360, o->threads);
    const char *prompts[3] = {"red glass spheres floating over a misty lake at sunset", "two fighters duel in a dojo anime",
                              "abstract geometric motion graphics circles grid"};
    for (int k = 0; k < 3; k++) {
        b1u_engine_set_prompt(e, prompts[k], 1, err, sizeof err);
        double t0 = b1u_now_ms();
        int n = 6;
        for (int i = 0; i < n; i++) b1u_engine_render(e, (float)i / 30.0f, i, NULL, err, sizeof err);
        double ms = (b1u_now_ms() - t0) / n;
        printf("engine 640x360 \"%s\": %.1f ms/frame (%.1f fps)\n", prompts[k], ms, 1000.0 / ms);
    }
    b1u_engine_free(e);
    b1u_program_free(&p);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) { usage(); return 2; }
    const char *cmd = argv[1];
    opts o;
    memset(&o, 0, sizeof o);
    o.w = 960;
    o.h = 540;
    o.fps = 30;
    o.audio = 1;
    o.port = 8080;
    o.host = "127.0.0.1";
    o.quality = -1;
    o.max_seconds = 120;
    if (!strcmp(cmd, "version") || !strcmp(cmd, "--version")) {
        printf("b1u %s\n", b1u_version());
        return 0;
    }
    if (!strcmp(cmd, "help") || !strcmp(cmd, "--help") || !strcmp(cmd, "-h")) { usage(); return 0; }
    if (parse(argc, argv, 2, &o)) return 2;
    char err[512] = {0};

    if (!strcmp(cmd, "render")) {
        b1u_engine *e = make_engine(&o, err, sizeof err);
        if (!e) { fprintf(stderr, "b1u: %s\n", err); return 1; }
        report_scene(e);
        const char *out = o.out ? o.out : "b1u.png";
        double t0 = b1u_now_ms();
        if (b1u_export_png(e, out, o.t, err, sizeof err)) { fprintf(stderr, "b1u: %s\n", err); return 1; }
        b1u_fabric *f = b1u_engine_fabric(e);
        fprintf(stderr, "  wrote %s (%dx%d) in %.1f ms; fabric %.1f ms, %.2f G lane-ops\n", out, o.w, o.h, b1u_now_ms() - t0,
                f->stat_ms, (double)f->stat_lane_ops / 1e9);
        if (o.dump_planes) {
            /* write every memory-stack plane as a normalised greyscale PNG (debug / inspection) */
            size_t np = (size_t)f->w * f->h;
            float *pl = malloc(sizeof(float) * np);
            uint8_t *g = malloc(np * 3);
            for (int k = 0; k < f->nplanes; k++) {
                b1u_fabric_read_plane(f, k, pl);
                float lo = 1e30f, hi = -1e30f;
                for (size_t i = 0; i < np; i++) { if (pl[i] < lo) lo = pl[i]; if (pl[i] > hi) hi = pl[i]; }
                float sc = hi > lo ? 255.0f / (hi - lo) : 0;
                for (size_t i = 0; i < np; i++) g[i * 3] = g[i * 3 + 1] = g[i * 3 + 2] = (uint8_t)((pl[i] - lo) * sc);
                b1u_buf pb;
                b1u_buf_init(&pb);
                b1u_png_encode(g, f->w, f->h, 3, 1, NULL, 0, &pb);
                char fn[1024];
                snprintf(fn, sizeof fn, "%s%02d.png", o.dump_planes, k);
                b1u_write_file(fn, pb.data, pb.len);
                b1u_buf_free(&pb);
                fprintf(stderr, "  plane %2d: [%g, %g] -> %s\n", k, lo, hi, fn);
            }
            free(pl);
            free(g);
        }
        b1u_engine_free(e);
        return 0;
    }
    if (!strcmp(cmd, "video")) {
        b1u_engine *e = make_engine(&o, err, sizeof err);
        if (!e) { fprintf(stderr, "b1u: %s\n", err); return 1; }
        report_scene(e);
        const char *out = o.out ? o.out : "b1u.avi";
        int fmt = ends_with(out, ".gif") ? B1U_FMT_GIF : ends_with(out, ".y4m") ? B1U_FMT_Y4M : ends_with(out, ".avi") ? B1U_FMT_AVI : B1U_FMT_PNGSEQ;
        float dur = o.dur > 0 ? o.dur : b1u_engine_scene(e)->duration;
        double t0 = b1u_now_ms();
        if (b1u_export_video(e, out, fmt, dur, o.fps, o.audio, progress, NULL, err, sizeof err)) {
            fprintf(stderr, "b1u: %s\n", err);
            return 1;
        }
        fprintf(stderr, "  wrote %s: %.1fs @ %.0f fps, %dx%d in %.1f s\n", out, dur, o.fps, o.w, o.h, (b1u_now_ms() - t0) / 1000.0);
        b1u_engine_free(e);
        return 0;
    }
    if (!strcmp(cmd, "audio")) {
        b1u_engine *e = make_engine(&o, err, sizeof err);
        if (!e) { fprintf(stderr, "b1u: %s\n", err); return 1; }
        const char *out = o.out ? o.out : "b1u.wav";
        float dur = o.dur > 0 ? o.dur : b1u_engine_scene(e)->duration;
        if (b1u_export_audio(e, out, dur, err, sizeof err)) { fprintf(stderr, "b1u: %s\n", err); return 1; }
        b1u_music_state ms;
        b1u_music_state_at(b1u_engine_scene(e), 0, &ms);
        fprintf(stderr, "  wrote %s (%.1fs, %.0f bpm)\n", out, dur, ms.bpm);
        b1u_engine_free(e);
        return 0;
    }
    if (!strcmp(cmd, "voice")) {
        if (!o.prompt) { fprintf(stderr, "b1u voice \"<romaji>\"\n"); return 2; }
        float *v = NULL;
        size_t n = b1u_voice_render(o.prompt, 210.0f, 44100, o.seed, &v);
        int16_t *pcm = malloc(sizeof(int16_t) * (n ? n : 1));
        for (size_t i = 0; i < n; i++) pcm[i] = (int16_t)lrintf(b1u_clampf(v[i], -1, 1) * 32767.0f);
        b1u_buf w;
        b1u_buf_init(&w);
        b1u_wav_encode(pcm, n, 1, 44100, &w);
        const char *out = o.out ? o.out : "b1u-voice.wav";
        b1u_write_file(out, w.data, w.len);
        fprintf(stderr, "  wrote %s (%.2fs)\n", out, (double)n / 44100.0);
        free(v); free(pcm); b1u_buf_free(&w);
        return 0;
    }
    if (!strcmp(cmd, "scene")) {
        if (!o.prompt) { fprintf(stderr, "b1u scene \"<prompt>\"\n"); return 2; }
        b1u_scene *s = malloc(sizeof *s);
        b1u_scene_from_prompt(s, o.prompt, o.seed);
        b1u_scene_finalize(s);
        b1u_buf b;
        b1u_buf_init(&b);
        b1u_scene_write(s, &b);
        if (o.out) b1u_write_file(o.out, b.data, b.len); else fwrite(b.data, 1, b.len, stdout);
        b1u_buf_free(&b);
        free(s);
        return 0;
    }
    if (!strcmp(cmd, "compile")) {
        b1u_engine *e = make_engine(&o, err, sizeof err);
        if (!e) { fprintf(stderr, "b1u: %s\n", err); return 1; }
        const b1u_program *p = b1u_engine_program(e);
        b1u_buf b;
        b1u_buf_init(&b);
        b1u_program_save(p, &b);
        const char *out = o.out ? o.out : "b1u.b1x";
        b1u_write_file(out, b.data, b.len);
        fprintf(stderr, "  wrote %s: %d instructions, %d constants, %zu bytes\n", out, p->ncode, p->nconst, b.len);
        if (o.asm_out) {
            b1u_buf a;
            b1u_buf_init(&a);
            b1u_disassemble(p, &a);
            b1u_write_file(o.asm_out, a.data, a.len);
            b1u_buf_free(&a);
        }
        b1u_buf_free(&b);
        b1u_engine_free(e);
        return 0;
    }
    if (!strcmp(cmd, "asm") || !strcmp(cmd, "disasm") || !strcmp(cmd, "verify") || !strcmp(cmd, "run")) {
        if (!o.prompt) { fprintf(stderr, "b1u %s <file>\n", cmd); return 2; }
        b1u_program p;
        if (load_program_file(o.prompt, &p, err, sizeof err)) { fprintf(stderr, "b1u: %s\n", err); return 1; }
        if (!strcmp(cmd, "asm")) {
            b1u_buf b;
            b1u_buf_init(&b);
            b1u_program_save(&p, &b);
            const char *out = o.out ? o.out : "out.b1x";
            b1u_write_file(out, b.data, b.len);
            fprintf(stderr, "  assembled %d instructions -> %s (%zu bytes)\n", p.ncode, out, b.len);
            b1u_buf_free(&b);
        } else if (!strcmp(cmd, "disasm")) {
            b1u_buf b;
            b1u_buf_init(&b);
            b1u_disassemble(&p, &b);
            fwrite(b.data, 1, b.len, stdout);
            b1u_buf_free(&b);
        } else if (!strcmp(cmd, "verify")) {
            if (b1u_verify(&p, 0, err, sizeof err)) { printf("INVALID: %s\n", err); return 1; }
            uint8_t d[32];
            char hx[65];
            b1u_program_digest(&p, d);
            b1u_hex(d, 32, hx);
            printf("OK: %d instructions, %d constants, %d planes, sha256 %s\n", p.ncode, p.nconst, p.nplanes, hx);
        } else {
            b1u_engine *e = b1u_engine_new(o.w, o.h, o.threads);
            if (b1u_engine_set_program(e, &p, err, sizeof err)) { fprintf(stderr, "b1u: %s\n", err); return 1; }
            const char *out = o.out ? o.out : "b1u-run.png";
            if (b1u_export_png(e, out, o.t, err, sizeof err)) { fprintf(stderr, "b1u: %s\n", err); return 1; }
            b1u_fabric *f = b1u_engine_fabric(e);
            fprintf(stderr, "  ran %d instructions on %dx%d atoms in %.2f ms -> %s\n", p.ncode, f->w, f->h, f->stat_ms, out);
            b1u_engine_free(e);
        }
        b1u_program_free(&p);
        return 0;
    }
    if (!strcmp(cmd, "quantum")) {
        if (!o.prompt) { fprintf(stderr, "b1u quantum circuit.b1q\n"); return 2; }
        size_t n;
        uint8_t *d = b1u_read_file(o.prompt, &n);
        if (!d) { fprintf(stderr, "cannot read %s\n", o.prompt); return 1; }
        b1u_buf rep;
        b1u_buf_init(&rep);
        int rc = b1u_quantum_run((const char *)d, o.seed, o.threads, &rep, o.json, err, sizeof err);
        free(d);
        if (rc) { fprintf(stderr, "b1u: %s\n", err); return 1; }
        fwrite(rep.data, 1, rep.len, stdout);
        b1u_buf_free(&rep);
        return 0;
    }
    if (!strcmp(cmd, "serve")) return b1u_serve(o.host, o.port, o.w, o.h, o.threads, o.max_seconds);
    if (!strcmp(cmd, "inspect")) {
        if (!o.prompt) { fprintf(stderr, "b1u inspect image.png\n"); return 2; }
        return cmd_inspect(o.prompt);
    }
    if (!strcmp(cmd, "bench")) return cmd_bench(&o);
    if (!strcmp(cmd, "lexicon")) {
        static const char *cats[] = {"none", "stop", "colour", "shape", "composite", "material", "sky", "terrain", "water",
                                     "style", "camera", "weather", "mood", "animation", "number", "size", "motion-mode",
                                     "fight", "figure", "fog", "clouds", "speed", "framing", "motif", "quality", "flavour",
                                     "snow", "space", "voice"};
        int n = b1u_lex_count();
        for (int c = 2; c < (int)(sizeof cats / sizeof cats[0]); c++) {
            if (c == 25) continue;
            int first = 1;
            for (int i = 0; i < n; i++) {
                const lexrow *r = b1u_lex_at(i);
                if (r->cat != c) continue;
                if (first) printf("%s:", cats[c]);
                printf(" %s", r->w);
                first = 0;
            }
            if (!first) printf("\n");
        }
        return 0;
    }
    usage();
    return 2;
}
