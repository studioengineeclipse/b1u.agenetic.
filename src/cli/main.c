/*
 * b1u — command line interface for the B1U engine.
 */
#include <dirent.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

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
    const char *params_file;
    const char *param_kv[32];
    int nparam_kv;
    const char *dump_tensors;
    int px, py, limit;
    const char *corpus;     /* SYNTH: learned corpus pack */
    const char *guide_out;  /* SYNTH: also save the guide frame */
    b1u_synth_opts so;      /* SYNTH options, from the library defaults; flags set them as given */
    int from, to;           /* video: render only frames [from, to) (PNG sequences) */
} opts;

static void usage(void) {
    fprintf(stderr,
            "B1U %s — deterministic generative media engine on the B1U Atom Fabric\n\n"
            "usage: b1u <command> [args]\n\n"
            "  render  \"<prompt>\" [-o out.png] [-t sec]        render a still\n"
            "  video   \"<prompt>\" [-o out.avi|.gif|.y4m|dir/prefix] [-d sec] [--fps N] [--no-audio]\n"
            "  dataset prompts.txt -o dir [--seeds 1,2,3] [--rates 16,30] [-d sec] [--ext gif|avi|y4m]\n"
            "                                                     moving clips for every prompt x seed x rate, with\n"
            "                                                     manifest.jsonl (prompt, seed, fps, frames, sha256)\n"
            "  audio   \"<prompt>\" [-o out.wav] [-d sec]         music + foley for the prompt\n"
            "  voice   \"<romaji>\" [-o out.wav]                  Japanese formant voice\n"
            "  scene   \"<prompt>\" [-o out.b1s]                  print the compiled scene IR\n"
            "  compile \"<prompt>\" [-o out.b1x] [--asm out.b1a]  emit the atom program\n"
            "  asm     in.b1a [-o out.b1x]                        assemble\n"
            "  disasm  in.b1x                                     disassemble\n"
            "  verify  in.b1x|in.b1a                              static verification\n"
            "  run     in.b1x|in.b1a [-o out.png] [-t sec]        execute a raw atom program\n"
            "  quantum circuit.b1q [--json]                       quantum circuit on the fabric\n"
            "  serve   [--port 8080] [--host 127.0.0.1] [--corpus c.b1w]  live server (MJPEG streaming)\n"
            "  inspect image.png                                  image analysis on the fabric\n"
            "  bench                                              fabric throughput\n"
            "  svg     in.svg [-o out.png] [-w W] [-h H] [--scale s] [--slice] [--bg #rrggbb|none] [--info]\n"
            "                                                     draw an SVG with the native rasterizer\n"
            "  vectorize <image|video|dir>... -o out.svg|dir [--every s] [--max n] [--max-tokens n] [--device auto|cpu|cuda] [--png] [--check]\n"
            "                                                     trace pictures into SVG with Unlimited-SVG (docs/VECTOR.md)\n"
            "          --mode ink|line|color [--detail 0..1]     or with the native tracer: ink for anime frames, line for pencil\n"
            "  enlarge image... -o out.png|dir                    four times the size, redrawn sharp by a network trained on anime\n"
            "  animate scene.b1v | a.svg [b.svg ...] | dir  [-o out.avi|.gif|.y4m|dir/prefix] [-d s] [--fps N] [--hold s] [--fade s]\n"
            "          [--push zoom] [--audio \"prompt\"]       vector scenes and traced clips to video (render/video take them too)\n"
            "  inbetween key.svg|.png key.svg|.png [...] -o dir [--at 0,12,24] [--on 2] [--ease both|in|out|even] [--breakdown i]\n"
            "          [--chart 0.1,0.4,0.8] [--anticipate a] [--overshoot o] [--by auto|lines|carry] [--png] [--video out.gif]\n"
            "                                                     the drawings between key drawings: arcs, slow in and out\n"
            "  ground  a.svg b.svg c.svg [...] -o dir             what stands still in a shot's drawings, drawn once under all of them\n"
            "  lexicon                                            list bound concepts\n"
            "  params  \"<prompt>\" [-o p.b1w]                    resolved named parameters (PAINT)\n"
            "  trace   \"<prompt>\" --pixel X,Y [-t s] [--limit N] [-o t.b1w]  one atom's execution, value by value\n"
            "  learn   clip.mp4 [--tags \"caption words\"] img.png ... -o corpus.b1w [-w 960 -h 540] [--every 0.25] [--max N]\n"
            "                                                     learn a pixel corpus (the weights of SYNTH)\n"
            "  tensor  info|stats f.b1w | diff a.b1w b.b1w | convert in.b1w out.b1w f32|f16|u8\n"
            "          | png f.b1w name out.png                  inspect / convert tensor packs\n"
            "  version\n\n"
            "common: -w W -h H --seed N --threads N --scene file.b1s --program file.b1a|.b1x --quality 0|1|2\n"
            "params: --params p.b1w  --param name=v[,v,v,v] (repeatable)\n"
            "synth:  --corpus c.b1w [--k N] [--iters rounds] [--structure v] [--blur px] [--coherence v]\n"
            "        [--place v] [--subject v] [--chroma v] [--energy v] [--anchor v] [--plate auto|v] [--fill-holes] [--grade v] [--sharp v] [--synth-mix v] [--guide g.png]\n"
            "        generate the final pixels from a learned corpus (render, video, serve)\n"
            "debug:  --dump-planes prefix | --dump-tensors f.b1w (render), B1U_PROFILE=1, B1U_POISON=1, B1U_DEBUG_REGS=1\n",
            b1u_version());
}

/* a numeric option value: the whole string must be a number within [lo, hi] */
static float num(const char *flag, const char *v, float lo, float hi) {
    char *end;
    float x = strtof(v, &end);
    if (end == v || *end || !(x >= lo && x <= hi)) {
        fprintf(stderr, "b1u: %s expects a number in [%g, %g], got '%s'\n", flag, (double)lo, (double)hi, v);
        exit(2);
    }
    return x;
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
        else if (!strcmp(a, "--params")) o->params_file = NEXT();
        else if (!strcmp(a, "--dump-tensors")) o->dump_tensors = NEXT();
        else if (!strcmp(a, "--pixel")) {
            if (sscanf(NEXT(), "%d,%d", &o->px, &o->py) != 2) { fprintf(stderr, "--pixel expects X,Y\n"); return -1; }
        } else if (!strcmp(a, "--limit")) o->limit = atoi(NEXT());
        else if (!strcmp(a, "--corpus")) o->corpus = NEXT();
        else if (!strcmp(a, "--guide")) o->guide_out = NEXT();
        else if (b1u_synth_opt_arity(a) >= 0) { /* synth options: the library's parser, as every binding's */
            const char *v = b1u_synth_opt_arity(a) ? NEXT() : NULL;
            char e[192];
            if (b1u_synth_opt_set(&o->so, a, v, e, sizeof e)) { fprintf(stderr, "b1u: %s\n", e); exit(2); }
        }
        else if (!strcmp(a, "--from")) o->from = (int)num(a, NEXT(), 0, 1e7f);
        else if (!strcmp(a, "--to")) o->to = (int)num(a, NEXT(), 1, 1e7f);
        else if (!strcmp(a, "--param")) {
            const char *kv = NEXT();
            if (o->nparam_kv < 32) o->param_kv[o->nparam_kv++] = kv;
        }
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

/* named parameter overrides from a .b1w pack and/or --param name=v,... into the scene */
static int apply_overrides(const opts *o, b1u_scene *s, char *err, size_t errn) {
    if (o->params_file) {
        b1u_tpack pk;
        if (b1u_tpack_load(&pk, o->params_file, err, errn)) return -1;
        for (int i = 0; i < pk.n; i++) {
            const b1u_tensor *t = &pk.t[i];
            size_t n = b1u_tensor_numel(t);
            const char *nm = t->name;
            if (!strncmp(nm, "param.", 6)) nm += 6; /* snapshots prefix their parameters */
            else if (strchr(nm, '.') == NULL || !strncmp(nm, "plane.", 6) || !strncmp(nm, "frame.", 6) ||
                     !strncmp(nm, "program.", 8) || !strcmp(nm, "uniforms"))
                continue;
            if (n < 1 || n > 4) continue;
            float v[4];
            for (size_t k = 0; k < n; k++) v[k] = b1u_tensor_get(t, k);
            if (b1u_scene_param_set(s, nm, (int)n, v)) { snprintf(err, errn, "too many parameters"); b1u_tpack_free(&pk); return -1; }
        }
        b1u_tpack_free(&pk);
    }
    for (int i = 0; i < o->nparam_kv; i++) {
        const char *kv = o->param_kv[i];
        const char *eq = strchr(kv, '=');
        if (!eq || eq == kv || eq - kv >= 40) { snprintf(err, errn, "--param expects name=v[,v...], got '%s'", kv); return -1; }
        char nm[40];
        memcpy(nm, kv, (size_t)(eq - kv));
        nm[eq - kv] = 0;
        float v[4];
        int n = 0;
        const char *q = eq + 1;
        while (*q && n < 4) {
            char *end;
            v[n] = strtof(q, &end);
            if (end == q) break;
            n++;
            q = *end == ',' ? end + 1 : end;
        }
        if (n < 1 || *q) { snprintf(err, errn, "--param %s: expected 1-4 comma-separated numbers", nm); return -1; }
        if (b1u_scene_param_set(s, nm, n, v)) { snprintf(err, errn, "too many parameters"); return -1; }
    }
    if (s->mode == B1U_MODE_PAINT)
        for (int i = 0; i < s->nparams; i++) {
            int k = b1u_paint_param_known(s, s->params[i].name);
            if (!k) fprintf(stderr, "  warning: parameter '%s' is not used by this template (see `b1u params`)\n", s->params[i].name);
            else if (k != s->params[i].n)
                fprintf(stderr, "  warning: parameter '%s' has %d component(s), expected %d\n", s->params[i].name, s->params[i].n, k);
        }
    return 0;
}

/* ------------------------------------------------------------------ SYNTH */

typedef struct {
    b1u_synth *s;
    const char *guide_out;
} cli_synth;
static cli_synth g_synth;

static int cli_post(void *u, uint8_t *rgb, const float *subject, int w, int h, float t, int frame, char *err, size_t errn) {
    cli_synth *c = u;
    if (c->guide_out) {
        b1u_buf pb;
        b1u_buf_init(&pb);
        b1u_png_encode(rgb, w, h, 3, 6, NULL, 0, &pb);
        b1u_write_file(c->guide_out, pb.data, pb.len);
        b1u_buf_free(&pb);
        fprintf(stderr, "  guide frame -> %s\n", c->guide_out);
        c->guide_out = NULL;
    }
    return b1u_synth_post(c->s, rgb, subject, w, h, t, frame, err, errn);
}

static int attach_synth(b1u_engine *e, const opts *o, char *err, size_t errn) {
    if (!o->corpus) return 0;
    b1u_tpack pk;
    if (b1u_tpack_load(&pk, o->corpus, err, errn)) return -1;
    b1u_synth_opts so = o->so;
    so.threads = o->threads;
    so.seed = b1u_synth_seed_for(o->seed);
    g_synth.s = b1u_synth_new(&pk, &so, err, errn);
    const b1u_tensor *fr = b1u_tpack_find(&pk, "frames");
    char src[256];
    if (g_synth.s)
        fprintf(stderr, "  synth: corpus %s, %u frames %ux%u (%s), k=%d\n", o->corpus, fr->shape[0], fr->shape[2], fr->shape[1],
                b1u_meta_get(pk.meta, "sources", src, sizeof src) ? src : "?", so.k);
    b1u_tpack_free(&pk);
    if (!g_synth.s) return -1;
    g_synth.guide_out = o->guide_out;
    const b1u_scene *sc = b1u_engine_scene(e);
    b1u_synth_set_prompt(g_synth.s, o->prompt ? o->prompt : sc ? sc->prompt : NULL);
    b1u_engine_set_post(e, cli_post, &g_synth);
    return 0;
}

static void report_synth(void) {
    if (!g_synth.s) return;
    b1u_synth_stats st;
    b1u_synth_get_stats(g_synth.s, &st);
    fprintf(stderr, "  synth: %.1f ms, %.2f G lane-ops, mean patch error %.5f, coherence %.1f%% (detail %.1f%%), corpus frames",
            st.ms, (double)st.lane_ops / 1e9, st.mean_err, st.coherence * 100.0, st.coherence_detail * 100.0);
    for (int i = 0; i < st.k; i++) fprintf(stderr, " %d%s", st.chosen[i], i >= st.k - st.nsubj ? "(subject)" : "");
    fputc('\n', stderr);
}

static int cmd_learn(int argc, char **argv) {
    const char *out = "corpus.b1w";
    int w = 960, h = 540, mx = 0;
    float every = 0.25f;
    const char *paths[256], *tags[256];
    int np = 0;
    for (int i = 0; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "-o") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(a, "-w") && i + 1 < argc) w = atoi(argv[++i]);
        else if (!strcmp(a, "-h") && i + 1 < argc) h = atoi(argv[++i]);
        else if (!strcmp(a, "--every") && i + 1 < argc) every = strtof(argv[++i], NULL);
        else if (!strcmp(a, "--max") && i + 1 < argc) mx = atoi(argv[++i]);
        else if (!strcmp(a, "--tags") && i + 1 < argc) {
            if (!np) { fprintf(stderr, "learn: --tags captions the file before it\n"); return 2; }
            tags[np - 1] = argv[++i];
        }
        else if (a[0] == '-' && a[1]) { fprintf(stderr, "learn: unknown option %s\n", a); return 2; }
        else if (np < 256) { tags[np] = NULL; paths[np++] = a; }
    }
    if (!np) { fprintf(stderr, "b1u learn video.mp4|image.png ... -o corpus.b1w [-w W -h H] [--every s] [--max N]\n"); return 2; }
    b1u_tpack pk;
    b1u_tpack_init(&pk);
    char err[512] = {0};
    double t0 = b1u_now_ms();
    if (b1u_corpus_learn(paths, tags, np, w, h, every, mx, &pk, err, sizeof err)) {
        fprintf(stderr, "b1u: %s\n", err);
        b1u_tpack_free(&pk);
        return 1;
    }
    if (b1u_tpack_save(&pk, out)) { fprintf(stderr, "b1u: cannot write %s\n", out); b1u_tpack_free(&pk); return 1; }
    const b1u_tensor *fr = b1u_tpack_find(&pk, "frames");
    const b1u_tensor *so = b1u_tpack_find(&pk, "source");
    int per[256] = {0};
    for (uint32_t i = 0; i < fr->shape[0]; i++) per[((int32_t *)so->data)[i * 2]]++;
    for (int i = 0; i < np; i++) fprintf(stderr, "  %4d frames  %s%s%s%s\n", per[i], paths[i], tags[i] ? "  [" : "", tags[i] ? tags[i] : "", tags[i] ? "]" : "");
    fprintf(stderr, "  wrote %s: %u frames at %dx%d (%.1f MB) in %.1f s\n", out, fr->shape[0], w, h,
            (double)b1u_tensor_nbytes(fr) / 1e6, (b1u_now_ms() - t0) / 1000.0);
    b1u_tpack_free(&pk);
    return 0;
}

