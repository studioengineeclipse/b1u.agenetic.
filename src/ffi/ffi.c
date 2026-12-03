/* The flat C ABI for foreign-function bindings: see include/b1u/ffi.h.
 *
 * An engine here remembers its content's prompt and seed, so an attached synthesiser is
 * ranked and seeded exactly as the CLI ranks and seeds it, and re-targeted when the content
 * changes. A binding therefore cannot get that bookkeeping wrong. Corpora are reference-
 * counted with atomics: engines on any threads share one, and it outlives its last user. */
#include "b1u/ffi.h"

#include "b1u/b1u.h"
#include "b1u/codec.h"
#include "b1u/scene.h"
#include "b1u/synth.h"
#include "b1u/tensor.h"

#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct b1u_ffi_corpus {
    b1u_synth *proto; /* the corpus, read-only once loaded; views share its arrays */
    atomic_int refs;
};

struct b1u_ffi_engine {
    b1u_engine *e;
    char *prompt;          /* what the synthesiser ranks the corpus by (the CLI's choice) */
    uint64_t seed;         /* the render seed; the synth seed derives from it */
    b1u_ffi_corpus *corpus;
    b1u_synth *view;       /* owned by the engine's post stage while attached */
};

static void say(char *err, size_t errn, const char *fmt, ...) {
    if (!err || !errn) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, errn, fmt, ap);
    va_end(ap);
}

/* the library's message, through a local buffer when the caller passed none */
#define ERRBUF(err, errn) \
    char local_[256] = "";  \
    if (!(err) || !(errn)) { (err) = local_; (errn) = sizeof local_; }

int b1u_ffi_abi(void) { return B1U_FFI_ABI; }
const char *b1u_ffi_version(void) { return B1U_VERSION_STRING; }

void *b1u_ffi_alloc(size_t n) { return calloc(1, n ? n : 1); }
void b1u_ffi_free(void *p) { free(p); }

static char *dup_text(const char *s) {
    size_t n = strlen(s);
    char *d = malloc(n + 1);
    if (d) memcpy(d, s, n + 1);
    return d;
}

/* ---- corpora */

static void corpus_ref(b1u_ffi_corpus *c) { atomic_fetch_add_explicit(&c->refs, 1, memory_order_relaxed); }

void b1u_ffi_corpus_release(b1u_ffi_corpus *c) {
    if (!c) return;
    if (atomic_fetch_sub_explicit(&c->refs, 1, memory_order_acq_rel) == 1) {
        b1u_synth_free(c->proto);
        free(c);
    }
}

b1u_ffi_corpus *b1u_ffi_corpus_load(const char *path, const char *options, char *err, size_t errn) {
    ERRBUF(err, errn);
    if (!path) { say(err, errn, "no corpus path"); return NULL; }
    b1u_synth_opts o;
    b1u_synth_defaults(&o);
    if (b1u_synth_opts_parse(&o, options, err, errn)) return NULL;
    b1u_tpack pk;
    if (b1u_tpack_load(&pk, path, err, errn)) return NULL;
    b1u_synth *s = b1u_synth_new(&pk, &o, err, errn);
    b1u_tpack_free(&pk);
    if (!s) return NULL;
    b1u_ffi_corpus *c = malloc(sizeof *c);
    if (!c) { b1u_synth_free(s); say(err, errn, "out of memory"); return NULL; }
    c->proto = s;
    atomic_init(&c->refs, 1);
    return c;
}

/* ---- engines */

b1u_ffi_engine *b1u_ffi_engine_new(int w, int h, int threads, char *err, size_t errn) {
    ERRBUF(err, errn);
    b1u_engine *en = b1u_engine_new(w, h, threads);
    if (!en) { say(err, errn, "invalid engine size %dx%d or thread count %d", w, h, threads); return NULL; }
    b1u_ffi_engine *e = calloc(1, sizeof *e);
    if (!e) { b1u_engine_free(en); say(err, errn, "out of memory"); return NULL; }
    e->e = en;
    return e;
}

void b1u_ffi_engine_detach(b1u_ffi_engine *e) {
    if (!e || !e->corpus) return;
    b1u_engine_set_post_owned(e->e, NULL, NULL, NULL); /* frees the view, which uses the corpus */
    e->view = NULL;
    b1u_ffi_corpus_release(e->corpus);
    e->corpus = NULL;
}

void b1u_ffi_engine_free(b1u_ffi_engine *e) {
    if (!e) return;
    b1u_ffi_engine_detach(e);
    b1u_engine_free(e->e);
    free(e->prompt);
    free(e);
}

int b1u_ffi_engine_width(const b1u_ffi_engine *e) { return b1u_engine_width(e->e); }
int b1u_ffi_engine_height(const b1u_ffi_engine *e) { return b1u_engine_height(e->e); }

