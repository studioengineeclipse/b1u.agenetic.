/* Internal code-generation helpers shared by the B1U compilers. */
#ifndef B1U_CG_H
#define B1U_CG_H

#include "b1u/fabric.h"

typedef struct { int x, y, z; } V3;

#define OP_(sym) B1U_OP_##sym

static inline int cg_r(b1u_pb *b) { return b1u_pb_reg(b); }
static inline void cg_f(b1u_pb *b, int s) { b1u_pb_free_reg(b, s); }
static inline int cg_c(b1u_pb *b, float v) { return b1u_pb_c(b, v); }
static inline int cg_u(int u) { return b1u_pb_u(u); }
static inline void cg_op(b1u_pb *b, int op, int d, int a, int bb, int c) { b1u_pb_op(b, op, d, a, bb, c); }
static inline int cg1(b1u_pb *b, int op, int a) { return b1u_e1(b, op, a); }
static inline int cg2(b1u_pb *b, int op, int a, int c) { return b1u_e2(b, op, a, c); }
static inline int cg3(b1u_pb *b, int op, int a, int c, int d) { return b1u_e3(b, op, a, c, d); }
/* in-place: d = op(d, a) etc. */
static inline void cgi2(b1u_pb *b, int op, int d, int a) { b1u_pb_op(b, op, d, d, a, 0); }

static inline V3 v3c(b1u_pb *b, float x, float y, float z) { V3 v = {cg_c(b, x), cg_c(b, y), cg_c(b, z)}; return v; }
static inline V3 v3u(int u0) { V3 v = {cg_u(u0), cg_u(u0 + 1), cg_u(u0 + 2)}; return v; }
static inline V3 v3r(b1u_pb *b) { V3 v = {cg_r(b), cg_r(b), cg_r(b)}; return v; }
static inline void v3free(b1u_pb *b, V3 v) { cg_f(b, v.x); cg_f(b, v.y); cg_f(b, v.z); }
static inline V3 v3mov(b1u_pb *b, V3 a) { V3 v = {cg1(b, OP_(MOV), a.x), cg1(b, OP_(MOV), a.y), cg1(b, OP_(MOV), a.z)}; return v; }
static inline void v3set(b1u_pb *b, V3 d, V3 a) {
    cg_op(b, OP_(MOV), d.x, a.x, 0, 0); cg_op(b, OP_(MOV), d.y, a.y, 0, 0); cg_op(b, OP_(MOV), d.z, a.z, 0, 0);
}
static inline V3 v3add(b1u_pb *b, V3 a, V3 c) { V3 v = {cg2(b, OP_(ADD), a.x, c.x), cg2(b, OP_(ADD), a.y, c.y), cg2(b, OP_(ADD), a.z, c.z)}; return v; }
static inline V3 v3sub(b1u_pb *b, V3 a, V3 c) { V3 v = {cg2(b, OP_(SUB), a.x, c.x), cg2(b, OP_(SUB), a.y, c.y), cg2(b, OP_(SUB), a.z, c.z)}; return v; }
static inline V3 v3mul(b1u_pb *b, V3 a, V3 c) { V3 v = {cg2(b, OP_(MUL), a.x, c.x), cg2(b, OP_(MUL), a.y, c.y), cg2(b, OP_(MUL), a.z, c.z)}; return v; }
static inline V3 v3scale(b1u_pb *b, V3 a, int s) { V3 v = {cg2(b, OP_(MUL), a.x, s), cg2(b, OP_(MUL), a.y, s), cg2(b, OP_(MUL), a.z, s)}; return v; }
/* a*s + c */
static inline V3 v3mad(b1u_pb *b, V3 a, int s, V3 c) { V3 v = {cg3(b, OP_(MAD), a.x, s, c.x), cg3(b, OP_(MAD), a.y, s, c.y), cg3(b, OP_(MAD), a.z, s, c.z)}; return v; }
static inline V3 v3mix(b1u_pb *b, V3 a, V3 c, int t) { V3 v = {cg3(b, OP_(MIX), a.x, c.x, t), cg3(b, OP_(MIX), a.y, c.y, t), cg3(b, OP_(MIX), a.z, c.z, t)}; return v; }
static inline V3 v3sel(b1u_pb *b, int cond, V3 a, V3 c) { V3 v = {cg3(b, OP_(SEL), cond, a.x, c.x), cg3(b, OP_(SEL), cond, a.y, c.y), cg3(b, OP_(SEL), cond, a.z, c.z)}; return v; }
static inline int v3dot(b1u_pb *b, V3 a, V3 c) {
    int r = cg2(b, OP_(MUL), a.x, c.x);
    cg_op(b, OP_(MAD), r, a.y, c.y, r);
    cg_op(b, OP_(MAD), r, a.z, c.z, r);
    return r;
}
static inline int v3len(b1u_pb *b, V3 a) { return cg3(b, OP_(LEN3), a.x, a.y, a.z); }
static inline V3 v3norm(b1u_pb *b, V3 a) {
    int l = cg3(b, OP_(LEN3), a.x, a.y, a.z);
    int inv = cg1(b, OP_(RCP), l);
    cg_f(b, l);
    V3 v = v3scale(b, a, inv);
    cg_f(b, inv);
    return v;
}
/* write src into dst's existing registers and release src. Required inside blocks that a
 * tile may skip (JNONE/JANY): renaming would leave the skipped path reading registers that
 * were never written on this tile. */
static inline void v3into(b1u_pb *b, V3 dst, V3 src) { v3set(b, dst, src); v3free(b, src); }
/* replace helpers: assign result into existing V3 and free temporaries */
static inline void v3assign(b1u_pb *b, V3 *dst, V3 src) { v3free(b, *dst); *dst = src; }
static inline void cgassign(b1u_pb *b, int *dst, int src) { cg_f(b, *dst); *dst = src; }

#endif
