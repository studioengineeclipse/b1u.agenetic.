/* JNI glue for the Java binding (bindings/java/src/b1u). Handles are C pointers carried as
 * Java longs; ownership is in the Java classes (Engine, Synth), which never pass a freed
 * handle here. Every failure becomes a b1u.B1UException carrying the library's message. */
#include <jni.h>
#include <stdlib.h>
#include <string.h>

#include "b1u/b1u.h"
#include "b1u/scene.h"
#include "b1u/synth.h"
#include "b1u/tensor.h"

static void throw_b1u(JNIEnv *env, const char *msg) {
    jclass c = (*env)->FindClass(env, "b1u/B1UException");
    if (c) (*env)->ThrowNew(env, c, msg && *msg ? msg : "b1u: unknown error");
}

static void throw_oom(JNIEnv *env) {
    jclass c = (*env)->FindClass(env, "java/lang/OutOfMemoryError");
    if (c) (*env)->ThrowNew(env, c, "b1u: native allocation failed");
}

/* text crosses as standard UTF-8 bytes (String.getBytes(UTF_8)), not JNI's modified UTF-8,
 * which encodes characters outside the BMP differently from what the CLI receives. Returns a
 * NUL-terminated copy, or NULL with an exception pending. */
static char *utf(JNIEnv *env, jbyteArray s) {
    if (!s) return NULL;
    jsize n = (*env)->GetArrayLength(env, s);
    char *d = malloc((size_t)n + 1);
    if (!d) { throw_oom(env); return NULL; }
    (*env)->GetByteArrayRegion(env, s, 0, n, (jbyte *)d);
    d[n] = 0;
    if (memchr(d, 0, (size_t)n)) { free(d); throw_b1u(env, "b1u: text contains a NUL character"); return NULL; }
    return d;
}

static jbyteArray bytes(JNIEnv *env, const void *p, size_t n) {
    jbyteArray r = (*env)->NewByteArray(env, (jsize)n);
    if (r) (*env)->SetByteArrayRegion(env, r, 0, (jsize)n, (const jbyte *)p);
    return r;
}

#define ENGINE(h) ((b1u_engine *)(intptr_t)(h))
#define SYNTH(h) ((b1u_synth *)(intptr_t)(h))

JNIEXPORT jbyteArray JNICALL Java_b1u_Native_version(JNIEnv *env, jclass c) {
    return bytes(env, B1U_VERSION_STRING, strlen(B1U_VERSION_STRING));
}

JNIEXPORT jlong JNICALL Java_b1u_Native_engineNew(JNIEnv *env, jclass c, jint w, jint h, jint threads) {
    b1u_engine *e = b1u_engine_new(w, h, threads);
    if (!e) throw_b1u(env, "b1u: invalid engine size or thread count");
    return (jlong)(intptr_t)e;
}

JNIEXPORT void JNICALL Java_b1u_Native_engineFree(JNIEnv *env, jclass c, jlong e) { b1u_engine_free(ENGINE(e)); }

JNIEXPORT jint JNICALL Java_b1u_Native_engineWidth(JNIEnv *env, jclass c, jlong e) { return b1u_engine_width(ENGINE(e)); }
JNIEXPORT jint JNICALL Java_b1u_Native_engineHeight(JNIEnv *env, jclass c, jlong e) { return b1u_engine_height(ENGINE(e)); }

JNIEXPORT void JNICALL Java_b1u_Native_enginePrompt(JNIEnv *env, jclass c, jlong e, jbyteArray prompt, jlong seed) {
    char *p = utf(env, prompt), err[256] = "";
    if (!p) return;
    if (b1u_engine_set_prompt(ENGINE(e), p, (uint64_t)seed, err, sizeof err)) throw_b1u(env, err);
    free(p);
}

/* a .b1s scene (the text `b1u scene` writes, or the Ruby scene DSL) */
JNIEXPORT void JNICALL Java_b1u_Native_engineScene(JNIEnv *env, jclass c, jlong e, jbyteArray text) {
    char *t = utf(env, text), err[256] = "";
    if (!t) return;
    b1u_scene *s = malloc(sizeof *s);
    if (!s) { free(t); throw_oom(env); return; }
    if (b1u_scene_read(s, t, err, sizeof err) || b1u_engine_set_scene(ENGINE(e), s, err, sizeof err)) throw_b1u(env, err);
    free(s);
    free(t);
}

JNIEXPORT jbyteArray JNICALL Java_b1u_Native_engineSceneText(JNIEnv *env, jclass c, jlong e) {
    const b1u_scene *s = b1u_engine_scene(ENGINE(e));
    if (!s) return NULL;
    b1u_buf b;
    b1u_buf_init(&b);
    b1u_scene_write(s, &b);
    jbyteArray r = bytes(env, b.data, b.len);
    b1u_buf_free(&b);
    return r;
}

