/*
 * B1U SYNTH — non-parametric pixel generation from a learned corpus.
 *
 * Learning stores real frames from videos or images as a tensor corpus. Those frames are
 * the engine's weights: every pixel B1U generates in this mode is a pixel that was really
 * drawn, painted or filmed, with its linework, shading, grain and compression texture intact.
 *
 * Generation runs on the Atom Fabric. The fabric is stacked: the output region on top, then
 * K corpus frames chosen for the shot, each frame occupying its own band of atoms with its
 * pixels and structure features in the memory stack. Every output atom keeps a
 * nearest-neighbour field entry (corpus frame, x, y) and improves it by PatchMatch:
 * jump-flood propagation from neighbouring atoms at halving distances, plus seeded random
 * search through the corpus. The patch it points at is the corpus patch that best fits the
 * guide (B1U's own render of the prompt: world, light, figures) around that atom. Finally
 * every atom votes the pixels of the overlapping matched patches into the output.
 *
 * There is no neural network anywhere: the weights are the corpus, and inference is a
 * deterministic, seeded search. The output is bit-identical for any thread count.
 */
#ifndef B1U_SYNTH_H
#define B1U_SYNTH_H

#include "b1u/tensor.h"
#ifdef __cplusplus
extern "C" {
#endif

/* Decode videos and images into a corpus pack. PNG is decoded natively; video containers
 * and JPEG go through ffmpeg (decode only). Frames are scaled to cover w x h, centre-cropped,
 * sampled every `every_sec` seconds, and near-duplicates are dropped.
 *   "frames" u8 [N, h, w, 3]   (qscale 1/255): the corpus pixels
 *   "source" i32 [N, 2]        source file index, time in ms
 *   "subject" u8 [N, h, w]     where each frame has drawn subjects (inked characters, creatures)
 * tags[i] (may be NULL) captions source i ("forest ruins moth creature"); captions are how a
 * prompt finds its material, the way a captioned dataset is searched. */
int b1u_corpus_learn(const char *const *paths, const char *const *tags, int npaths, int w, int h, float every_sec,
                     int max_frames, b1u_tpack *out, char *err, size_t errn);

typedef struct b1u_synth b1u_synth;

typedef struct {
    int k;           /* corpus frames stacked per shot (default 6) */
    int rounds;      /* EM rounds (search + vote) for a new shot (default 4) */
    int rounds_cont; /* EM rounds when continuing from the previous frame (default 2) */
    int passes;      /* PatchMatch passes per round (default 4, even) */
    float structure; /* weight of the guide's layout against the corpus texture (default 2) */
    int blur;        /* guide low-pass radius in pixels (0: height / 60) */
    float coherence; /* bias toward propagated (coherent) matches, 0..0.9 (default 0.3) */
    float chroma;    /* weight of colour in the match, relative to luminance (default 0.35) */
    float guide_mix; /* how much of the guide's colour is kept in the output (default 0) */
    float sharp;     /* final vote: weight of the atom's own match against its 8 neighbours (default 4) */
    int levels;      /* pyramid levels, coarse to fine (default 3) */
    float place;     /* placement prior: cost of copying from far up/down the frame (default 0.04) */
    float subject;   /* weight of the subject channel: drawn subjects where the guide has them,
                        scenery elsewhere (default 0.4) */
    float grade;     /* how far the output's colour moves toward the guide's light (default 0.5) */
    float energy;    /* weight of texture energy (busy vs flat) in the match (default 0: off) */
    float anchor;    /* how rigidly an aligned corpus character stays in place on its figure (default 20) */
    float cut;       /* mean guide change (0..1) that starts a new shot in video (default 0.06) */
    int fill_holes;  /* fill the plate's character holes when its masks had motion evidence:
                        steadier video, slightly more fragmented drawing (default 0) */
    float plate;     /* lay the cleanest world frame (minus its characters) under the guide, 0..1,
                        panning with the camera (default -1: auto, 0.8 when the shot has
                        characters, off for pure scenery) */
    int threads;
    uint64_t seed;
} b1u_synth_opts;

void b1u_synth_defaults(b1u_synth_opts *o);
/* options as the CLI spells them, shared by the CLI and every binding so that one option
 * string means one synthesiser everywhere: "--k 2 --grade 0 --plate auto --fill-holes".
 * Values are read as floats (integer options truncate) and checked against the CLI's ranges.
 * opt_arity: 1 if the flag takes a value, 0 for a switch, -1 if it is not a synth option.
 * opt_set: value is NULL for a switch. Both setters return 0, or -1 with the reason in err. */
int b1u_synth_opt_arity(const char *flag);
int b1u_synth_opt_set(b1u_synth_opts *o, const char *flag, const char *value, char *err, size_t errn);
int b1u_synth_opts_parse(b1u_synth_opts *o, const char *text, char *err, size_t errn);
/* corpus must hold "frames"; it is copied, so the pack may be freed afterwards */
b1u_synth *b1u_synth_new(const b1u_tpack *corpus, const b1u_synth_opts *o, char *err, size_t errn);
/* generate one w x h frame guided by guide_rgb into out_rgb (may alias guide_rgb).
 * subject (w*h, 0..1, may be NULL) marks where the guide has characters: there the corpus's
 * drawn subjects are copied, elsewhere its scenery. NULL estimates it from the guide's ink.
 * continue_field carries the field and the chosen corpus frames from the previous call
 * (temporal coherence for video); it is ignored if the size changed. */
int b1u_synth_frame(b1u_synth *s, const uint8_t *guide_rgb, const float *subject, int w, int h, uint8_t *out_rgb,
                    int continue_field, char *err, size_t errn);
/* where frame i of a sequence (n frames of w x h RGB8; src[j] = source of frame j, or NULL)
 * has drawn subjects, 0..1: ink lines, motion against the camera-compensated neighbours of
 * the same source, and a colour model grown from those cores. No learned model. */
void b1u_synth_subject_map(const uint8_t *frames, const int *src, int n, int i, int w, int h, float *out);
/* rank corpus frames by how many of the prompt's words their captions carry: scenery words
 * for the world, character words (by B1U's lexicon) for the subject slots */
void b1u_synth_set_prompt(b1u_synth *s, const char *prompt);
/* the time (s) of the next frame. A new shot starts its characters' animation clock there;
 * continued frames step each character through its own clip by (t - shot start) at the
 * corpus's sampling interval. The engine post hook sets it for you. */
void b1u_synth_set_time(b1u_synth *s, float t);
/* engine post hook: continues the field when frame == previous frame + 1 */
int b1u_synth_post(void *synth, uint8_t *rgb, const float *subject, int w, int h, float t, int frame, char *err,
                   size_t errn);
/* statistics of the last frame */
typedef struct {
    int chosen[16], k;   /* corpus frame indices stacked for the shot */
    double ms;           /* wall time of the last frame */
    double mean_err;     /* mean patch distance of the final field */
    double coherence;    /* fraction of atoms whose match continues its right neighbour's */
    double coherence_detail; /* the same, among atoms where the output has drawn detail */
    int levels;
    int nsubj;           /* chosen frames aligned onto the guide's subject */
    uint64_t lane_ops;
} b1u_synth_stats;
void b1u_synth_get_stats(const b1u_synth *s, b1u_synth_stats *st);
void b1u_synth_free(b1u_synth *s);
void b1u_synth_free_void(void *s); /* for b1u_engine_set_post_owned */
/* a synthesiser of its own (field, fabrics, prompt ranking) over proto's corpus, which is
 * shared read-only: proto must outlive it. For many concurrent sessions over one corpus. */
b1u_synth *b1u_synth_share(const b1u_synth *proto);
/* the seed of the synthesiser's search (b1u_synth_opts.seed), e.g. per request on a shared
 * view. A frame already built is rebuilt for the new seed. */
void b1u_synth_set_seed(b1u_synth *s, uint64_t seed);
/* the synth seed for a render seed, as every B1U front end derives it: the render's seed,
 * 1 for seed 0. A CLI render and an HTTP request with the same seed give the same pixels. */
static inline uint64_t b1u_synth_seed_for(uint64_t render_seed) { return render_seed ? render_seed : 1; }

#ifdef __cplusplus
}
#endif

#endif
