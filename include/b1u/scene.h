/*
 * B1U scene IR — the semantic description that prompts compile to, and that the
 * renderers compile into atom programs. Scenes serialise to editable `.b1s` text.
 */
#ifndef B1U_SCENE_H
#define B1U_SCENE_H

#include "b1u/core.h"
#include "b1u/fabric.h"
#ifdef __cplusplus
extern "C" {
#endif

enum { B1U_MODE_3D = 0, B1U_MODE_MOTION = 1, B1U_MODE_PAINT = 2 };

/* PAINT templates (dense 2.5D analytic painter) */
enum { B1U_PT_FOREST = 0, B1U_PT_CORRIDOR = 1, B1U_PT_COUNT };
/* world grammar (PAINT): biome, season and feature flags composed by the generator */
enum { B1U_BIOME_GLADE = 0, B1U_BIOME_FOREST, B1U_BIOME_MEADOW, B1U_BIOME_SHORE, B1U_BIOME_COUNT };
enum { B1U_SEASON_SUMMER = 0, B1U_SEASON_SPRING, B1U_SEASON_AUTUMN, B1U_SEASON_WINTER, B1U_SEASON_COUNT };
enum { B1U_WF_PATH = 1, B1U_WF_RUINS = 2, B1U_WF_MOUNTAINS = 4, B1U_WF_WATER = 8, B1U_WF_FLOWERS = 16, B1U_WF_FALL = 32 };
/* finish stage appended after any compiler: paints or draws the frame (src/paint/stroke.c) */
enum { B1U_FINISH_NONE = 0, B1U_FINISH_OIL = 1, B1U_FINISH_SKETCH = 2, B1U_FINISH_GRAPHITE = 3, B1U_FINISH_FILM = 4 };

enum {
    B1U_STYLE_SOFT = 0, B1U_STYLE_CEL, B1U_STYLE_FLAT, B1U_STYLE_INK, B1U_STYLE_PIXEL, B1U_STYLE_PAINT,
    B1U_STYLE_NEON, B1U_STYLE_BLUEPRINT, B1U_STYLE_NOIR, B1U_STYLE_PASTEL, B1U_STYLE_COUNT
};

enum { B1U_SKY_DAY = 0, B1U_SKY_SUNSET, B1U_SKY_NIGHT, B1U_SKY_SPACE, B1U_SKY_OVERCAST, B1U_SKY_DAWN,
       B1U_SKY_STUDIO, B1U_SKY_STORM, B1U_SKY_COUNT };

enum { B1U_TER_NONE = 0, B1U_TER_PLANE, B1U_TER_HILLS, B1U_TER_MOUNTAINS, B1U_TER_DUNES, B1U_TER_ISLANDS,
       B1U_TER_COUNT };

enum {
    B1U_SH_SPHERE = 0, B1U_SH_BOX, B1U_SH_TORUS, B1U_SH_CYLINDER, B1U_SH_CAPSULE, B1U_SH_CONE, B1U_SH_OCTA,
    B1U_SH_PYRAMID, B1U_SH_ROCK, B1U_SH_HALFSPHERE, B1U_SH_COUNT
};

enum { B1U_PAT_SOLID = 0, B1U_PAT_CHECKER, B1U_PAT_STRIPES, B1U_PAT_MARBLE, B1U_PAT_WOOD, B1U_PAT_GRID,
       B1U_PAT_NOISE, B1U_PAT_WINDOWS, B1U_PAT_COUNT };

enum { B1U_CAM_STATIC = 0, B1U_CAM_ORBIT, B1U_CAM_DOLLY, B1U_CAM_PAN, B1U_CAM_CRANE, B1U_CAM_FLY,
       B1U_CAM_HANDHELD, B1U_CAM_COUNT };

enum { B1U_WX_NONE = 0, B1U_WX_RAIN, B1U_WX_SNOW, B1U_WX_EMBERS, B1U_WX_PETALS, B1U_WX_COUNT };

enum { B1U_ANIM_SPIN = 1, B1U_ANIM_BOB = 2, B1U_ANIM_PULSE = 4, B1U_ANIM_BOUNCE = 8, B1U_ANIM_SWAY = 16 };

#define B1U_MAX_MATS 16
#define B1U_MAX_OBJS 64
#define B1U_MAX_FIGS 2
#define B1U_FIG_JOINTS 16

typedef struct {
    float albedo[3];
    float albedo2[3];
    float rough, metal, emit, pattern_scale;
    int pattern;
} b1u_material;

typedef struct {
    int shape;
    float pos[3];
    float size[3];
    float rot[3];      /* euler radians (x, y, z) */
    float pivot[3];    /* centre for spin / sway */
    int mat;
    int anim;
    float anim_speed, anim_amp, phase;
    int rep_n[2];      /* limited repetition counts along x / z (0 = none) */
    float rep_s[2];    /* spacing */
    float round;       /* edge rounding / smooth blend radius */
    int smooth;        /* smooth-union with previous object */
    int vary;          /* per-instance size variation for repetition */
    int sparse;        /* repetition cells are present only where hash < density */
    float density;
    int dyn;           /* >0: position offset read from uniforms p[dyn], p[dyn+1], p[dyn+2] (games / hosts) */
} b1u_object;

/* character genome vocabulary */
enum { B1U_BODY_ADULT = 0, B1U_BODY_CHIBI, B1U_BODY_PLUSH, B1U_BODY_HEAVY, B1U_BODY_COUNT };
enum { B1U_HAIR_SPIKY = 0, B1U_HAIR_SHORT, B1U_HAIR_BOB, B1U_HAIR_LONG, B1U_HAIR_PONY, B1U_HAIR_BUN, B1U_HAIR_BALD,
       B1U_HAIR_COUNT };
enum { B1U_EARS_NONE = 0, B1U_EARS_ELF, B1U_EARS_CAT, B1U_EARS_BEAR, B1U_EARS_COUNT };
enum { B1U_GARM_NONE = 0, B1U_GARM_JACKET, B1U_GARM_ROBE, B1U_GARM_PANTS, B1U_GARM_SKIRT, B1U_GARM_BELT, B1U_GARM_CAPE,
       B1U_GARM_HOOD, B1U_GARM_COUNT };
/* whole outfits the drawn characters know (the garments still carry the colours) */
enum { B1U_OUTFIT_NONE = 0, B1U_OUTFIT_SAILOR /* sailor-collar school uniform */, B1U_OUTFIT_GAKURAN /* standing-collar school uniform */,
       B1U_OUTFIT_ROBOT /* a machine: armour plates over a dark frame, a visor head, glowing eyes */, B1U_OUTFIT_COUNT };
/* what a character holds in its right hand (a katana or a spear two-handed in a fight) */
enum { B1U_WPN_NONE = 0, B1U_WPN_KATANA /* curved, a round guard, a wrapped grip */, B1U_WPN_SWORD /* straight, a cross guard */,
       B1U_WPN_DAGGER, B1U_WPN_SPEAR, B1U_WPN_STAFF, B1U_WPN_BEAM /* a hilt and a blade of light */, B1U_WPN_COUNT };
enum { B1U_CPAT_SOLID = 0, B1U_CPAT_STRIPES, B1U_CPAT_KOI, B1U_CPAT_CHECK, B1U_CPAT_DOTS, B1U_CPAT_WAVES, B1U_CPAT_COUNT };
#define B1U_MAX_GARM 6
/* one garment; all floats so a whole outfit serialises as one numeric field */
typedef struct {
    float type, pattern;      /* B1U_GARM_*, B1U_CPAT_* */
    float color[3], color2[3];
    float length;             /* hem: metres below the waist (tops) or fraction of the leg (pants) */
    float flare;              /* extra hem radius, metres */
    float sleeve;             /* 0 sleeveless .. 0.5 elbow .. 1 wrist */
} b1u_garment;
#define B1U_GARM_FLOATS ((int)(sizeof(b1u_garment) / sizeof(float)))

typedef struct {
    float skin[3], cloth[3], cloth2[3], hair[3];
    float height;
    /* ---- generative character genome (src/sem/character.c samples it; compile3d builds it) */
    int body;            /* B1U_BODY_* */
    float head, limb, girth; /* head scale, limb thickness, torso width (x adult) */
    int hair_style;      /* B1U_HAIR_* */
    float hair_len;      /* metres of hair below the skull (long / pony styles) */
    int ears;            /* B1U_EARS_* */
    int horns;           /* 0, 2 */
    float horn_len;
    float tail;          /* tail length in metres, 0 = none */
    float eye_size, brow; /* eye scale; brow -1 gentle .. 1 fierce */
    float eye_color[3];
    int ngarm;
    b1u_garment garm[B1U_MAX_GARM]; /* inner to outer */
    int fem;             /* build: 1 feminine, 2 masculine, 0 unrecorded (read from the outfit) */
    int outfit;          /* B1U_OUTFIT_* */
    int weapon;          /* B1U_WPN_* held in the right hand */
} b1u_figure_look;

typedef struct {
    /* abstract motion-design (KAGENASHI JMV) parameters */
    float bg[3], ink[3], accent[4][3];
    int naccent;
    int family_mask;   /* bit0 circles, bit1 bars, bit2 grid, bit3 stairs, bit4 rings, bit5 checker, bit6 lines */
    float density;     /* 0..1 */
    float energy;      /* 0..1 tempo / attack */
    float depth25;     /* 0..1 amount of 2.5D extrusion */
    float grain;
    int text_free;     /* always 1: no text unless supplied */
} b1u_motion_params;

/* named numeric parameter override (PAINT palettes, light, grading ...); see b1u_paint_params */
#define B1U_MAX_PARAMS 128
typedef struct {
    char name[40];
    int n;       /* 1..4 components */
    float v[4];
} b1u_param;

typedef struct b1u_scene {
    int version;
    uint64_t seed;
    char prompt[512];
    int mode;
    int style;
    /* sky + light */
    int sky;
    float sky_zenith[3], sky_horizon[3], sun_color[3], sun_dir[3], ambient[3];
    float sun_size, sun_intensity, cloud_cover, cloud_speed, stars, aurora, moon;
    float fog_density, fog_color[3];
    int weather;
    float weather_amount;
    /* ground */
    int terrain;
    float terrain_height, terrain_scale;
    int terrain_mat;
    int water;
    float water_level, water_color[3], snow_line;
    /* look */
    int cel_bands;
    float outline, grain, vignette, saturation, contrast, exposure, bloom;
    int pixel_size;
    float ink_color[3], paper_color[3];
    /* camera */
    int cam_motion;
    float cam_pos[3], cam_target[3], fov, cam_speed, cam_dist, cam_height, shake;
    /* content */
    b1u_material mats[B1U_MAX_MATS];
    int nmats;
    b1u_object objs[B1U_MAX_OBJS];
    int nobjs;
    int nfigures;
    int fig_mode;     /* 0 fight (two figures), 1 idle, 2 walk, 3 run, 4 dance */
    b1u_figure_look figs[B1U_MAX_FIGS];
    float arena_center[3];
    /* motion graphics */
    b1u_motion_params motion;
    /* time + sound */
    float duration, fps;
    int quality;      /* march steps scale: 0 draft, 1 normal, 2 high */
    int paint_tmpl;   /* B1U_PT_* when mode == B1U_MODE_PAINT */
    int finish;       /* B1U_FINISH_*: stroke stage over the rendered frame */
    int biome, season, wfeat; /* world grammar (B1U_BIOME_*, B1U_SEASON_*, B1U_WF_* bits) */
    float density;    /* vegetation density 0..1 */
    float tempo;      /* bpm */
    int music_mode;   /* 0 major,1 minor,2 dorian,3 pentatonic,4 phrygian */
    int music_energy; /* 0 calm .. 3 intense */
    int voice;        /* 1 = include synthesized Japanese voice line */
    char voice_text[128];
    /* named parameter overrides, applied by the compiler that owns the name */
    b1u_param params[B1U_MAX_PARAMS];
    int nparams;
    /* provenance */
    char bound[1024];
    char unbound[512];
} b1u_scene;

/* add or replace an override; returns 0, or -1 if the table is full / n out of range */
int b1u_scene_param_set(b1u_scene *s, const char *name, int n, const float *v);
const b1u_param *b1u_scene_param_find(const b1u_scene *s, const char *name);

/* defaults + semantic compilation */
void b1u_scene_default(b1u_scene *s, uint64_t seed);
int  b1u_scene_from_prompt(b1u_scene *s, const char *prompt, uint64_t seed);
void b1u_scene_finalize(b1u_scene *s); /* layout, camera framing, palette fill */

/* .b1s text */
void b1u_scene_write(const b1u_scene *s, b1u_buf *out);
int  b1u_scene_read(b1u_scene *s, const char *text, char *err, size_t errn);

/* 3D renderer reserved parameter slots (offsets into the uniform bank) */
enum {
    B1U_R3_RX = B1U_U_P0, B1U_R3_RY, B1U_R3_RZ, B1U_R3_UX, B1U_R3_UY, B1U_R3_UZ,
    B1U_R3_FX, B1U_R3_FY, B1U_R3_FZ, B1U_R3_FL,
    B1U_R3_FIG = B1U_U_P0 + 16, /* figures: 2 x 16 joints x 3 floats */
    B1U_R3_FIGEXTRA = B1U_U_P0 + 16 + B1U_MAX_FIGS * B1U_FIG_JOINTS * 3,
    B1U_R3_IMPACT = B1U_R3_FIGEXTRA + B1U_MAX_FIGS * 5 * 4, /* 3 impact effects x (sx, sy, age, kind) */
    /* strike smears: 2 figures x 4 effectors x (6 screen points, strength, width) */
    B1U_R3_TRAIL = B1U_R3_IMPACT + 3 * 4,
    /* character build: per figure, derived points (B1U_FP_*) and body frames (B1U_FF_*) */
    B1U_R3_FIGPTS = B1U_R3_TRAIL + 8 * 14
};
/* derived character points (host-computed from the joints each frame) */
enum { B1U_FP_FISTL, B1U_FP_FISTR, B1U_FP_TOEL, B1U_FP_TOER, B1U_FP_SLVL, B1U_FP_SLVR, B1U_FP_HEM, B1U_FP_BELT,
       B1U_FP_TAILL, B1U_FP_TAILR, B1U_FP_KNOT, B1U_FP_PHEML, B1U_FP_PHEMR, B1U_FP_HEELL, B1U_FP_HEELR, B1U_FP_HAIR,
       B1U_FP_CHIN, B1U_FP_ROBEHEM, B1U_FP_SKIRTHEM, B1U_FP_CAPETOP, B1U_FP_CAPEBOT, B1U_FP_EARBL, B1U_FP_EARBR,
       B1U_FP_EARTL, B1U_FP_EARTR, B1U_FP_HORNBL, B1U_FP_HORNBR, B1U_FP_HORNTL, B1U_FP_HORNTR, B1U_FP_TAIL0,
       B1U_FP_TAIL1, B1U_FP_TAIL2, B1U_FP_TAIL3,
       /* the held weapon: the grip's butt, the guard, the blade's middle (bowed toward the edge
        * on a curved blade) and the tip; all at the right fist when the figure holds nothing */
       B1U_FP_WPNB, B1U_FP_WPNG, B1U_FP_WPNM, B1U_FP_WPNT, B1U_FP_COUNT };
/* body frames: facing, side, head up, body up (unit vectors) */
enum { B1U_FF_FACE = B1U_FP_COUNT, B1U_FF_SIDE, B1U_FF_HEADUP, B1U_FF_BODYUP, B1U_FF_BOUND /* centre */,
       B1U_FF_BRAD /* x: whole-figure radius */, B1U_FF_HEADFACE /* where the face looks (may turn from the body) */,
       B1U_FF_END };
#define B1U_R3_FIGPTS_SZ (B1U_FF_END * 3)
/* drawn characters: every joint and attachment point projected to the screen (sx, sy), then
 * scale (screen units per metre), depth, head turn (-1..1), mouth opening (0..1), a screen
 * bounding box (4), and the face's depth direction (-1 toward the camera .. 1 away) */
#define B1U_FIG2D_NPT (16 + B1U_FP_COUNT)
#define B1U_FIG2D_SZ (B1U_FIG2D_NPT * 2 + 10)
#define B1U_R3_FIG2D (B1U_R3_FIGPTS + 2 * B1U_R3_FIGPTS_SZ)
#define B1U_FIG_NMAT 5 /* skin, jacket, trousers, hair, belt */
#define B1U_R3_NFX 3
#define B1U_R3_NTRAIL 8
#define B1U_R3_TRAILPTS 6
#define B1U_R3_TRAILSZ (B1U_R3_TRAILPTS * 2 + 2)

#define B1U_3D_PLANES 16
/* the engine's fabric carries one more plane: the subject mask (coverage of generated
 * characters), which programs that place subjects write and the post stage (SYNTH) reads */
#define B1U_PL_SUBJECT 16
#define B1U_ENGINE_PLANES 17

/* compile a 3D scene to an atom program */
int b1u_compile_3d(const b1u_scene *s, b1u_program *out, char *err, size_t errn);
/* character build: from the joints already in the uniforms, derive every figure's body frames,
 * the attachment points of its genome (hems, cape, ears, horns, tail ...) and group bounds */
void b1u_fig_build(const b1u_scene *s, float *U, float t);
/* per-frame host animation: camera basis, sun, music phase, figure joints */
void b1u_animate_3d(const b1u_scene *s, b1u_fabric *f, float t, int frame);

/* dense painter: analytic 2.5D geometry + procedural micro-detail + painterly post */
int  b1u_compile_paint(const b1u_scene *s, b1u_program *out, char *err, size_t errn);
/* every PAINT parameter for this scene, resolved (template defaults + overrides), in a
 * stable order; returns the count. b1u_paint_param_known tells a valid name and its arity. */
int  b1u_paint_params(const b1u_scene *s, b1u_param *out, int max);
/* 1 when a painted frame has letterbox bars (the post.letterbox parameter; off by default) */
int  b1u_paint_letterbox(const b1u_scene *s);
int  b1u_paint_param_known(const b1u_scene *s, const char *name);
/* append the finish passes (oil strokes / sketch) for s->finish to a compiled program */
int  b1u_finish_append(const b1u_scene *s, b1u_program *p, char *err, size_t errn);
void b1u_animate_paint(const b1u_scene *s, b1u_fabric *f, float t, int frame);

#ifdef __cplusplus
}
#endif

#endif
