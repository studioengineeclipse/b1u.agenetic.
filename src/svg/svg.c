/*
 * B1U SVG: reader and anti-aliased rasterizer, from scratch (see include/b1u/svg.h).
 *
 * Reading is two passes over the XML text. The first collects what may be referenced
 * before it is defined: gradients (with their stops and href chains), <style> rules, and
 * the offsets of elements with an id (for <use>). The second walks the tree in document
 * order with the inherited style and the current transform, and turns every visible
 * element into a shape: path commands normalised to moves, lines, cubics and closes in the
 * root's user space, and a fill and a stroke paint.
 *
 * Drawing flattens each shape through the canvas matrix to within a fifth of a pixel and
 * fills it scanline by scanline: 16 sub-scanlines per pixel row, each crossing's span added
 * with its exact horizontal coverage, the winding counted for the fill rule. A stroke is
 * the nonzero union of a quad per segment, a wedge or disc per join, and its caps.
 */
#include "b1u/svg.h"

#include <ctype.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#define SVG_PI 3.14159265358979323846f
#define SUBS 16          /* sub-scanlines per pixel row */
#define FLAT_TOL 0.2f    /* curve flattening tolerance, px */
#define MAX_DEPTH 48     /* nesting and <use> recursion */

/* ------------------------------------------------------------------ matrices */

void b1u_mat_mul(const float a[6], const float b[6], float r[6]) {
    float t[6];
    t[0] = b[0] * a[0] + b[2] * a[1];
    t[1] = b[1] * a[0] + b[3] * a[1];
    t[2] = b[0] * a[2] + b[2] * a[3];
    t[3] = b[1] * a[2] + b[3] * a[3];
    t[4] = b[0] * a[4] + b[2] * a[5] + b[4];
    t[5] = b[1] * a[4] + b[3] * a[5] + b[5];
    memcpy(r, t, sizeof t);
}

int b1u_mat_inv(const float a[6], float r[6]) {
    float det = a[0] * a[3] - a[1] * a[2];
    if (fabsf(det) < 1e-12f) return 0;
    float id = 1.0f / det, t[6];
    t[0] = a[3] * id;
    t[1] = -a[1] * id;
    t[2] = -a[2] * id;
    t[3] = a[0] * id;
    t[4] = -(t[0] * a[4] + t[2] * a[5]);
    t[5] = -(t[1] * a[4] + t[3] * a[5]);
    memcpy(r, t, sizeof t);
    return 1;
}

static void mat_id(float m[6]) {
    m[0] = m[3] = 1;
    m[1] = m[2] = m[4] = m[5] = 0;
}

static void mat_apply(const float m[6], float x, float y, float *ox, float *oy) {
    *ox = m[0] * x + m[2] * y + m[4];
    *oy = m[1] * x + m[3] * y + m[5];
}

static float mat_scale(const float m[6]) { return sqrtf(fabsf(m[0] * m[3] - m[1] * m[2])); }

/* ------------------------------------------------------------------ storage */

static int grow(void **p, int *cap, int need, size_t sz) {
    if (need <= *cap) return 0;
    int nc = *cap ? *cap : 64;
    while (nc < need) nc *= 2;
    void *q = realloc(*p, (size_t)nc * sz);
    if (!q) return -1;
    *p = q;
    *cap = nc;
    return 0;
}

enum { PC_MOVE = 0, PC_LINE, PC_CUBIC, PC_CLOSE };
typedef struct {
    int op;
    float p[6];
} pcmd;

enum { PAINT_NONE = 0, PAINT_COLOR, PAINT_GRAD };
typedef struct {
    int kind;
    float c[4];  /* colour (straight alpha) */
    int grad;    /* gradient index */
    float gm[6]; /* gradient space -> root user space */
} paint;

typedef struct {
    float off, c[4];
} gstop;

#define MAX_STOPS 64
enum { GA_X1, GA_Y1, GA_X2, GA_Y2, GA_CX, GA_CY, GA_R, GA_FX, GA_FY, GA_N };
typedef struct {
    char id[64], href[64];
    int radial, units_user, spread;
    int has_units, has_spread, has_tf, has[GA_N], pct[GA_N];
    float tf[6], v[GA_N];
    int nstop;
    gstop stops[MAX_STOPS];
    int resolved;
} grad;

typedef struct {
    int c0, nc;
    paint fill, stroke;
    float fill_a, stroke_a; /* opacity multipliers */
    int evenodd;
    float sw; /* stroke width in root user units */
    int join, cap;
    float miter;
    int ndash;
    float dash[8], dash_off;
    float bb[4]; /* bounds in root user space, the stroke included */
} shape;

typedef struct {
    char sel[96];
    char *decl;
} cssrule;

typedef struct {
    char id[64];
    long off;
} idref;

struct b1u_svg {
    float vb[4], width, height;
    pcmd *cmd;
    int ncmd, capcmd;
    shape *sh;
    int nsh, capsh;
    grad *g;
    int ng, capg;
    int skipped;
    char skipped_names[96];
};

/* parsing context (not kept) */
typedef struct {
    b1u_svg *s;
    const char *text, *end;
    cssrule *css;
    int ncss, capcss;
    idref *ids;
    int nids, capids;
    int failed;
    int uses, use_depth; /* <use> expansions in all, and nested */
    char *err;
    size_t errn;
    /* scratch for a path in local coordinates */
    pcmd *loc;
    int nloc, caploc;
} pctx;

/* ------------------------------------------------------------------ numbers and colours */

static int is_ws(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; }

static const char *skip_wsc(const char *p, const char *e) {
    while (p < e && (is_ws(*p) || *p == ',')) p++;
    return p;
}

/* a float in SVG/CSS syntax; no locale. Returns the end, or p if none. */
static const char *parse_float(const char *p, const char *e, float *out) {
    const char *q = p;
    double sign = 1, v = 0;
    int digits = 0;
    if (q < e && (*q == '+' || *q == '-')) {
        if (*q == '-') sign = -1;
        q++;
    }
    while (q < e && *q >= '0' && *q <= '9') {
        v = v * 10 + (*q - '0');
        q++;
        digits++;
    }
    if (q < e && *q == '.') {
        q++;
        double f = 0.1;
        while (q < e && *q >= '0' && *q <= '9') {
            v += (*q - '0') * f;
            f *= 0.1;
            q++;
            digits++;
        }
    }
    if (!digits) return p;
    if (q < e && (*q == 'e' || *q == 'E')) {
        const char *r = q + 1;
        int es = 1, ev = 0, ed = 0;
        if (r < e && (*r == '+' || *r == '-')) {
            if (*r == '-') es = -1;
            r++;
        }
        while (r < e && *r >= '0' && *r <= '9') {
            if (ev < 400) ev = ev * 10 + (*r - '0');
            r++;
            ed++;
        }
        if (ed) {
            v *= pow(10.0, es * ev);
            q = r;
        }
    }
    *out = (float)(sign * v);
    return q;
}

/* a length with a unit; percentages relative to ref */
static float parse_length_s(const char *p, const char *e, float ref, int *ok) {
    float v = 0;
    p = skip_wsc(p, e);
    const char *q = parse_float(p, e, &v);
    if (q == p) {
        if (ok) *ok = 0;
        return 0;
    }
    if (ok) *ok = 1;
    if (q < e) {
        if (*q == '%') return v * ref / 100.0f;
        if (q + 1 < e) {
            if (!strncmp(q, "px", 2)) return v;
            if (!strncmp(q, "pt", 2)) return v * (96.0f / 72.0f);
            if (!strncmp(q, "pc", 2)) return v * 16.0f;
            if (!strncmp(q, "mm", 2)) return v * (96.0f / 25.4f);
            if (!strncmp(q, "cm", 2)) return v * (96.0f / 2.54f);
            if (!strncmp(q, "in", 2)) return v * 96.0f;
            if (!strncmp(q, "em", 2)) return v * 16.0f;
            if (!strncmp(q, "ex", 2)) return v * 8.0f;
        }
    }
    return v;
}

typedef struct {
    const char *n;
    unsigned rgb;
} ncolor;
static const ncolor named[] = {
    {"aliceblue", 0xf0f8ff}, {"antiquewhite", 0xfaebd7}, {"aqua", 0x00ffff}, {"aquamarine", 0x7fffd4}, {"azure", 0xf0ffff},
    {"beige", 0xf5f5dc}, {"bisque", 0xffe4c4}, {"black", 0x000000}, {"blanchedalmond", 0xffebcd}, {"blue", 0x0000ff},
    {"blueviolet", 0x8a2be2}, {"brown", 0xa52a2a}, {"burlywood", 0xdeb887}, {"cadetblue", 0x5f9ea0}, {"chartreuse", 0x7fff00},
    {"chocolate", 0xd2691e}, {"coral", 0xff7f50}, {"cornflowerblue", 0x6495ed}, {"cornsilk", 0xfff8dc}, {"crimson", 0xdc143c},
    {"cyan", 0x00ffff}, {"darkblue", 0x00008b}, {"darkcyan", 0x008b8b}, {"darkgoldenrod", 0xb8860b}, {"darkgray", 0xa9a9a9},
    {"darkgreen", 0x006400}, {"darkgrey", 0xa9a9a9}, {"darkkhaki", 0xbdb76b}, {"darkmagenta", 0x8b008b}, {"darkolivegreen", 0x556b2f},
    {"darkorange", 0xff8c00}, {"darkorchid", 0x9932cc}, {"darkred", 0x8b0000}, {"darksalmon", 0xe9967a}, {"darkseagreen", 0x8fbc8f},
    {"darkslateblue", 0x483d8b}, {"darkslategray", 0x2f4f4f}, {"darkslategrey", 0x2f4f4f}, {"darkturquoise", 0x00ced1},
    {"darkviolet", 0x9400d3}, {"deeppink", 0xff1493}, {"deepskyblue", 0x00bfff}, {"dimgray", 0x696969}, {"dimgrey", 0x696969},
    {"dodgerblue", 0x1e90ff}, {"firebrick", 0xb22222}, {"floralwhite", 0xfffaf0}, {"forestgreen", 0x228b22}, {"fuchsia", 0xff00ff},
    {"gainsboro", 0xdcdcdc}, {"ghostwhite", 0xf8f8ff}, {"gold", 0xffd700}, {"goldenrod", 0xdaa520}, {"gray", 0x808080},
    {"green", 0x008000}, {"greenyellow", 0xadff2f}, {"grey", 0x808080}, {"honeydew", 0xf0fff0}, {"hotpink", 0xff69b4},
    {"indianred", 0xcd5c5c}, {"indigo", 0x4b0082}, {"ivory", 0xfffff0}, {"khaki", 0xf0e68c}, {"lavender", 0xe6e6fa},
    {"lavenderblush", 0xfff0f5}, {"lawngreen", 0x7cfc00}, {"lemonchiffon", 0xfffacd}, {"lightblue", 0xadd8e6}, {"lightcoral", 0xf08080},
    {"lightcyan", 0xe0ffff}, {"lightgoldenrodyellow", 0xfafad2}, {"lightgray", 0xd3d3d3}, {"lightgreen", 0x90ee90}, {"lightgrey", 0xd3d3d3},
    {"lightpink", 0xffb6c1}, {"lightsalmon", 0xffa07a}, {"lightseagreen", 0x20b2aa}, {"lightskyblue", 0x87cefa},
    {"lightslategray", 0x778899}, {"lightslategrey", 0x778899}, {"lightsteelblue", 0xb0c4de}, {"lightyellow", 0xffffe0},
    {"lime", 0x00ff00}, {"limegreen", 0x32cd32}, {"linen", 0xfaf0e6}, {"magenta", 0xff00ff}, {"maroon", 0x800000},
    {"mediumaquamarine", 0x66cdaa}, {"mediumblue", 0x0000cd}, {"mediumorchid", 0xba55d3}, {"mediumpurple", 0x9370db},
    {"mediumseagreen", 0x3cb371}, {"mediumslateblue", 0x7b68ee}, {"mediumspringgreen", 0x00fa9a}, {"mediumturquoise", 0x48d1cc},
    {"mediumvioletred", 0xc71585}, {"midnightblue", 0x191970}, {"mintcream", 0xf5fffa}, {"mistyrose", 0xffe4e1}, {"moccasin", 0xffe4b5},
    {"navajowhite", 0xffdead}, {"navy", 0x000080}, {"oldlace", 0xfdf5e6}, {"olive", 0x808000}, {"olivedrab", 0x6b8e23},
    {"orange", 0xffa500}, {"orangered", 0xff4500}, {"orchid", 0xda70d6}, {"palegoldenrod", 0xeee8aa}, {"palegreen", 0x98fb98},
    {"paleturquoise", 0xafeeee}, {"palevioletred", 0xdb7093}, {"papayawhip", 0xffefd5}, {"peachpuff", 0xffdab9}, {"peru", 0xcd853f},
    {"pink", 0xffc0cb}, {"plum", 0xdda0dd}, {"powderblue", 0xb0e0e6}, {"purple", 0x800080}, {"rebeccapurple", 0x663399},
    {"red", 0xff0000}, {"rosybrown", 0xbc8f8f}, {"royalblue", 0x4169e1}, {"saddlebrown", 0x8b4513}, {"salmon", 0xfa8072},
    {"sandybrown", 0xf4a460}, {"seagreen", 0x2e8b57}, {"seashell", 0xfff5ee}, {"sienna", 0xa0522d}, {"silver", 0xc0c0c0},
    {"skyblue", 0x87ceeb}, {"slateblue", 0x6a5acd}, {"slategray", 0x708090}, {"slategrey", 0x708090}, {"snow", 0xfffafa},
    {"springgreen", 0x00ff7f}, {"steelblue", 0x4682b4}, {"tan", 0xd2b48c}, {"teal", 0x008080}, {"thistle", 0xd8bfd8},
    {"tomato", 0xff6347}, {"turquoise", 0x40e0d0}, {"violet", 0xee82ee}, {"wheat", 0xf5deb3}, {"white", 0xffffff},
    {"whitesmoke", 0xf5f5f5}, {"yellow", 0xffff00}, {"yellowgreen", 0x9acd32},
};