static b1u_engine *make_engine_core(opts *o, char *err, size_t errn);
static b1u_engine *make_engine(opts *o, char *err, size_t errn) {
    b1u_engine *e = make_engine_core(o, err, errn);
    if (e && attach_synth(e, o, err, errn)) {
        b1u_engine_free(e);
        return NULL;
    }
    return e;
}

static b1u_engine *make_engine_core(opts *o, char *err, size_t errn) {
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
        if (rc == 0) rc = apply_overrides(o, s, err, errn);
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
    int rc = apply_overrides(o, s, err, errn);
    if (rc == 0) rc = b1u_engine_set_scene(e, s, err, errn);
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

/* ------------------------------------------------------------------ tensor packs */

static void print_tensor_row(const b1u_tensor *t) {
    char sh[64], hx[65];
    uint8_t d[32];
    b1u_tensor_shape_str(t, sh, sizeof sh);
    b1u_tensor_digest(t, d);
    b1u_hex(d, 32, hx);
    b1u_tstats st;
    b1u_tensor_stats(t, &st);
    printf("  %-22s %-4s %-16s min %-11.6g max %-11.6g mean %-11.6g std %-10.4g", t->name, b1u_dtype_name(t->dtype), sh, st.min,
           st.max, st.mean, st.std);
    if (st.nan || st.inf) printf(" nan %zu inf %zu", st.nan, st.inf);
    printf(" sha %.12s\n", hx);
}

static int cmd_tensor(int argc, char **argv) {
    char err[256];
    if (argc < 2) {
        fprintf(stderr, "b1u tensor info|stats f.b1w | diff a.b1w b.b1w | convert in.b1w out.b1w f32|f16|u8 | png f.b1w name out.png\n");
        return 2;
    }
    const char *sub = argv[0];
    b1u_tpack a, b;
    if (b1u_tpack_load(&a, argv[1], err, sizeof err)) { fprintf(stderr, "b1u: %s: %s\n", argv[1], err); return 1; }
    int rc = 0;
    if (!strcmp(sub, "info") || !strcmp(sub, "stats")) {
        size_t bytes = 0;
        for (int i = 0; i < a.n; i++) bytes += b1u_tensor_nbytes(&a.t[i]);
        printf("%s: %d tensors, %zu payload bytes, seal verified\n", argv[1], a.n, bytes);
        if (a.meta[0]) {
            printf("meta:\n");
            for (const char *q = a.meta; *q;) {
                const char *e = strchr(q, '\n');
                int l = e ? (int)(e - q) : (int)strlen(q);
                printf("  %.*s\n", l, q);
                q = e ? e + 1 : q + l;
            }
        }
        for (int i = 0; i < a.n; i++) {
            print_tensor_row(&a.t[i]);
            if (!strcmp(sub, "stats")) {
                b1u_tstats st;
                b1u_tensor_stats(&a.t[i], &st);
                uint64_t mx = 1;
                for (int k = 0; k < 32; k++) if (st.hist[k] > mx) mx = st.hist[k];
                printf("    histogram ");
                static const char *bars[] = {" ", ".", ":", "-", "=", "+", "*", "#"};
                for (int k = 0; k < 32; k++) printf("%s", bars[st.hist[k] ? 1 + (int)(6.0 * st.hist[k] / (double)mx) : 0]);
                printf("  zeros %zu\n", st.zero);
            }
        }
    } else if (!strcmp(sub, "diff")) {
        if (argc < 3) { fprintf(stderr, "b1u tensor diff a.b1w b.b1w\n"); b1u_tpack_free(&a); return 2; }
        if (b1u_tpack_load(&b, argv[2], err, sizeof err)) { fprintf(stderr, "b1u: %s: %s\n", argv[2], err); b1u_tpack_free(&a); return 1; }
        int identical = 1;
        for (int i = 0; i < a.n; i++) {
            const b1u_tensor *tb = b1u_tpack_find(&b, a.t[i].name);
            if (!tb) { printf("  %-22s only in %s\n", a.t[i].name, argv[1]); identical = 0; continue; }
            b1u_tdiff d;
            if (b1u_tensor_diff(&a.t[i], tb, &d)) { printf("  %-22s shape mismatch\n", a.t[i].name); identical = 0; continue; }
            if (!d.ndiff) { printf("  %-22s bit-identical (%zu elements)\n", a.t[i].name, d.n); continue; }
            identical = 0;
            printf("  %-22s %zu/%zu differ  max|d| %.6g at %zu  rms %.6g  max ulp %lld\n", a.t[i].name, d.ndiff, d.n, d.max_abs, d.worst,
                   d.rms, (long long)d.max_ulp);
        }
        for (int i = 0; i < b.n; i++)
            if (!b1u_tpack_find(&a, b.t[i].name)) { printf("  %-22s only in %s\n", b.t[i].name, argv[2]); identical = 0; }
        printf("%s\n", identical ? "packs are numerically identical" : "packs differ");
        rc = identical ? 0 : 3;
        b1u_tpack_free(&b);
    } else if (!strcmp(sub, "convert")) {
        int dt = argc >= 4 ? b1u_dtype_parse(argv[3]) : -1;
        if (argc < 4 || dt < 0) { fprintf(stderr, "b1u tensor convert in.b1w out.b1w f32|f16|u8|i32\n"); b1u_tpack_free(&a); return 2; }
        b1u_tpack_init(&b);
        memcpy(b.meta, a.meta, sizeof b.meta);
        for (int i = 0; i < a.n; i++) {
            const b1u_tensor *src = &a.t[i];
            /* only floating tensors change type; bytes (program, frame) stay exact */
            int to = (src->dtype == B1U_DT_F32 || src->dtype == B1U_DT_F16) ? dt : src->dtype;
            b1u_tensor *dst = b1u_tpack_add(&b, src->name, B1U_DT_F32, 0, NULL);
            b1u_tensor_free(dst);
            b1u_tensor_convert(src, dst, to);
            b1u_tdiff d;
            b1u_tensor_diff(src, dst, &d);
            printf("  %-22s %s -> %s  max|err| %.6g  rms %.6g  max ulp %lld\n", src->name, b1u_dtype_name(src->dtype), b1u_dtype_name(to),
                   d.max_abs, d.rms, (long long)d.max_ulp);
        }
        if (b1u_tpack_save(&b, argv[2])) { fprintf(stderr, "b1u: cannot write %s\n", argv[2]); rc = 1; }
        b1u_tpack_free(&b);
    } else if (!strcmp(sub, "png")) {
        if (argc < 4) { fprintf(stderr, "b1u tensor png f.b1w name out.png\n"); b1u_tpack_free(&a); return 2; }
        const b1u_tensor *t = b1u_tpack_find(&a, argv[2]);
        if (!t || t->rank < 2 || (t->rank == 3 && t->shape[2] != 3) || t->rank > 3) {
            fprintf(stderr, "b1u: '%s' is not a [H,W] or [H,W,3] tensor in %s\n", argv[2], argv[1]);
            b1u_tpack_free(&a);
            return 1;
        }
        int h = (int)t->shape[0], w = (int)t->shape[1], ch = t->rank == 3 ? 3 : 1;
        size_t n = (size_t)w * h;
        b1u_tstats st;
        b1u_tensor_stats(t, &st);
        int raw = t->dtype == B1U_DT_U8 && t->qscale == 1.0f && t->qzero == 0.0f;
        double lo = raw ? 0 : st.min, sc = raw ? 1 : (st.max > st.min ? 255.0 / (st.max - st.min) : 0);
        uint8_t *g = malloc(n * 3);
        for (size_t i = 0; i < n; i++)
            for (int c = 0; c < 3; c++) {
                float v = b1u_tensor_get(t, i * ch + (ch == 3 ? c : 0));
                double q = isfinite(v) ? (v - lo) * sc : 0;
                g[i * 3 + c] = (uint8_t)(q < 0 ? 0 : q > 255 ? 255 : q + 0.5);
            }
        b1u_buf pb;
        b1u_buf_init(&pb);
        b1u_png_encode(g, w, h, 3, 6, NULL, 0, &pb);
        rc = b1u_write_file(argv[3], pb.data, pb.len) ? 1 : 0;
        if (!rc) fprintf(stderr, "  wrote %s (%dx%d, %s mapped [%g, %g] -> [0, 255])\n", argv[3], w, h, t->name, raw ? 0.0 : st.min, raw ? 255.0 : st.max);
        b1u_buf_free(&pb);
        free(g);
    } else {
        fprintf(stderr, "b1u tensor: unknown subcommand '%s'\n", sub);
        rc = 2;
    }
    b1u_tpack_free(&a);
    return rc;
}

/* ------------------------------------------------------------------ atom trace */

static void fmt_operand(const b1u_program *p, int kind, int v, char *o, size_t n) {
    o[0] = 0;
    switch (kind) {
    case K_DREG: snprintf(o, n, "r%d", v); break;
    case K_SLOT:
        if (v < B1U_SLOT_UNIFORM) snprintf(o, n, "r%d", v);
        else if (v < B1U_SLOT_CONST) {
            const char *nm = b1u_uniform_name(v - B1U_SLOT_UNIFORM);
            if (nm) snprintf(o, n, "@%s", nm); else snprintf(o, n, "@u%d", v - B1U_SLOT_UNIFORM);
        } else if (v - B1U_SLOT_CONST < p->nconst) snprintf(o, n, "#%.6g", (double)p->consts[v - B1U_SLOT_CONST]);
        else snprintf(o, n, "#?%d", v);
        break;
    case K_PLANE: snprintf(o, n, "p%d", v); break;
    case K_INT: snprintf(o, n, "%d", (int16_t)v); break;
    case K_LABEL: snprintf(o, n, "@pc%d", v); break;
    case K_KREG: snprintf(o, n, "k%d", v); break;
    }
}

static void fmt_ins(const b1u_program *p, const b1u_trace_rec *r, char *o, size_t n) {
    const b1u_opinfo *oi = &b1u_ops[r->op];
    if (r->op == B1U_OP_ATTR) {
        static const char *an[] = {"x", "y", "u", "v", "index", "sx", "sy", "lane"};
        snprintf(o, n, "attr r%d, %s", r->dst, r->a < 8 ? an[r->a] : "?");
        return;
    }
    int k = snprintf(o, n, "%s", oi->name);
    const int kinds[4] = {oi->kd, oi->ka, oi->kb, oi->kc}, vals[4] = {r->dst, r->a, r->b, r->c};
    int first = 1;
    for (int i = 0; i < 4 && k < (int)n; i++) {
        if (kinds[i] == K_NONE) continue;
        char t[48];
        fmt_operand(p, kinds[i], vals[i], t, sizeof t);
        k += snprintf(o + k, n - (size_t)k, "%s%s", first ? " " : ", ", t);
        first = 0;
    }
}

static int cmd_trace(opts *o) {
    char err[512];
    b1u_engine *e = make_engine(o, err, sizeof err);
    if (!e) { fprintf(stderr, "b1u: %s\n", err); return 1; }
    const b1u_program *p = b1u_engine_program(e);
    b1u_fabric *f = b1u_engine_fabric(e);
    int x = o->px >= 0 ? o->px : o->w / 2, y = o->py >= 0 ? o->py : o->h / 2;
    if (x >= o->w || y >= o->h) { fprintf(stderr, "b1u: pixel %d,%d outside %dx%d\n", x, y, o->w, o->h); b1u_engine_free(e); return 1; }
    b1u_trace tr = {x, y, 1 << 21, 0, 0, NULL};
    tr.rec = malloc(sizeof(b1u_trace_rec) * (size_t)tr.cap);
    f->trace = &tr;
    const b1u_scene *sc = b1u_engine_scene(e);
    int rc = b1u_engine_render(e, o->t, b1u_engine_frame_at(e, o->t), NULL, err, sizeof err);
    f->trace = NULL;
    if (rc) { fprintf(stderr, "b1u: %s\n", err); free(tr.rec); b1u_engine_free(e); return 1; }
    int limit = o->limit > 0 ? o->limit : (o->limit == 0 ? 60 : tr.n);
    printf("atom (%d, %d) of %dx%d at t=%g: %d instructions executed%s\n\n", x, y, o->w, o->h, (double)o->t, tr.n,
           tr.dropped ? " (trace capacity reached)" : "");
    printf("%6s %4s %6s  %-40s %13s %13s %13s   %-15s %s\n", "step", "pass", "pc", "instruction", "a", "b", "c", "result", "bits");
    long first_bad = -1, taken = 0, skipped_pcs = 0, scal = 0;
    long per_pass[16] = {0}, per_op[B1U_OP_COUNT] = {0};
    for (int i = 0; i < tr.n; i++) {
        const b1u_trace_rec *r = &tr.rec[i];
        const b1u_opinfo *oi = &b1u_ops[r->op];
        per_pass[r->pass < 16 ? r->pass : 15]++;
        per_op[r->op]++;
        if (r->uniform) scal++;
        int is_branch = oi->ka == K_LABEL || oi->kb == K_LABEL || r->op == B1U_OP_RET;
        if (is_branch && r->next != r->pc + 1) {
            taken++;
            if (r->next > r->pc) skipped_pcs += r->next - r->pc - 1;
        }
        int writes = oi->kd == K_DREG || oi->kd == K_PLANE;
        if (first_bad < 0 && writes && !isfinite(r->vd)) first_bad = i;
        if (i >= limit && !(first_bad == i)) continue;
        char ins[96], va[24] = "", vb[24] = "", vc[24] = "", res[40] = "", bits[16] = "";
        fmt_ins(p, r, ins, sizeof ins);
        if (oi->ka == K_SLOT) snprintf(va, sizeof va, "%.7g", (double)r->va);
        if (oi->kb == K_SLOT) snprintf(vb, sizeof vb, "%.7g", (double)r->vb);
        if (oi->kc == K_SLOT) snprintf(vc, sizeof vc, "%.7g", (double)r->vc);
        if (writes) {
            snprintf(res, sizeof res, "%.9g%s", (double)r->vd, r->uniform ? " *" : "");
            snprintf(bits, sizeof bits, "%08x", b1u_f32_bits(r->vd));
        } else if (is_branch) {
            snprintf(res, sizeof res, r->next != r->pc + 1 ? "-> pc %d" : "falls through", r->next);
        }
        printf("%6d %4d %6d  %-40.40s %13s %13s %13s   %-15s %s%s\n", i, r->pass, r->pc, ins, va, vb, vc, res, bits,
               first_bad == i ? "   <- first non-finite value" : "");
        if (i == limit - 1 && tr.n > limit) printf("   ... %d more (use --limit N, or --limit -1 for all)\n", tr.n - limit);
    }
    printf("\nsummary\n  executed per pass:");
    for (int k = 0; k < 16; k++) if (per_pass[k]) printf(" [%d] %ld", k, per_pass[k]);
    printf("\n  results computed once per tile (scalarised): %ld of %d (%.1f%%)\n", scal, tr.n, tr.n ? 100.0 * scal / tr.n : 0.0);
    printf("  branches taken: %ld, instructions skipped by them: %ld\n", taken, skipped_pcs);
    printf("  program: %d instructions; this atom executed %d (%.1f%% of the program length)\n", p->ncode, tr.n,
           p->ncode ? 100.0 * tr.n / p->ncode : 0.0);
    printf("  top opcodes:");
    for (int k = 0; k < 8; k++) {
        int best = -1;
        for (int q = 0; q < B1U_OP_COUNT; q++) if (per_op[q] && (best < 0 || per_op[q] > per_op[best])) best = q;
        if (best < 0) break;
        printf(" %s %ld", b1u_ops[best].name, per_op[best]);
        per_op[best] = 0;
    }
    printf("\n  first non-finite result: %s", first_bad < 0 ? "none" : "");
    if (first_bad >= 0) printf("step %ld (pc %d)", first_bad, tr.rec[first_bad].pc);
    printf("\n  planes at this atom:");
    float *pl = malloc(sizeof(float) * (size_t)o->w * o->h);
    for (int k = 0; k < f->nplanes; k++) {
        b1u_fabric_read_plane(f, k, pl);
        printf("%s p%d=%.6g", k % 8 == 0 && k ? "\n                       " : "", k, (double)pl[y * o->w + x]);
    }
    printf("\n");
    free(pl);
    if (o->out) {
        b1u_tpack pk;
        b1u_tpack_init(&pk);
        uint32_t n1[1] = {(uint32_t)tr.n}, n3[2] = {(uint32_t)tr.n, 3};
        b1u_tensor *tpc = b1u_tpack_add(&pk, "trace.pc", B1U_DT_I32, 1, n1);
        b1u_tensor *tnx = b1u_tpack_add(&pk, "trace.next", B1U_DT_I32, 1, n1);
        b1u_tensor *top = b1u_tpack_add(&pk, "trace.op", B1U_DT_I32, 1, n1);
        b1u_tensor *tps = b1u_tpack_add(&pk, "trace.pass", B1U_DT_I32, 1, n1);
        b1u_tensor *tun = b1u_tpack_add(&pk, "trace.uniform", B1U_DT_U8, 1, n1);
        b1u_tensor *tvo = b1u_tpack_add(&pk, "trace.operands", B1U_DT_F32, 2, n3);
        b1u_tensor *tvr = b1u_tpack_add(&pk, "trace.result", B1U_DT_F32, 1, n1);
        for (int i = 0; i < tr.n; i++) {
            const b1u_trace_rec *r = &tr.rec[i];
            ((int32_t *)tpc->data)[i] = r->pc;
            ((int32_t *)tnx->data)[i] = r->next;
            ((int32_t *)top->data)[i] = r->op;
            ((int32_t *)tps->data)[i] = r->pass;
            ((uint8_t *)tun->data)[i] = r->uniform;
            float *v = (float *)tvo->data + 3 * (size_t)i;
            v[0] = r->va;
            v[1] = r->vb;
            v[2] = r->vc;
            ((float *)tvr->data)[i] = r->vd;
        }
        b1u_buf pb;
        b1u_buf_init(&pb);
        b1u_program_save(p, &pb);
        uint32_t np[1] = {(uint32_t)pb.len};
        memcpy(b1u_tpack_add(&pk, "program.b1x", B1U_DT_U8, 1, np)->data, pb.data, pb.len);
        b1u_buf_free(&pb);
        char tmp[64];
        b1u_tpack_meta(&pk, "generator", "b1u " B1U_VERSION_STRING);
        b1u_tpack_meta(&pk, "kind", "atom-trace");
        if (sc) b1u_tpack_meta(&pk, "prompt", sc->prompt);
        snprintf(tmp, sizeof tmp, "%d,%d", x, y);
        b1u_tpack_meta(&pk, "atom", tmp);
        snprintf(tmp, sizeof tmp, "%.9g", (double)o->t);
        b1u_tpack_meta(&pk, "t", tmp);
        if (b1u_tpack_save(&pk, o->out)) { fprintf(stderr, "b1u: cannot write %s\n", o->out); rc = 1; }
        else fprintf(stderr, "  wrote %s: %d trace records as tensors\n", o->out, tr.n);
        b1u_tpack_free(&pk);
    }
    free(tr.rec);
    b1u_engine_free(e);
    return rc;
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

/* `b1u dataset`: every prompt (one per line, # comments) x seed x frame rate as a moving clip,
 * plus manifest.jsonl describing each one. Clips are deterministic: the manifest's SHA-256
 * values reproduce exactly on any machine and thread count. */
static void json_str(FILE *f, const char *s) {
    fputc('"', f);
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') fprintf(f, "\\%c", c);
        else if (c < 0x20) fprintf(f, "\\u%04x", c);
        else fputc(c, f);
    }
    fputc('"', f);
}

static int parse_list(const char *s, double *v, int max) {
    int n = 0;
    while (s && *s && n < max) {
        char *end;
        v[n] = strtod(s, &end);
        if (end == s) return -1;
        n++;
        s = *end == ',' ? end + 1 : end;
        if (*end && *end != ',') return -1;
    }
    return n;
}

static int cmd_dataset(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "b1u dataset prompts.txt -o dir [--seeds 1,2,3] [--rates 16,30] [-d sec] [--ext gif|avi|y4m] [-w W -h H]\n");
        return 2;
    }
    const char *list = argv[2], *seeds_s = "1", *rates_s = "16,30", *ext = "gif";
    char **rest = malloc(sizeof(char *) * (size_t)(argc + 1));
    int nr = 0;
    rest[nr++] = argv[0];
    rest[nr++] = argv[1];
    for (int i = 3; i < argc; i++) {
        if (!strcmp(argv[i], "--seeds") && i + 1 < argc) seeds_s = argv[++i];
        else if (!strcmp(argv[i], "--rates") && i + 1 < argc) rates_s = argv[++i];
        else if (!strcmp(argv[i], "--ext") && i + 1 < argc) ext = argv[++i];
        else rest[nr++] = argv[i];
    }
    opts o;
    memset(&o, 0, sizeof o);
    b1u_synth_defaults(&o.so);
    o.to = -1;
    o.w = 640;
    o.h = 360;
    o.fps = 30;
    o.dur = 4;
    o.quality = -1;
    if (parse(nr, rest, 2, &o)) { free(rest); return 2; }
    free(rest);
    if (o.prompt) { fprintf(stderr, "b1u dataset: unexpected argument \"%s\"\n", o.prompt); return 2; }
    if (!o.out) { fprintf(stderr, "b1u dataset: -o dir is required\n"); return 2; }
    int fmt = !strcmp(ext, "gif") ? B1U_FMT_GIF : !strcmp(ext, "avi") ? B1U_FMT_AVI : !strcmp(ext, "y4m") ? B1U_FMT_Y4M : -1;
    if (fmt < 0) { fprintf(stderr, "b1u dataset: --ext must be gif, avi or y4m\n"); return 2; }
    double seeds[64], rates[16];
    int ns = parse_list(seeds_s, seeds, 64), nf = parse_list(rates_s, rates, 16);
    if (ns <= 0 || nf <= 0) { fprintf(stderr, "b1u dataset: --seeds and --rates take comma-separated numbers\n"); return 2; }
    for (int k = 0; k < nf; k++)
        if (rates[k] <= 0 || rates[k] > 120) { fprintf(stderr, "b1u dataset: frame rates must be in (0, 120]\n"); return 2; }
    size_t n;
    uint8_t *txt = b1u_read_file(list, &n);
    if (!txt) { fprintf(stderr, "b1u dataset: cannot read %s\n", list); return 1; }
    char *buf = malloc(n + 1);
    memcpy(buf, txt, n);
    buf[n] = 0;
    free(txt);
    mkdir(o.out, 0755);
    char mp[1024];
    snprintf(mp, sizeof mp, "%s/manifest.jsonl", o.out);
    FILE *man = fopen(mp, "w");
    if (!man) { fprintf(stderr, "b1u dataset: cannot write %s\n", mp); free(buf); return 1; }
    int idx = 0, rc = 0;
    double t0 = b1u_now_ms();
    for (char *line = strtok(buf, "\n"); line && rc == 0; line = strtok(NULL, "\n")) {
        while (*line == ' ' || *line == '\t') line++;
        size_t L = strlen(line);
        while (L && (line[L - 1] == '\r' || line[L - 1] == ' ' || line[L - 1] == '\t')) line[--L] = 0;
        if (!L || line[0] == '#') continue;
        /* a short slug from the prompt's words names the files */
        char slug[40];
        int sl = 0;
        for (const char *c = line; *c && sl < 32; c++) {
            if ((*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9')) slug[sl++] = *c;
            else if (*c >= 'A' && *c <= 'Z') slug[sl++] = (char)(*c - 'A' + 'a');
            else if (sl && slug[sl - 1] != '_') slug[sl++] = '_';
        }
        while (sl && slug[sl - 1] == '_') sl--;
        slug[sl] = 0;
        for (int si = 0; si < ns && rc == 0; si++) {
            char err[512] = {0};
            o.prompt = line;
            o.seed = (uint64_t)seeds[si];
            b1u_engine *e = make_engine(&o, err, sizeof err);
            if (!e) { fprintf(stderr, "b1u dataset: %s\n", err); rc = 1; break; }
            for (int fi = 0; fi < nf && rc == 0; fi++) {
                char fn[1024], path[2048];
                snprintf(fn, sizeof fn, "%03d_%s_s%llu_%gfps.%s", idx, slug, (unsigned long long)o.seed, rates[fi], ext);
                snprintf(path, sizeof path, "%s/%s", o.out, fn);
                if (b1u_export_video(e, path, fmt, o.dur, (float)rates[fi], fmt == B1U_FMT_AVI, NULL, NULL, err, sizeof err)) {
                    fprintf(stderr, "b1u dataset: %s\n", err);
                    rc = 1;
                    break;
                }
                size_t fl;
                uint8_t *fd = b1u_read_file(path, &fl);
                uint8_t dg[32];
                b1u_sha256 h;
                b1u_sha256_init(&h);
                b1u_sha256_update(&h, fd, fl);
                b1u_sha256_final(&h, dg);
                free(fd);
                fprintf(man, "{\"file\": ");
                json_str(man, fn);
                fprintf(man, ", \"prompt\": ");
                json_str(man, line);
                fprintf(man, ", \"seed\": %llu, \"fps\": %g, \"frames\": %d, \"duration\": %g, \"w\": %d, \"h\": %d, \"bytes\": %zu, \"sha256\": \"",
                        (unsigned long long)o.seed, rates[fi], b1u_video_frames(o.dur, (float)rates[fi]), (double)o.dur, o.w, o.h, fl);
                for (int k = 0; k < 32; k++) fprintf(man, "%02x", dg[k]);
                fprintf(man, "\", \"bound\": ");
                json_str(man, b1u_engine_scene(e)->bound);
                fprintf(man, "}\n");
                fflush(man);
                fprintf(stderr, "  %s (%d frames)\n", fn, b1u_video_frames(o.dur, (float)rates[fi]));
            }
            b1u_engine_free(e);
        }
        idx++;
    }
    fclose(man);
    free(buf);
    if (rc == 0) fprintf(stderr, "  wrote %s: %d prompts in %.1f s\n", mp, idx, (b1u_now_ms() - t0) / 1000.0);
    return rc;
}

static int cmp_str(const void *a, const void *b) { return strcmp(*(const char *const *)a, *(const char *const *)b); }

static int is_image_name(const char *p) {
    const char *d = strrchr(p, '.');
    if (!d) return 0;
    static const char *ext[] = {".png", ".jpg", ".jpeg", ".webp", ".bmp", ".PNG", ".JPG", ".JPEG"};
    for (size_t i = 0; i < sizeof ext / sizeof ext[0]; i++) if (!strcmp(d, ext[i])) return 1;
    return 0;
}

/* render an SVG to a PNG at its own size (the traced image's size) */
static int svg_preview(const char *svg, const char *png) {
    char err[256];
    b1u_svg *s = b1u_svg_load(svg, err, sizeof err);
    if (!s) return -1;
    b1u_svg_info inf;
    b1u_svg_stats(s, &inf);
    int w = (int)(inf.width + 0.5f), h = (int)(inf.height + 0.5f);
    if (w < 1 || h < 1 || w > 8192 || h > 8192) { b1u_svg_free(s); return -1; }
    uint8_t *px = malloc((size_t)w * h * 3);
    memset(px, 255, (size_t)w * h * 3);
    float m[6];
    b1u_svg_fit(s, w, h, 0, m);
    b1u_svg_render(s, px, w, h, m, 1);
    b1u_buf pb;
    b1u_buf_init(&pb);
    b1u_png_encode(px, w, h, 3, 6, NULL, 0, &pb);
    int rc = b1u_write_file(png, pb.data, pb.len);
    b1u_buf_free(&pb);
    free(px);
    b1u_svg_free(s);
    return rc;
}

static int ends_with_ci(const char *s, const char *suf) {
    size_t a = strlen(s), b = strlen(suf);
    return a >= b && !strcasecmp(s + a - b, suf);
}

/* the native tracer's mode by its name; 0 when there is no such mode */
static int ntrace_mode(const char *m, int *mode) {
    if (!strcmp(m, "auto")) *mode = B1U_NTRACE_AUTO;
    else if (!strcmp(m, "color") || !strcmp(m, "colour")) *mode = B1U_NTRACE_COLOR;
    else if (!strcmp(m, "line")) *mode = B1U_NTRACE_LINE;
    else if (!strcmp(m, "ink")) *mode = B1U_NTRACE_INK;
    else return 0;
    return 1;
}

/* b1u enlarge <image>... -o out.png|dir [--threads n] [--net f.b1w]: four times the size, redrawn
 * sharp by the trained network of b1u/enlarge.h */
static int cmd_enlarge(int argc, char **argv) {
    const char *out = NULL, *ins[4096], *path = NULL;
    int nin = 0, threads = 0, bad = 0;
    for (int i = 0; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "-o") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(a, "--threads") && i + 1 < argc) threads = (int)num("--threads", argv[++i], 1, 256);
        else if (!strcmp(a, "--net") && i + 1 < argc) path = argv[++i];
        else if (a[0] == '-' && a[1]) {
            fprintf(stderr, "b1u enlarge: unknown option %s\n", a);
            return 2;
        } else if (nin < 4096) ins[nin++] = a;
    }
    if (!nin || !out) {
        fprintf(stderr, "b1u enlarge <image>... -o out.png|dir [--threads n] [--net f.b1w]\n"
                        "  four times the size, redrawn sharp by a small network trained on anime video\n"
                        "  (realesr-animevideov3 of Real-ESRGAN, BSD-3-Clause; built in)\n");
        return 2;
    }
    char err[1024], about[256];
    int dir = nin > 1 || !ends_with_ci(out, ".png");
    if (dir && b1u_mkdirs(out)) {
        fprintf(stderr, "b1u: cannot create %s\n", out);
        return 1;
    }
    b1u_enlarger *m = b1u_enlarger_open(path, err, sizeof err);
    if (!m) {
        fprintf(stderr, "b1u: %s\n", err);
        return 1;
    }
    fprintf(stderr, "  enlarging with %s", b1u_enlarger_about(m, "name", about, sizeof about));
    fprintf(stderr, " (%s)\n", b1u_enlarger_about(m, "source", about, sizeof about));
    for (int i = 0; i < nin; i++) {
        uint8_t *px = NULL, *big = NULL;
        int w, h;
        char op[4096];
        const char *b = strrchr(ins[i], '/'), *dot;
        b = b ? b + 1 : ins[i], dot = strrchr(b, '.');
        if (dir) snprintf(op, sizeof op, "%s/%.*s.png", out, (int)(dot ? dot - b : (long)strlen(b)), b);
        else snprintf(op, sizeof op, "%s", out);
        double t0 = b1u_now_ms();
        if (b1u_image_load(ins[i], &px, &w, &h, err, sizeof err)) {
            fprintf(stderr, "  %s: FAILED: %s\n", ins[i], err);
            bad = 1;
            continue;
        }
        if (b1u_enlarge(m, px, w, h, threads, &big)) {
            fprintf(stderr, "  %s: FAILED: out of memory, or too large\n", ins[i]);
            bad = 1;
        } else {
            b1u_buf pb;
            b1u_buf_init(&pb);
            int S = B1U_ENLARGE_SCALE, rc = b1u_png_encode(big, w * S, h * S, 4, 6, NULL, 0, &pb);
            if (!rc) rc = b1u_write_file(op, pb.data, pb.len);
            b1u_buf_free(&pb);
            if (rc) fprintf(stderr, "  %s: FAILED: cannot write %s\n", ins[i], op), bad = 1;
            else fprintf(stderr, "  %s -> %s: %dx%d from %dx%d in %.0f ms\n", ins[i], op, w * S, h * S, w, h, b1u_now_ms() - t0);
        }
        free(px), free(big);
    }
    b1u_enlarger_close(m);
    return bad;
}