/* the scene's own prompt (what --scene ranks the corpus by), or NULL */
JNIEXPORT jbyteArray JNICALL Java_b1u_Native_engineScenePrompt(JNIEnv *env, jclass c, jlong e) {
    const b1u_scene *s = b1u_engine_scene(ENGINE(e));
    return s ? bytes(env, s->prompt, strlen(s->prompt)) : NULL;
}

JNIEXPORT jint JNICALL Java_b1u_Native_engineFrameAt(JNIEnv *env, jclass c, jlong e, jfloat t) {
    return b1u_engine_frame_at(ENGINE(e), t);
}

/* render into a native buffer, then copy: the render runs worker threads for milliseconds,
 * which a JNI critical section must not span */
JNIEXPORT void JNICALL Java_b1u_Native_engineRender(JNIEnv *env, jclass c, jlong e, jfloat t, jint frame, jbyteArray out) {
    b1u_engine *en = ENGINE(e);
    size_t n = (size_t)b1u_engine_width(en) * b1u_engine_height(en) * 3;
    if ((size_t)(*env)->GetArrayLength(env, out) != n) { throw_b1u(env, "b1u: output array is not width*height*3"); return; }
    uint8_t *rgb = malloc(n);
    char err[256] = "";
    if (!rgb) { throw_oom(env); return; }
    if (b1u_engine_render(en, t, frame, rgb, err, sizeof err)) throw_b1u(env, err);
    else (*env)->SetByteArrayRegion(env, out, 0, (jsize)n, (const jbyte *)rgb);
    free(rgb);
}

/* ---- SYNTH: options travel as a double[] in this fixed order (Synth.Options mirrors it) */
enum { O_K, O_ROUNDS, O_ROUNDS_CONT, O_PASSES, O_STRUCTURE, O_BLUR, O_COHERENCE, O_CHROMA, O_GUIDE_MIX, O_SHARP,
       O_LEVELS, O_PLACE, O_SUBJECT, O_GRADE, O_ENERGY, O_ANCHOR, O_CUT, O_FILL_HOLES, O_PLATE, O_THREADS, O_SEED, O_N };

JNIEXPORT jint JNICALL Java_b1u_Native_synthOptionCount(JNIEnv *env, jclass c) { return O_N; }

JNIEXPORT jdoubleArray JNICALL Java_b1u_Native_synthDefaults(JNIEnv *env, jclass c) {
    b1u_synth_opts o;
    b1u_synth_defaults(&o);
    double v[O_N] = {[O_K] = o.k, [O_ROUNDS] = o.rounds, [O_ROUNDS_CONT] = o.rounds_cont, [O_PASSES] = o.passes,
                     [O_STRUCTURE] = o.structure, [O_BLUR] = o.blur, [O_COHERENCE] = o.coherence, [O_CHROMA] = o.chroma,
                     [O_GUIDE_MIX] = o.guide_mix, [O_SHARP] = o.sharp, [O_LEVELS] = o.levels, [O_PLACE] = o.place,
                     [O_SUBJECT] = o.subject, [O_GRADE] = o.grade, [O_ENERGY] = o.energy, [O_ANCHOR] = o.anchor,
                     [O_CUT] = o.cut, [O_FILL_HOLES] = o.fill_holes, [O_PLATE] = o.plate, [O_THREADS] = o.threads,
                     [O_SEED] = (double)o.seed};
    jdoubleArray r = (*env)->NewDoubleArray(env, O_N);
    if (r) (*env)->SetDoubleArrayRegion(env, r, 0, O_N, v);
    return r;
}

