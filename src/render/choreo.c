#include "b1u/choreo.h"
#include "b1u/scene.h"

#include <stdio.h>
#include <string.h>

static const char *names[B1U_ACT_COUNT] = {"jab", "cross", "hook", "uppercut", "front-kick", "round-kick", "low-kick",
                                           "knee", "sweep", "elbow", "slip", "duck", "block", "parry", "check",
                                           "step-back", "step-in", "circle", "hit-react"};

const char *b1u_action_name(int a) { return (a >= 0 && a < B1U_ACT_COUNT) ? names[a] : "?"; }

static const float act_dur[B1U_ACT_COUNT] = {0.30f, 0.40f, 0.44f, 0.42f, 0.62f, 0.74f, 0.55f, 0.50f, 0.72f, 0.40f,
                                             0.38f, 0.46f, 0.40f, 0.32f, 0.46f, 0.42f, 0.32f, 0.60f, 0.48f};
/* 0 high, 1 mid, 2 low */
static const int act_level[10] = {0, 0, 0, 0, 1, 0, 2, 1, 2, 0};
static const float act_contact[10] = {0.40f, 0.42f, 0.45f, 0.45f, 0.5f, 0.52f, 0.5f, 0.45f, 0.55f, 0.42f};
static const float act_lunge[10] = {0.16f, 0.2f, 0.14f, 0.16f, 0.0f, 0.04f, 0.08f, 0.32f, 0.1f, 0.28f};

static void add_ev(b1u_choreo *c, int who, int type, float t0, float dur, float side, float amount) {
    if (c->nev >= B1U_CHOREO_MAXEV) return;
    b1u_cevent *e = &c->ev[c->nev++];
    e->who = who;
    e->type = type;
    e->t0 = t0;
    e->dur = dur;
    e->side = side;
    e->amount = amount;
}

static int pick_attack(b1u_rng *r, int last1, int last2, float energy) {
    static const float w[10] = {1.6f, 1.4f, 1.1f, 0.8f, 0.8f, 0.9f, 0.9f, 0.6f, 0.35f, 0.6f};
    for (int tries = 0; tries < 16; tries++) {
        float tot = 0;
        for (int i = 0; i < 10; i++) tot += w[i] * (i >= 4 ? 0.7f + energy * 0.6f : 1.0f);
        float x = (float)b1u_rng_unit(r) * tot;
        int a = 9;
        for (int i = 0; i < 10; i++) {
            x -= w[i] * (i >= 4 ? 0.7f + energy * 0.6f : 1.0f);
            if (x <= 0) { a = i; break; }
        }
        if (a != last1 && a != last2) return a;
    }
    return (last1 + 3) % 10;
}

void b1u_choreo_plan(b1u_choreo *c, uint64_t seed, float duration, float energy, const float arena[3]) {
    memset(c, 0, sizeof *c);
    b1u_rng r;
    b1u_rng_seed(&r, seed ^ 0xC0EB47ULL);
    c->duration = duration;
    c->theta0 = b1u_rng_range(&r, -0.6f, 0.6f);
    if (arena) memcpy(c->base, arena, sizeof c->base);
    float speed = 0.85f + 0.5f * b1u_clampf(energy, 0, 1);
    float t = -0.32f + b1u_rng_range(&r, 0.0f, 0.12f); /* already mid-exchange at t = 0 */
    int att = b1u_rng_int(&r, 0, 1);
    int last[2][2] = {{-1, -1}, {-1, -1}};
    while (t < duration + 0.8f && c->nev < B1U_CHOREO_MAXEV - 8) {
        int a = pick_attack(&r, last[att][0], last[att][1], energy);
        last[att][1] = last[att][0];
        last[att][0] = a;
        float d = act_dur[a] / speed * b1u_rng_range(&r, 0.9f, 1.1f);
        float side = b1u_rng_unit(&r) < 0.5 ? -1.0f : 1.0f;
        add_ev(c, att, a, t, d, side, act_lunge[a]);
        float tc = t + d * act_contact[a];
        int def = 1 - att;
        int lvl = act_level[a];
        float x = (float)b1u_rng_unit(&r);
        int resp;
        if (lvl == 0) resp = x < 0.34f ? B1U_ACT_SLIP : (x < 0.52f ? B1U_ACT_DUCK : (x < 0.78f ? B1U_ACT_BLOCK : B1U_ACT_PARRY));
        else if (lvl == 1) resp = x < 0.4f ? B1U_ACT_BLOCK : (x < 0.8f ? B1U_ACT_STEPBACK : B1U_ACT_PARRY);
        else resp = x < 0.55f ? B1U_ACT_CHECK : B1U_ACT_STEPBACK;
        float rs = t + d * b1u_rng_range(&r, 0.06f, 0.2f);
        float rd = act_dur[resp] / speed;
        add_ev(c, def, resp, rs, rd, -side, resp == B1U_ACT_STEPBACK ? 0.32f : 0.0f);
        int kind;
        if (b1u_rng_unit(&r) < 0.12f + 0.08f * energy) {
            kind = B1U_CONTACT_HIT;
            add_ev(c, def, B1U_ACT_HITREACT, tc - 0.02f, act_dur[B1U_ACT_HITREACT] / speed, side, 0.3f);
        } else if (resp == B1U_ACT_SLIP || resp == B1U_ACT_DUCK || resp == B1U_ACT_STEPBACK) kind = B1U_CONTACT_MISS;
        else if (resp == B1U_ACT_PARRY) kind = B1U_CONTACT_PARRY;
        else kind = B1U_CONTACT_BLOCKED;
        if (c->ncontact < B1U_CHOREO_MAXC) {
            b1u_contact *ct = &c->contact[c->ncontact++];
            ct->t = tc;
            ct->kind = kind;
            ct->attacker = att;
            ct->action = a;
        }
        /* pair-level motion: pressure pushes the pair, occasional circling */
        add_ev(c, 3, B1U_ACT_STEPIN, t + d * 0.1f, d * 0.9f, att == 0 ? 1.0f : -1.0f, b1u_rng_range(&r, 0.12f, 0.3f));
        if (b1u_rng_unit(&r) < 0.35f)
            add_ev(c, 2, B1U_ACT_CIRCLE, t + d * 0.3f, 0.7f, b1u_rng_unit(&r) < 0.5f ? -1.0f : 1.0f,
                   b1u_rng_range(&r, 0.25f, 0.6f));
        /* combo or counter — the next action always begins before this one ends */
        if (b1u_rng_unit(&r) < 0.28f) {
            t = t + d * b1u_rng_range(&r, 0.5f, 0.65f);
        } else {
            float ct = t + d * b1u_rng_range(&r, 0.52f, 0.78f);
            if (ct < rs + rd * 0.45f) ct = rs + rd * 0.45f;
            if (ct > t + d * 0.95f) ct = t + d * 0.95f;
            t = ct;
            att = def;
        }
    }
}