/* b1u vectorize <image|video|dir>... -o out.svg|dir [--every s] [--max n] [--max-tokens n] [--device d]
 *   [--threads n] [--model dir] [--png] [--keep-pad] [--no-cache] [--check] */
static int cmd_vectorize(int argc, char **argv) {
    b1u_trace_opts to;
    b1u_trace_defaults(&to);
    b1u_ntrace_opts no;
    b1u_ntrace_defaults(&no);
    const char *out = NULL, *ins[256], *engine = "auto";
    int nin = 0, check = 0, png = 0, maxf = 0, moded = 0;
    float every = 1;
    for (int i = 0; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "-o") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(a, "--engine") && i + 1 < argc) {
            engine = argv[++i];
            if (strcmp(engine, "auto") && strcmp(engine, "native") && strcmp(engine, "model")) {
                fprintf(stderr, "b1u vectorize: --engine is auto, native or model\n");
                return 2;
            }
        } else if (!strcmp(a, "--mode") && i + 1 < argc) {
            if (!ntrace_mode(argv[++i], &no.mode)) {
                fprintf(stderr, "b1u vectorize: --mode is auto, color, line or ink\n");
                return 2;
            }
            moded = 1;
        } else if (!strcmp(a, "--no-enlarge")) no.enlarge = 0;
        else if (!strcmp(a, "--no-soft")) no.soft = 0;
        else if (!strcmp(a, "--detail") && i + 1 < argc) no.detail = num("--detail", argv[++i], 0, 1);
        else if (!strcmp(a, "--tolerance") && i + 1 < argc) no.tolerance = num("--tolerance", argv[++i], 0.05f, 10);
        else if (!strcmp(a, "--every") && i + 1 < argc) every = num("--every", argv[++i], 0.01f, 3600);
        else if (!strcmp(a, "--max") && i + 1 < argc) maxf = (int)num("--max", argv[++i], 1, 100000);
        else if (!strcmp(a, "--max-tokens") && i + 1 < argc) to.max_tokens = (int)num("--max-tokens", argv[++i], 16, 200000);
        else if (!strcmp(a, "--device") && i + 1 < argc) to.device = argv[++i];
        else if (!strcmp(a, "--threads") && i + 1 < argc) no.threads = to.threads = (int)num("--threads", argv[++i], 1, 256);
        else if (!strcmp(a, "--model") && i + 1 < argc) to.model = argv[++i];
        else if (!strcmp(a, "--python") && i + 1 < argc) to.python = argv[++i];
        else if (!strcmp(a, "--png")) png = 1;
        else if (!strcmp(a, "--keep-pad")) to.keep_pad = 1;
        else if (!strcmp(a, "--no-cache")) to.no_cache = 1;
        else if (!strcmp(a, "--check")) check = 1;
        else if (a[0] == '-') { fprintf(stderr, "b1u vectorize: unknown option %s\n", a); return 2; }
        else if (nin < 256) ins[nin++] = a;
    }
    if (check) {
        char rep[4096];
        int rc = b1u_trace_check(&to, rep, sizeof rep);
        fprintf(stderr, "%s", rep);
        if (rc)
            fprintf(stderr, "\nnot ready. The model is baidu/Unlimited-SVG (MIT); put its Hugging Face files, with the 6.7 GB\n"
                            "model-00001-of-000001.safetensors, in the model directory above (or --model DIR / B1U_USVG_MODEL),\n"
                            "and the Python packages in the interpreter above (or --python / B1U_USVG_PYTHON). docs/VECTOR.md\n");
        else fprintf(stderr, "\nready\n");
        return rc ? 1 : 0;
    }
    if (!nin) {
        fprintf(stderr, "b1u vectorize <image|video|dir>... -o out.svg|dir [--engine auto|native|model] [--every s] [--max n] [--png]\n"
                        "  native: [--mode auto|color|line|ink] [--detail 0..1] [--tolerance px] [--no-enlarge] [--no-soft] [--threads n]\n"
                        "          ink: inked and cel-painted anime; enlarged by a trained network first (b1u enlarge),\n"
                        "          and what is shaded softly drawn so (--no-soft: every colour area with an edge)\n"
                        "  model:  [--max-tokens n] [--device auto|cpu|cuda] [--threads n] [--model dir] [--keep-pad] [--no-cache] [--check]\n"
                        "  auto (the default) uses the model when --check passes and no --mode is given, else the native\n"
                        "  tracer, and says so\n");
        return 2;
    }
    /* the jobs */
    int cap = 64, n = 0, video = 0;
    char **in = malloc(sizeof(char *) * cap), **op = malloc(sizeof(char *) * cap);
    float *times = malloc(sizeof(float) * cap);
    int single = nin == 1 && !b1u_trace_is_video(ins[0]) && out && strlen(out) > 4 && !strcmp(out + strlen(out) - 4, ".svg");
    const char *dir = single ? NULL : (out ? out : "b1u-vector");
    if (dir && b1u_mkdirs(dir)) { fprintf(stderr, "b1u: cannot create %s\n", dir); return 1; }
    char err[512];
    for (int k = 0; k < nin; k++) {
        const char *a = ins[k];
        char *list[4096];
        int nl = 0;
        float lt[4096];
        if (b1u_trace_is_video(a)) {
            if (nin > 1) { fprintf(stderr, "b1u vectorize: give one video at a time\n"); return 2; }
            char src[4096];
            snprintf(src, sizeof src, "%s/src", dir);
            int cnt = b1u_video_extract(a, src, every, maxf, err, sizeof err);
            if (cnt <= 0) { fprintf(stderr, "b1u: %s\n", err); return 1; }
            for (int i = 0; i < cnt && nl < 4096; i++) {
                char p[4096];
                snprintf(p, sizeof p, "%s/src_%05d.png", src, i);
                lt[nl] = i * every;
                list[nl++] = strdup(p);
            }
            video = 1;
            fprintf(stderr, "  %s: %d frames, one every %g s\n", a, cnt, (double)every);
        } else if (is_image_name(a)) {
            lt[nl] = 0;
            list[nl++] = strdup(a);
        } else {
            DIR *d = opendir(a);
            if (!d) { fprintf(stderr, "b1u vectorize: %s is not an image, a video or a directory\n", a); return 2; }
            struct dirent *de;
            while ((de = readdir(d)) && nl < 4096) {
                if (!is_image_name(de->d_name)) continue;
                char p[4096];
                snprintf(p, sizeof p, "%s/%s", a, de->d_name);
                lt[nl] = 0;
                list[nl++] = strdup(p);
            }
            closedir(d);
            qsort(list, (size_t)nl, sizeof(char *), cmp_str);
        }
        for (int i = 0; i < nl; i++) {
            if (maxf && n >= maxf) { free(list[i]); continue; }
            if (n == cap) {
                cap *= 2;
                in = realloc(in, sizeof(char *) * cap);
                op = realloc(op, sizeof(char *) * cap);
                times = realloc(times, sizeof(float) * cap);
            }
            in[n] = list[i];
            times[n] = lt[i];
            char o[4096];
            if (single) snprintf(o, sizeof o, "%s", out);
            else if (video) snprintf(o, sizeof o, "%s/frame_%05d.svg", dir, i);
            else {
                const char *b = strrchr(list[i], '/');
                b = b ? b + 1 : list[i];
                const char *dot = strrchr(b, '.');
                snprintf(o, sizeof o, "%s/%.*s.svg", dir, (int)(dot ? dot - b : (long)strlen(b)), b);
            }
            op[n++] = strdup(o);
        }
    }
    if (!n) { fprintf(stderr, "b1u vectorize: no images found\n"); return 1; }
    b1u_trace_result *res = calloc((size_t)n, sizeof *res);
    double t0 = b1u_now_ms();
    int native = !strcmp(engine, "native") || (moded && !strcmp(engine, "auto"));
    if (!native && !strcmp(engine, "auto")) {
        char rep[4096];
        native = b1u_trace_check(&to, rep, sizeof rep) != 0;
        if (native)
            fprintf(stderr, "  Unlimited-SVG is not ready on this machine (b1u vectorize --check says why);\n"
                            "  tracing with the native tracer instead (--engine native: no model, deterministic)\n");
    }
    int nok = 0;
    if (native) {
        static const char *mname[4] = {"auto", "colour", "line art", "ink"};
        fprintf(stderr, "  tracing %d image%s with the native tracer (mode %s, detail %g)\n", n, n > 1 ? "s" : "", mname[no.mode],
                (double)no.detail);
        for (int i = 0; i < n; i++) {
            b1u_ntrace_stats ns;
            double t1 = b1u_now_ms();
            if (b1u_ntrace_file(in[i], op[i], &no, &ns, err, sizeof err)) {
                fprintf(stderr, "  %s: FAILED: %s\n", in[i], err);
                continue;
            }
            res[i].ok = 1;
            nok++;
            if (ns.mode == 2) fprintf(stderr, "  %s -> %s: line art, %d strokes over %d tone region%s", in[i], op[i], ns.paths - ns.regions, ns.regions,
                                    ns.regions == 1 ? "" : "s");
            else if (ns.mode == B1U_NTRACE_INK)
                fprintf(stderr, "  %s -> %s: %d strokes, %d solid blacks, %d colour areas (%d shaded, %d with soft borders)%s", in[i], op[i], ns.strokes, ns.blacks, ns.regions, ns.gradients, ns.soft,
                        ns.enlarged ? ", enlarged first" : "");
            else fprintf(stderr, "  %s -> %s: %d colour regions (%d shaded)", in[i], op[i], ns.regions, ns.gradients);
            fprintf(stderr, ", %d segments in %.0f ms\n", ns.segments, b1u_now_ms() - t1);
            if (png) {
                char pp[4096];
                snprintf(pp, sizeof pp, "%.*s.png", (int)strlen(op[i]) - 4, op[i]);
                if (!svg_preview(op[i], pp)) fprintf(stderr, "    preview %s\n", pp);
            }
        }
    } else {
        fprintf(stderr, "  tracing %d image%s with Unlimited-SVG (device %s, up to %d tokens each)\n", n, n > 1 ? "s" : "", to.device,
                to.max_tokens);
        b1u_trace_images(&to, (const char *const *)in, (const char *const *)op, n, res, err, sizeof err);
        if (err[0]) fprintf(stderr, "b1u: %s\n", err);
        for (int i = 0; i < n; i++) {
            const b1u_trace_result *r = &res[i];
            if (!r->ok) { fprintf(stderr, "  %s: FAILED: %s\n", in[i], r->error); continue; }
            nok++;
            fprintf(stderr, "  %s -> %s: %d shapes, %d gradients", in[i], op[i], r->info.shapes, r->info.gradients);
            if (r->cached) fprintf(stderr, " (from the cache)");
            else fprintf(stderr, "; %d tokens in %.0f s (%.1f s to the first, then %.1f/s)%s", r->tokens, (double)r->seconds,
                         (double)r->prefill_seconds, (double)r->tokens_per_second, r->complete ? "" : r->repaired ? "; cut off at the token limit and closed" : "");
            if (r->info.skipped) fprintf(stderr, "; not drawn natively: %s", r->info.skipped_names);
            fprintf(stderr, "\n");
            if (png) {
                char pp[4096];
                snprintf(pp, sizeof pp, "%.*s.png", (int)strlen(op[i]) - 4, op[i]);
                if (!svg_preview(op[i], pp)) fprintf(stderr, "    preview %s\n", pp);
            }
        }
    }
    if (video && nok) { /* the timing of the frames, for b1u animate */
        char mp[4096];
        snprintf(mp, sizeof mp, "%s/frames.txt", dir);
        FILE *f = fopen(mp, "w");
        if (f) {
            fprintf(f, "# b1u vectorize: %s, one frame every %g s, traced by %s\n", ins[0], (double)every,
                    native ? "the native tracer" : "Unlimited-SVG");
            for (int i = 0; i < n; i++)
                if (res[i].ok) {
                    const char *b = strrchr(op[i], '/');
                    fprintf(f, "%.3f %s\n", (double)times[i], b ? b + 1 : op[i]);
                }
            fclose(f);
            fprintf(stderr, "  wrote %s\n", mp);
        }
    }
    fprintf(stderr, "  %d of %d traced in %.1f s\n", nok, n, (b1u_now_ms() - t0) / 1000.0);
    for (int i = 0; i < n; i++) { free(in[i]); free(op[i]); }
    free(in);
    free(op);
    free(times);
    free(res);
    return nok == n ? 0 : 1;
}