static int hexv(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* a CSS colour into rgba 0..1; returns 1 if it is one */
static int parse_color(const char *p, const char *e, float c[4]) {
    while (p < e && is_ws(*p)) p++;
    while (e > p && is_ws(e[-1])) e--;
    size_t n = (size_t)(e - p);
    if (!n) return 0;
    c[3] = 1;
    if (*p == '#') {
        int d[8], k = 0;
        for (const char *q = p + 1; q < e && k < 8; q++) {
            int h = hexv(*q);
            if (h < 0) return 0;
            d[k++] = h;
        }
        if (k == 3 || k == 4) {
            for (int i = 0; i < 3; i++) c[i] = (float)(d[i] * 17) / 255.0f;
            if (k == 4) c[3] = (float)(d[3] * 17) / 255.0f;
            return 1;
        }
        if (k == 6 || k == 8) {
            for (int i = 0; i < 3; i++) c[i] = (float)(d[2 * i] * 16 + d[2 * i + 1]) / 255.0f;
            if (k == 8) c[3] = (float)(d[6] * 16 + d[7]) / 255.0f;
            return 1;
        }
        return 0;
    }
    if (n > 4 && (!strncmp(p, "rgb(", 4) || !strncmp(p, "rgba(", 5))) {
        const char *q = p + (p[3] == 'a' ? 5 : 4);
        for (int i = 0; i < 4; i++) {
            q = skip_wsc(q, e);
            while (q < e && *q == '/') q = skip_wsc(q + 1, e);
            float v;
            const char *r = parse_float(q, e, &v);
            if (r == q) {
                if (i == 3) break;
                return 0;
            }
            int pct = r < e && *r == '%';
            if (pct) r++;
            if (i < 3) c[i] = pct ? v / 100.0f : v / 255.0f;
            else c[3] = pct ? v / 100.0f : v;
            q = r;
        }
        for (int i = 0; i < 4; i++) c[i] = c[i] < 0 ? 0 : c[i] > 1 ? 1 : c[i];
        return 1;
    }
    char low[32];
    if (n >= sizeof low) return 0;
    for (size_t i = 0; i < n; i++) low[i] = (char)tolower((unsigned char)p[i]);
    low[n] = 0;
    if (!strcmp(low, "transparent")) {
        c[0] = c[1] = c[2] = c[3] = 0;
        return 1;
    }
    int lo = 0, hi = (int)(sizeof named / sizeof named[0]) - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2, r = strcmp(low, named[mid].n);
        if (!r) {
            unsigned v = named[mid].rgb;
            c[0] = (float)((v >> 16) & 255) / 255.0f;
            c[1] = (float)((v >> 8) & 255) / 255.0f;
            c[2] = (float)(v & 255) / 255.0f;
            return 1;
        }
        if (r < 0) hi = mid - 1;
        else lo = mid + 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ XML */

typedef struct {
    const char *n;
    int nl;
    const char *v;
    int vl;
} xattr;

#define MAX_ATTR 64
typedef struct {
    const char *name;
    int nl;
    int na;
    xattr a[MAX_ATTR];
    int selfclose;
    const char *start, *after;
} xtag;

enum { XT_EOF = 0, XT_START, XT_END };

static const char *find_str(const char *p, const char *e, const char *s) {
    size_t n = strlen(s);
    while (p + n <= e) {
        if (*p == *s && !memcmp(p, s, n)) return p;
        p++;
    }
    return NULL;
}

static const char *xml_next(const char *p, const char *e, xtag *t, int *kind) {
    for (;;) {
        while (p < e && *p != '<') p++;
        if (p >= e) {
            *kind = XT_EOF;
            return e;
        }
        if (e - p >= 4 && !memcmp(p, "<!--", 4)) {
            const char *q = find_str(p + 4, e, "-->");
            p = q ? q + 3 : e;
            continue;
        }
        if (e - p >= 9 && !memcmp(p, "<![CDATA[", 9)) {
            const char *q = find_str(p + 9, e, "]]>");
            p = q ? q + 3 : e;
            continue;
        }
        if (p + 1 < e && p[1] == '?') {
            const char *q = find_str(p + 2, e, "?>");
            p = q ? q + 2 : e;
            continue;
        }
        if (p + 1 < e && p[1] == '!') {
            int depth = 0;
            p += 2;
            while (p < e) {
                if (*p == '[') depth++;
                else if (*p == ']') depth--;
                else if (*p == '>' && depth <= 0) break;
                p++;
            }
            if (p < e) p++;
            continue;
        }
        if (p + 1 < e && p[1] == '/') {
            p += 2;
            t->name = p;
            while (p < e && !is_ws(*p) && *p != '>') p++;
            t->nl = (int)(p - t->name);
            while (p < e && *p != '>') p++;
            if (p < e) p++;
            *kind = XT_END;
            return p;
        }
        t->start = p;
        p++;
        t->name = p;
        while (p < e && !is_ws(*p) && *p != '>' && *p != '/') p++;
        t->nl = (int)(p - t->name);
        t->na = 0;
        t->selfclose = 0;
        for (;;) {
            while (p < e && is_ws(*p)) p++;
            if (p >= e) break;
            if (*p == '>') {
                p++;
                break;
            }
            if (*p == '/' && p + 1 < e && p[1] == '>') {
                p += 2;
                t->selfclose = 1;
                break;
            }
            const char *an = p;
            while (p < e && !is_ws(*p) && *p != '=' && *p != '>' && *p != '/') p++;
            int anl = (int)(p - an);
            if (!anl) {
                p++;
                continue;
            }
            while (p < e && is_ws(*p)) p++;
            const char *av = p;
            int avl = 0;
            if (p < e && *p == '=') {
                p++;
                while (p < e && is_ws(*p)) p++;
                if (p < e && (*p == '"' || *p == '\'')) {
                    char q = *p++;
                    av = p;
                    while (p < e && *p != q) p++;
                    avl = (int)(p - av);
                    if (p < e) p++;
                } else {
                    av = p;
                    while (p < e && !is_ws(*p) && *p != '>') p++;
                    avl = (int)(p - av);
                }
            }
            if (t->na < MAX_ATTR) {
                t->a[t->na].n = an;
                t->a[t->na].nl = anl;
                t->a[t->na].v = av;
                t->a[t->na].vl = avl;
                t->na++;
            }
        }
        t->after = p;
        *kind = XT_START;
        return p;
    }
}

static int name_is(const char *n, int nl, const char *s) { return (int)strlen(s) == nl && !memcmp(n, s, (size_t)nl); }

/* the local part of a possibly prefixed name ("svg:path" -> "path") */
static void local_name(const char **n, int *nl) {
    for (int i = 0; i < *nl; i++)
        if ((*n)[i] == ':') {
            *n += i + 1;
            *nl -= i + 1;
            return;
        }
}

static const xattr *attr(const xtag *t, const char *name) {
    for (int i = 0; i < t->na; i++)
        if (name_is(t->a[i].n, t->a[i].nl, name)) return &t->a[i];
    return NULL;
}

/* an attribute's value, entities decoded, into buf */
static int attr_str(const xattr *a, char *buf, size_t bn) {
    if (!a || !bn) return 0;
    size_t k = 0;
    for (int i = 0; i < a->vl && k + 1 < bn; i++) {
        char c = a->v[i];
        if (c == '&') {
            const char *s = a->v + i, *e = a->v + a->vl, *semi = memchr(s, ';', (size_t)(e - s));
            if (semi && semi - s < 12) {
                int len = (int)(semi - s);
                int ch = -1;
                if (len == 4 && !memcmp(s, "&amp", 4)) ch = '&';
                else if (len == 3 && !memcmp(s, "&lt", 3)) ch = '<';
                else if (len == 3 && !memcmp(s, "&gt", 3)) ch = '>';
                else if (len == 5 && !memcmp(s, "&quot", 5)) ch = '"';
                else if (len == 5 && !memcmp(s, "&apos", 5)) ch = '\'';
                else if (len > 2 && s[1] == '#') ch = (int)(s[2] == 'x' ? strtol(s + 3, NULL, 16) : strtol(s + 2, NULL, 10));
                if (ch > 0 && ch < 128) {
                    buf[k++] = (char)ch;
                    i += len;
                    continue;
                }
            }
        }
        buf[k++] = c;
    }
    buf[k] = 0;
    return 1;
}

/* past the element whose start tag ends at p (its children and its end tag) */
static const char *skip_subtree(const char *p, const char *e) {
    int depth = 1, kind;
    xtag t;
    while (depth > 0) {
        p = xml_next(p, e, &t, &kind);
        if (kind == XT_EOF) return e;
        if (kind == XT_START && !t.selfclose) depth++;
        else if (kind == XT_END) depth--;
    }
    return p;
}

/* ------------------------------------------------------------------ style */

enum { PK_NONE = 0, PK_COLOR, PK_URL, PK_CURRENT };
enum { JOIN_MITER = 0, JOIN_ROUND, JOIN_BEVEL };
enum { CAP_BUTT = 0, CAP_ROUND, CAP_SQUARE };

typedef struct {
    float ctm[6];
    int fill_k, stroke_k;
    float fill_c[4], stroke_c[4];
    char fill_url[64], stroke_url[64];
    float fill_fb[4], stroke_fb[4]; /* url() fallback colours */
    int fill_hasfb, stroke_hasfb;
    float color[4];
    float fill_op, stroke_op, op_parent, op_own;
    float sw;
    int evenodd, join, cap;
    float miter;
    int ndash;
    float dash[8], dash_off;
    int display_none, hidden;
} style;

static void style_root(style *st) {
    memset(st, 0, sizeof *st);
    mat_id(st->ctm);
    st->fill_k = PK_COLOR;
    st->fill_c[3] = 1; /* black */
    st->stroke_k = PK_NONE;
    st->color[3] = 1;
    st->fill_op = st->stroke_op = st->op_parent = st->op_own = 1;
    st->sw = 1;
    st->miter = 4;
}

/* a child's inherited start (opacity and display do not inherit; opacity composes) */
static void style_child(const style *p, style *c) {
    *c = *p;
    c->op_parent = p->op_parent * p->op_own;
    c->op_own = 1;
    c->display_none = 0;
}

static int parse_paint(const char *p, const char *e, int *kind, float c[4], char url[64], float fb[4], int *hasfb) {
    while (p < e && is_ws(*p)) p++;
    while (e > p && is_ws(e[-1])) e--;
    if (e - p == 4 && !strncmp(p, "none", 4)) {
        *kind = PK_NONE;
        return 1;
    }
    if (e - p == 12 && !strncasecmp(p, "currentColor", 12)) {
        *kind = PK_CURRENT;
        return 1;
    }
    if (e - p > 4 && !strncmp(p, "url(", 4)) {
        const char *q = p + 4, *r = memchr(q, ')', (size_t)(e - q));
        if (!r) return 0;
        while (q < r && (is_ws(*q) || *q == '\'' || *q == '"')) q++;
        if (q < r && *q == '#') q++;
        const char *qe = r;
        while (qe > q && (is_ws(qe[-1]) || qe[-1] == '\'' || qe[-1] == '"')) qe--;
        size_t n = (size_t)(qe - q);
        if (n > 63) n = 63;
        memcpy(url, q, n);
        url[n] = 0;
        *kind = PK_URL;
        *hasfb = parse_color(r + 1, e, fb);
        return 1;
    }
    float t[4];
    if (parse_color(p, e, t)) {
        memcpy(c, t, sizeof t);
        *kind = PK_COLOR;
        return 1;
    }
    return 0;
}

static float clamp01(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }

static float parse_opacity(const char *p, const char *e) {
    float v = 1;
    p = skip_wsc(p, e);
    const char *q = parse_float(p, e, &v);
    if (q == p) return 1;
    if (q < e && *q == '%') v /= 100.0f;
    return clamp01(v);
}

/* one property (from an attribute, a CSS rule or style="") */
static void apply_prop(style *st, const char *n, int nl, const char *v, int vl) {
    const char *e = v + vl;
    while (v < e && is_ws(*v)) v++;
    while (e > v && is_ws(e[-1])) e--;
    {   /* drop !important */
        const char *imp = NULL;
        for (const char *q = v; q < e; q++)
            if (*q == '!') imp = q;
        if (imp && e - imp >= 10 && !strncmp(imp, "!important", 10)) {
            e = imp;
            while (e > v && is_ws(e[-1])) e--;
        }
    }
    if (e - v == 7 && !strncmp(v, "inherit", 7)) return;
#define IS(s) name_is(n, nl, s)
    if (IS("fill")) {
        parse_paint(v, e, &st->fill_k, st->fill_c, st->fill_url, st->fill_fb, &st->fill_hasfb);
    } else if (IS("stroke")) {
        parse_paint(v, e, &st->stroke_k, st->stroke_c, st->stroke_url, st->stroke_fb, &st->stroke_hasfb);
    } else if (IS("color")) {
        float c[4];
        if (parse_color(v, e, c)) memcpy(st->color, c, sizeof c);
    } else if (IS("fill-opacity")) {
        st->fill_op = parse_opacity(v, e);
    } else if (IS("stroke-opacity")) {
        st->stroke_op = parse_opacity(v, e);
    } else if (IS("opacity")) {
        st->op_own = parse_opacity(v, e);
    } else if (IS("stroke-width")) {
        int ok;
        float w = parse_length_s(v, e, 100.0f, &ok);
        if (ok && w >= 0) st->sw = w;
    } else if (IS("fill-rule")) {
        st->evenodd = e - v == 7 && !strncmp(v, "evenodd", 7);
    } else if (IS("stroke-linejoin")) {
        st->join = (e - v >= 5 && !strncmp(v, "round", 5)) ? JOIN_ROUND : (e - v >= 5 && !strncmp(v, "bevel", 5)) ? JOIN_BEVEL : JOIN_MITER;
    } else if (IS("stroke-linecap")) {
        st->cap = (e - v >= 5 && !strncmp(v, "round", 5)) ? CAP_ROUND : (e - v >= 6 && !strncmp(v, "square", 6)) ? CAP_SQUARE : CAP_BUTT;
    } else if (IS("stroke-miterlimit")) {
        float m;
        if (parse_float(v, e, &m) != v && m >= 1) st->miter = m;
    } else if (IS("stroke-dasharray")) {
        st->ndash = 0;
        if (e - v == 4 && !strncmp(v, "none", 4)) return;
        const char *q = v;
        float sum = 0;
        while (q < e && st->ndash < 8) {
            q = skip_wsc(q, e);
            int ok;
            const char *r = q;
            while (r < e && !is_ws(*r) && *r != ',') r++;
            float d = parse_length_s(q, r, 100.0f, &ok);
            if (!ok || d < 0) {
                st->ndash = 0;
                return;
            }
            st->dash[st->ndash++] = d;
            sum += d;
            q = r;
        }
        if (sum <= 0) st->ndash = 0;
        if (st->ndash & 1 && st->ndash <= 4) { /* an odd list repeats once */
            for (int i = 0, k = st->ndash; i < k; i++) st->dash[st->ndash++] = st->dash[i];
        }
    } else if (IS("stroke-dashoffset")) {
        int ok;
        float d = parse_length_s(v, e, 100.0f, &ok);
        if (ok) st->dash_off = d;
    } else if (IS("display")) {
        st->display_none = e - v == 4 && !strncmp(v, "none", 4);
    } else if (IS("visibility")) {
        st->hidden = (e - v == 6 && !strncmp(v, "hidden", 6)) || (e - v == 8 && !strncmp(v, "collapse", 8));
    }
#undef IS
}

/* "a: b; c: d" */
static void apply_decls(style *st, const char *p, const char *e) {
    while (p < e) {
        while (p < e && (is_ws(*p) || *p == ';')) p++;
        const char *n = p;
        while (p < e && *p != ':' && *p != ';') p++;
        if (p >= e || *p != ':') {
            while (p < e && *p != ';') p++;
            continue;
        }
        const char *ne = p;
        while (ne > n && is_ws(ne[-1])) ne--;
        p++;
        const char *v = p;
        int paren = 0;
        while (p < e && (*p != ';' || paren)) {
            if (*p == '(') paren++;
            else if (*p == ')') paren--;
            p++;
        }
        apply_prop(st, n, (int)(ne - n), v, (int)(p - v));
    }
}

static const char *presentation[] = {"fill", "stroke", "color", "fill-opacity", "stroke-opacity", "opacity", "stroke-width",
                                     "fill-rule", "stroke-linejoin", "stroke-linecap", "stroke-miterlimit", "stroke-dasharray",
                                     "stroke-dashoffset", "display", "visibility"};

/* does a simple selector (tag, .class, #id, tag.class, .a.b, *) match this element */
static int sel_match(const char *sel, const xtag *t, const char *ln, int lnl) {
    const char *p = sel;
    if (*p == '*') {
        p++;
        if (!*p) return 1;
    }
    if (*p && *p != '.' && *p != '#') {
        const char *q = p;
        while (*q && *q != '.' && *q != '#') q++;
        if ((int)(q - p) != lnl || memcmp(p, ln, (size_t)lnl)) return 0;
        p = q;
    }
    while (*p) {
        char k = *p++;
        const char *q = p;
        while (*q && *q != '.' && *q != '#') q++;
        int len = (int)(q - p);
        if (!len) return 0;
        if (k == '#') {
            const xattr *a = attr(t, "id");
            if (!a || a->vl != len || memcmp(a->v, p, (size_t)len)) return 0;
        } else {
            const xattr *a = attr(t, "class");
            if (!a) return 0;
            int found = 0;
            const char *c = a->v, *ce = a->v + a->vl;
            while (c < ce && !found) {
                while (c < ce && is_ws(*c)) c++;
                const char *w = c;
                while (c < ce && !is_ws(*c)) c++;
                if (c - w == len && !memcmp(w, p, (size_t)len)) found = 1;
            }
            if (!found) return 0;
        }
        p = q;
    }
    return 1;
}

static int parse_transform(const char *p, const char *e, float m[6]);

/* the element's own style from its parent's: presentation attributes, then CSS rules in
 * document order, then style="" */
static void element_style(pctx *X, const xtag *t, const style *parent, style *st) {
    style_child(parent, st);
    const char *ln = t->name;
    int lnl = t->nl;
    local_name(&ln, &lnl);
    for (int i = 0; i < t->na; i++)
        for (size_t k = 0; k < sizeof presentation / sizeof presentation[0]; k++)
            if (name_is(t->a[i].n, t->a[i].nl, presentation[k])) apply_prop(st, t->a[i].n, t->a[i].nl, t->a[i].v, t->a[i].vl);
    for (int r = 0; r < X->ncss; r++)
        if (sel_match(X->css[r].sel, t, ln, lnl)) apply_decls(st, X->css[r].decl, X->css[r].decl + strlen(X->css[r].decl));
    const xattr *sa = attr(t, "style");
    if (sa) apply_decls(st, sa->v, sa->v + sa->vl);
    const xattr *ta = attr(t, "transform");
    if (ta) {
        float m[6];
        if (parse_transform(ta->v, ta->v + ta->vl, m)) b1u_mat_mul(m, st->ctm, st->ctm);
    }
}

/* ------------------------------------------------------------------ transforms */

static int parse_transform(const char *p, const char *e, float out[6]) {
    float M[6];
    mat_id(M);
    while (p < e) {
        p = skip_wsc(p, e);
        if (p >= e) break;
        const char *n = p;
        while (p < e && isalpha((unsigned char)*p)) p++;
        int nl = (int)(p - n);
        while (p < e && is_ws(*p)) p++;
        if (p >= e || *p != '(' || !nl) return 0;
        p++;
        float a[6] = {0};
        int k = 0;
        for (;;) {
            p = skip_wsc(p, e);
            if (p < e && *p == ')') {
                p++;
                break;
            }
            float v;
            const char *q = parse_float(p, e, &v);
            if (q == p) return 0;
            if (k < 6) a[k++] = v;
            p = q;
        }
        float T[6];
        mat_id(T);
        if (name_is(n, nl, "matrix") && k == 6) {
            memcpy(T, a, sizeof T);
        } else if (name_is(n, nl, "translate") && k >= 1) {
            T[4] = a[0];
            T[5] = k > 1 ? a[1] : 0;
        } else if (name_is(n, nl, "scale") && k >= 1) {
            T[0] = a[0];
            T[3] = k > 1 ? a[1] : a[0];
        } else if (name_is(n, nl, "rotate") && k >= 1) {
            float r = a[0] * SVG_PI / 180.0f, c = cosf(r), s = sinf(r);
            T[0] = c;
            T[1] = s;
            T[2] = -s;
            T[3] = c;
            if (k >= 3) {
                T[4] = a[1] - c * a[1] + s * a[2];
                T[5] = a[2] - s * a[1] - c * a[2];
            }
        } else if (name_is(n, nl, "skewX") && k >= 1) {
            T[2] = tanf(a[0] * SVG_PI / 180.0f);
        } else if (name_is(n, nl, "skewY") && k >= 1) {
            T[1] = tanf(a[0] * SVG_PI / 180.0f);
        } else {
            return 0;
        }
        b1u_mat_mul(T, M, M); /* the list applies right to left */
    }
    memcpy(out, M, sizeof M);
    return 1;
}

/* ------------------------------------------------------------------ path data */

static int loc_push(pctx *X, int op, const float *p) {
    if (grow((void **)&X->loc, &X->caploc, X->nloc + 1, sizeof(pcmd))) return -1;
    pcmd *c = &X->loc[X->nloc++];
    c->op = op;
    memset(c->p, 0, sizeof c->p);
    int n = op == PC_CUBIC ? 6 : op == PC_CLOSE ? 0 : 2;
    for (int i = 0; i < n; i++) c->p[i] = p[i];
    return 0;
}

static void loc_cubic(pctx *X, float x1, float y1, float x2, float y2, float x, float y) {
    float p[6] = {x1, y1, x2, y2, x, y};
    loc_push(X, PC_CUBIC, p);
}

/* an elliptical arc (endpoint form, SVG F.6.5) as cubics of at most 90 degrees */
static void arc_to(pctx *X, float x0, float y0, float rx, float ry, float rot, int large, int sweep, float x, float y) {
    if (x0 == x && y0 == y) return;
    rx = fabsf(rx);
    ry = fabsf(ry);
    if (rx == 0 || ry == 0) {
        float p[2] = {x, y};
        loc_push(X, PC_LINE, p);
        return;
    }
    float phi = rot * SVG_PI / 180.0f, cp = cosf(phi), sp = sinf(phi);
    float dx = (x0 - x) * 0.5f, dy = (y0 - y) * 0.5f;
    float x1p = cp * dx + sp * dy, y1p = -sp * dx + cp * dy;
    float lam = (x1p * x1p) / (rx * rx) + (y1p * y1p) / (ry * ry);
    if (lam > 1) {
        float s = sqrtf(lam);
        rx *= s;
        ry *= s;
    }
    float num = rx * rx * ry * ry - rx * rx * y1p * y1p - ry * ry * x1p * x1p;
    float den = rx * rx * y1p * y1p + ry * ry * x1p * x1p;
    float co = den > 0 ? sqrtf(fmaxf(0.0f, num / den)) : 0;
    if (large == sweep) co = -co;
    float cxp = co * rx * y1p / ry, cyp = -co * ry * x1p / rx;
    float cx = cp * cxp - sp * cyp + (x0 + x) * 0.5f, cy = sp * cxp + cp * cyp + (y0 + y) * 0.5f;
    float ux = (x1p - cxp) / rx, uy = (y1p - cyp) / ry, vx = (-x1p - cxp) / rx, vy = (-y1p - cyp) / ry;
    float th1 = atan2f(uy, ux);
    float dth = atan2f(ux * vy - uy * vx, ux * vx + uy * vy);
    if (!sweep && dth > 0) dth -= 2 * SVG_PI;
    else if (sweep && dth < 0) dth += 2 * SVG_PI;
    int nseg = (int)ceilf(fabsf(dth) / (SVG_PI * 0.5f) - 1e-4f);
    if (nseg < 1) nseg = 1;
    float d = dth / (float)nseg, k = 4.0f / 3.0f * tanf(d * 0.25f);
    float th = th1;
    for (int i = 0; i < nseg; i++) {
        float c1 = cosf(th), s1 = sinf(th), c2 = cosf(th + d), s2 = sinf(th + d);
        float e1x = c1 - k * s1, e1y = s1 + k * c1, e2x = c2 + k * s2, e2y = s2 - k * c2;
        float px[3] = {e1x * rx, e2x * rx, c2 * rx}, py[3] = {e1y * ry, e2y * ry, s2 * ry};
        float q[6];
        for (int j = 0; j < 3; j++) {
            q[2 * j] = cp * px[j] - sp * py[j] + cx;
            q[2 * j + 1] = sp * px[j] + cp * py[j] + cy;
        }
        if (i == nseg - 1) {
            q[4] = x;
            q[5] = y;
        }
        loc_cubic(X, q[0], q[1], q[2], q[3], q[4], q[5]);
        th += d;
    }
}

/* path data into X->loc (absolute moves, lines, cubics, closes) */
static void parse_path(pctx *X, const char *p, const char *e) {
    float cx = 0, cy = 0, sx = 0, sy = 0, lcx = 0, lcy = 0; /* current, subpath start, last control */
    char cmd = 0, prev = 0;
    int open = 0;
    while (p < e) {
        p = skip_wsc(p, e);
        if (p >= e) break;
        if (isalpha((unsigned char)*p)) {
            cmd = *p++;
        } else if (!cmd) {
            return;
        }
        char C = (char)toupper((unsigned char)cmd);
        int rel = cmd != C;
        float a[7];
        int need = C == 'M' || C == 'L' || C == 'T' ? 2 : C == 'H' || C == 'V' ? 1 : C == 'C' ? 6 : C == 'S' || C == 'Q' ? 4 : C == 'A' ? 7 : 0;
        if (C == 'Z') {
            if (open) {
                loc_push(X, PC_CLOSE, NULL);
                open = 0;
            }
            cx = sx;
            cy = sy;
            prev = 'Z';
            cmd = 0;
            continue;
        }
        if (!need) return;
        int got = 0;
        for (int i = 0; i < need; i++) {
            p = skip_wsc(p, e);
            if (C == 'A' && (i == 3 || i == 4)) { /* flags may be packed: "a1 1 0 00 1 1" */
                if (p < e && (*p == '0' || *p == '1')) {
                    a[i] = (float)(*p - '0');
                    p++;
                    got++;
                    continue;
                }
                break;
            }
            const char *q = parse_float(p, e, &a[i]);
            if (q == p) break;
            p = q;
            got++;
        }
        if (got < need) return;
        float ox = rel ? cx : 0, oy = rel ? cy : 0;
        switch (C) {
        case 'M': {
            float q[2] = {a[0] + ox, a[1] + oy};
            loc_push(X, PC_MOVE, q);
            cx = sx = q[0];
            cy = sy = q[1];
            open = 1;
            cmd = rel ? 'l' : 'L'; /* further pairs are lines */
            break;
        }
        case 'L':
        case 'H':
        case 'V': {
            float q[2] = {cx, cy};
            if (C == 'L') {
                q[0] = a[0] + ox;
                q[1] = a[1] + oy;
            } else if (C == 'H') {
                q[0] = a[0] + ox;
            } else {
                q[1] = a[0] + oy;
            }
            if (!open) {
                float m[2] = {cx, cy};
                loc_push(X, PC_MOVE, m);
                sx = cx;
                sy = cy;
                open = 1;
            }
            loc_push(X, PC_LINE, q);
            cx = q[0];
            cy = q[1];
            break;
        }
        case 'C':
        case 'S': {
            float x1, y1, x2, y2, x, y;
            if (C == 'C') {
                x1 = a[0] + ox;
                y1 = a[1] + oy;
                x2 = a[2] + ox;
                y2 = a[3] + oy;
                x = a[4] + ox;
                y = a[5] + oy;
            } else {
                int refl = prev == 'C' || prev == 'S';
                x1 = refl ? 2 * cx - lcx : cx;
                y1 = refl ? 2 * cy - lcy : cy;
                x2 = a[0] + ox;
                y2 = a[1] + oy;
                x = a[2] + ox;
                y = a[3] + oy;
            }
            if (!open) {
                float m[2] = {cx, cy};
                loc_push(X, PC_MOVE, m);
                sx = cx;
                sy = cy;
                open = 1;
            }
            loc_cubic(X, x1, y1, x2, y2, x, y);
            lcx = x2;
            lcy = y2;
            cx = x;
            cy = y;
            break;
        }
        case 'Q':
        case 'T': {
            float qx, qy, x, y;
            if (C == 'Q') {
                qx = a[0] + ox;
                qy = a[1] + oy;
                x = a[2] + ox;
                y = a[3] + oy;
            } else {
                int refl = prev == 'Q' || prev == 'T';
                qx = refl ? 2 * cx - lcx : cx;
                qy = refl ? 2 * cy - lcy : cy;
                x = a[0] + ox;
                y = a[1] + oy;
            }
            if (!open) {
                float m[2] = {cx, cy};
                loc_push(X, PC_MOVE, m);
                sx = cx;
                sy = cy;
                open = 1;
            }
            loc_cubic(X, cx + 2.0f / 3.0f * (qx - cx), cy + 2.0f / 3.0f * (qy - cy), x + 2.0f / 3.0f * (qx - x), y + 2.0f / 3.0f * (qy - y), x, y);
            lcx = qx;
            lcy = qy;
            cx = x;
            cy = y;
            break;
        }
        case 'A': {
            float x = a[5] + ox, y = a[6] + oy;
            if (!open) {
                float m[2] = {cx, cy};
                loc_push(X, PC_MOVE, m);
                sx = cx;
                sy = cy;
                open = 1;
            }
            arc_to(X, cx, cy, a[0], a[1], a[2], a[3] != 0, a[4] != 0, x, y);
            cx = x;
            cy = y;
            break;
        }
        }
        prev = C;
    }
}

/* ------------------------------------------------------------------ shapes */

static void note_skip(b1u_svg *s, const char *n, int nl) {
    s->skipped++;
    char nm[24];
    if (nl > 23) nl = 23;
    memcpy(nm, n, (size_t)nl);
    nm[nl] = 0;
    /* list each kind once */
    const char *q = s->skipped_names;
    size_t L = strlen(nm);
    while ((q = strstr(q, nm))) {
        if ((q == s->skipped_names || q[-1] == ',') && (q[L] == 0 || q[L] == ',')) return;
        q += L;
    }
    size_t cur = strlen(s->skipped_names);
    if (cur + L + 2 < sizeof s->skipped_names) {
        if (cur) s->skipped_names[cur++] = ',';
        memcpy(s->skipped_names + cur, nm, L + 1);
    }
}

static int find_grad(const b1u_svg *s, const char *id) {
    for (int i = 0; i < s->ng; i++)
        if (!strcmp(s->g[i].id, id)) return i;
    return -1;
}

/* resolve a paint for a shape with local bounding box bb (x0, y0, x1, y1) */
static void make_paint(const b1u_svg *s, const style *st, int kind, const float *c, const char *url, const float *fb, int hasfb,
                       const float bb[4], paint *out) {
    memset(out, 0, sizeof *out);
    if (kind == PK_NONE) return;
    if (kind == PK_CURRENT) {
        out->kind = PAINT_COLOR;
        memcpy(out->c, st->color, sizeof out->c);
        return;
    }
    if (kind == PK_COLOR) {
        out->kind = PAINT_COLOR;
        memcpy(out->c, c, sizeof out->c);
        return;
    }
    int gi = find_grad(s, url);
    if (gi < 0 || !s->g[gi].nstop) {
        if (hasfb) {
            out->kind = PAINT_COLOR;
            memcpy(out->c, fb, sizeof out->c);
        }
        return;
    }
    const grad *g = &s->g[gi];
    if (g->nstop == 1) { /* one stop paints its colour */
        out->kind = PAINT_COLOR;
        memcpy(out->c, g->stops[0].c, sizeof out->c);
        return;
    }
    float U[6];
    mat_id(U);
    if (!g->units_user) {
        float bw = bb[2] - bb[0], bh = bb[3] - bb[1];
        if (bw <= 0 || bh <= 0) { /* no box: the last stop's colour */
            out->kind = PAINT_COLOR;
            memcpy(out->c, g->stops[g->nstop - 1].c, sizeof out->c);
            return;
        }
        U[0] = bw;
        U[3] = bh;
        U[4] = bb[0];
        U[5] = bb[1];
    }
    float T[6];
    if (g->has_tf) memcpy(T, g->tf, sizeof T);
    else mat_id(T);
    b1u_mat_mul(T, U, out->gm);
    b1u_mat_mul(out->gm, st->ctm, out->gm);
    out->kind = PAINT_GRAD;
    out->grad = gi;
    out->c[3] = 1;
}

static void add_shape(pctx *X, const style *st) {
    b1u_svg *s = X->s;
    if (X->nloc == 0 || st->hidden || st->display_none) return;
    float bb[4] = {1e30f, 1e30f, -1e30f, -1e30f};
    for (int i = 0; i < X->nloc; i++) {
        const pcmd *c = &X->loc[i];
        int n = c->op == PC_CUBIC ? 3 : c->op == PC_CLOSE ? 0 : 1;
        for (int j = 0; j < n; j++) {
            bb[0] = fminf(bb[0], c->p[2 * j]);
            bb[1] = fminf(bb[1], c->p[2 * j + 1]);
            bb[2] = fmaxf(bb[2], c->p[2 * j]);
            bb[3] = fmaxf(bb[3], c->p[2 * j + 1]);
        }
    }
    shape sh;
    memset(&sh, 0, sizeof sh);
    make_paint(s, st, st->fill_k, st->fill_c, st->fill_url, st->fill_fb, st->fill_hasfb, bb, &sh.fill);
    make_paint(s, st, st->stroke_k, st->stroke_c, st->stroke_url, st->stroke_fb, st->stroke_hasfb, bb, &sh.stroke);
    float op = st->op_parent * st->op_own;
    sh.fill_a = st->fill_op * op;
    sh.stroke_a = st->stroke_op * op;
    float sc = mat_scale(st->ctm);
    sh.sw = st->sw * sc;
    if (sh.sw <= 0) sh.stroke.kind = PAINT_NONE;
    if ((sh.fill.kind == PAINT_NONE || sh.fill_a <= 0) && (sh.stroke.kind == PAINT_NONE || sh.stroke_a <= 0)) return;
    sh.evenodd = st->evenodd;
    sh.join = st->join;
    sh.cap = st->cap;
    sh.miter = st->miter;
    sh.ndash = st->ndash;
    for (int i = 0; i < st->ndash; i++) sh.dash[i] = st->dash[i] * sc;
    sh.dash_off = st->dash_off * sc;
    if (grow((void **)&s->cmd, &s->capcmd, s->ncmd + X->nloc, sizeof(pcmd)) || grow((void **)&s->sh, &s->capsh, s->nsh + 1, sizeof(shape))) {
        X->failed = 1;
        return;
    }
    sh.c0 = s->ncmd;
    sh.nc = X->nloc;
    sh.bb[0] = sh.bb[1] = 1e30f;
    sh.bb[2] = sh.bb[3] = -1e30f;
    for (int i = 0; i < X->nloc; i++) {
        pcmd c = X->loc[i];
        int n = c.op == PC_CUBIC ? 3 : c.op == PC_CLOSE ? 0 : 1;
        for (int j = 0; j < n; j++) {
            mat_apply(st->ctm, c.p[2 * j], c.p[2 * j + 1], &c.p[2 * j], &c.p[2 * j + 1]);
            sh.bb[0] = fminf(sh.bb[0], c.p[2 * j]);
            sh.bb[1] = fminf(sh.bb[1], c.p[2 * j + 1]);
            sh.bb[2] = fmaxf(sh.bb[2], c.p[2 * j]);
            sh.bb[3] = fmaxf(sh.bb[3], c.p[2 * j + 1]);
        }
        s->cmd[s->ncmd++] = c;
    }
    if (sh.stroke.kind != PAINT_NONE) { /* a miter reaches at most miter x half width; square caps sqrt 2 */
        float pad = sh.sw * 0.5f * (sh.join == JOIN_MITER ? fmaxf(sh.miter, 1.42f) : 1.42f);
        sh.bb[0] -= pad;
        sh.bb[1] -= pad;
        sh.bb[2] += pad;
        sh.bb[3] += pad;
    }
    s->sh[s->nsh++] = sh;
}

static float attr_len(const xtag *t, const char *name, float ref, float def) {
    const xattr *a = attr(t, name);
    if (!a) return def;
    int ok;
    float v = parse_length_s(a->v, a->v + a->vl, ref, &ok);
    return ok ? v : def;
}

static void ellipse_path(pctx *X, float cx, float cy, float rx, float ry) {
    const float k = 0.5522847498f;
    float m[2] = {cx + rx, cy};
    loc_push(X, PC_MOVE, m);
    loc_cubic(X, cx + rx, cy + ry * k, cx + rx * k, cy + ry, cx, cy + ry);
    loc_cubic(X, cx - rx * k, cy + ry, cx - rx, cy + ry * k, cx - rx, cy);
    loc_cubic(X, cx - rx, cy - ry * k, cx - rx * k, cy - ry, cx, cy - ry);
    loc_cubic(X, cx + rx * k, cy - ry, cx + rx, cy - ry * k, cx + rx, cy);
    loc_push(X, PC_CLOSE, NULL);
}

static void points_path(pctx *X, const xattr *a, int close) {
    if (!a) return;
    const char *p = a->v, *e = a->v + a->vl;
    int n = 0;
    for (;;) {
        float x, y;
        p = skip_wsc(p, e);
        const char *q = parse_float(p, e, &x);
        if (q == p) break;
        p = skip_wsc(q, e);
        q = parse_float(p, e, &y);
        if (q == p) break;
        p = q;
        float pt[2] = {x, y};
        loc_push(X, n ? PC_LINE : PC_MOVE, pt);
        n++;
    }
    if (n && close) loc_push(X, PC_CLOSE, NULL);
}

/* geometry of a basic element into X->loc; returns 1 if it is a shape element */
static int element_geometry(pctx *X, const xtag *t, const char *ln, int lnl) {
    const b1u_svg *s = X->s;
    float rw = s->vb[2], rh = s->vb[3], rd = sqrtf((rw * rw + rh * rh) * 0.5f);
    X->nloc = 0;
    if (name_is(ln, lnl, "path")) {
        const xattr *d = attr(t, "d");
        if (d) parse_path(X, d->v, d->v + d->vl);
        return 1;
    }
    if (name_is(ln, lnl, "rect")) {
        float x = attr_len(t, "x", rw, 0), y = attr_len(t, "y", rh, 0), w = attr_len(t, "width", rw, 0), h = attr_len(t, "height", rh, 0);
        if (w <= 0 || h <= 0) return 1;
        const xattr *ax = attr(t, "rx"), *ay = attr(t, "ry");
        float rx = ax ? attr_len(t, "rx", rw, 0) : -1, ry = ay ? attr_len(t, "ry", rh, 0) : -1;
        if (rx < 0 && ry >= 0) rx = ry;
        if (ry < 0 && rx >= 0) ry = rx;
        if (rx < 0) rx = ry = 0;
        rx = fminf(rx, w * 0.5f);
        ry = fminf(ry, h * 0.5f);
        if (rx <= 0 || ry <= 0) {
            float p0[2] = {x, y}, p1[2] = {x + w, y}, p2[2] = {x + w, y + h}, p3[2] = {x, y + h};
            loc_push(X, PC_MOVE, p0);
            loc_push(X, PC_LINE, p1);
            loc_push(X, PC_LINE, p2);
            loc_push(X, PC_LINE, p3);
            loc_push(X, PC_CLOSE, NULL);
        } else {
            const float k = 0.5522847498f;
            float m[2] = {x + rx, y};
            loc_push(X, PC_MOVE, m);
            float l1[2] = {x + w - rx, y};
            loc_push(X, PC_LINE, l1);
            loc_cubic(X, x + w - rx + rx * k, y, x + w, y + ry - ry * k, x + w, y + ry);
            float l2[2] = {x + w, y + h - ry};
            loc_push(X, PC_LINE, l2);
            loc_cubic(X, x + w, y + h - ry + ry * k, x + w - rx + rx * k, y + h, x + w - rx, y + h);
            float l3[2] = {x + rx, y + h};
            loc_push(X, PC_LINE, l3);
            loc_cubic(X, x + rx - rx * k, y + h, x, y + h - ry + ry * k, x, y + h - ry);
            float l4[2] = {x, y + ry};
            loc_push(X, PC_LINE, l4);
            loc_cubic(X, x, y + ry - ry * k, x + rx - rx * k, y, x + rx, y);
            loc_push(X, PC_CLOSE, NULL);
        }
        return 1;
    }
    if (name_is(ln, lnl, "circle")) {
        float r = attr_len(t, "r", rd, 0);
        if (r > 0) ellipse_path(X, attr_len(t, "cx", rw, 0), attr_len(t, "cy", rh, 0), r, r);
        return 1;
    }
    if (name_is(ln, lnl, "ellipse")) {
        float rx = attr_len(t, "rx", rw, -1), ry = attr_len(t, "ry", rh, -1);
        if (rx < 0) rx = ry;
        if (ry < 0) ry = rx;
        if (rx > 0 && ry > 0) ellipse_path(X, attr_len(t, "cx", rw, 0), attr_len(t, "cy", rh, 0), rx, ry);
        return 1;
    }
    if (name_is(ln, lnl, "line")) {
        float a[2] = {attr_len(t, "x1", rw, 0), attr_len(t, "y1", rh, 0)}, b[2] = {attr_len(t, "x2", rw, 0), attr_len(t, "y2", rh, 0)};
        loc_push(X, PC_MOVE, a);
        loc_push(X, PC_LINE, b);
        return 1;
    }
    if (name_is(ln, lnl, "polyline")) {
        points_path(X, attr(t, "points"), 0);
        return 1;
    }
    if (name_is(ln, lnl, "polygon")) {
        points_path(X, attr(t, "points"), 1);
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ the tree */

static const char *href_of(const xtag *t) {
    const xattr *a = attr(t, "href");
    if (!a) a = attr(t, "xlink:href");
    if (!a || !a->vl) return NULL;
    return a->v;
}

static long find_id(const pctx *X, const char *id, int idl) {
    for (int i = 0; i < X->nids; i++)
        if ((int)strlen(X->ids[i].id) == idl && !memcmp(X->ids[i].id, id, (size_t)idl)) return X->ids[i].off;
    return -1;
}

static const char *walk_children(pctx *X, const char *p, const style *st, int depth);

/* a viewport (nested <svg>, or a <symbol> through <use>): x, y, width, height, viewBox */
static void viewport_tf(const xtag *t, float x, float y, float w, float h, float M[6]) {
    mat_id(M);
    M[4] = x;
    M[5] = y;
    const xattr *vb = attr(t, "viewBox");
    if (!vb) return;
    float v[4];
    const char *p = vb->v, *e = vb->v + vb->vl;
    for (int i = 0; i < 4; i++) {
        p = skip_wsc(p, e);
        const char *q = parse_float(p, e, &v[i]);
        if (q == p) return;
        p = q;
    }
    if (v[2] <= 0 || v[3] <= 0 || w <= 0 || h <= 0) return;
    float sc = fminf(w / v[2], h / v[3]);
    const xattr *par = attr(t, "preserveAspectRatio");
    float sx = sc, sy = sc;
    if (par && par->vl >= 4 && !strncmp(par->v, "none", 4)) {
        sx = w / v[2];
        sy = h / v[3];
    }
    M[0] = sx;
    M[3] = sy;
    M[4] = x + (w - v[2] * sx) * 0.5f - v[0] * sx;
    M[5] = y + (h - v[3] * sy) * 0.5f - v[1] * sy;
}

/* one element whose start tag was just read (t), its content starting at p; returns the
 * position after the element */
static const char *walk_element(pctx *X, const xtag *t, const char *p, const style *parent, int depth, const float *extra) {
    const char *ln = t->name;
    int lnl = t->nl;
    local_name(&ln, &lnl);
#define SKIP() (t->selfclose ? p : skip_subtree(p, X->end))
    if (depth > MAX_DEPTH || X->failed) return SKIP();
    /* never drawn in place */
    if (name_is(ln, lnl, "defs") || name_is(ln, lnl, "symbol") || name_is(ln, lnl, "linearGradient") || name_is(ln, lnl, "radialGradient") ||
        name_is(ln, lnl, "style") || name_is(ln, lnl, "title") || name_is(ln, lnl, "desc") || name_is(ln, lnl, "metadata") ||
        name_is(ln, lnl, "script") || name_is(ln, lnl, "marker"))
        return SKIP();
    if (name_is(ln, lnl, "text") || name_is(ln, lnl, "image") || name_is(ln, lnl, "filter") || name_is(ln, lnl, "clipPath") ||
        name_is(ln, lnl, "mask") || name_is(ln, lnl, "pattern") || name_is(ln, lnl, "foreignObject")) {
        note_skip(X->s, ln, lnl);
        return SKIP();
    }
    style st;
    element_style(X, t, parent, &st);
    if (extra) b1u_mat_mul(extra, st.ctm, st.ctm);
    if (st.display_none) return SKIP();
    if (name_is(ln, lnl, "g") || name_is(ln, lnl, "a") || name_is(ln, lnl, "switch") || name_is(ln, lnl, "svg")) {
        if (name_is(ln, lnl, "svg") && depth > 0) { /* a nested viewport */
            float rw = X->s->vb[2], rh = X->s->vb[3], M[6];
            viewport_tf(t, attr_len(t, "x", rw, 0), attr_len(t, "y", rh, 0), attr_len(t, "width", rw, rw), attr_len(t, "height", rh, rh), M);
            b1u_mat_mul(M, st.ctm, st.ctm);
        }
        if (t->selfclose) return p;
        return walk_children(X, p, &st, depth + 1);
    }
    if (name_is(ln, lnl, "use")) {
        const char *h = href_of(t);
        if (h && *h == '#') {
            const xattr *ha = attr(t, "href");
            if (!ha) ha = attr(t, "xlink:href");
            long off = find_id(X, ha->v + 1, ha->vl - 1);
            if (off >= 0 && X->uses < 20000 && X->use_depth < 16) {
                X->uses++;
                X->use_depth++;
                float rw = X->s->vb[2], rh = X->s->vb[3];
                float ux = attr_len(t, "x", rw, 0), uy = attr_len(t, "y", rh, 0);
                xtag rt;
                int kind;
                const char *rp = xml_next(X->text + off, X->end, &rt, &kind);
                if (kind == XT_START) {
                    const char *rn = rt.name;
                    int rnl = rt.nl;
                    local_name(&rn, &rnl);
                    float T[6];
                    mat_id(T);
                    T[4] = ux;
                    T[5] = uy;
                    if (name_is(rn, rnl, "symbol")) {
                        float M[6];
                        viewport_tf(&rt, ux, uy, attr_len(t, "width", rw, rw), attr_len(t, "height", rh, rh), M);
                        style ss;
                        element_style(X, &rt, &st, &ss);
                        b1u_mat_mul(M, ss.ctm, ss.ctm);
                        if (!rt.selfclose) walk_children(X, rp, &ss, depth + 1);
                    } else {
                        style us = st; /* the referenced element inherits from <use> */
                        b1u_mat_mul(T, us.ctm, us.ctm);
                        us.op_parent *= us.op_own;
                        us.op_own = 1;
                        float I[6];
                        mat_id(I);
                        walk_element(X, &rt, rp, &us, depth + 1, I);
                    }
                }
                X->use_depth--;
            }
        }
        return SKIP();
    }
    if (element_geometry(X, t, ln, lnl)) {
        add_shape(X, &st);
        return SKIP();
    }
    /* unknown elements: draw their children as a group would */
    if (t->selfclose) return p;
    return walk_children(X, p, &st, depth + 1);
#undef SKIP
}

static const char *walk_children(pctx *X, const char *p, const style *st, int depth) {
    for (;;) {
        xtag t;
        int kind;
        p = xml_next(p, X->end, &t, &kind);
        if (kind == XT_EOF || kind == XT_END) return p;
        p = walk_element(X, &t, t.after, st, depth, NULL);
        if (X->failed) return X->end;
    }
}

/* ------------------------------------------------------------------ first pass */

static void css_parse(pctx *X, const char *p, const char *e) {
    while (p < e) {
        while (p < e && is_ws(*p)) p++;
        if (p >= e) break;
        if (e - p >= 2 && p[0] == '/' && p[1] == '*') {
            const char *q = find_str(p + 2, e, "*/");
            p = q ? q + 2 : e;
            continue;
        }
        if (*p == '@') { /* an at-rule: skip it with its block */
            int depth = 0;
            while (p < e) {
                if (*p == '{') depth++;
                else if (*p == '}') {
                    if (--depth <= 0) {
                        p++;
                        break;
                    }
                } else if (*p == ';' && depth == 0) {
                    p++;
                    break;
                }
                p++;
            }
            continue;
        }
        const char *sel = p;
        while (p < e && *p != '{') p++;
        if (p >= e) break;
        const char *sele = p++;
        const char *d = p;
        while (p < e && *p != '}') p++;
        const char *de = p;
        if (p < e) p++;
        /* each selector of the group */
        const char *s = sel;
        while (s < sele) {
            while (s < sele && (is_ws(*s) || *s == ',')) s++;
            const char *q = s;
            while (q < sele && *q != ',') q++;
            const char *qe = q;
            while (qe > s && is_ws(qe[-1])) qe--;
            int simple = qe > s && qe - s < 95;
            for (const char *c = s; c < qe; c++)
                if (is_ws(*c) || *c == '>' || *c == '+' || *c == '~' || *c == ':' || *c == '[') simple = 0;
            if (simple && !grow((void **)&X->css, &X->capcss, X->ncss + 1, sizeof(cssrule))) {
                cssrule *r = &X->css[X->ncss];
                memcpy(r->sel, s, (size_t)(qe - s));
                r->sel[qe - s] = 0;
                r->decl = malloc((size_t)(de - d) + 1);
                if (r->decl) {
                    memcpy(r->decl, d, (size_t)(de - d));
                    r->decl[de - d] = 0;
                    X->ncss++;
                }
            }
            s = q;
        }
    }
}

static void grad_attr(grad *g, const xtag *t, const char *name, int idx) {
    const xattr *a = attr(t, name);
    if (!a) return;
    float v;
    const char *p = skip_wsc(a->v, a->v + a->vl), *q = parse_float(p, a->v + a->vl, &v);
    if (q == p) return;
    g->has[idx] = 1;
    g->pct[idx] = q < a->v + a->vl && *q == '%';
    g->v[idx] = v;
}

/* stop-color and stop-opacity from "a: b; c: d" */
static void stop_decls(const char *p, const char *e, float c[4], float *op) {
    while (p < e) {
        while (p < e && (is_ws(*p) || *p == ';')) p++;
        const char *n = p;
        while (p < e && *p != ':' && *p != ';') p++;
        if (p >= e || *p != ':') continue;
        const char *ne = p++;
        while (ne > n && is_ws(ne[-1])) ne--;
        const char *v = p;
        while (p < e && *p != ';') p++;
        if (name_is(n, (int)(ne - n), "stop-color")) parse_color(v, p, c);
        else if (name_is(n, (int)(ne - n), "stop-opacity")) *op = parse_opacity(v, p);
    }
}

static void first_pass(pctx *X) {
    b1u_svg *s = X->s;
    const char *p = X->text;
    int cur_grad = -1, grad_depth = 0, depth = 0;
    while (p < X->end) {
        xtag t;
        int kind;
        const char *tag_at = p;
        p = xml_next(p, X->end, &t, &kind);
        (void)tag_at;
        if (kind == XT_EOF) break;
        if (kind == XT_END) {
            depth--;
            if (cur_grad >= 0 && depth < grad_depth) cur_grad = -1;
            continue;
        }
        const char *ln = t.name;
        int lnl = t.nl;
        local_name(&ln, &lnl);
        const xattr *ida = attr(&t, "id");
        if (ida && ida->vl > 0 && ida->vl < 64 && !grow((void **)&X->ids, &X->capids, X->nids + 1, sizeof(idref))) {
            memcpy(X->ids[X->nids].id, ida->v, (size_t)ida->vl);
            X->ids[X->nids].id[ida->vl] = 0;
            X->ids[X->nids].off = (long)(t.start - X->text);
            X->nids++;
        }
        if (name_is(ln, lnl, "style") && !t.selfclose) {
            const char *a = p, *b;
            while (a < X->end && is_ws(*a)) a++;
            if (X->end - a >= 9 && !memcmp(a, "<![CDATA[", 9)) { /* CDATA markers are not CSS */
                a += 9;
                b = find_str(a, X->end, "]]>");
            } else {
                b = find_str(a, X->end, "</");
            }
            css_parse(X, a, b ? b : X->end);
            p = skip_subtree(p, X->end);
            continue;
        }
        if (name_is(ln, lnl, "linearGradient") || name_is(ln, lnl, "radialGradient")) {
            if (!grow((void **)&s->g, &s->capg, s->ng + 1, sizeof(grad))) {
                grad *g = &s->g[s->ng];
                memset(g, 0, sizeof *g);
                g->radial = name_is(ln, lnl, "radialGradient");
                if (ida) attr_str(ida, g->id, sizeof g->id);
                const char *h = href_of(&t);
                if (h && *h == '#') {
                    const xattr *ha = attr(&t, "href");
                    if (!ha) ha = attr(&t, "xlink:href");
                    int n = ha->vl - 1 < 63 ? ha->vl - 1 : 63;
                    memcpy(g->href, ha->v + 1, (size_t)n);
                    g->href[n] = 0;
                }
                const xattr *u = attr(&t, "gradientUnits");
                if (u) {
                    g->has_units = 1;
                    g->units_user = u->vl == 14 && !memcmp(u->v, "userSpaceOnUse", 14);
                }
                const xattr *sp = attr(&t, "spreadMethod");
                if (sp) {
                    g->has_spread = 1;
                    g->spread = sp->vl == 7 && !memcmp(sp->v, "reflect", 7) ? 1 : sp->vl == 6 && !memcmp(sp->v, "repeat", 6) ? 2 : 0;
                }
                const xattr *tf = attr(&t, "gradientTransform");
                if (tf && parse_transform(tf->v, tf->v + tf->vl, g->tf)) g->has_tf = 1;
                static const char *an[GA_N] = {"x1", "y1", "x2", "y2", "cx", "cy", "r", "fx", "fy"};
                for (int i = 0; i < GA_N; i++) grad_attr(g, &t, an[i], i);
                cur_grad = s->ng++;
                grad_depth = depth + 1;
            }
            if (!t.selfclose) depth++;
            else cur_grad = -1;
            continue;
        }
        if (name_is(ln, lnl, "stop") && cur_grad >= 0) {
            grad *g = &s->g[cur_grad];
            if (g->nstop < MAX_STOPS) {
                gstop *st = &g->stops[g->nstop];
                const xattr *o = attr(&t, "offset");
                float off = 0;
                if (o) {
                    const char *q = skip_wsc(o->v, o->v + o->vl), *r = parse_float(q, o->v + o->vl, &off);
                    if (r < o->v + o->vl && *r == '%') off /= 100.0f;
                }
                st->off = clamp01(off);
                if (g->nstop && st->off < g->stops[g->nstop - 1].off) st->off = g->stops[g->nstop - 1].off;
                float c[4] = {0, 0, 0, 1}, op = 1;
                const xattr *sc = attr(&t, "stop-color"), *so = attr(&t, "stop-opacity"), *sa = attr(&t, "style");
                if (sc) parse_color(sc->v, sc->v + sc->vl, c);
                if (so) op = parse_opacity(so->v, so->v + so->vl);
                for (int r = 0; r < X->ncss; r++) /* stop properties from CSS, then style="" */
                    if (sel_match(X->css[r].sel, &t, "stop", 4)) stop_decls(X->css[r].decl, X->css[r].decl + strlen(X->css[r].decl), c, &op);
                if (sa) stop_decls(sa->v, sa->v + sa->vl, c, &op);
                c[3] *= op;
                memcpy(st->c, c, sizeof c);
                g->nstop++;
            }
        }
        if (!t.selfclose) depth++;
    }
    /* href chains: stops and unset attributes come from the referenced gradient */
    for (int pass = 0; pass < 8; pass++)
        for (int i = 0; i < s->ng; i++) {
            grad *g = &s->g[i];
            if (!g->href[0]) continue;
            int j = find_grad(s, g->href);
            if (j < 0 || j == i) continue;
            const grad *r = &s->g[j];
            if (!g->nstop && r->nstop) {
                g->nstop = r->nstop;
                memcpy(g->stops, r->stops, sizeof g->stops);
            }
            if (!g->has_units && r->has_units) {
                g->has_units = 1;
                g->units_user = r->units_user;
            }
            if (!g->has_spread && r->has_spread) {
                g->has_spread = 1;
                g->spread = r->spread;
            }
            if (!g->has_tf && r->has_tf) {
                g->has_tf = 1;
                memcpy(g->tf, r->tf, sizeof g->tf);
            }
            for (int k = 0; k < GA_N; k++)
                if (!g->has[k] && r->has[k]) {
                    g->has[k] = 1;
                    g->v[k] = r->v[k];
                    g->pct[k] = r->pct[k];
                }
        }
    /* defaults and percentages */
    for (int i = 0; i < s->ng; i++) {
        grad *g = &s->g[i];
        static const float def[GA_N] = {0, 0, 1, 0, 0.5f, 0.5f, 0.5f, -1, -1};
        for (int k = 0; k < GA_N; k++) {
            if (!g->has[k]) {
                if (k == GA_FX) g->v[k] = g->v[GA_CX];
                else if (k == GA_FY) g->v[k] = g->v[GA_CY];
                else g->v[k] = def[k] * (g->units_user ? (k == GA_X1 || k == GA_X2 || k == GA_CX ? s->vb[2] : k == GA_R ? sqrtf((s->vb[2] * s->vb[2] + s->vb[3] * s->vb[3]) * 0.5f) : s->vb[3]) : 1.0f);
            } else if (g->pct[k]) {
                float ref = 1;
                if (g->units_user) ref = (k == GA_X1 || k == GA_X2 || k == GA_CX || k == GA_FX) ? s->vb[2] : k == GA_R ? sqrtf((s->vb[2] * s->vb[2] + s->vb[3] * s->vb[3]) * 0.5f) : s->vb[3];
                g->v[k] = g->v[k] / 100.0f * ref;
            }
        }
        if (!g->has[GA_FX]) g->v[GA_FX] = g->v[GA_CX];
        if (!g->has[GA_FY]) g->v[GA_FY] = g->v[GA_CY];
    }
}

/* ------------------------------------------------------------------ parse entry points */

b1u_svg *b1u_svg_parse(const char *text, size_t n, char *err, size_t errn) {
    if (err && errn) err[0] = 0;
    if (!text) {
        if (err) snprintf(err, errn, "svg: no text");
        return NULL;
    }
    b1u_svg *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    pctx X;
    memset(&X, 0, sizeof X);
    X.s = s;
    X.text = text;
    X.end = text + n;
    X.err = err;
    X.errn = errn;
    /* the root */
    const char *p = text;
    xtag t;
    int kind;
    for (;;) {
        p = xml_next(p, X.end, &t, &kind);
        if (kind != XT_START) {
            if (err) snprintf(err, errn, "svg: no <svg> element");
            free(s);
            return NULL;
        }
        const char *ln = t.name;
        int lnl = t.nl;
        local_name(&ln, &lnl);
        if (name_is(ln, lnl, "svg")) break;
        if (!t.selfclose) { /* a wrapper element: look inside it */
            continue;
        }
    }
    const char *body = p;
    float w = 0, h = 0;
    int okw = 0, okh = 0;
    const xattr *wa = attr(&t, "width"), *ha = attr(&t, "height"), *va = attr(&t, "viewBox");
    if (wa && !(wa->vl && wa->v[wa->vl - 1] == '%')) w = parse_length_s(wa->v, wa->v + wa->vl, 0, &okw);
    if (ha && !(ha->vl && ha->v[ha->vl - 1] == '%')) h = parse_length_s(ha->v, ha->v + ha->vl, 0, &okh);
    int okv = 0;
    if (va) {
        const char *q = va->v, *e = va->v + va->vl;
        okv = 1;
        for (int i = 0; i < 4 && okv; i++) {
            q = skip_wsc(q, e);
            const char *r = parse_float(q, e, &s->vb[i]);
            if (r == q) okv = 0;
            q = r;
        }
        if (s->vb[2] <= 0 || s->vb[3] <= 0) okv = 0;
    }
    if (!okv) {
        s->vb[0] = s->vb[1] = 0;
        s->vb[2] = okw && w > 0 ? w : 300;
        s->vb[3] = okh && h > 0 ? h : 150;
    }
    s->width = okw && w > 0 ? w : s->vb[2];
    s->height = okh && h > 0 ? h : s->vb[3];
    first_pass(&X);
    style root;
    style_root(&root);
    walk_element(&X, &t, body, &root, 0, NULL);
    for (int i = 0; i < X.ncss; i++) free(X.css[i].decl);
    free(X.css);
    free(X.ids);
    free(X.loc);
    if (X.failed) {
        if (err) snprintf(err, errn, "svg: out of memory");
        b1u_svg_free(s);
        return NULL;
    }
    return s;
}

b1u_svg *b1u_svg_load(const char *path, char *err, size_t errn) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        if (err) snprintf(err, errn, "svg: cannot open %s", path);
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < 0) {
        fclose(f);
        if (err) snprintf(err, errn, "svg: cannot read %s", path);
        return NULL;
    }
    char *buf = malloc((size_t)n + 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t got = fread(buf, 1, (size_t)n, f);
    fclose(f);
    buf[got] = 0;
    b1u_svg *s = b1u_svg_parse(buf, got, err, errn);
    free(buf);
    return s;
}

void b1u_svg_free(b1u_svg *s) {
    if (!s) return;
    free(s->cmd);
    free(s->sh);
    free(s->g);
    free(s);
}

void b1u_svg_stats(const b1u_svg *s, b1u_svg_info *info) {
    memset(info, 0, sizeof *info);
    if (!s) return;
    info->shapes = s->nsh;
    info->commands = s->ncmd;
    info->gradients = s->ng;
    info->skipped = s->skipped;
    memcpy(info->skipped_names, s->skipped_names, sizeof info->skipped_names);
    memcpy(info->viewbox, s->vb, sizeof info->viewbox);
    info->width = s->width;
    info->height = s->height;
}

void b1u_svg_fit(const b1u_svg *s, int w, int h, int slice, float m[6]) {
    mat_id(m);
    if (!s || w <= 0 || h <= 0) return;
    float sx = (float)w / s->vb[2], sy = (float)h / s->vb[3];
    float sc = slice ? fmaxf(sx, sy) : fminf(sx, sy);
    m[0] = m[3] = sc;
    m[4] = ((float)w - s->vb[2] * sc) * 0.5f - s->vb[0] * sc;
    m[5] = ((float)h - s->vb[3] * sc) * 0.5f - s->vb[1] * sc;
}

/* ------------------------------------------------------------------ geometry for drawing */

typedef struct {
    float *xy; /* x, y pairs */
    int n, cap;
    int *start; /* contour starts; closed flags */
    unsigned char *closed;
    int nc, capc;
} poly;

static int poly_pt(poly *P, float x, float y) {
    if (grow((void **)&P->xy, &P->cap, 2 * (P->n + 1), sizeof(float))) return -1;
    P->xy[2 * P->n] = x;
    P->xy[2 * P->n + 1] = y;
    P->n++;
    return 0;
}

static int poly_begin(poly *P) {
    int need = P->nc + 1;
    int cap = P->capc;
    if (grow((void **)&P->start, &P->capc, need, sizeof(int))) return -1;
    if (P->capc != cap || !P->closed) {
        unsigned char *c = realloc(P->closed, (size_t)P->capc);
        if (!c) return -1;
        P->closed = c;
    }
    P->start[P->nc] = P->n;
    P->closed[P->nc] = 0;
    P->nc++;
    return 0;
}

static void flatten_cubic(poly *P, float x0, float y0, float x1, float y1, float x2, float y2, float x3, float y3) {
    float ddx = fmaxf(fabsf(x0 - 2 * x1 + x2), fabsf(x1 - 2 * x2 + x3));
    float ddy = fmaxf(fabsf(y0 - 2 * y1 + y2), fabsf(y1 - 2 * y2 + y3));
    float dd = sqrtf(ddx * ddx + ddy * ddy);
    int n = (int)ceilf(sqrtf(0.75f * dd / FLAT_TOL));
    if (n < 1) n = 1;
    if (n > 256) n = 256;
    for (int i = 1; i <= n; i++) {
        float t = (float)i / (float)n, u = 1 - t;
        float a = u * u * u, b = 3 * u * u * t, c = 3 * u * t * t, d = t * t * t;
        poly_pt(P, a * x0 + b * x1 + c * x2 + d * x3, a * y0 + b * y1 + c * y2 + d * y3);
    }
}

/* a shape's commands through matrix m, flattened into contours */
static void flatten_shape(const b1u_svg *s, const shape *sh, const float m[6], poly *P) {
    P->n = P->nc = 0;
    float cx = 0, cy = 0;
    int have = 0;
    for (int i = 0; i < sh->nc; i++) {
        const pcmd *c = &s->cmd[sh->c0 + i];
        switch (c->op) {
        case PC_MOVE: {
            float x, y;
            mat_apply(m, c->p[0], c->p[1], &x, &y);
            poly_begin(P);
            poly_pt(P, x, y);
            cx = x;
            cy = y;
            have = 1;
            break;
        }
        case PC_LINE: {
            float x, y;
            mat_apply(m, c->p[0], c->p[1], &x, &y);
            if (!have) {
                poly_begin(P);
                poly_pt(P, cx, cy);
                have = 1;
            }
            poly_pt(P, x, y);
            cx = x;
            cy = y;
            break;
        }
        case PC_CUBIC: {
            float x1, y1, x2, y2, x3, y3;
            mat_apply(m, c->p[0], c->p[1], &x1, &y1);
            mat_apply(m, c->p[2], c->p[3], &x2, &y2);
            mat_apply(m, c->p[4], c->p[5], &x3, &y3);
            if (!have) {
                poly_begin(P);
                poly_pt(P, cx, cy);
                have = 1;
            }
            flatten_cubic(P, cx, cy, x1, y1, x2, y2, x3, y3);
            cx = x3;
            cy = y3;
            break;
        }
        case PC_CLOSE:
            if (P->nc) {
                P->closed[P->nc - 1] = 1;
                int st = P->start[P->nc - 1];
                cx = P->xy[2 * st];
                cy = P->xy[2 * st + 1];
            }
            have = 0;
            break;
        }
    }
}

/* ------------------------------------------------------------------ rasterizer */

typedef struct {
    float x0, y0, x1, y1, dxdy;
    int dir;
} edge;

typedef struct {
    float x;
    int d;
} cross;

typedef struct {
    edge *E;
    int ne, cap;
    float *acc, *run, *cov; /* per row, width + 2 */
    cross *xs;
    int nx, capx;
    int *act;
    int nact, capact;
    poly fillp, strokep, dashp;
    int W, H;
    int ya, yb; /* the band of rows this context draws */
} rctx;

static void edge_add(rctx *R, float x0, float y0, float x1, float y1) {
    if (y0 == y1) return;
    if (grow((void **)&R->E, &R->cap, R->ne + 1, sizeof(edge))) return;
    edge *e = &R->E[R->ne++];
    if (y0 < y1) {
        e->x0 = x0;
        e->y0 = y0;
        e->x1 = x1;
        e->y1 = y1;
        e->dir = 1;
    } else {
        e->x0 = x1;
        e->y0 = y1;
        e->x1 = x0;
        e->y1 = y0;
        e->dir = -1;
    }
    e->dxdy = (e->x1 - e->x0) / (e->y1 - e->y0);
}

static void edges_from_poly(rctx *R, const poly *P) {
    for (int c = 0; c < P->nc; c++) {
        int a = P->start[c], b = c + 1 < P->nc ? P->start[c + 1] : P->n;
        if (b - a < 2) continue;
        for (int i = a; i < b; i++) {
            int j = i + 1 < b ? i + 1 : a;
            edge_add(R, P->xy[2 * i], P->xy[2 * i + 1], P->xy[2 * j], P->xy[2 * j + 1]);
        }
    }
}

static int cmp_edge_y(const void *a, const void *b) {
    const edge *x = a, *y = b;
    if (x->y0 < y->y0) return -1;
    if (x->y0 > y->y0) return 1;
    if (x->x0 < y->x0) return -1;
    if (x->x0 > y->x0) return 1;
    return 0;
}

static int cmp_cross(const void *a, const void *b) {
    const cross *x = a, *y = b;
    if (x->x != y->x) return x->x < y->x ? -1 : 1;
    return x->d - y->d;
}

static void sort_cross(cross *c, int n) {
    if (n > 24) {
        qsort(c, (size_t)n, sizeof(cross), cmp_cross);
        return;
    }
    for (int i = 1; i < n; i++) {
        cross v = c[i];
        int j = i - 1;
        while (j >= 0 && cmp_cross(&c[j], &v) > 0) {
            c[j + 1] = c[j];
            j--;
        }
        c[j + 1] = v;
    }
}

typedef struct {
    const b1u_svg *s;
    const paint *pt;
    float amul;
    float inv[6]; /* canvas -> gradient space */
    uint8_t *px;
    int ch, W;
} painter;

static float spread_t(float t, int sp) {
    if (sp == 1) {
        t = fmodf(t, 2.0f);
        if (t < 0) t += 2;
        return t > 1 ? 2 - t : t;
    }
    if (sp == 2) {
        t = t - floorf(t);
        return t;
    }
    return clamp01(t);
}

static void grad_color(const grad *g, float t, float c[4]) {
    t = spread_t(t, g->spread);
    if (t <= g->stops[0].off) {
        memcpy(c, g->stops[0].c, 4 * sizeof(float));
        return;
    }
    for (int i = 1; i < g->nstop; i++) {
        if (t <= g->stops[i].off) {
            float a = g->stops[i - 1].off, b = g->stops[i].off, f = b > a ? (t - a) / (b - a) : 1;
            for (int k = 0; k < 4; k++) c[k] = g->stops[i - 1].c[k] + (g->stops[i].c[k] - g->stops[i - 1].c[k]) * f;
            return;
        }
    }
    memcpy(c, g->stops[g->nstop - 1].c, 4 * sizeof(float));
}

static void paint_at(const painter *Pn, float x, float y, float c[4]) {
    const paint *p = Pn->pt;
    if (p->kind == PAINT_COLOR) {
        memcpy(c, p->c, 4 * sizeof(float));
        return;
    }
    const grad *g = &Pn->s->g[p->grad];
    float u, v;
    mat_apply(Pn->inv, x, y, &u, &v);
    float t;
    if (!g->radial) {
        float dx = g->v[GA_X2] - g->v[GA_X1], dy = g->v[GA_Y2] - g->v[GA_Y1], l2 = dx * dx + dy * dy;
        t = l2 > 0 ? ((u - g->v[GA_X1]) * dx + (v - g->v[GA_Y1]) * dy) / l2 : 0;
    } else {
        float cx = g->v[GA_CX], cy = g->v[GA_CY], r = g->v[GA_R], fx = g->v[GA_FX], fy = g->v[GA_FY];
        if (r <= 0) {
            memcpy(c, g->stops[g->nstop - 1].c, 4 * sizeof(float));
            return;
        }
        float fdx = fx - cx, fdy = fy - cy, fl = sqrtf(fdx * fdx + fdy * fdy);
        if (fl > r * 0.999f) { /* the focus kept inside the circle */
            fx = cx + fdx / fl * r * 0.999f;
            fy = cy + fdy / fl * r * 0.999f;
        }
        float dx = u - fx, dy = v - fy, ex = fx - cx, ey = fy - cy;
        float A = dx * dx + dy * dy, B = 2 * (dx * ex + dy * ey), Cc = ex * ex + ey * ey - r * r;
        if (A <= 0) t = 0;
        else {
            float disc = B * B - 4 * A * Cc;
            float sroot = (-B + sqrtf(fmaxf(disc, 0.0f))) / (2 * A);
            t = sroot > 0 ? 1.0f / sroot : 0;
        }
    }
    grad_color(g, t, c);
}

static void composite_row(const painter *Pn, int y, int x0, int x1, const float *cov) {
    for (int x = x0; x < x1; x++) {
        float k = cov[x];
        if (k <= 0) continue;
        if (k > 1) k = 1;
        float c[4];
        paint_at(Pn, (float)x + 0.5f, (float)y + 0.5f, c);
        float a = k * c[3] * Pn->amul;
        if (a <= 0) continue;
        uint8_t *d = Pn->px + ((size_t)y * (size_t)Pn->W + (size_t)x) * (size_t)Pn->ch;
        if (Pn->ch == 3) {
            for (int i = 0; i < 3; i++) {
                float v = (float)d[i] + (c[i] * 255.0f - (float)d[i]) * a;
                d[i] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : (int)(v + 0.5f));
            }
        } else {
            float da = (float)d[3] / 255.0f, oa = a + da * (1 - a);
            for (int i = 0; i < 3; i++) {
                float v = oa > 0 ? (c[i] * 255.0f * a + (float)d[i] * da * (1 - a)) / oa : 0;
                d[i] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : (int)(v + 0.5f));
            }
            float va = oa * 255.0f;
            d[3] = (uint8_t)(va > 255 ? 255 : (int)(va + 0.5f));
        }
    }
}

static void add_span(rctx *R, float xa, float xb, float wgt, int bx0, int bx1) {
    if (xa < (float)bx0) xa = (float)bx0;
    if (xb > (float)bx1) xb = (float)bx1;
    if (xb <= xa) return;
    int ia = (int)floorf(xa), ib = (int)floorf(xb);
    if (ia == ib) {
        R->acc[ia] += (xb - xa) * wgt;
        return;
    }
    R->acc[ia] += ((float)(ia + 1) - xa) * wgt;
    R->run[ia + 1] += wgt;
    R->run[ib] -= wgt;
    if (ib < bx1) R->acc[ib] += (xb - (float)ib) * wgt;
}

/* fill the edges in R with the rule, compositing with the painter */
static void fill_edges(rctx *R, int evenodd, const painter *Pn) {
    if (!R->ne) return;
    float minx = 1e30f, maxx = -1e30f, miny = 1e30f, maxy = -1e30f;
    for (int i = 0; i < R->ne; i++) {
        const edge *e = &R->E[i];
        minx = fminf(minx, fminf(e->x0, e->x1));
        maxx = fmaxf(maxx, fmaxf(e->x0, e->x1));
        miny = fminf(miny, e->y0);
        maxy = fmaxf(maxy, e->y1);
    }
    int W = R->W;
    int y0 = (int)floorf(miny), y1 = (int)ceilf(maxy);
    if (y0 < R->ya) y0 = R->ya;
    if (y1 > R->yb) y1 = R->yb;
    int bx0 = (int)floorf(minx), bx1 = (int)ceilf(maxx);
    if (bx0 < 0) bx0 = 0;
    if (bx1 > W) bx1 = W;
    if (y0 >= y1 || bx0 >= bx1) return;
    qsort(R->E, (size_t)R->ne, sizeof(edge), cmp_edge_y);
    int next = 0;
    R->nact = 0;
    const float wgt = 1.0f / SUBS;
    for (int y = y0; y < y1; y++) {
        /* active edges for this row */
        float ry1 = (float)(y + 1);
        while (next < R->ne && R->E[next].y0 < ry1) {
            if (R->E[next].y1 > (float)y && !grow((void **)&R->act, &R->capact, R->nact + 1, sizeof(int))) R->act[R->nact++] = next;
            next++;
        }
        int k = 0;
        for (int i = 0; i < R->nact; i++)
            if (R->E[R->act[i]].y1 > (float)y) R->act[k++] = R->act[i];
        R->nact = k;
        if (!R->nact) continue;
        memset(R->acc + bx0, 0, sizeof(float) * (size_t)(bx1 - bx0 + 1));
        memset(R->run + bx0, 0, sizeof(float) * (size_t)(bx1 - bx0 + 1));
        int touched = 0;
        for (int sidx = 0; sidx < SUBS; sidx++) {
            float sy = (float)y + ((float)sidx + 0.5f) / (float)SUBS;
            R->nx = 0;
            for (int i = 0; i < R->nact; i++) {
                const edge *e = &R->E[R->act[i]];
                if (sy < e->y0 || sy >= e->y1) continue;
                if (grow((void **)&R->xs, &R->capx, R->nx + 1, sizeof(cross))) return;
                R->xs[R->nx].x = e->x0 + (sy - e->y0) * e->dxdy;
                R->xs[R->nx].d = e->dir;
                R->nx++;
            }
            if (R->nx < 2) continue;
            sort_cross(R->xs, R->nx);
            int wind = 0;
            for (int i = 0; i < R->nx; i++) {
                if (i > 0) {
                    int in = evenodd ? (wind & 1) : wind != 0;
                    if (in) {
                        add_span(R, R->xs[i - 1].x, R->xs[i].x, wgt, bx0, bx1);
                        touched = 1;
                    }
                }
                wind += R->xs[i].d;
            }
        }
        if (!touched) continue;
        float r = 0;
        for (int x = bx0; x < bx1; x++) {
            r += R->run[x];
            R->cov[x] = R->acc[x] + r;
        }
        composite_row(Pn, y, bx0, bx1, R->cov);
    }
}

/* ------------------------------------------------------------------ strokes */

static void poly_oriented(poly *P, const float *xy, int n) {
    /* a positive (counter-clockwise in y-up terms) contour, so the union is nonzero */
    float a = 0;
    for (int i = 0; i < n; i++) {
        int j = (i + 1) % n;
        a += xy[2 * i] * xy[2 * j + 1] - xy[2 * j] * xy[2 * i + 1];
    }
    poly_begin(P);
    if (a >= 0)
        for (int i = 0; i < n; i++) poly_pt(P, xy[2 * i], xy[2 * i + 1]);
    else
        for (int i = n - 1; i >= 0; i--) poly_pt(P, xy[2 * i], xy[2 * i + 1]);
    P->closed[P->nc - 1] = 1;
}

static void stroke_disc(poly *P, float cx, float cy, float r) {
    int n = (int)ceilf(2 * SVG_PI * r / 1.0f);
    if (n < 8) n = 8;
    if (n > 128) n = 128;
    float xy[256];
    for (int i = 0; i < n; i++) {
        float a = 2 * SVG_PI * (float)i / (float)n;
        xy[2 * i] = cx + r * cosf(a);
        xy[2 * i + 1] = cy + r * sinf(a);
    }
    poly_oriented(P, xy, n);
}

/* the stroke outline of one polyline (pts, n points; closed or open) into P */
static void stroke_polyline(poly *P, const float *pts, int n, int closed, float hw, int join, int cap, float miter) {
    if (n < 2) return; /* a lone moveto draws nothing */
    /* drop repeated points */
    int m = 0;
    float *q = malloc(sizeof(float) * 2 * (size_t)(n + 1));
    if (!q) return;
    for (int i = 0; i < n; i++) {
        if (m && fabsf(pts[2 * i] - q[2 * (m - 1)]) < 1e-6f && fabsf(pts[2 * i + 1] - q[2 * (m - 1) + 1]) < 1e-6f) continue;
        q[2 * m] = pts[2 * i];
        q[2 * m + 1] = pts[2 * i + 1];
        m++;
    }
    if (closed && m > 1 && fabsf(q[0] - q[2 * (m - 1)]) < 1e-6f && fabsf(q[1] - q[2 * (m - 1) + 1]) < 1e-6f) m--;
    if (m == 1) { /* a dot: only round and square caps show it */
        if (cap == CAP_ROUND) stroke_disc(P, q[0], q[1], hw);
        else if (cap == CAP_SQUARE) {
            float xy[8] = {q[0] - hw, q[1] - hw, q[0] + hw, q[1] - hw, q[0] + hw, q[1] + hw, q[0] - hw, q[1] + hw};
            poly_oriented(P, xy, 4);
        }
        free(q);
        return;
    }
    if (m < 2) {
        free(q);
        return;
    }
    int nseg = closed ? m : m - 1;
    for (int i = 0; i < nseg; i++) {
        int j = (i + 1) % m;
        float ax = q[2 * i], ay = q[2 * i + 1], bx = q[2 * j], by = q[2 * j + 1];
        float dx = bx - ax, dy = by - ay, l = sqrtf(dx * dx + dy * dy);
        if (l <= 0) continue;
        dx /= l;
        dy /= l;
        float nx = -dy * hw, ny = dx * hw;
        if (!closed && cap == CAP_SQUARE) {
            if (i == 0) {
                ax -= dx * hw;
                ay -= dy * hw;
            }
            if (i == nseg - 1) {
                bx += dx * hw;
                by += dy * hw;
            }
        }
        float xy[8] = {ax + nx, ay + ny, bx + nx, by + ny, bx - nx, by - ny, ax - nx, ay - ny};
        poly_oriented(P, xy, 4);
    }
    /* joins */
    for (int i = closed ? 0 : 1; i < (closed ? m : m - 1); i++) {
        int a = (i - 1 + m) % m, b = (i + 1) % m;
        float px = q[2 * i], py = q[2 * i + 1];
        float d1x = px - q[2 * a], d1y = py - q[2 * a + 1], d2x = q[2 * b] - px, d2y = q[2 * b + 1] - py;
        float l1 = sqrtf(d1x * d1x + d1y * d1y), l2 = sqrtf(d2x * d2x + d2y * d2y);
        if (l1 <= 0 || l2 <= 0) continue;
        d1x /= l1;
        d1y /= l1;
        d2x /= l2;
        d2y /= l2;
        float cr = d1x * d2y - d1y * d2x;
        if (fabsf(cr) < 1e-6f && d1x * d2x + d1y * d2y > 0) continue; /* straight on */
        if (join == JOIN_ROUND) {
            stroke_disc(P, px, py, hw);
            continue;
        }
        float sgn = cr > 0 ? -1.0f : 1.0f;
        float o1x = sgn * -d1y * hw, o1y = sgn * d1x * hw, o2x = sgn * -d2y * hw, o2y = sgn * d2x * hw;
        float mx = o1x + o2x, my = o1y + o2y, ml = sqrtf(mx * mx + my * my);
        int use_miter = 0;
        float tipx = 0, tipy = 0;
        if (join == JOIN_MITER && ml > 1e-6f) {
            float cosh = (mx * o1x + my * o1y) / (ml * hw); /* cos of half the angle between the offsets */
            if (cosh > 1e-4f) {
                float len = hw / cosh;
                if (len / hw <= miter) {
                    use_miter = 1;
                    tipx = px + mx / ml * len;
                    tipy = py + my / ml * len;
                }
            }
        }
        if (use_miter) {
            float xy[8] = {px, py, px + o1x, py + o1y, tipx, tipy, px + o2x, py + o2y};
            poly_oriented(P, xy, 4);
        } else {
            float xy[6] = {px, py, px + o1x, py + o1y, px + o2x, py + o2y};
            poly_oriented(P, xy, 3);
        }
    }
    if (!closed && cap == CAP_ROUND) {
        stroke_disc(P, q[0], q[1], hw);
        stroke_disc(P, q[2 * (m - 1)], q[2 * (m - 1) + 1], hw);
    }
    free(q);
}

/* split the contours of P into dashes (lengths in px) into D; open pieces */
static void dash_poly(const poly *P, const float *dash, int nd, float off, poly *D) {
    D->n = D->nc = 0;
    float total = 0;
    for (int i = 0; i < nd; i++) total += dash[i];
    if (total <= 0) return;
    for (int c = 0; c < P->nc; c++) {
        int a = P->start[c], b = c + 1 < P->nc ? P->start[c + 1] : P->n;
        int cnt = b - a;
        if (cnt < 2) continue;
        int segs = P->closed[c] ? cnt : cnt - 1;
        float ph = fmodf(off, total);
        if (ph < 0) ph += total;
        int di = 0;
        while (ph >= dash[di]) {
            ph -= dash[di];
            di = (di + 1) % nd;
        }
        float left = dash[di] - ph;
        int on = !(di & 1);
        int first = -1; /* the dash that starts at the contour's start */
        if (on) {
            first = D->nc;
            poly_begin(D);
            poly_pt(D, P->xy[2 * a], P->xy[2 * a + 1]);
        }
        for (int i = 0; i < segs; i++) {
            int p0 = a + i, p1 = a + (i + 1) % cnt;
            float x0 = P->xy[2 * p0], y0 = P->xy[2 * p0 + 1], x1 = P->xy[2 * p1], y1 = P->xy[2 * p1 + 1];
            float dx = x1 - x0, dy = y1 - y0, L = sqrtf(dx * dx + dy * dy), pos = 0;
            while (L - pos > left) {
                pos += left;
                float t = pos / L;
                float x = x0 + dx * t, y = y0 + dy * t;
                if (on) poly_pt(D, x, y);
                on = !on;
                di = (di + 1) % nd;
                left = dash[di];
                if (on) {
                    poly_begin(D);
                    poly_pt(D, x, y);
                }
            }
            left -= L - pos;
            if (on) poly_pt(D, x1, y1);
        }
        /* a closed contour that is on at both ends: the last dash runs on into the first */
        if (P->closed[c] && on && first >= 0 && first < D->nc - 1) {
            int fa = D->start[first], fb = D->start[first + 1];
            for (int k = fa + 1; k < fb; k++) poly_pt(D, D->xy[2 * k], D->xy[2 * k + 1]);
            D->closed[first] = 2; /* drawn as part of the last */
        }
    }
}

/* ------------------------------------------------------------------ render */

/* every shape, in order, over rows [ya, yb) */
static int render_band(const b1u_svg *s, uint8_t *px, int W, int H, int ch, const float m[6], float opacity, int ya, int yb) {
    rctx R;
    memset(&R, 0, sizeof R);
    R.W = W;
    R.H = H;
    R.ya = ya;
    R.yb = yb;
    R.acc = calloc((size_t)W + 2, sizeof(float));
    R.run = calloc((size_t)W + 2, sizeof(float));
    R.cov = calloc((size_t)W + 2, sizeof(float));
    if (!R.acc || !R.run || !R.cov) {
        free(R.acc);
        free(R.run);
        free(R.cov);
        return -1;
    }
    float msc = mat_scale(m);
    opacity = clamp01(opacity);
    for (int i = 0; i < s->nsh; i++) {
        const shape *sh = &s->sh[i];
        { /* skip shapes outside the band */
            float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
            for (int k = 0; k < 4; k++) {
                float x, y;
                mat_apply(m, sh->bb[k & 1 ? 2 : 0], sh->bb[k & 2 ? 3 : 1], &x, &y);
                x0 = fminf(x0, x);
                y0 = fminf(y0, y);
                x1 = fmaxf(x1, x);
                y1 = fmaxf(y1, y);
            }
            if (x1 < 0 || x0 > (float)W || y1 < (float)ya || y0 > (float)yb) continue;
        }
        flatten_shape(s, sh, m, &R.fillp);
        for (int pass = 0; pass < 2; pass++) {
            const paint *pt = pass ? &sh->stroke : &sh->fill;
            float amul = (pass ? sh->stroke_a : sh->fill_a) * opacity;
            if (pt->kind == PAINT_NONE || amul <= 0) continue;
            painter Pn = {s, pt, amul, {1, 0, 0, 1, 0, 0}, px, ch, W};
            if (pt->kind == PAINT_GRAD) {
                float G[6];
                b1u_mat_mul(pt->gm, m, G);
                if (!b1u_mat_inv(G, Pn.inv)) continue;
            }
            R.ne = 0;
            if (!pass) {
                edges_from_poly(&R, &R.fillp);
                fill_edges(&R, sh->evenodd, &Pn);
                continue;
            }
            float hw = sh->sw * msc * 0.5f;
            if (hw <= 0) continue;
            const poly *src = &R.fillp;
            int dashed = 0;
            if (sh->ndash) {
                float dl[8];
                for (int k = 0; k < sh->ndash; k++) dl[k] = sh->dash[k] * msc;
                dash_poly(&R.fillp, dl, sh->ndash, sh->dash_off * msc, &R.dashp);
                src = &R.dashp;
                dashed = 1;
            }
            R.strokep.n = R.strokep.nc = 0;
            for (int c = 0; c < src->nc; c++) {
                if (dashed && src->closed[c] == 2) continue;
                int a = src->start[c], b = c + 1 < src->nc ? src->start[c + 1] : src->n;
                stroke_polyline(&R.strokep, src->xy + 2 * a, b - a, !dashed && src->closed[c], hw, sh->join, sh->cap, sh->miter);
            }
            edges_from_poly(&R, &R.strokep);
            fill_edges(&R, 0, &Pn);
        }
    }
    free(R.E);
    free(R.acc);
    free(R.run);
    free(R.cov);
    free(R.xs);
    free(R.act);
    free(R.fillp.xy);
    free(R.fillp.start);
    free(R.fillp.closed);
    free(R.strokep.xy);
    free(R.strokep.start);
    free(R.strokep.closed);
    free(R.dashp.xy);
    free(R.dashp.start);
    free(R.dashp.closed);
    return 0;
}

typedef struct {
    const b1u_svg *s;
    uint8_t *px;
    int W, H, ch, ya, yb, rc;
    const float *m;
    float opacity;
} band_job;

static void *band_main(void *arg) {
    band_job *j = arg;
    j->rc = render_band(j->s, j->px, j->W, j->H, j->ch, j->m, j->opacity, j->ya, j->yb);
    return NULL;
}

/* bands of rows on threads; each pixel is computed the same way whatever the split, so
 * the bytes do not depend on the thread count */
static int render_any(const b1u_svg *s, uint8_t *px, int W, int H, int ch, const float m[6], float opacity) {
    if (!s || !px || W <= 0 || H <= 0 || !m) return -1;
    long cores = sysconf(_SC_NPROCESSORS_ONLN);
    const char *env = getenv("B1U_SVG_THREADS");
    int nt = env ? atoi(env) : (int)(cores > 0 ? cores : 1);
    if (nt > 16) nt = 16;
    if (nt > H / 32) nt = H / 32;
    if ((size_t)W * (size_t)H < 65536 || s->nsh < 2) nt = 1;
    if (nt <= 1) return render_band(s, px, W, H, ch, m, opacity, 0, H);
    band_job J[16];
    pthread_t th[16];
    int started[16] = {0}, rc = 0;
    for (int i = 0; i < nt; i++) {
        J[i] = (band_job){s, px, W, H, ch, H * i / nt, H * (i + 1) / nt, 0, m, opacity};
        started[i] = i > 0 && !pthread_create(&th[i], NULL, band_main, &J[i]);
    }
    band_main(&J[0]);
    for (int i = 1; i < nt; i++) {
        if (started[i]) pthread_join(th[i], NULL);
        else band_main(&J[i]);
        rc |= J[i].rc;
    }
    return rc | J[0].rc;
}

int b1u_svg_render(const b1u_svg *s, uint8_t *rgb, int w, int h, const float m[6], float opacity) {
    return render_any(s, rgb, w, h, 3, m, opacity);
}

int b1u_svg_render_rgba(const b1u_svg *s, uint8_t *rgba, int w, int h, const float m[6], float opacity) {
    return render_any(s, rgba, w, h, 4, m, opacity);
}
