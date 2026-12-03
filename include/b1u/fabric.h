/*
 * B1U Atom Fabric — the B1U machine.
 *
 * Architecture (what a fabricated part implements; what the host emulator executes):
 *
 *   - The fabric is a W x H array of ATOMS. Each atom is one processing element at
 *     1 micron pitch with:
 *        * 64 vector-lane registers  r0..r63   (float32)
 *        * a vertical MEMORY STACK of planes  (float32 per plane, per atom)
 *        * a fixed identity: (x, y, linear index)
 *   - Atoms are grouped into 16x16 TILES. A tile shares a sequencer: one instruction
 *     stream, 16 k-registers (k0..k15, integer loop counters) and a call stack.
 *     Control flow (JMP, JANY, JNONE, LOOP, CALL, RET) is tile-uniform.
 *   - Every tile runs the same broadcast program. Data never moves through a central
 *     processor: atoms compute locally, read neighbours (LDN), gather (GATHER) or
 *     sample (SAMPLE) from the memory stack, and write their own plane cells (STP).
 *   - BARRIER splits a program into passes. All tiles complete pass N before pass N+1.
 *     Registers do not survive a barrier; planes do.
 *   - SCALAR SPACE: uniforms (runtime-set: time, camera, music phase, game input, scene
 *     params) and the program's constant pool. Scalars broadcast to every lane.
 *
 * Instruction word (8 bytes, little endian): op:u8 dst:u8 a:u16 b:u16 c:u16
 * Operand slot space (u16):   0..63 = r0..r63,
 *                            64..64+B1U_NUNIFORM-1 = uniforms,
 *                            above = constant pool.
 */
#ifndef B1U_FABRIC_H
#define B1U_FABRIC_H