/* a .b1v scene, an .svg, or a directory of SVGs (a traced video) */
static int is_vector_input(const char *p) {
    if (ends_with_ci(p, ".b1v") || ends_with_ci(p, ".svg")) return 1;
    struct stat st;
    if (stat(p, &st) || !S_ISDIR(st.st_mode)) return 0;
    DIR *d = opendir(p);
    if (!d) return 0;
    struct dirent *de;
    int found = 0;
    while (!found && (de = readdir(d))) found = ends_with_ci(de->d_name, ".svg") || !strcmp(de->d_name, "frames.txt");
    closedir(d);
    return found;
}

/* b1u animate <scene.b1v | a.svg [b.svg ...] | dir> [-o out] [-w W] [-h H] [--fps N] [-d s] [-t s]
 *   [--hold s] [--fade s] [--push z] [--fit meet|slice] [--audio "prompt"] [--no-audio] [--bg #rrggbb] [--seed n]
 * still: write one frame at -t to a PNG (b1u render) */
static int cmd_animate(int argc, char **argv, int still) {
    const char *out = NULL, *ins[512], *audio = NULL, *bg = "#000000", *fit = "meet";
    int nin = 0, w = 0, h = 0, with_audio = 1;
    float fps = 0, dur = 0, t = 0, hold = 2, fade = 0.5f, push = 1.08f;
    int fade_given = 0;
    unsigned long long seed = 1;
    for (int i = 0; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "-o") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(a, "-w") && i + 1 < argc) w = (int)num("-w", argv[++i], 2, 8192);
        else if (!strcmp(a, "-h") && i + 1 < argc) h = (int)num("-h", argv[++i], 2, 8192);
        else if (!strcmp(a, "--fps") && i + 1 < argc) fps = num("--fps", argv[++i], 1, 240);
        else if (!strcmp(a, "-d") && i + 1 < argc) dur = num("-d", argv[++i], 0.05f, 36000);
        else if (!strcmp(a, "-t") && i + 1 < argc) t = num("-t", argv[++i], 0, 36000);
        else if (!strcmp(a, "--hold") && i + 1 < argc) hold = num("--hold", argv[++i], 0.04f, 3600);
        else if (!strcmp(a, "--fade") && i + 1 < argc) fade = num("--fade", argv[++i], 0, 60), fade_given = 1;
        else if (!strcmp(a, "--push") && i + 1 < argc) push = num("--push", argv[++i], 0.1f, 10);
        else if (!strcmp(a, "--fit") && i + 1 < argc) fit = argv[++i];
        else if (!strcmp(a, "--audio") && i + 1 < argc) audio = argv[++i];
        else if (!strcmp(a, "--no-audio")) with_audio = 0;
        else if (!strcmp(a, "--bg") && i + 1 < argc) bg = argv[++i];
        else if (!strcmp(a, "--seed") && i + 1 < argc) seed = strtoull(argv[++i], NULL, 0);
        else if (a[0] == '-' && a[1]) { fprintf(stderr, "b1u animate: unknown option %s\n", a); return 2; }
        else if (nin < 512) ins[nin++] = a;
    }
    if (!nin) {
        fprintf(stderr, "b1u animate <scene.b1v | a.svg [b.svg ...] | dir> [-o out.avi|.gif|.y4m|dir/prefix] [-w W -h H] [--fps N] [-d s]\n"
                        "            [--hold s] [--fade s] [--push zoom] [--fit meet|slice] [--audio \"prompt\"] [--no-audio] [--bg #rrggbb]\n");
        return 2;
    }
    char err[512];
    b1u_vscene *v = NULL;
    if (nin == 1 && ends_with_ci(ins[0], ".b1v")) {
        v = b1u_vscene_load(ins[0], err, sizeof err);
    } else {
        /* a scene written for the inputs: one SVG with a slow push-in, a list of SVGs one
         * after another with cross-fades, or a directory as a timed sequence */
        b1u_buf sc;
        b1u_buf_init(&sc);
        char line[8192];
        int ew = w, eh = h;
        if (!ew || !eh) { /* the size from the first SVG's shape, 1280 wide */
            const char *first = ins[0];
            char probe[4096];
            struct stat st;
            if (!stat(first, &st) && S_ISDIR(st.st_mode)) {
                DIR *d = opendir(first);
                struct dirent *de;
                probe[0] = 0;
                while (d && (de = readdir(d)))
                    if (ends_with_ci(de->d_name, ".svg") && (!probe[0] || strcmp(de->d_name, strrchr(probe, '/') + 1) < 0))
                        snprintf(probe, sizeof probe, "%s/%s", first, de->d_name);
                if (d) closedir(d);
                first = probe;
            }
            b1u_svg *s0 = first[0] ? b1u_svg_load(first, err, sizeof err) : NULL;
            float aspect = 16.0f / 9.0f;
            if (s0) {
                b1u_svg_info si;
                b1u_svg_stats(s0, &si);
                if (si.viewbox[3] > 0) aspect = si.viewbox[2] / si.viewbox[3];
                b1u_svg_free(s0);
            }
            if (!ew && !eh) ew = 1280;
            if (!ew) ew = (int)(eh * aspect + 0.5f);
            if (!eh) eh = (int)(ew / aspect + 0.5f);
            ew += ew & 1;
            eh += eh & 1;
        }
        snprintf(line, sizeof line, "size %d %d\nbackground %s\nseed %llu\n", ew, eh, bg, seed);
        b1u_buf_put(&sc, line, strlen(line));
        if (audio) { snprintf(line, sizeof line, "audio \"%s\"\n", audio); b1u_buf_put(&sc, line, strlen(line)); }
        struct stat st;
        if (nin == 1 && !stat(ins[0], &st) && S_ISDIR(st.st_mode)) {
            /* a manifest that says how its drawings change (in-betweens: cut, not faded) keeps that
             * unless --fade is given */
            char man[4096], ml[256];
            int has_fade = 0;
            snprintf(man, sizeof man, "%s/frames.txt", ins[0]);
            FILE *mf = fopen(man, "r");
            while (mf && !has_fade && fgets(ml, sizeof ml, mf)) has_fade = !strncmp(ml, "fade", 4) && (ml[4] == ' ' || ml[4] == '\t');
            if (mf) fclose(mf);
            if (has_fade && !fade_given) snprintf(line, sizeof line, "layer seq \"%s\" fit=%s hold=%g\n", ins[0], fit, (double)hold);
            else snprintf(line, sizeof line, "layer seq \"%s\" fit=%s hold=%g fade=%g\n", ins[0], fit, (double)hold, (double)fade);
            b1u_buf_put(&sc, line, strlen(line));
        } else if (nin == 1) {
            float d = dur > 0 ? dur : 6;
            snprintf(line, sizeof line, "duration %g\nlayer a \"%s\" fit=%s\ncamera 0 zoom=1\ncamera %g zoom=%g\n", (double)d, ins[0], fit,
                     (double)d, (double)push);
            b1u_buf_put(&sc, line, strlen(line));
        } else {
            for (int i = 0; i < nin; i++) {
                float st0 = hold * i, en = hold * (i + 1) + (i + 1 < nin ? fade : 0);
                snprintf(line, sizeof line, "layer s%d \"%s\" fit=%s start=%g end=%g\n", i, ins[i], fit, (double)st0, (double)en);
                b1u_buf_put(&sc, line, strlen(line));
                if (i > 0 && fade > 0) {
                    snprintf(line, sizeof line, "key s%d %g opacity=0\nkey s%d %g opacity=1\n", i, (double)st0, i, (double)(st0 + fade));
                    b1u_buf_put(&sc, line, strlen(line));
                }
            }
            snprintf(line, sizeof line, "duration %g\n", (double)(hold * nin));
            b1u_buf_put(&sc, line, strlen(line));
        }
        b1u_buf_put(&sc, "", 1);
        v = b1u_vscene_parse((const char *)sc.data, NULL, err, sizeof err);
        b1u_buf_free(&sc);
    }
    if (!v) { fprintf(stderr, "b1u: %s\n", err); return 1; }
    b1u_vscene_info vi;
    b1u_vscene_stats(v, &vi);
    if (!w) w = vi.w;
    if (!h) h = vi.h;
    fprintf(stderr, "  vector scene: %d layers, %d SVGs, %d shapes; %dx%d, %.2f s @ %g fps%s%s\n", vi.layers, vi.svgs, vi.shapes, w, h,
            (double)(dur > 0 ? dur : vi.duration), (double)(fps > 0 ? fps : vi.fps), vi.audio[0] ? "; music: " : "", vi.audio);
    int rc = 0;
    double t0 = b1u_now_ms();
    if (still) {
        if (!out) out = "b1u.png";
        uint8_t *px = malloc((size_t)w * h * 3);
        rc = b1u_vscene_render(v, t, px, w, h);
        if (!rc) {
            b1u_buf pb;
            b1u_buf_init(&pb);
            b1u_png_encode(px, w, h, 3, 6, NULL, 0, &pb);
            rc = b1u_write_file(out, pb.data, pb.len);
            b1u_buf_free(&pb);
        }
        free(px);
        if (!rc) fprintf(stderr, "  wrote %s (%dx%d, t=%g s) in %.1f ms\n", out, w, h, (double)t, b1u_now_ms() - t0);
    } else {
        if (!out) out = "b1u.avi";
        int fmt = ends_with(out, ".gif") ? B1U_FMT_GIF : ends_with(out, ".y4m") ? B1U_FMT_Y4M : ends_with(out, ".avi") ? B1U_FMT_AVI : B1U_FMT_PNGSEQ;
        rc = b1u_vscene_export(v, out, fmt, w, h, fps, dur, with_audio, progress, NULL, err, sizeof err);
        if (rc) fprintf(stderr, "b1u: %s\n", err);
        else fprintf(stderr, "  wrote %s in %.1f s\n", out, (b1u_now_ms() - t0) / 1000.0);
    }
    b1u_vscene_free(v);
    return rc ? 1 : 0;
}