JNIEXPORT jlong JNICALL Java_b1u_Native_synthLoad(JNIEnv *env, jclass c, jbyteArray path, jdoubleArray opts) {
    if ((*env)->GetArrayLength(env, opts) != O_N) { throw_b1u(env, "b1u: synth options array has the wrong length"); return 0; }
    double v[O_N];
    (*env)->GetDoubleArrayRegion(env, opts, 0, O_N, v);
    /* float fields take the double's float value: the same value the CLI's strtof gives */
    b1u_synth_opts o = {.k = (int)v[O_K], .rounds = (int)v[O_ROUNDS], .rounds_cont = (int)v[O_ROUNDS_CONT],
                        .passes = (int)v[O_PASSES], .structure = (float)v[O_STRUCTURE], .blur = (int)v[O_BLUR],
                        .coherence = (float)v[O_COHERENCE], .chroma = (float)v[O_CHROMA], .guide_mix = (float)v[O_GUIDE_MIX],
                        .sharp = (float)v[O_SHARP], .levels = (int)v[O_LEVELS], .place = (float)v[O_PLACE],
                        .subject = (float)v[O_SUBJECT], .grade = (float)v[O_GRADE], .energy = (float)v[O_ENERGY],
                        .anchor = (float)v[O_ANCHOR], .cut = (float)v[O_CUT], .fill_holes = (int)v[O_FILL_HOLES],
                        .plate = (float)v[O_PLATE], .threads = (int)v[O_THREADS], .seed = (uint64_t)v[O_SEED]};
    char *p = utf(env, path), err[256] = "";
    if (!p) return 0;
    b1u_tpack pk;
    b1u_synth *s = NULL;
    if (b1u_tpack_load(&pk, p, err, sizeof err) == 0) {
        s = b1u_synth_new(&pk, &o, err, sizeof err);
        b1u_tpack_free(&pk);
    }
    free(p);
    if (!s) throw_b1u(env, err);
    return (jlong)(intptr_t)s;
}

/* options as the CLI spells them ("--k 2 --grade 0"), parsed by the library's own parser, so
 * a bad option fails with the CLI's message */
JNIEXPORT jlong JNICALL Java_b1u_Native_synthLoadText(JNIEnv *env, jclass c, jbyteArray path, jbyteArray options) {
    char *p = utf(env, path), *t = options ? utf(env, options) : NULL, err[256] = "";
    if (!p || (options && !t)) { free(p); free(t); return 0; }
    b1u_synth_opts o;
    b1u_synth_defaults(&o);
    b1u_synth *s = NULL;
    b1u_tpack pk;
    if (b1u_synth_opts_parse(&o, t, err, sizeof err) == 0 && b1u_tpack_load(&pk, p, err, sizeof err) == 0) {
        s = b1u_synth_new(&pk, &o, err, sizeof err);
        b1u_tpack_free(&pk);
    }
    free(p);
    free(t);
    if (!s) throw_b1u(env, err);
    return (jlong)(intptr_t)s;
}

JNIEXPORT jint JNICALL Java_b1u_Native_videoFrames(JNIEnv *env, jclass c, jfloat duration, jfloat fps) {
    return b1u_video_frames(duration, fps);
}

JNIEXPORT jfloat JNICALL Java_b1u_Native_videoTime(JNIEnv *env, jclass c, jint frame, jfloat fps) {
    return b1u_video_time(frame, fps);
}

JNIEXPORT void JNICALL Java_b1u_Native_synthFree(JNIEnv *env, jclass c, jlong s) { b1u_synth_free(SYNTH(s)); }

/* the engine takes a view of its own over the shared corpus, seeded and ranked for its
 * prompt as the CLI seeds it; the engine owns (and frees) the view */
JNIEXPORT jlong JNICALL Java_b1u_Native_synthAttach(JNIEnv *env, jclass c, jlong e, jlong proto, jbyteArray prompt, jlong seed) {
    char *p = prompt ? utf(env, prompt) : NULL;
    if (prompt && !p) return 0;
    b1u_synth *v = b1u_synth_share(SYNTH(proto));
    b1u_synth_set_seed(v, b1u_synth_seed_for((uint64_t)seed));
    b1u_synth_set_prompt(v, p);
    b1u_engine_set_post_owned(ENGINE(e), b1u_synth_post, v, b1u_synth_free_void);
    free(p);
    return (jlong)(intptr_t)v;
}

JNIEXPORT void JNICALL Java_b1u_Native_synthRetarget(JNIEnv *env, jclass c, jlong view, jbyteArray prompt, jlong seed) {
    char *p = prompt ? utf(env, prompt) : NULL;
    if (prompt && !p) return;
    b1u_synth_set_seed(SYNTH(view), b1u_synth_seed_for((uint64_t)seed));
    b1u_synth_set_prompt(SYNTH(view), p);
    free(p);
}

JNIEXPORT void JNICALL Java_b1u_Native_engineDetach(JNIEnv *env, jclass c, jlong e) {
    b1u_engine_set_post_owned(ENGINE(e), NULL, NULL, NULL); /* frees the view */
}

JNIEXPORT jdoubleArray JNICALL Java_b1u_Native_synthStats(JNIEnv *env, jclass c, jlong view) {
    b1u_synth_stats st;
    b1u_synth_get_stats(SYNTH(view), &st);
    double v[4] = {st.mean_err, st.coherence, st.coherence_detail, st.ms};
    jdoubleArray r = (*env)->NewDoubleArray(env, 4);
    if (r) (*env)->SetDoubleArrayRegion(env, r, 0, 4, v);
    return r;
}
