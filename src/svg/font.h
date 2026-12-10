/*
 * B1U fonts (internal to src/svg): a reader for the fonts installed on the machine, from
 * scratch. TrueType (glyf) and OpenType CFF outlines, single files and collections; the
 * character map, advances, kerning (GPOS pairs, or the old kern table) and standard
 * ligatures. Faces are found by scanning the font directories once, matched by family,
 * weight and style the way CSS does, read when first used and kept for the life of the
 * process.
 */
#ifndef B1U_SVG_FONT_H
#define B1U_SVG_FONT_H

#include <stdint.h>

typedef struct b1u_face b1u_face;

/* where an outline goes: font units, y up */
typedef struct {
    void *ctx;
    void (*move)(void *ctx, float x, float y);
    void (*line)(void *ctx, float x, float y);
    void (*cubic)(void *ctx, float x1, float y1, float x2, float y2, float x, float y);
    void (*close)(void *ctx);
} b1u_pathsink;

typedef struct {
    float upem;
    float asc, desc;        /* above and below the baseline (both positive), font units */
    float xh, caph;         /* x height and cap height */
    float ul_pos, ul_thick; /* underline offset (negative: below the baseline) and thickness */
    float st_pos, st_thick; /* line-through */
    int weight, italic;     /* 1..1000; 1 italic or oblique */
} b1u_face_info;

#define B1U_FONT_CHAIN 16
/* the faces to try for a font-family list, in order: the families named, then the default,
 * then fallbacks for characters those lack; and whether each needs synthetic bold or slant */
typedef struct {
    int n;
    int ent[B1U_FONT_CHAIN];
    unsigned char fake_bold[B1U_FONT_CHAIN], fake_italic[B1U_FONT_CHAIN];
} b1u_font_chain;

/* families: a CSS font-family list ("Arial", 'Times New Roman', serif). Returns the number
 * of faces (0 when the machine has no readable font). Thread-safe, as is everything here. */
int b1u_font_select(const char *families, int weight, int italic, b1u_font_chain *out);
/* the chain's face i, read on first use (NULL if it cannot be read) */
const b1u_face *b1u_font_face(const b1u_font_chain *c, int i);
/* the first face of the chain that maps cp: its index, and the glyph in *gid; -1 if none.
 * When none does, the first face of the machine's that does (the closest to the weight and
 * style asked for) joins the chain. */
int b1u_font_find(b1u_font_chain *c, uint32_t cp, int *gid, int weight, int italic);

int b1u_face_glyph(const b1u_face *f, uint32_t cp);          /* 0: not mapped */
float b1u_face_advance(const b1u_face *f, int gid);          /* font units */
float b1u_face_kern(const b1u_face *f, int left, int right); /* font units, added to left's advance */
/* standard ligatures (liga, clig, rlig) over n glyphs in place; span[i] counts the input
 * glyphs that glyph i stands for. Returns the new count. */
int b1u_face_ligate(const b1u_face *f, int *gids, int *span, int n);
int b1u_face_outline(const b1u_face *f, int gid, const b1u_pathsink *sink); /* 0 ok */
void b1u_face_info_get(const b1u_face *f, b1u_face_info *info);
const char *b1u_face_family(const b1u_face *f);

/* how many faces the scan found (it runs on first use) */
int b1u_font_count(void);

#endif