/* an SVG file drawn to a PNG of its own size, on white */
static int svg_png(const char *in, const char *out, char *err, size_t errn) {
    b1u_svg *s = b1u_svg_load(in, err, errn);
    if (!s) return -1;
    b1u_svg_info inf;
    b1u_svg_stats(s, &inf);
    int w = (int)(inf.width + 0.5f), h = (int)(inf.height + 0.5f);
    if (w < 1 || h < 1 || w > 16384 || h > 16384) {
        snprintf(err, errn, "%s: %dx%d cannot be drawn", in, w, h);
        b1u_svg_free(s);
        return -1;
    }
    uint8_t *px = malloc((size_t)w * h * 3);
    if (!px) {
        b1u_svg_free(s);
        return -1;
    }
    memset(px, 255, (size_t)w * h * 3);
    float m[6];
    b1u_svg_fit(s, w, h, 0, m);
    int rc = b1u_svg_render(s, px, w, h, m, 1);
    if (!rc) {
        b1u_buf pb;
        b1u_buf_init(&pb);
        b1u_png_encode(px, w, h, 3, 6, NULL, 0, &pb);
        rc = b1u_write_file(out, pb.data, pb.len);
        b1u_buf_free(&pb);
        if (rc) snprintf(err, errn, "cannot write %s", out);
    }
    free(px);
    b1u_svg_free(s);
    return rc;
}