/* rank and seed the view for the engine's content, as the CLI does for the same request */
static void target(b1u_ffi_engine *e) {
    if (!e->view) return;
    b1u_synth_set_seed(e->view, b1u_synth_seed_for(e->seed));
    b1u_synth_set_prompt(e->view, e->prompt);
}

static int set_content(b1u_ffi_engine *e, const char *prompt, uint64_t seed, char *err, size_t errn) {
    char *p = prompt ? dup_text(prompt) : NULL;
    if (prompt && !p) { say(err, errn, "out of memory"); return -1; }
    free(e->prompt);
    e->prompt = p;
    e->seed = seed;
    target(e);
    return 0;
}

int b1u_ffi_engine_prompt(b1u_ffi_engine *e, const char *prompt, uint64_t seed, char *err, size_t errn) {
    ERRBUF(err, errn);
    if (!prompt) { say(err, errn, "no prompt"); return -1; }
    if (b1u_engine_set_prompt(e->e, prompt, seed, err, errn)) return -1;
    return set_content(e, prompt, seed, err, errn);
}

int b1u_ffi_engine_scene(b1u_ffi_engine *e, const char *b1s, char *err, size_t errn) {
    ERRBUF(err, errn);
    if (!b1s) { say(err, errn, "no scene text"); return -1; }
    b1u_scene *s = malloc(sizeof *s);
    if (!s) { say(err, errn, "out of memory"); return -1; }
    int rc = b1u_scene_read(s, b1s, err, errn) || b1u_engine_set_scene(e->e, s, err, errn) ? -1 : 0;
    /* `b1u render --scene` ranks by the scene's own prompt and seeds as its default seed, 0 */
    if (!rc) rc = set_content(e, b1u_engine_scene(e->e)->prompt, 0, err, errn);
    free(s);
    return rc;
}

char *b1u_ffi_engine_scene_text(const b1u_ffi_engine *e) {
    const b1u_scene *s = b1u_engine_scene(e->e);
    if (!s) return NULL;
    b1u_buf b;
    b1u_buf_init(&b);
    b1u_scene_write(s, &b);
    b1u_buf_u8(&b, 0);
    return (char *)b.data; /* realloc'd memory: b1u_ffi_free releases it */
}

int b1u_ffi_engine_frame_at(const b1u_ffi_engine *e, float t) { return b1u_engine_frame_at(e->e, t); }

int b1u_ffi_video_frames(float duration, float fps) { return b1u_video_frames(duration, fps); }
float b1u_ffi_video_time(int frame, float fps) { return b1u_video_time(frame, fps); }

int b1u_ffi_engine_render(b1u_ffi_engine *e, float t, int frame, uint8_t *rgb, size_t rgb_len, char *err,
                          size_t errn) {
    ERRBUF(err, errn);
    size_t n = (size_t)b1u_engine_width(e->e) * (size_t)b1u_engine_height(e->e) * 3;
    if (!rgb || rgb_len != n) {
        say(err, errn, "the output buffer holds %zu bytes; a %dx%d frame is %zu", rgb_len, b1u_engine_width(e->e),
            b1u_engine_height(e->e), n);
        return -1;
    }
    return b1u_engine_render(e->e, t, frame, rgb, err, errn) ? -1 : 0;
}

int b1u_ffi_engine_attach(b1u_ffi_engine *e, b1u_ffi_corpus *c, char *err, size_t errn) {
    ERRBUF(err, errn);
    if (!c) { say(err, errn, "no corpus"); return -1; }
    corpus_ref(c); /* before detaching: re-attaching the same corpus must not free it */
    b1u_ffi_engine_detach(e);
    e->corpus = c;
    e->view = b1u_synth_share(c->proto);
    target(e);
    b1u_engine_set_post_owned(e->e, b1u_synth_post, e->view, b1u_synth_free_void);
    return 0;
}

int b1u_ffi_engine_synth_stats(const b1u_ffi_engine *e, double out[4]) {
    if (!e->view) return -1;
    b1u_synth_stats st;
    b1u_synth_get_stats(e->view, &st);
    out[0] = st.mean_err;
    out[1] = st.coherence;
    out[2] = st.coherence_detail;
    out[3] = st.ms;
    return 0;
}

/* ---- images */

int b1u_ffi_png(const uint8_t *rgb, int w, int h, uint8_t **png, size_t *png_len, char *err, size_t errn) {
    ERRBUF(err, errn);
    if (!rgb || !png || !png_len || w < 1 || h < 1) { say(err, errn, "invalid image"); return -1; }
    b1u_buf b;
    b1u_buf_init(&b);
    if (b1u_png_encode(rgb, w, h, 3, 6, NULL, 0, &b)) {
        b1u_buf_free(&b);
        say(err, errn, "PNG encoding failed");
        return -1;
    }
    *png = b.data;
    *png_len = b.len;
    return 0;
}