/* ------------------------------------------------------------------ easing */
static float ease_out3(float x) { x = b1u_saturate(x); float y = 1.0f - x; return 1.0f - y * y * y; }
static float ease_io3(float x) {
    x = b1u_saturate(x);
    return x < 0.5f ? 4 * x * x * x : 1 - powf(-2 * x + 2, 3) / 2;
}
static float strike_env(float u) {
    if (u <= 0 || u >= 1) return 0;
    const float a = 0.12f, cpk = 0.42f, d = 0.55f;
    if (u < a) return -0.12f * ease_io3(u / a);
    if (u < cpk) return -0.12f + 1.12f * ease_out3((u - a) / (cpk - a));
    if (u < d) return 1.0f;
    return 1.0f - ease_io3((u - d) / (1 - d));
}
static float def_env(float u) {
    if (u <= 0 || u >= 1) return 0;
    return b1u_smoothstep(0, 0.28f, u) * (1.0f - b1u_smoothstep(0.68f, 1.0f, u));
}
static float bump(float u) {
    if (u <= 0 || u >= 1) return 0;
    return sinf(B1U_PI * u);
}
static float prog(const b1u_cevent *e, float t) { return (t - e->t0) / e->dur; }

static float theta_at(const b1u_choreo *c, float t) {
    float th = c->theta0 + 0.05f * t;
    for (int i = 0; i < c->nev; i++) {
        const b1u_cevent *e = &c->ev[i];
        if (e->who != 2 || t < e->t0) continue;
        th += e->side * e->amount * ease_io3(prog(e, t));
    }
    return th;
}