/* a list of whole numbers: "0,12,24" */
static int int_list(const char *flag, const char *v, int *out, int max) {
    int n = 0;
    const char *p = v;
    while (*p) {
        char *end;
        long x = strtol(p, &end, 10);
        if (end == p || n >= max || x < 0 || x > 1000000) {
            fprintf(stderr, "b1u: %s expects whole numbers separated by commas, got '%s'\n", flag, v);
            exit(2);
        }
        out[n++] = (int)x;
        p = *end == ',' ? end + 1 : end;
        if (*end && *end != ',') {
            fprintf(stderr, "b1u: %s expects whole numbers separated by commas, got '%s'\n", flag, v);
            exit(2);
        }
    }
    return n;
}

/* b1u ground a.svg b.svg ... -o dir: what stands still in a shot, drawn once, and each drawing laid over it */
static int cmd_ground(int argc, char **argv) {
    b1u_ground_opts o;
    b1u_ground_defaults(&o);
    const char *out = NULL, *ins[1024];
    int n = 0, png = 0, rc = 1;
    for (int i = 0; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "-o") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(a, "--threads") && i + 1 < argc) o.threads = (int)num("--threads", argv[++i], 0, 256);
        else if (!strcmp(a, "--size") && i + 1 < argc) o.size = (int)num("--size", argv[++i], 0, 8192);
        else if (!strcmp(a, "--lines")) o.inked = 0;
        else if (!strcmp(a, "--png")) png = 1;
        else if (a[0] == '-' && a[1]) {
            fprintf(stderr, "b1u ground: unknown option %s\n", a);
            return 2;
        } else if (n < 1024) ins[n++] = a;
    }
    if (n < 3 || !out) {
        fprintf(stderr, "b1u ground a.svg b.svg c.svg [...] -o dir [--lines] [--size 2656] [--threads n] [--png]\n"
                        "  the drawings of one shot, in their order: what stands still in most of them is drawn once, and each is laid over it,\n"
                        "  cut out to where it differs; --lines: they are line art; dir/ gets a drawing of the same name for each\n");
        return 2;
    }
    if (b1u_mkdirs(out)) {
        fprintf(stderr, "b1u: cannot create %s\n", out);
        return 1;
    }
    char *t[1024] = {0}, err[1024];
    size_t len[1024];
    for (int i = 0; i < n; i++)
        if (!(t[i] = (char *)b1u_read_file(ins[i], &len[i]))) {
            fprintf(stderr, "b1u: cannot read %s\n", ins[i]);
            goto done;
        }
    b1u_ground_stats st;
    if (b1u_ground(t, len, n, &o, &st, err, sizeof err)) {
        fprintf(stderr, "b1u: %s\n", err);
        goto done;
    }
    for (int i = 0; i < n; i++) {
        const char *name = strrchr(ins[i], '/');
        char p[4096];
        snprintf(p, sizeof p, "%s/%s", out, name ? name + 1 : ins[i]);
        if (b1u_write_file(p, t[i], len[i])) {
            fprintf(stderr, "b1u: cannot write %s\n", p);
            goto done;
        }
        if (png) {
            char pp[4200];
            snprintf(pp, sizeof pp, "%.*s.png", (int)(strlen(p) - (ends_with_ci(p, ".svg") ? 4 : 0)), p);
            if (svg_preview(p, pp)) goto done;
        }
    }
    printf("ground: %d of %d drawings laid over it, %.0f%% of the picture is ground, %.1f s -> %s\n", st.laid, st.drawings, 100 * (double)st.share, st.ms / 1000, out);
    rc = 0;