#include "b1u/core.h"
#ifdef __cplusplus
extern "C" {
#endif

#define B1U_TILE_W 16
#define B1U_TILE_H 16
#define B1U_LANES (B1U_TILE_W * B1U_TILE_H)
#define B1U_NREG 64
#define B1U_NK 16
#define B1U_CALLDEPTH 32
#define B1U_SLOT_UNIFORM 64
#define B1U_NUNIFORM 1024
#define B1U_SLOT_CONST (B1U_SLOT_UNIFORM + B1U_NUNIFORM)
#define B1U_MAX_SLOT 65535
#define B1U_MAX_PLANES 64
#define B1U_ATOM_PITCH_UM 1.0

/* Named uniforms (indices into the uniform bank). */
enum {
    B1U_U_TIME = 0, B1U_U_FRAME, B1U_U_WIDTH, B1U_U_HEIGHT, B1U_U_SEED, B1U_U_ASPECT,
    B1U_U_BEAT, B1U_U_BAR, B1U_U_KICK, B1U_U_SNARE, B1U_U_HAT, B1U_U_ENERGY,
    B1U_U_DUR, B1U_U_PROGRESS, B1U_U_FPS, B1U_U_SECTION,
    B1U_U_CAMX, B1U_U_CAMY, B1U_U_CAMZ, B1U_U_TGTX, B1U_U_TGTY, B1U_U_TGTZ,
    B1U_U_FOV, B1U_U_ROLL,
    B1U_U_SUNX, B1U_U_SUNY, B1U_U_SUNZ,
    B1U_U_IN0, B1U_U_IN1, B1U_U_IN2, B1U_U_IN3, B1U_U_SHAKE,
    B1U_U_P0 = 32 /* p0 .. p(B1U_NUNIFORM-33): scene / motion / game parameters */
};
#define B1U_NPARAM (B1U_NUNIFORM - B1U_U_P0)

/* Atom attributes for ATTR. */
enum {
    B1U_ATTR_X = 0,    /* pixel x + 0.5 */
    B1U_ATTR_Y,        /* pixel y + 0.5 (down) */
    B1U_ATTR_U,        /* x / width  in [0,1] */
    B1U_ATTR_V,        /* y / height in [0,1], top = 0 */
    B1U_ATTR_INDEX,    /* y * width + x */
    B1U_ATTR_SX,       /* centred, aspect-correct: (2x - w) / h */
    B1U_ATTR_SY,       /* centred, up positive:     (h - 2y) / h */
    B1U_ATTR_LANE,     /* lane within tile */
    B1U_ATTR_COUNT
};

/* Operand kinds used by the assembler / verifier. */
enum { K_NONE = 0, K_DREG, K_SLOT, K_PLANE, K_INT, K_LABEL, K_KREG };

#define B1U_OPS(X)                                       \
    X(NOP, "nop", K_NONE, K_NONE, K_NONE, K_NONE)        \
    X(HALT, "halt", K_NONE, K_NONE, K_NONE, K_NONE)      \
    X(MOV, "mov", K_DREG, K_SLOT, K_NONE, K_NONE)        \
    X(ATTR, "attr", K_DREG, K_INT, K_NONE, K_NONE)       \
    X(ADD, "add", K_DREG, K_SLOT, K_SLOT, K_NONE)        \
    X(SUB, "sub", K_DREG, K_SLOT, K_SLOT, K_NONE)        \
    X(MUL, "mul", K_DREG, K_SLOT, K_SLOT, K_NONE)        \
    X(DIV, "div", K_DREG, K_SLOT, K_SLOT, K_NONE)        \
    X(MIN, "min", K_DREG, K_SLOT, K_SLOT, K_NONE)        \
    X(MAX, "max", K_DREG, K_SLOT, K_SLOT, K_NONE)        \
    X(POW, "pow", K_DREG, K_SLOT, K_SLOT, K_NONE)        \
    X(ATAN2, "atan2", K_DREG, K_SLOT, K_SLOT, K_NONE)    \
    X(MOD, "mod", K_DREG, K_SLOT, K_SLOT, K_NONE)        \
    X(STEP, "step", K_DREG, K_SLOT, K_SLOT, K_NONE)      \
    X(LT, "lt", K_DREG, K_SLOT, K_SLOT, K_NONE)          \
    X(LE, "le", K_DREG, K_SLOT, K_SLOT, K_NONE)          \
    X(GT, "gt", K_DREG, K_SLOT, K_SLOT, K_NONE)          \
    X(GE, "ge", K_DREG, K_SLOT, K_SLOT, K_NONE)          \
    X(EQ, "eq", K_DREG, K_SLOT, K_SLOT, K_NONE)          \
    X(NE, "ne", K_DREG, K_SLOT, K_SLOT, K_NONE)          \
    X(AND, "and", K_DREG, K_SLOT, K_SLOT, K_NONE)        \
    X(OR, "or", K_DREG, K_SLOT, K_SLOT, K_NONE)          \
    X(LEN2, "len2", K_DREG, K_SLOT, K_SLOT, K_NONE)      \
    X(MAD, "mad", K_DREG, K_SLOT, K_SLOT, K_SLOT)        \
    X(CLAMP, "clamp", K_DREG, K_SLOT, K_SLOT, K_SLOT)    \
    X(MIX, "mix", K_DREG, K_SLOT, K_SLOT, K_SLOT)        \
    X(SSTEP, "sstep", K_DREG, K_SLOT, K_SLOT, K_SLOT)    \
    X(SEL, "sel", K_DREG, K_SLOT, K_SLOT, K_SLOT)        \
    X(LEN3, "len3", K_DREG, K_SLOT, K_SLOT, K_SLOT)      \
    X(ABS, "abs", K_DREG, K_SLOT, K_NONE, K_NONE)        \
    X(NEG, "neg", K_DREG, K_SLOT, K_NONE, K_NONE)        \
    X(FLOOR, "floor", K_DREG, K_SLOT, K_NONE, K_NONE)    \
    X(CEIL, "ceil", K_DREG, K_SLOT, K_NONE, K_NONE)      \
    X(FRACT, "fract", K_DREG, K_SLOT, K_NONE, K_NONE)    \
    X(ROUND, "round", K_DREG, K_SLOT, K_NONE, K_NONE)    \
    X(SQRT, "sqrt", K_DREG, K_SLOT, K_NONE, K_NONE)      \
    X(RSQ, "rsq", K_DREG, K_SLOT, K_NONE, K_NONE)        \
    X(RCP, "rcp", K_DREG, K_SLOT, K_NONE, K_NONE)        \
    X(SIN, "sin", K_DREG, K_SLOT, K_NONE, K_NONE)        \
    X(COS, "cos", K_DREG, K_SLOT, K_NONE, K_NONE)        \
    X(TAN, "tan", K_DREG, K_SLOT, K_NONE, K_NONE)        \
    X(EXP, "exp", K_DREG, K_SLOT, K_NONE, K_NONE)        \
    X(LOG, "log", K_DREG, K_SLOT, K_NONE, K_NONE)        \
    X(SIGN, "sign", K_DREG, K_SLOT, K_NONE, K_NONE)      \
    X(SAT, "sat", K_DREG, K_SLOT, K_NONE, K_NONE)        \
    X(NOT, "not", K_DREG, K_SLOT, K_NONE, K_NONE)        \
    X(NOISE2, "noise2", K_DREG, K_SLOT, K_SLOT, K_NONE)  \
    X(HASH2, "hash2", K_DREG, K_SLOT, K_SLOT, K_NONE)    \
    X(WORLEY2, "worley2", K_DREG, K_SLOT, K_SLOT, K_NONE) \
    X(NOISE3, "noise3", K_DREG, K_SLOT, K_SLOT, K_SLOT)  \
    X(HASH3, "hash3", K_DREG, K_SLOT, K_SLOT, K_SLOT)    \
    X(FBM2, "fbm2", K_DREG, K_SLOT, K_SLOT, K_SLOT)      \
    X(FBM3, "fbm3", K_DREG, K_SLOT, K_SLOT, K_SLOT)      \
    X(LDP, "ldp", K_DREG, K_PLANE, K_NONE, K_NONE)       \
    X(STP, "stp", K_PLANE, K_SLOT, K_NONE, K_NONE)       \
    X(LDN, "ldn", K_DREG, K_PLANE, K_INT, K_INT)         \
    X(GATHER, "gather", K_DREG, K_PLANE, K_SLOT, K_NONE) \
    X(SAMPLE, "sample", K_DREG, K_PLANE, K_SLOT, K_SLOT) \
    X(JMP, "jmp", K_NONE, K_LABEL, K_NONE, K_NONE)       \
    X(JANY, "jany", K_NONE, K_SLOT, K_LABEL, K_NONE)     \
    X(JNONE, "jnone", K_NONE, K_SLOT, K_LABEL, K_NONE)   \
    X(KSET, "kset", K_KREG, K_INT, K_NONE, K_NONE)       \
    X(LOOP, "loop", K_KREG, K_LABEL, K_NONE, K_NONE)     \
    X(CALL, "call", K_NONE, K_LABEL, K_NONE, K_NONE)     \
    X(RET, "ret", K_NONE, K_NONE, K_NONE, K_NONE)        \
    X(BARRIER, "barrier", K_NONE, K_NONE, K_NONE, K_NONE) \
    X(VORO, "voro", K_DREG, K_SLOT, K_SLOT, K_SLOT)

typedef enum {
#define B1U_OP_ENUM(sym, name, kd, ka, kb, kc) B1U_OP_##sym,
    B1U_OPS(B1U_OP_ENUM)
#undef B1U_OP_ENUM
    B1U_OP_COUNT
} b1u_opcode;

typedef struct {
    const char *name;
    uint8_t kd, ka, kb, kc;
} b1u_opinfo;

extern const b1u_opinfo b1u_ops[B1U_OP_COUNT];
int b1u_op_lookup(const char *name);

const char *b1u_uniform_name(int idx);     /* static string, or NULL for raw */
int b1u_uniform_lookup(const char *name);  /* -1 if unknown */

typedef struct {
    uint8_t op, dst;
    uint16_t a, b, c;
} b1u_ins;

typedef struct {
    b1u_ins *code;
    int ncode, capcode;
    float *consts;
    int nconst, capconst;
    uint64_t seed;
    int nplanes;     /* planes this program requires */
    char **meta_k, **meta_v;
    int nmeta;
} b1u_program;

void b1u_program_init(b1u_program *p);
void b1u_program_free(b1u_program *p);
int  b1u_program_emit(b1u_program *p, int op, int dst, int a, int b, int c);
int  b1u_program_const(b1u_program *p, float v);   /* returns slot (dedupes) */
void b1u_program_meta(b1u_program *p, const char *k, const char *v);
const char *b1u_program_get_meta(const b1u_program *p, const char *k);
void b1u_program_digest(const b1u_program *p, uint8_t out[32]);

/* Binary .b1x encode/decode. */
int b1u_program_save(const b1u_program *p, b1u_buf *out);
int b1u_program_load(b1u_program *p, const uint8_t *data, size_t n, char *err, size_t errn);

/* Text assembly. */
int b1u_assemble(const char *src, b1u_program *out, char *err, size_t errn);
void b1u_disassemble(const b1u_program *p, b1u_buf *out);

/* Static verification (ranges, labels, barrier/call structure, plane hazards). */
int b1u_verify(const b1u_program *p, int fabric_planes, char *err, size_t errn);

/* ------------------------------------------------------------------ fabric */

typedef struct b1u_pool b1u_pool;

/* Atom-level execution trace: every instruction one atom executes, the operand values as
 * that atom saw them, and the value it produced. Point f->trace at one before a run. */
typedef struct {
    int32_t pc, next;      /* instruction, and the pc executed after it (branch outcome) */
    uint8_t op, dst, pass, uniform; /* uniform: the result was computed once for the tile */
    uint16_t a, b, c;      /* raw operand fields */
    float va, vb, vc;      /* operand values for slot operands (0 otherwise) */
    float vd;              /* register or plane cell written, after the instruction */
} b1u_trace_rec;
typedef struct {
    int x, y;              /* the traced atom */
    int cap, n;            /* capacity and records written */
    long dropped;          /* records past capacity */
    b1u_trace_rec *rec;
} b1u_trace;

typedef struct {
    int w, h, nplanes;
    int tiles_x, tiles_y;
    float *planes[B1U_MAX_PLANES];
    float uniforms[B1U_NUNIFORM];
    uint64_t seed;
    uint8_t perm[512];
    int nthreads;
    b1u_pool *pool;
    /* statistics of the last run */
    uint64_t stat_lane_ops;
    uint64_t stat_tile_instr;
    uint64_t stat_tiles_skipped_branch;
    uint64_t stat_scalar_ops;   /* ops executed once thanks to uniformity tracking */
    double stat_ms;
    b1u_trace *trace;   /* optional: record one atom's execution (debugging) */
} b1u_fabric;

b1u_fabric *b1u_fabric_new(int w, int h, int nplanes, int nthreads);
void b1u_fabric_free(b1u_fabric *f);
void b1u_fabric_set_seed(b1u_fabric *f, uint64_t seed);
void b1u_fabric_clear(b1u_fabric *f);
int  b1u_fabric_run(b1u_fabric *f, const b1u_program *p, char *err, size_t errn);
void b1u_fabric_set_uniform(b1u_fabric *f, int idx, float v);

/* planes 0,1,2 (display-referred RGB in [0,1]) -> 8-bit RGB with ordered dithering */
void b1u_fabric_read_rgb8(const b1u_fabric *f, uint8_t *rgb, uint32_t frame);
/* single plane -> float copy */
void b1u_fabric_read_plane(const b1u_fabric *f, int plane, float *dst);
void b1u_fabric_write_plane(b1u_fabric *f, int plane, const float *src);

/* Noise used both by the fabric ops and by host-side tools, so they agree exactly. */
float b1u_noise2(const uint8_t *perm, float x, float y);
float b1u_noise3(const uint8_t *perm, float x, float y, float z);
float b1u_fbm2(const uint8_t *perm, float x, float y, int oct);
float b1u_fbm2f(const uint8_t *perm, float x, float y, float octaves); /* fractional octaves */
float b1u_fbm3(const uint8_t *perm, float x, float y, float z, int oct);
float b1u_worley2(uint32_t seed, float x, float y);
/* cellular noise: out = {F1, F2-F1 (edge distance), cell id in [0,1), dx, dy (to nearest feature)} */
void  b1u_voro2(uint32_t seed, float x, float y, float jitter, float out[5]);
float b1u_hash2f(uint32_t seed, float x, float y);
float b1u_hash3f(uint32_t seed, float x, float y, float z);
void  b1u_perm_build(uint8_t perm[512], uint64_t seed);

/* ------------------------------------------------------------------ program builder
 * Used by every compiler in B1U (scene, motion, quantum) to emit atom programs with
 * register allocation, constant pooling and label fix-ups.
 */
typedef struct {
    b1u_program *p;
    uint64_t regs_used;   /* bitmask r0..r63 */
    uint16_t kused;       /* bitmask k0..k15 */
    int *label_pos;
    int nlabels, caplabels;
    struct { int pc, field, label; } *fix;
    int nfix, capfix;
    int error;
    char errmsg[256];
    int hiwater;          /* highest register index ever allocated */
} b1u_pb;

void b1u_pb_init(b1u_pb *b, b1u_program *p);
int  b1u_pb_finish(b1u_pb *b);   /* resolves labels; returns 0 on success */
void b1u_pb_free(b1u_pb *b);
int  b1u_pb_reg(b1u_pb *b);       /* allocate r */
int  b1u_pb_regs(b1u_pb *b, int n); /* allocate n consecutive registers (multi-result ops) */
void b1u_pb_free_reg(b1u_pb *b, int slot); /* no-op for non-registers */
void b1u_pb_keep(b1u_pb *b, int slot);
int  b1u_pb_k(b1u_pb *b);
void b1u_pb_free_k(b1u_pb *b, int k);
int  b1u_pb_c(b1u_pb *b, float v);   /* constant slot */
int  b1u_pb_u(int uniform);          /* uniform slot */
int  b1u_pb_label(b1u_pb *b);
void b1u_pb_place(b1u_pb *b, int label);
void b1u_pb_op(b1u_pb *b, int op, int dst, int a, int bb, int c);
void b1u_pb_jmp(b1u_pb *b, int op, int cond_slot, int label); /* JMP/JANY/JNONE/CALL */
void b1u_pb_loop(b1u_pb *b, int k, int label);

/* expression helpers: return a newly allocated register holding the result;
 * operands that are temporaries are NOT freed (callers manage lifetimes). */
int b1u_e1(b1u_pb *b, int op, int a);
int b1u_e2(b1u_pb *b, int op, int a, int c2);
int b1u_e3(b1u_pb *b, int op, int a, int c2, int c3);

#ifdef __cplusplus
}
#endif

#endif