/* ------------------------------------------------------------------ IK + pose */
typedef struct { float x, y, z; } f3;
static f3 f3m(float x, float y, float z) { f3 v = {x, y, z}; return v; }
static f3 add3(f3 a, f3 b) { return f3m(a.x + b.x, a.y + b.y, a.z + b.z); }
static f3 sub3(f3 a, f3 b) { return f3m(a.x - b.x, a.y - b.y, a.z - b.z); }
static f3 scl3(f3 a, float s) { return f3m(a.x * s, a.y * s, a.z * s); }
static float dot3(f3 a, f3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static float len3(f3 a) { return sqrtf(dot3(a, a)); }
static f3 lerp3(f3 a, f3 b, float t) { return add3(a, scl3(sub3(b, a), t)); }
static f3 bez3(f3 a, f3 c, f3 b, float t) { return lerp3(lerp3(a, c, t), lerp3(c, b, t), t); }
static f3 roty(f3 v, float a) {
    float c = cosf(a), s = sinf(a);
    return f3m(v.x * c + v.z * s, v.y, -v.x * s + v.z * c);
}

static void ik2(f3 root, f3 target, float la, float lb, f3 pole, f3 *mid, f3 *end) {
    f3 d = sub3(target, root);
    float dl = len3(d);
    if (dl < 1e-5f) { d = f3m(0, -1, 0); dl = 1e-5f; }
    f3 dir = scl3(d, 1.0f / dl);
    float lo = fabsf(la - lb) + 1e-3f, hi = la + lb - 1e-3f;
    float L = b1u_clampf(dl, lo, hi);
    float ca = (la * la + L * L - lb * lb) / (2 * la * L);
    ca = b1u_clampf(ca, -1, 1);
    float sa = sqrtf(1 - ca * ca);
    f3 pp = sub3(pole, scl3(dir, dot3(pole, dir)));
    float pl = len3(pp);
    if (pl < 1e-5f) pp = f3m(0, 0, 1); else pp = scl3(pp, 1.0f / pl);
    *mid = add3(root, add3(scl3(dir, la * ca), scl3(pp, la * sa)));
    *end = add3(root, scl3(dir, L));
}

typedef struct {
    f3 pel, chest_off, head_off, hand[2], foot[2];
    float twist, lean;
    int hand_set[2];
    float elbow_down[2]; /* per arm, 0: the elbow out (guard, strikes) .. 1: it hangs down (standing, talking) */
} body_acc;

static void apply_action(const b1u_cevent *e, float u, body_acc *B, const f3 guard_hand[2], const f3 guard_foot[2]) {
    float s = strike_env(u), d = def_env(u);
    float side = e->side;
    int lead = 0, rear = 1; /* left (0) leads */
    switch (e->type) {
    case B1U_ACT_JAB:
        B->hand[lead] = add3(B->hand[lead], scl3(sub3(f3m(-0.04f, 1.47f, 0.78f), guard_hand[lead]), s));
        B->twist += 0.12f * s;
        B->pel.z += 0.05f * s;
        break;
    case B1U_ACT_CROSS:
        B->hand[rear] = add3(B->hand[rear], scl3(sub3(f3m(-0.03f, 1.47f, 0.8f), guard_hand[rear]), s));
        B->twist -= 0.75f * s;
        B->lean += 0.09f * s;
        B->pel.z += 0.06f * s;
        break;
    case B1U_ACT_HOOK: {
        int h = side > 0 ? lead : rear;
        f3 tip = h == lead ? f3m(0.12f, 1.44f, 0.5f) : f3m(-0.12f, 1.44f, 0.5f);
        f3 ctl = h == lead ? f3m(-0.55f, 1.46f, 0.42f) : f3m(0.55f, 1.46f, 0.42f);
        f3 p = bez3(guard_hand[h], ctl, tip, b1u_saturate(s));
        B->hand[h] = add3(B->hand[h], sub3(p, guard_hand[h]));
        B->twist += (h == lead ? 0.55f : -0.65f) * s;
        break;
    }
    case B1U_ACT_UPPER: {
        f3 p = bez3(guard_hand[rear], f3m(0.12f, 0.98f, 0.32f), f3m(0.0f, 1.62f, 0.52f), b1u_saturate(s));
        B->hand[rear] = add3(B->hand[rear], sub3(p, guard_hand[rear]));
        B->pel.y += -0.07f * bump(b1u_saturate(u * 2.0f)) + 0.03f * s;
        B->twist -= 0.4f * s;
        break;
    }
    case B1U_ACT_ELBOW:
        B->hand[lead] = add3(B->hand[lead], scl3(sub3(f3m(0.05f, 1.52f, 0.3f), guard_hand[lead]), s));
        B->twist += 0.7f * s;
        B->pel.z += 0.08f * s;
        break;
    case B1U_ACT_FRONTKICK: {
        f3 p = bez3(guard_foot[rear], f3m(0.08f, 0.72f, 0.18f), f3m(0.04f, 0.98f, 0.92f), b1u_saturate(s));
        B->foot[rear] = add3(B->foot[rear], sub3(p, guard_foot[rear]));
        B->lean -= 0.14f * s;
        B->pel.z -= 0.04f * s;
        break;
    }
    case B1U_ACT_ROUNDKICK: {
        f3 p = bez3(guard_foot[rear], f3m(0.75f, 0.85f, 0.05f), f3m(-0.15f, 1.28f, 0.82f), b1u_saturate(s));
        B->foot[rear] = add3(B->foot[rear], sub3(p, guard_foot[rear]));
        B->twist -= 1.05f * s;
        B->chest_off.x -= 0.14f * s;
        B->lean -= 0.08f * s;
        B->hand[rear] = add3(B->hand[rear], scl3(f3m(0.18f, -0.35f, -0.1f), s));
        break;
    }
    case B1U_ACT_LOWKICK: {
        f3 p = bez3(guard_foot[rear], f3m(0.55f, 0.32f, 0.08f), f3m(-0.15f, 0.45f, 0.78f), b1u_saturate(s));
        B->foot[rear] = add3(B->foot[rear], sub3(p, guard_foot[rear]));
        B->twist -= 0.75f * s;
        break;
    }
    case B1U_ACT_KNEE: {
        f3 p = f3m(0.05f, 0.38f, 0.12f);
        B->foot[rear] = add3(B->foot[rear], scl3(sub3(p, guard_foot[rear]), s));
        B->pel.z += 0.1f * s;
        B->hand[0] = add3(B->hand[0], scl3(sub3(f3m(-0.1f, 1.3f, 0.5f), guard_hand[0]), s));
        B->hand[1] = add3(B->hand[1], scl3(sub3(f3m(0.1f, 1.3f, 0.5f), guard_hand[1]), s));
        break;
    }
    case B1U_ACT_SWEEP: {
        float lowr = def_env(u);
        B->pel.y -= 0.36f * lowr;
        f3 p = bez3(guard_foot[lead], f3m(-0.8f, 0.03f, 0.25f), f3m(0.25f, 0.03f, 0.95f), b1u_saturate(s));
        B->foot[lead] = add3(B->foot[lead], sub3(p, guard_foot[lead]));
        B->twist += 0.9f * s;
        B->hand[rear] = add3(B->hand[rear], scl3(sub3(f3m(0.35f, 0.25f, -0.05f), guard_hand[rear]), lowr));
        break;
    }
    case B1U_ACT_SLIP:
        B->pel.x += side * 0.1f * d;
        B->chest_off.x += side * 0.17f * d;
        B->chest_off.y -= 0.06f * d;
        B->twist += side * 0.25f * d;
        break;
    case B1U_ACT_DUCK:
        B->pel.y -= 0.27f * d;
        B->lean += 0.24f * d;
        break;
    case B1U_ACT_BLOCK:
        B->hand[0] = add3(B->hand[0], scl3(sub3(f3m(-0.11f, 1.63f, 0.24f), guard_hand[0]), d));
        B->hand[1] = add3(B->hand[1], scl3(sub3(f3m(0.11f, 1.63f, 0.22f), guard_hand[1]), d));
        B->lean -= 0.04f * d;
        break;
    case B1U_ACT_PARRY:
        B->hand[lead] = add3(B->hand[lead], scl3(sub3(f3m(0.22f, 1.46f, 0.42f), guard_hand[lead]), d));
        B->twist += 0.2f * d;
        break;
    case B1U_ACT_CHECK:
        B->foot[lead] = add3(B->foot[lead], scl3(sub3(f3m(-0.1f, 0.46f, 0.32f), guard_foot[lead]), d));
        B->lean -= 0.05f * d;
        break;
    case B1U_ACT_STEPBACK: {
        float bb = bump(u);
        B->foot[0].y += 0.07f * bb;
        B->lean -= 0.06f * bb;
        break;
    }
    case B1U_ACT_HITREACT: {
        float h = def_env(u);
        B->lean -= 0.24f * h;
        B->head_off.z -= 0.08f * h;
        B->twist += side * 0.35f * h;
        B->pel.z -= 0.08f * h;
        break;
    }
    default: break;
    }
}

/* ---- armed fighters: both hands on one weapon ---- */
typedef struct { f3 g, w; } grip; /* the grip's centre and the blade's direction, in the fighter's frame */

static f3 nrm3(f3 a) {
    float l = len3(a);
    return l > 1e-6f ? scl3(a, 1.0f / l) : f3m(0, 1, 0);
}
static grip gripm(float x, float y, float z, float wx, float wy, float wz) {
    grip k = {f3m(x, y, z), nrm3(f3m(wx, wy, wz))};
    return k;
}
static int blade_wpn(int w) { return w > 0 && w != B1U_WPN_DAGGER; }
static int pole_wpn(int w) { return w == B1U_WPN_SPEAR || w == B1U_WPN_STAFF; }

/* the guard: the blade's point toward the opponent's throat (a pole lower and longer) */
static grip guard_grip(int wp) {
    return pole_wpn(wp) ? gripm(0.04f, 1.04f, 0.2f, 0, 0.28f, 0.96f) : gripm(0.03f, 1.08f, 0.3f, 0, 0.62f, 0.78f);
}

/* a hand attack as a cut: the wind-up, the blade at contact, the follow-through */
static int cut_keys(int type, float side, grip k[3]) {
    float sd = side > 0 ? 1.0f : -1.0f;
    switch (type) {
    case B1U_ACT_JAB: /* thrust */
        k[0] = gripm(0.04f, 1.1f, 0.14f, 0, 0.22f, 1);
        k[1] = gripm(0.0f, 1.22f, 0.5f, 0, 0.06f, 1);
        k[2] = k[1];
        return 1;
    case B1U_ACT_CROSS: /* diagonal cut down from the right shoulder */
        k[0] = gripm(0.22f, 1.6f, 0.04f, 0.45f, 0.75f, -0.45f);
        k[1] = gripm(0.04f, 1.32f, 0.44f, -0.3f, 0.2f, 0.93f);
        k[2] = gripm(-0.2f, 0.98f, 0.34f, -0.55f, -0.45f, 0.7f);
        return 1;
    case B1U_ACT_HOOK: /* horizontal cut, from either side */
        k[0] = gripm(0.3f * sd, 1.24f, 0.1f, 0.85f * sd, 0.12f, -0.5f);
        k[1] = gripm(0.02f, 1.2f, 0.46f, 0, 0.05f, 1);
        k[2] = gripm(-0.3f * sd, 1.18f, 0.26f, -0.9f * sd, 0.05f, 0.4f);
        return 1;
    case B1U_ACT_UPPER: /* rising cut */
        k[0] = gripm(-0.18f, 0.9f, 0.26f, -0.45f, -0.55f, 0.7f);
        k[1] = gripm(0.02f, 1.24f, 0.46f, 0.2f, 0.5f, 0.85f);
        k[2] = gripm(0.2f, 1.62f, 0.2f, 0.4f, 0.85f, 0.3f);
        return 1;
    case B1U_ACT_ELBOW: /* overhead cut */
        k[0] = gripm(0.02f, 1.76f, 0.0f, 0, 0.6f, -0.8f);
        k[1] = gripm(0.0f, 1.44f, 0.46f, 0, 0.3f, 0.95f);
        k[2] = gripm(0.0f, 1.0f, 0.42f, 0, -0.35f, 0.94f);
        return 1;
    default: return 0;
    }
}

/* the grip along a cut at progress u: wind up, swing through the contact pose (the swing is
 * fastest there, at the contact time), hold the follow-through, return to the guard */
static grip cut_at(const grip k[3], grip gd, float u) {
    const float a = 0.28f, b = 0.58f, h = 0.7f;
    grip r;
    if (u < a) {
        float x = ease_io3(u / a);
        r.g = lerp3(gd.g, k[0].g, x);
        r.w = lerp3(gd.w, k[0].w, x);
    } else if (u < b) {
        float x = ease_io3((u - a) / (b - a));
        f3 cg = sub3(scl3(k[1].g, 2.0f), scl3(add3(k[0].g, k[2].g), 0.5f));
        f3 cw = sub3(scl3(k[1].w, 2.0f), scl3(add3(k[0].w, k[2].w), 0.5f));
        r.g = bez3(k[0].g, cg, k[2].g, x);
        r.w = bez3(k[0].w, cw, k[2].w, x);
    } else if (u < h) {
        r = k[2];
    } else {
        float x = ease_io3((u - h) / (1 - h));
        r.g = lerp3(k[2].g, gd.g, x);
        r.w = lerp3(k[2].w, gd.w, x);
    }
    return r;
}

/* both hands on the weapon: its grip follows the fighter's cuts and blade defences (the
 * body still moves with every action); the right hand holds near the guard */
static void arm_hands(const b1u_choreo *c, int fig, float t, body_acc *B) {
    const int wp = c->armed[fig];
    const grip gd = guard_grip(wp);
    f3 g = gd.g, w = gd.w;
    g.y += 0.012f * sinf(t * 4.9f + (float)fig);
    for (int i = 0; i < c->nev; i++) {
        const b1u_cevent *e = &c->ev[i];
        if (e->who != fig || t < e->t0) continue;
        float u = prog(e, t);
        if (u >= 1) continue;
        grip k[3], p;
        if (cut_keys(e->type, e->side, k)) {
            p = cut_at(k, gd, u);
        } else if (e->type == B1U_ACT_BLOCK || e->type == B1U_ACT_PARRY) {
            float d = def_env(u);
            /* a block takes the blade across in front of the head; a parry turns it upright aside */
            grip kb = e->type == B1U_ACT_BLOCK ? gripm(0.12f, 1.5f, 0.3f, -0.9f, 0.35f, 0.25f) : gripm(0.12f, 1.22f, 0.34f, 0.3f, 0.92f, 0.25f);
            p.g = lerp3(gd.g, kb.g, d);
            p.w = lerp3(gd.w, kb.w, d);
        } else {
            continue;
        }
        g = add3(g, sub3(p.g, gd.g));
        w = add3(w, sub3(p.w, gd.w));
    }
    w = nrm3(w);
    float hr = pole_wpn(wp) ? 0.2f : 0.05f, hl = pole_wpn(wp) ? 0.26f : 0.08f;
    B->hand[1] = add3(g, scl3(w, hr));
    B->hand[0] = sub3(g, scl3(w, hl));
    B->elbow_down[0] = B->elbow_down[1] = 0.6f;
}

/* body accumulator -> 16 world-space joints (shared by fights and solo motion) */
static void build_joints(const body_acc *Bp, f3 root, f3 Ff, f3 Rv, float out[16][3]) {
    body_acc B = *Bp;
    f3 pel = B.pel;
    float tp = B.twist * 0.55f, tc = B.twist;
    f3 chest = add3(pel, f3m(B.chest_off.x, 0.42f + B.chest_off.y, B.lean * 0.9f));
    f3 neck = add3(chest, f3m(B.chest_off.x * 0.3f, 0.17f, B.lean * 0.35f));
    f3 head = add3(neck, f3m(B.head_off.x, 0.115f + B.head_off.y, B.lean * 0.3f + B.head_off.z));
    f3 lsh = add3(chest, roty(f3m(-0.19f, 0.03f, 0), tc));
    f3 rsh = add3(chest, roty(f3m(0.19f, 0.03f, 0), tc));
    f3 lhip = add3(pel, roty(f3m(-0.1f, -0.05f, 0), tp));
    f3 rhip = add3(pel, roty(f3m(0.1f, -0.05f, 0), tp));
    f3 shift = add3(sub3(pel, f3m(0, 0.92f, 0)), B.chest_off);
    f3 hl = add3(B.hand[0], shift), hr = add3(B.hand[1], shift);
    f3 lel, rel2, lha, rha;
    f3 pl = lerp3(f3m(-0.7f, -1.0f, -0.35f), f3m(-0.22f, -1.0f, -0.3f), B.elbow_down[0]);
    f3 pr = lerp3(f3m(0.7f, -1.0f, -0.35f), f3m(0.22f, -1.0f, -0.3f), B.elbow_down[1]);
    ik2(lsh, hl, 0.29f, 0.27f, pl, &lel, &lha);
    ik2(rsh, hr, 0.29f, 0.27f, pr, &rel2, &rha);
    f3 fl = B.foot[0], fr = B.foot[1];
    fl.y = fmaxf(fl.y, 0.0f) + 0.05f;
    fr.y = fmaxf(fr.y, 0.0f) + 0.05f;
    f3 lkn, rkn, lft, rft;
    ik2(lhip, fl, 0.45f, 0.44f, f3m(-0.15f, 0.25f, 1.0f), &lkn, &lft);
    ik2(rhip, fr, 0.45f, 0.44f, f3m(0.15f, 0.25f, 1.0f), &rkn, &rft);
    f3 loc[16] = {pel, chest, neck, head, lsh, lel, lha, rsh, rel2, rha, lhip, lkn, lft, rhip, rkn, rft};
    for (int j = 0; j < 16; j++) {
        f3 w = add3(root, add3(add3(scl3(Rv, loc[j].x), f3m(0, loc[j].y, 0)), scl3(Ff, loc[j].z)));
        out[j][0] = w.x;
        out[j][1] = w.y;
        out[j][2] = w.z;
    }
}

/* ------------------------------------------------------------------ solo motion */

static void solo_pose_impl(int mode, float t, float bpm, uint64_t seed, const float arena[3], float joints[16][3], float root_out[3],
                           float *heading_out, int placed, float placed_heading, float talk);

void b1u_solo_pose(int mode, float t, float bpm, uint64_t seed, const float arena[3], float joints[16][3], float root_out[3],
                   float *heading_out) {
    solo_pose_impl(mode, t, bpm, seed, arena, joints, root_out, heading_out, 0, 0, 0);
}

/* the same body motion, but the host chooses where the figure stands and which way it faces;
 * walking and running step in place (the host moves the root) */
void b1u_pose_at(int mode, float t, float bpm, uint64_t seed, const float root[3], float heading, float joints[16][3]) {
    solo_pose_impl(mode, t, bpm, seed, root, joints, NULL, NULL, 1, heading, 0);
}

/* ------------------------------------------------------------------ conversation */

static float smooth01(float x) {
    x = b1u_saturate(x);
    return x * x * (3 - 2 * x);
}

/* turns of speech: who speaks over [t0, t0 + dur) of each turn, from the seed. With two
 * figures the speakers alternate with short gaps; a lone speaker alternates talking and
 * pausing (a pause is a turn with who = -1). */
typedef struct {
    b1u_rng r;
    float t0, dur, gap;
    int who, idx, n;
} talk_iter;

static void talk_begin(talk_iter *it, uint64_t seed, int n) {
    b1u_rng_seed(&it->r, seed ^ 0x7A1CB5ULL);
    it->n = n;
    it->who = n >= 2 ? b1u_rng_int(&it->r, 0, 1) : 0;
    it->t0 = -b1u_rng_range(&it->r, 0.0f, 1.2f); /* already mid-sentence at t = 0 */
    it->idx = 0;
    it->dur = b1u_rng_range(&it->r, 1.7f, 3.6f);
    it->gap = b1u_rng_range(&it->r, 0.25f, 0.6f);
}

static void talk_next(talk_iter *it) {
    it->t0 += it->dur + it->gap;
    it->idx++;
    it->who = it->n >= 2 ? 1 - it->who : (it->who < 0 ? 0 : -1);
    it->dur = b1u_rng_range(&it->r, 1.7f, 3.6f);
    it->gap = b1u_rng_range(&it->r, 0.25f, 0.6f);
    if (it->who < 0) it->dur = b1u_rng_range(&it->r, 0.6f, 1.4f);
}

/* the turn that holds time t (its gap included) */
static void talk_seek(talk_iter *it, uint64_t seed, int n, float t) {
    talk_begin(it, seed, n);
    for (int i = 0; i < 4096 && t >= it->t0 + it->dur + it->gap; i++) talk_next(it);
}

int b1u_talk_turns(uint64_t seed, int n, float until, b1u_talk_turn *out, int max) {
    talk_iter it;
    talk_begin(&it, seed, n);
    int k = 0;
    for (int i = 0; i < 4096 && it.t0 < until && k < max; i++, talk_next(&it)) {
        if (it.who < 0 || it.t0 + it.dur <= 0) continue;
        out[k].t0 = it.t0;
        out[k].dur = it.dur;
        out[k].who = it.who;
        out[k].turn = it.idx;
        k++;
    }
    return k;
}

/* a turn's words: Japanese-sounding morae in words of two to four, as many as fit the turn
 * (a mora lasts B1U_TALK_MORA s, a gap between words half that). The voice reads the romaji;
 * the mouth shapes each mora's vowel. */
static const char *const TALK_CONS[] = {"k", "s", "t", "n", "h", "m", "r", "", "", "g", "d", "y", "w", "sh", "ch", "ts", "b"};

static int talk_morae(uint64_t seed, int turn, float dur, char vows[], int maxm, char *romaji, size_t rn) {
    b1u_rng r;
    b1u_rng_seed(&r, seed ^ (0x5A11ULL + (uint64_t)turn * 0x9E3779B97F4A7C15ULL));
    int nm = 0;
    size_t rl = 0;
    float used = 0.05f, limit = dur - 0.12f;
    if (romaji && rn) romaji[0] = 0;
    while (nm < maxm - 1) {
        int wl = b1u_rng_int(&r, 2, 4);
        if (used + wl * B1U_TALK_MORA > limit) break;
        if (nm > 0) {
            vows[nm++] = ' ';
            used += B1U_TALK_MORA * 0.5f;
            if (romaji && rl + 1 < rn) { romaji[rl++] = ' '; romaji[rl] = 0; }
        }
        for (int k = 0; k < wl && nm < maxm - 1; k++) {
            static const char V[] = "aaaiiuueeooo";
            char v = V[b1u_rng_int(&r, 0, 11)];
            const char *c = TALK_CONS[b1u_rng_int(&r, 0, (int)(sizeof TALK_CONS / sizeof TALK_CONS[0]) - 1)];
            /* the syllables Japanese does not have */
            if ((!strcmp(c, "y") && (v == 'i' || v == 'e')) || (!strcmp(c, "w") && v != 'a' && v != 'o')) c = "";
            if ((!strcmp(c, "sh") || !strcmp(c, "ch")) && v == 'e') v = 'a';
            if (!strcmp(c, "ts")) v = 'u';
            int fin_n = k == wl - 1 && k > 0 && b1u_rng_unit(&r) < 0.15;
            vows[nm++] = fin_n ? 'N' : v;
            used += B1U_TALK_MORA;
            if (romaji) {
                const char *syl = fin_n ? "n" : NULL;
                char tmp[8];
                if (!syl) {
                    snprintf(tmp, sizeof tmp, "%s%c", c, v);
                    syl = tmp;
                }
                size_t sl = strlen(syl);
                if (rl + sl < rn) {
                    memcpy(romaji + rl, syl, sl + 1);
                    rl += sl;
                }
            }
        }
    }
    vows[nm] = 0;
    return nm;
}

int b1u_talk_phrase(uint64_t seed, int turn, float dur, char *out, size_t n) {
    char vows[128];
    return talk_morae(seed, turn, dur, vows, (int)sizeof vows, out, n);
}

float b1u_talk_level(uint64_t seed, int who, int n, float t) {
    if (t < 0) t = 0;
    talk_iter it;
    talk_seek(&it, seed, n, t);
    if (it.who != who) return 0.0f;
    const float edge = 0.18f;
    float u = t - it.t0;
    if (u >= it.dur) return 0.0f;
    float a = b1u_saturate(u / edge), b = b1u_saturate((it.dur - u) / edge);
    return a * a * (3 - 2 * a) * b * b * (3 - 2 * b);
}

float b1u_talk_mouth(uint64_t seed, int who, int n, float t) {
    if (t < 0) t = 0;
    talk_iter it;
    talk_seek(&it, seed, n, t);
    if (it.who != who) return 0.0f;
    float lt = t - it.t0 - 0.05f; /* the voice starts 50 ms into its turn */
    if (lt < 0 || t - it.t0 >= it.dur) return 0.0f;
    char vows[128];
    int nm = talk_morae(seed, it.idx, it.dur, vows, (int)sizeof vows, NULL, 0);
    for (int i = 0; i < nm; i++) {
        float len = vows[i] == ' ' ? B1U_TALK_MORA * 0.5f : B1U_TALK_MORA;
        if (lt < len) {
            float open;
            switch (vows[i]) {
            case 'a': open = 1.0f; break;
            case 'o': open = 0.75f; break;
            case 'e': open = 0.6f; break;
            case 'i': open = 0.35f; break;
            case 'u': open = 0.3f; break;
            case 'N': open = 0.08f; break;
            default: open = 0.0f; break;
            }
            /* the lips part after the consonant and close toward the next */
            float u = lt / len;
            float env = sinf(B1U_PI * b1u_saturate((u - 0.12f) / 0.8f));
            return open * fmaxf(env, 0.0f);
        }
        lt -= len;
    }
    return 0.0f;
}

void b1u_pose_talk(float t, uint64_t seed, int who, int n, const float root[3], float heading, float joints[16][3]) {
    solo_pose_impl(B1U_SOLO_TALK, t, 0, seed + (uint64_t)who, root, joints, NULL, NULL, 1, heading,
                   b1u_talk_level(seed, who, n, t));
}

static void solo_pose_impl(int mode, float t, float bpm, uint64_t seed, const float arena[3], float joints[16][3], float root_out[3],
                           float *heading_out, int placed, float placed_heading, float talk) {
    body_acc B;
    memset(&B, 0, sizeof B);
    f3 gh[2] = {f3m(-0.2f, 0.98f, 0.02f), f3m(0.2f, 0.98f, 0.02f)};
    f3 gf[2] = {f3m(-0.11f, 0.0f, 0.0f), f3m(0.11f, 0.0f, 0.0f)};
    B.pel = f3m(0, 0.93f, 0);
    B.hand[0] = gh[0];
    B.hand[1] = gh[1];
    B.foot[0] = gf[0];
    B.foot[1] = gf[1];
    float ph0 = (float)(seed % 1000) * 0.001f;
    float heading = 0.3f;
    f3 root = f3m(arena ? arena[0] : 0, 0, arena ? arena[2] : 0);
    if (mode == B1U_SOLO_WALK || mode == B1U_SOLO_RUN) {
        int run = mode == B1U_SOLO_RUN;
        float T = run ? 0.68f : 1.08f, speed = run ? 3.4f : 1.35f, stride = run ? 1.25f : 0.62f;
        float R = run ? 9.0f : 5.0f; /* circular path keeps the subject near the arena */
        float s = speed * t, a = s / R + ph0 * 6.28f;
        if (!placed) {
            root = add3(root, f3m(cosf(a) * R, 0, sinf(a) * R));
            heading = a + B1U_PI * 0.5f;
        }
        float ph = t / T + ph0;
        for (int leg = 0; leg < 2; leg++) {
            float u = ph + (leg ? 0.5f : 0.0f);
            u -= floorf(u);
            float stance = run ? 0.42f : 0.6f;
            float z, y;
            if (u < stance) { z = stride * (0.5f - u / stance); y = 0; }
            else { float w = (u - stance) / (1 - stance); z = stride * (-0.5f + w); y = (run ? 0.28f : 0.12f) * sinf(B1U_PI * w); }
            B.foot[leg] = f3m(gf[leg].x, y, z);
            /* arms swing opposite to the leg on the same side */
            float sw = sinf(2 * B1U_PI * (u - 0.25f));
            /* walking, the arms hang and swing from the shoulder; running, they bend at the
             * elbow and pump close to the body */
            B.hand[leg] = run ? f3m(gh[leg].x * 0.85f, 1.1f + 0.05f * sw, -0.3f * sw + 0.1f)
                              : f3m(gh[leg].x * 1.2f, 0.88f + 0.03f * fabsf(sw), -0.2f * sw + 0.03f);
            B.elbow_down[leg] = run ? 0.75f : 1.0f;
        }
        B.pel.y += (run ? 0.05f : 0.025f) * cosf(4 * B1U_PI * ph) - (run ? 0.06f : 0.0f);
        B.lean = run ? 0.16f : 0.04f;
        B.twist = (run ? 0.18f : 0.1f) * sinf(2 * B1U_PI * ph);
    } else if (mode == B1U_SOLO_DANCE) {
        float beat = t * (bpm > 0 ? bpm : 120.0f) / 60.0f + ph0;
        float b = beat - floorf(beat);
        int bi = (int)floorf(beat);
        float bounce = sinf(B1U_PI * b);
        B.pel.y += -0.07f * bounce;
        B.pel.x = 0.09f * sinf(B1U_PI * beat);
        B.twist = 0.35f * sinf(B1U_PI * beat * 0.5f);
        float side = (bi & 1) ? 1.0f : -1.0f;
        B.foot[0] = f3m(-0.16f + (side < 0 ? -0.12f * bounce : 0), side < 0 ? 0.12f * bounce : 0, 0.05f);
        B.foot[1] = f3m(0.16f + (side > 0 ? 0.12f * bounce : 0), side > 0 ? 0.12f * bounce : 0, -0.05f);
        int move = (bi / 4) % 3;
        float up = 0.5f + 0.5f * sinf(B1U_PI * beat);
        if (move == 0) {
            B.hand[0] = f3m(-0.3f, 1.25f + 0.45f * up, 0.1f);
            B.hand[1] = f3m(0.3f, 1.7f - 0.45f * up, 0.1f);
        } else if (move == 1) {
            B.hand[0] = f3m(-0.45f, 1.35f, 0.15f * sinf(2 * B1U_PI * b));
            B.hand[1] = f3m(0.45f, 1.35f, -0.15f * sinf(2 * B1U_PI * b));
        } else {
            B.hand[0] = f3m(-0.1f + 0.12f * bounce, 1.5f, 0.3f);
            B.hand[1] = f3m(0.1f - 0.12f * bounce, 1.5f, 0.3f);
        }
        B.head_off.x = 0.03f * sinf(2 * B1U_PI * beat);
        heading = 0.4f * sinf(t * 0.35f);
    } else {
        /* standing: the arms hang loose at the sides, the hands clasp in front, or one hand
         * rests on the hip, by the seed; then breathing, a weight shift and small glances */
        int style = (int)((seed / 7u) % 3u);
        int dom = (int)((seed >> 4) & 1u); /* the hand that gestures */
        f3 rest[2] = {f3m(-0.25f, 0.86f, 0.05f), f3m(0.25f, 0.86f, 0.05f)};
        B.elbow_down[0] = B.elbow_down[1] = 1.0f;
        if (style == 1) {
            /* held together in front of the waist, the elbows bent and loose */
            rest[0] = f3m(-0.05f, 0.99f, 0.22f);
            rest[1] = f3m(0.05f, 0.98f, 0.23f);
        } else if (style == 2) {
            rest[1 - dom] = gh[1 - dom]; /* a hand on the hip: that elbow goes out */
            B.elbow_down[1 - dom] = 0.0f;
        }
        float br = sinf(t * 1.7f + ph0 * 6.0f);
        B.chest_off.y = 0.008f * br;
        B.pel.x = 0.03f * sinf(t * 0.4f + ph0);
        for (int h = 0; h < 2; h++) {
            B.hand[h] = rest[h];
            B.hand[h].y += 0.01f * br;
            B.hand[h].z += 0.01f * sinf(t * 0.9f + h * 2.1f + ph0 * 5.0f);
        }
        B.head_off.x = 0.02f * sinf(t * 0.3f + 1.0f);
        heading = 0.25f + 0.15f * sinf(t * 0.2f);
        if (mode == B1U_SOLO_TALK) {
            /* speaking: the hand comes up in front of the chest and beats with the words; now
             * and then the other joins it, palms open. Listening: small nods. */
            float L = talk;
            float sd = dom ? 1.0f : -1.0f;
            float bt = t * 6.3f + ph0 * 9.0f;
            f3 g = f3m(sd * 0.12f + 0.04f * sinf(t * 2.9f + ph0), 1.13f + 0.03f * sinf(bt) * L, 0.3f + 0.04f * sinf(t * 1.7f));
            B.hand[dom] = add3(scl3(B.hand[dom], 1 - L), scl3(g, L));
            float both = smooth01((sinf(t * 0.8f + ph0 * 4.0f) - 0.35f) / 0.3f) * L;
            f3 g2 = f3m(-sd * 0.17f, 1.07f + 0.02f * sinf(bt + 1.3f), 0.26f);
            B.hand[1 - dom] = add3(scl3(B.hand[1 - dom], 1 - both), scl3(g2, both));
            B.lean += 0.04f * L;
            B.head_off.y += 0.008f * sinf(bt * 0.5f) * L;
            float nod = smooth01((sinf(t * 1.9f + ph0 * 3.0f) - 0.6f) / 0.4f) * (1 - L);
            B.head_off.z += 0.02f * nod;
            B.head_off.y -= 0.012f * nod;
            heading = 0.25f + 0.06f * sinf(t * 0.2f);
        }
    }
    if (placed) heading = placed_heading + (mode == B1U_SOLO_WALK || mode == B1U_SOLO_RUN ? 0.0f : heading - 0.25f);
    f3 Ff = f3m(cosf(heading), 0, sinf(heading));
    f3 Rv = f3m(-Ff.z, 0, Ff.x);
    build_joints(&B, root, Ff, Rv, joints);
    if (root_out) { root_out[0] = root.x; root_out[1] = root.y; root_out[2] = root.z; }
    if (heading_out) *heading_out = heading;
}

void b1u_choreo_pose(const b1u_choreo *c, float t, float joints[2][16][3], float center[3], float *axis_angle,
                     float *pair_dist) {
    float th = theta_at(c, t);
    f3 cen = f3m(c->base[0], c->base[1], c->base[2]);
    /* a blade keeps the pair apart; a bare-handed fighter steps in to strike */
    const float reach = blade_wpn(c->armed[0]) || blade_wpn(c->armed[1]) ? 0.32f : 0.0f;
    float dist = 1.18f + reach;
    for (int i = 0; i < c->nev; i++) {
        const b1u_cevent *e = &c->ev[i];
        if (t < e->t0) continue;
        float u = prog(e, t);
        if (e->who == 3) {
            float th0 = theta_at(c, e->t0);
            f3 dir = f3m(cosf(th0), 0, sinf(th0));
            cen = add3(cen, scl3(dir, e->side * e->amount * ease_io3(u)));
        } else if (e->who < 2 && u < 1) {
            if (e->type < 10) dist -= (e->amount + (blade_wpn(c->armed[e->who]) ? 0.0f : reach)) * bump(u);
            if (e->type == B1U_ACT_STEPBACK || e->type == B1U_ACT_HITREACT) dist += e->amount * bump(u);
        }
    }
    /* keep the pair loosely inside the arena */
    f3 rel = sub3(cen, f3m(c->base[0], c->base[1], c->base[2]));
    float rl = len3(rel);
    if (rl > 3.5f) cen = add3(f3m(c->base[0], c->base[1], c->base[2]), scl3(rel, 3.5f / rl * (1.0f + 0.15f * tanhf(rl - 3.5f))));
    dist = b1u_clampf(dist, 0.78f + reach * 0.5f, 2.2f + reach);
    f3 F = f3m(cosf(th), 0, sinf(th));
    for (int fig = 0; fig < 2; fig++) {
        f3 Ff = fig == 0 ? F : scl3(F, -1.0f);
        f3 Rv = f3m(-Ff.z, 0, Ff.x);
        f3 root = add3(cen, scl3(F, fig == 0 ? -dist * 0.5f : dist * 0.5f));
        f3 gh[2] = {f3m(-0.12f, 1.42f, 0.30f), f3m(0.10f, 1.46f, 0.17f)};
        f3 gf[2] = {f3m(-0.13f, 0.0f, 0.24f), f3m(0.16f, 0.0f, -0.22f)};
        body_acc B;
        memset(&B, 0, sizeof B);
        B.pel = f3m(0, 0.92f + 0.014f * sinf(t * 7.3f + fig * 1.7f), 0);
        B.hand[0] = gh[0];
        B.hand[1] = gh[1];
        B.foot[0] = gf[0];
        B.foot[1] = gf[1];
        B.twist = 0.32f;
        B.lean = 0.05f;
        for (int i = 0; i < c->nev; i++) {
            const b1u_cevent *e = &c->ev[i];
            if (e->who != fig || t < e->t0) continue;
            float u = prog(e, t);
            if (u >= 1) continue;
            apply_action(e, u, &B, gh, gf);
        }
        /* guard breathing on the hands */
        B.hand[0].y += 0.01f * sinf(t * 5.1f + fig);
        B.hand[1].y += 0.01f * sinf(t * 4.7f + fig + 1);
        if (blade_wpn(c->armed[fig])) arm_hands(c, fig, t, &B);
        build_joints(&B, root, Ff, Rv, joints[fig]);
    }
    if (center) {
        center[0] = cen.x;
        center[1] = cen.y;
        center[2] = cen.z;
    }
    if (axis_angle) *axis_angle = th;
    if (pair_dist) *pair_dist = dist;
}