done:
    for (int i = 0; i < n; i++) free(t[i]);
    return rc;
}

/* b1u inbetween key.svg|key.png key.svg|key.png [...] -o dir: the drawings between key drawings
 * (docs/VECTOR.md, "In-betweens") */
static int cmd_inbetween(int argc, char **argv) {
    b1u_ib_opts o;
    b1u_ib_defaults(&o);
    b1u_ntrace_opts no;
    b1u_ntrace_defaults(&no);
    no.mode = B1U_NTRACE_LINE; /* keys are line art: the lines in-between, colour comes after */
    const char *out = NULL, *ins[256], *video = NULL;
    int nin = 0, png = 0, every = 12, at[256], nat = -1, bd[256], nbd = 0;
    const char *charts = NULL;
    for (int i = 0; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "-o") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(a, "--at") && i + 1 < argc) nat = int_list("--at", argv[++i], at, 256);
        else if (!strcmp(a, "--every") && i + 1 < argc) every = (int)num("--every", argv[++i], 1, 100000);
        else if (!strcmp(a, "--on") && i + 1 < argc) o.on = (int)num("--on", argv[++i], 1, 24);
        else if (!strcmp(a, "--fps") && i + 1 < argc) o.fps = num("--fps", argv[++i], 1, 240);
        else if (!strcmp(a, "--ease") && i + 1 < argc) {
            const char *e = argv[++i];
            if (!strcmp(e, "both")) o.ease = B1U_IB_SLOW_BOTH;
            else if (!strcmp(e, "in")) o.ease = B1U_IB_SLOW_IN;
            else if (!strcmp(e, "out")) o.ease = B1U_IB_SLOW_OUT;
            else if (!strcmp(e, "even")) o.ease = B1U_IB_EVEN;
            else {
                fprintf(stderr, "b1u inbetween: --ease is both, in, out or even\n");
                return 2;
            }
        } else if (!strcmp(a, "--ease-power") && i + 1 < argc) o.ease_power = num("--ease-power", argv[++i], 1, 8);
        else if (!strcmp(a, "--breakdown") && i + 1 < argc) nbd = int_list("--breakdown", argv[++i], bd, 256);
        else if (!strcmp(a, "--chart") && i + 1 < argc) charts = argv[++i];
        else if (!strcmp(a, "--anticipate") && i + 1 < argc) o.anticipation = num("--anticipate", argv[++i], 0, 1);
        else if (!strcmp(a, "--overshoot") && i + 1 < argc) o.overshoot = num("--overshoot", argv[++i], 0, 1);
        else if (!strcmp(a, "--match") && i + 1 < argc) {
            const char *m = argv[++i];
            if (!strcmp(m, "auto")) o.match = B1U_IB_MATCH_AUTO;
            else if (!strcmp(m, "order")) o.match = B1U_IB_MATCH_ORDER;
            else if (!strcmp(m, "shape")) o.match = B1U_IB_MATCH_SHAPE;
            else {
                fprintf(stderr, "b1u inbetween: --match is auto, order or shape\n");
                return 2;
            }
        } else if (!strcmp(a, "--by") && i + 1 < argc) {
            const char *m = argv[++i];
            if (!strcmp(m, "auto")) o.by = B1U_IB_BY_AUTO;
            else if (!strcmp(m, "lines")) o.by = B1U_IB_BY_LINES;
            else if (!strcmp(m, "carry")) o.by = B1U_IB_BY_CARRY;
            else {
                fprintf(stderr, "b1u inbetween: --by is auto, lines or carry\n");
                return 2;
            }
        } else if (!strcmp(a, "--threads") && i + 1 < argc) o.threads = (int)num("--threads", argv[++i], 0, 256);
        else if (!strcmp(a, "--size") && i + 1 < argc) o.size = (int)num("--size", argv[++i], 0, 8192);
        else if (!strcmp(a, "--no-ground")) o.ground = 0;
        else if (!strcmp(a, "--straight")) o.arcs = 0;
        else if (!strcmp(a, "--tolerance") && i + 1 < argc) o.tolerance = num("--tolerance", argv[++i], 0.01f, 10);
        else if (!strcmp(a, "--mode") && i + 1 < argc) {
            if (!ntrace_mode(argv[++i], &no.mode)) {
                fprintf(stderr, "b1u inbetween: --mode is auto, color, line or ink\n");
                return 2;
            }
        } else if (!strcmp(a, "--no-enlarge")) no.enlarge = 0;
        else if (!strcmp(a, "--no-soft")) no.soft = 0;
        else if (!strcmp(a, "--png")) png = 1;
        else if (!strcmp(a, "--video") && i + 1 < argc) video = argv[++i];
        else if (a[0] == '-' && a[1]) {
            fprintf(stderr, "b1u inbetween: unknown option %s\n", a);
            return 2;
        } else if (nin < 256) ins[nin++] = a;
    }
    if (nin < 2 || !out) {
        fprintf(stderr, "b1u inbetween key.svg|.png key.svg|.png [...] -o dir [--at 0,12,24 | --every 12] [--on 1|2|3] [--fps 24]\n"
                        "              [--ease both|in|out|even] [--ease-power 2] [--breakdown 2] [--chart 0.2,0.5,0.8] [--anticipate 0.15]\n"
                        "              [--overshoot 0.1] [--by auto|lines|carry] [--size 2656] [--threads n] [--no-ground] [--match auto|order|shape] [--straight]\n"
                        "              [--tolerance 0.1]\n"
                        "              [--mode line|ink|color|auto]\n"
                        "              [--png] [--video out.gif|.avi|.y4m]\n"
                        "  keys are SVGs, or pictures traced natively first (as line art; --mode ink for inked and painted ones, with their colours);\n"
                        "  --by carry: each drawing is the nearer key moved whole, the way a trained network finds, and traced again;\n"
                        "  --by lines: the keys' lines are paired and moved; auto carries inked keys and takes the lines of others;\n"
                        "  --size: how large carried keys are drawn (pixels; half is a quick draft); --match, --straight, --tolerance: lines only;\n"
                        "  what stands still in three carried keys or more is drawn once, and all drawings are laid over it; --no-ground: each stands for itself;\n"
                        "  --at puts key i on frame at[i], else every --every frames;\n"
                        "  --chart: the timing chart, where each drawing lies between its keys (0 to 1), one list for each gap (0.1,0.4,0.8:0.5:...);\n"
                        "  a gap with an empty list goes by --ease;\n"
                        "  --breakdown names the keys (1 is the first) the motion passes through without cushions\n");
        return 2;
    }
    if (nat >= 0 && nat != nin) {
        fprintf(stderr, "b1u inbetween: --at gives %d frames for %d keys\n", nat, nin);
        return 2;
    }
    if (b1u_mkdirs(out)) {
        fprintf(stderr, "b1u: cannot create %s\n", out);
        return 1;
    }
    b1u_ib_key keys[256];
    memset(keys, 0, sizeof keys);
    char traced[256][4096];
    char err[1024];
    for (int i = 0; i < nin; i++) {
        keys[i].frame = nat >= 0 ? at[i] : i * every;
        keys[i].breakdown = 0;
        keys[i].path = ins[i];
        if (!ends_with_ci(ins[i], ".svg")) { /* a picture: traced natively first */
            char kd[4096];
            snprintf(kd, sizeof kd, "%s/keys", out);
            if (b1u_mkdirs(kd)) {
                fprintf(stderr, "b1u: cannot create %s\n", kd);
                return 1;
            }
            snprintf(traced[i], sizeof traced[i], "%s/key_%02d.svg", kd, i + 1);
            b1u_ntrace_stats ts;
            if (b1u_ntrace_file(ins[i], traced[i], &no, &ts, err, sizeof err)) {
                fprintf(stderr, "b1u: %s\n", err);
                return 1;
            }
            fprintf(stderr, "  key %d: %s traced by the native tracer (%s mode, %d paths) -> %s\n", i + 1, ins[i],
                    ts.mode == B1U_NTRACE_INK ? "ink" : ts.mode == B1U_NTRACE_LINE ? "line" : "colour", ts.paths, traced[i]);
            keys[i].path = traced[i];
        }
    }
    for (int k = 0; k < nbd; k++) {
        if (bd[k] < 1 || bd[k] > nin) {
            fprintf(stderr, "b1u inbetween: --breakdown %d: the keys are 1 to %d\n", bd[k], nin);
            return 2;
        }
        keys[bd[k] - 1].breakdown = 1;
    }
    static float place[4096];
    for (int k = 0, m = 0; charts && *charts; k++) { /* one list of places for each gap */
        int n = 0;
        while (*charts && *charts != ':') {
            char *end;
            float v = strtof(charts, &end);
            if (end == charts || (*end && *end != ',' && *end != ':') || m == 4096) {
                fprintf(stderr, "b1u inbetween: --chart expects places like 0.1,0.4,0.8, and a colon between the lists of two gaps\n");
                return 2;
            }
            place[m++] = v, n++, charts = *end == ',' ? end + 1 : end;
        }
        if (*charts) charts++;
        if (k + 1 >= nin) {
            fprintf(stderr, "b1u inbetween: --chart has more lists than the %d gaps between the keys\n", nin - 1);
            return 2;
        }
        if (n) keys[k].chart = place + m - n, keys[k].charted = n;
    }
    b1u_ib_stats st;
    if (b1u_inbetween(keys, nin, &o, out, &st, err, sizeof err)) {
        fprintf(stderr, "b1u: %s\n", err);
        return 1;
    }
    static const char *ON[4] = {"", "ones", "twos", "threes"};
    fprintf(stderr, "  %d keys -> %d drawings on %s over %d frames at %g fps: ", nin, st.drawings, o.on <= 3 ? ON[o.on] : "longer holds", st.frames, (double)o.fps);
    if (st.carried) {
        fprintf(stderr, "%d of them the nearer key carried and traced again; ", st.carried);
        if (st.laid) fprintf(stderr, "%d laid over what stands still (%.0f%% of the picture), drawn once; ", st.laid, 100 * (double)st.ground);
        fprintf(stderr, "%.1f ms\n", st.ms);
    }
    else
        fprintf(stderr, "%d lines paired, %d only in the later key, %d only in the earlier; %s; %.1f ms\n", st.paired, st.appearing, st.vanishing,
                o.arcs ? "on arcs" : "straight", st.ms);
    fprintf(stderr, "  wrote %s/ib_*.svg and %s/frames.txt\n", out, out);
    if (png) {
        int k = 0;
        for (int f = keys[0].frame; f <= keys[nin - 1].frame; f++) {
            char sp[4096], pp[4096];
            snprintf(sp, sizeof sp, "%s/ib_%05d.svg", out, f);
            struct stat sst;
            if (stat(sp, &sst)) continue;
            snprintf(pp, sizeof pp, "%s/ib_%05d.png", out, f);
            if (svg_png(sp, pp, err, sizeof err)) {
                fprintf(stderr, "b1u: %s\n", err);
                return 1;
            }
            k++;
        }
        fprintf(stderr, "  drew %d PNGs\n", k);
    }
    if (video) {
        char fps[32];
        snprintf(fps, sizeof fps, "%g", (double)o.fps);
        char *args[] = {(char *)out, "-o", (char *)video, "--fps", fps, "--no-audio"};
        return cmd_animate(6, args, 0);
    }
    return 0;
}

/* b1u svg in.svg [-o out.png] [-w W] [-h H] [--scale s] [--slice] [--bg #rrggbb|none] [--info] */
static int cmd_svg(int argc, char **argv) {
    const char *in = NULL, *out = NULL, *bg = "#ffffff";
    int w = 0, h = 0, slice = 0, info_only = 0;
    float scale = 1;
    for (int i = 0; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "-o") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(a, "-w") && i + 1 < argc) w = (int)num("-w", argv[++i], 1, 16384);
        else if (!strcmp(a, "-h") && i + 1 < argc) h = (int)num("-h", argv[++i], 1, 16384);
        else if (!strcmp(a, "--scale") && i + 1 < argc) scale = num("--scale", argv[++i], 0.01f, 64);
        else if (!strcmp(a, "--slice")) slice = 1;
        else if (!strcmp(a, "--bg") && i + 1 < argc) bg = argv[++i];
        else if (!strcmp(a, "--info")) info_only = 1;
        else if (a[0] == '-') { fprintf(stderr, "b1u svg: unknown option %s\n", a); return 2; }
        else in = a;
    }
    if (!in) {
        fprintf(stderr, "b1u svg in.svg [-o out.png] [-w W] [-h H] [--scale s] [--slice] [--bg #rrggbb|none] [--info]\n");
        return 2;
    }
    char err[256];
    b1u_svg *s = b1u_svg_load(in, err, sizeof err);
    if (!s) { fprintf(stderr, "b1u: %s\n", err); return 1; }
    b1u_svg_info inf;
    b1u_svg_stats(s, &inf);
    fprintf(stderr, "  %s: %g x %g, viewBox %g %g %g %g; %d shapes, %d path commands, %d gradients", in, (double)inf.width,
            (double)inf.height, (double)inf.viewbox[0], (double)inf.viewbox[1], (double)inf.viewbox[2], (double)inf.viewbox[3],
            inf.shapes, inf.commands, inf.gradients);
    if (inf.skipped) fprintf(stderr, "; not drawn: %d (%s)", inf.skipped, inf.skipped_names);
    fprintf(stderr, "\n");
    if (info_only) { b1u_svg_free(s); return 0; }
    /* the size: given, or from the other side and the aspect, or the intrinsic size times --scale */
    float aspect = inf.viewbox[3] > 0 ? inf.viewbox[2] / inf.viewbox[3] : 1;
    if (!w && !h) { w = (int)(inf.width * scale + 0.5f); h = (int)(inf.height * scale + 0.5f); }
    else if (!w) w = (int)(h * aspect + 0.5f);
    else if (!h) h = (int)(w / aspect + 0.5f);
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    if (w > 16384 || h > 16384) { fprintf(stderr, "b1u svg: %dx%d is too large\n", w, h); b1u_svg_free(s); return 1; }
    int ch = strcmp(bg, "none") ? 3 : 4;
    uint8_t *px = calloc((size_t)w * h, (size_t)ch);
    if (!px) { b1u_svg_free(s); return 1; }
    if (ch == 3) {
        unsigned v = 0xffffff;
        if (bg[0] == '#' && strlen(bg) == 7) v = (unsigned)strtoul(bg + 1, NULL, 16);
        else { fprintf(stderr, "b1u svg: --bg expects #rrggbb or none\n"); free(px); b1u_svg_free(s); return 2; }
        for (size_t i = 0; i < (size_t)w * h; i++) { px[3 * i] = (uint8_t)(v >> 16); px[3 * i + 1] = (uint8_t)(v >> 8); px[3 * i + 2] = (uint8_t)v; }
    }
    float m[6];
    b1u_svg_fit(s, w, h, slice, m);
    double t0 = b1u_now_ms();
    int rc = ch == 3 ? b1u_svg_render(s, px, w, h, m, 1) : b1u_svg_render_rgba(s, px, w, h, m, 1);
    double ms = b1u_now_ms() - t0;
    if (!rc) {
        if (!out) out = "b1u-svg.png";
        b1u_buf pb;
        b1u_buf_init(&pb);
        b1u_png_encode(px, w, h, ch, 6, NULL, 0, &pb);
        rc = b1u_write_file(out, pb.data, pb.len);
        b1u_buf_free(&pb);
        if (!rc) fprintf(stderr, "  wrote %s (%dx%d) in %.1f ms\n", out, w, h, ms);
        else fprintf(stderr, "b1u: cannot write %s\n", out);
    }
    free(px);
    b1u_svg_free(s);
    return rc ? 1 : 0;
}

int main(int argc, char **argv) {
    if (argc < 2) { usage(); return 2; }
    const char *cmd = argv[1];
    opts o;
    memset(&o, 0, sizeof o);
    b1u_synth_defaults(&o.so);
    o.to = -1;
    o.w = 960;
    o.h = 540;
    o.fps = 30;
    o.audio = 1;
    o.port = 8080;
    o.host = "127.0.0.1";
    o.quality = -1;
    o.max_seconds = 120;
    o.px = o.py = -1;
    if (!strcmp(cmd, "version") || !strcmp(cmd, "--version")) {
        printf("b1u %s\n", b1u_version());
        return 0;
    }
    if (!strcmp(cmd, "help") || !strcmp(cmd, "--help") || !strcmp(cmd, "-h")) { usage(); return 0; }
    if (!strcmp(cmd, "tensor")) return cmd_tensor(argc - 2, argv + 2);
    if (!strcmp(cmd, "learn")) return cmd_learn(argc - 2, argv + 2);
    if (!strcmp(cmd, "dataset")) return cmd_dataset(argc, argv);
    if (!strcmp(cmd, "svg")) return cmd_svg(argc - 2, argv + 2);
    if (!strcmp(cmd, "vectorize")) return cmd_vectorize(argc - 2, argv + 2);
    if (!strcmp(cmd, "ground")) return cmd_ground(argc - 2, argv + 2);
    if (!strcmp(cmd, "enlarge")) return cmd_enlarge(argc - 2, argv + 2);
    if (!strcmp(cmd, "animate")) return cmd_animate(argc - 2, argv + 2, 0);
    if (!strcmp(cmd, "inbetween")) return cmd_inbetween(argc - 2, argv + 2);
    /* render and video take a vector scene, an SVG or a traced directory as well as a prompt */
    if ((!strcmp(cmd, "render") || !strcmp(cmd, "video")) && argc > 2 && is_vector_input(argv[2]))
        return cmd_animate(argc - 2, argv + 2, !strcmp(cmd, "render"));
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
        report_synth();
        if (o.dump_tensors) {
            b1u_tpack pk;
            b1u_tpack_init(&pk);
            if (b1u_engine_snapshot(e, o.t, b1u_engine_frame_at(e, o.t), &pk, err, sizeof err) || b1u_tpack_save(&pk, o.dump_tensors)) {
                fprintf(stderr, "b1u: tensor snapshot failed: %s\n", err);
                b1u_tpack_free(&pk);
                return 1;
            }
            fprintf(stderr, "  wrote %s: %d tensors (exact f32 planes, frame, program, uniforms, parameters)\n", o.dump_tensors, pk.n);
            b1u_tpack_free(&pk);
        }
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
        if (o.from > 0 || o.to >= 0) {
            if (fmt != B1U_FMT_PNGSEQ) { fprintf(stderr, "b1u: --from/--to need a PNG sequence output (-o dir/prefix)\n"); return 2; }
            if (g_synth.s)
                fprintf(stderr, "  note: with --corpus a range starts a new shot at frame %d; its frames match a full run only from a cut on\n", o.from);
            if (b1u_export_frames(e, out, dur, o.fps, o.from, o.to, progress, NULL, err, sizeof err)) {
                fprintf(stderr, "b1u: %s\n", err);
                return 1;
            }
            fprintf(stderr, "  wrote frames [%d, %d) of %s\n", o.from, o.to < 0 ? (int)(dur * o.fps + 0.5f) : o.to, out);
            report_synth();
            b1u_engine_free(e);
            return 0;
        }
        if (b1u_export_video(e, out, fmt, dur, o.fps, o.audio, progress, NULL, err, sizeof err)) {
            fprintf(stderr, "b1u: %s\n", err);
            return 1;
        }
        fprintf(stderr, "  wrote %s: %.1fs @ %.0f fps, %dx%d in %.1f s\n", out, dur, o.fps, o.w, o.h, (b1u_now_ms() - t0) / 1000.0);
        report_synth();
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
        if (apply_overrides(&o, s, err, sizeof err)) { fprintf(stderr, "b1u: %s\n", err); free(s); return 1; }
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
    if (!strcmp(cmd, "serve")) {
        if (o.corpus) {
            b1u_synth_opts so = o.so;
            so.threads = o.threads;
            so.seed = b1u_synth_seed_for(o.seed); /* each request sets its own (b1u_synth_set_seed) */
            if (b1u_serve_set_corpus(o.corpus, &so, err, sizeof err)) { fprintf(stderr, "b1u: %s\n", err); return 1; }
            fprintf(stderr, "  synth options: k=%d rounds=%d structure=%g subject=%g grade=%g plate=%g anchor=%g\n", so.k, so.rounds,
                    (double)so.structure, (double)so.subject, (double)so.grade, (double)so.plate, (double)so.anchor);
            fprintf(stderr, "  synth: every render generates from %s (add &synth=0 to a request to opt out)\n", o.corpus);
        }
        return b1u_serve(o.host, o.port, o.w, o.h, o.threads, o.max_seconds);
    }
    if (!strcmp(cmd, "inspect")) {
        if (!o.prompt) { fprintf(stderr, "b1u inspect image.png\n"); return 2; }
        return cmd_inspect(o.prompt);
    }
    if (!strcmp(cmd, "bench")) return cmd_bench(&o);
    if (!strcmp(cmd, "trace")) return cmd_trace(&o);
    if (!strcmp(cmd, "params")) {
        b1u_scene *s = malloc(sizeof *s);
        int rc = 0;
        if (o.scene_file) {
            size_t n;
            uint8_t *d = b1u_read_file(o.scene_file, &n);
            if (!d) { fprintf(stderr, "b1u: cannot read %s\n", o.scene_file); free(s); return 1; }
            rc = b1u_scene_read(s, (const char *)d, err, sizeof err);
            free(d);
        } else if (o.prompt) {
            b1u_scene_from_prompt(s, o.prompt, o.seed);
            b1u_scene_finalize(s);
        } else {
            fprintf(stderr, "b1u params \"<prompt>\" | --scene f.b1s [-o p.b1w]\n");
            free(s);
            return 2;
        }
        if (rc == 0) rc = apply_overrides(&o, s, err, sizeof err);
        if (rc) { fprintf(stderr, "b1u: %s\n", err); free(s); return 1; }
        if (s->mode != B1U_MODE_PAINT) {
            printf("# mode %s: parameterised by its .b1s fields (b1u scene); no named PAINT parameters\n",
                   s->mode == B1U_MODE_MOTION ? "motion" : "3d");
            free(s);
            return 0;
        }
        b1u_param ps[96];
        int n = b1u_paint_params(s, ps, 96);
        printf("# PAINT/%s parameters (%d); paste lines into a .b1s, or pass --param name=v,...\n",
               s->paint_tmpl == B1U_PT_CORRIDOR ? "corridor" : "forest", n);
        for (int i = 0; i < n; i++) {
            const b1u_param *ov = b1u_scene_param_find(s, ps[i].name);
            printf("param %-20s ", ps[i].name);
            for (int k = 0; k < ps[i].n; k++) printf("%s%.6g", k ? "," : "", (double)ps[i].v[k]);
            printf("%s\n", ov ? "    # overridden" : "");
        }
        if (o.out) {
            b1u_tpack pk;
            b1u_tpack_init(&pk);
            for (int i = 0; i < n; i++) {
                b1u_tensor *t = b1u_tpack_add_f32(&pk, ps[i].name, ps[i].v, ps[i].n);
                snprintf(t->meta, sizeof t->meta, "source=%s\n", b1u_scene_param_find(s, ps[i].name) ? "override" : "template");
            }
            char sb[32];
            b1u_tpack_meta(&pk, "generator", "b1u " B1U_VERSION_STRING);
            b1u_tpack_meta(&pk, "kind", "paint-parameters");
            b1u_tpack_meta(&pk, "template", s->paint_tmpl == B1U_PT_CORRIDOR ? "corridor" : "forest");
            b1u_tpack_meta(&pk, "prompt", s->prompt);
            snprintf(sb, sizeof sb, "%llu", (unsigned long long)s->seed);
            b1u_tpack_meta(&pk, "seed", sb);
            b1u_tpack_meta(&pk, "note", "authored/procedural parameters, not trained weights");
            if (b1u_tpack_save(&pk, o.out)) { fprintf(stderr, "b1u: cannot write %s\n", o.out); rc = 1; }
            else fprintf(stderr, "  wrote %s: %d parameter tensors\n", o.out, pk.n);
            b1u_tpack_free(&pk);
        }
        free(s);
        return rc;
    }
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
