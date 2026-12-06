/*
 * B1U procedural combat choreography.
 *
 * A deterministic exchange planner produces overlapping attack / defence / counter
 * events for two fighters (the counter always starts before the previous action has
 * finished, and the first frame is already inside an exchange). Poses are evaluated in
 * closed form at any time t, so random access (live scrubbing, games) is exact.
 */
#ifndef B1U_CHOREO_H
#define B1U_CHOREO_H

#include "b1u/core.h"
#ifdef __cplusplus
extern "C" {
#endif

enum {
    B1U_ACT_JAB = 0, B1U_ACT_CROSS, B1U_ACT_HOOK, B1U_ACT_UPPER, B1U_ACT_FRONTKICK, B1U_ACT_ROUNDKICK,
    B1U_ACT_LOWKICK, B1U_ACT_KNEE, B1U_ACT_SWEEP, B1U_ACT_ELBOW,
    /* defences */
    B1U_ACT_SLIP, B1U_ACT_DUCK, B1U_ACT_BLOCK, B1U_ACT_PARRY, B1U_ACT_CHECK, B1U_ACT_STEPBACK,
    /* movement / consequence */
    B1U_ACT_STEPIN, B1U_ACT_CIRCLE, B1U_ACT_HITREACT,
    B1U_ACT_COUNT
};

enum { B1U_CONTACT_BLOCKED = 0, B1U_CONTACT_HIT, B1U_CONTACT_MISS, B1U_CONTACT_PARRY };

typedef struct {
    float t0, dur;
    int type, who;
    float side;     /* +1 / -1 variants */
    float amount;   /* displacement / intensity */
} b1u_cevent;

typedef struct {
    float t;        /* time of contact (peak extension) */
    int kind;       /* B1U_CONTACT_* */
    int attacker;
    int action;
} b1u_contact;

#define B1U_CHOREO_MAXEV 768
#define B1U_CHOREO_MAXC 256

typedef struct {
    b1u_cevent ev[B1U_CHOREO_MAXEV];
    int nev;
    b1u_contact contact[B1U_CHOREO_MAXC];
    int ncontact;
    float theta0;
    float base[3];
    float duration;
    /* what each fighter holds (B1U_WPN_*, 0 bare-handed); the caller sets it after planning.
     * A blade or a pole is held two-handed: the hand attacks become cuts and thrusts, blocks
     * and parries meet with the blade, and the pair stands farther apart (a bare-handed
     * fighter steps in to strike). The plan itself, and so every contact's time, is the same. */
    int armed[2];
} b1u_choreo;

void b1u_choreo_plan(b1u_choreo *c, uint64_t seed, float duration, float energy, const float arena[3]);
/* joints[fig][joint][xyz] in world space; center/axis of the pair for camera use */
void b1u_choreo_pose(const b1u_choreo *c, float t, float joints[2][16][3], float center[3], float *axis_angle,
                     float *pair_dist);
const char *b1u_action_name(int a);

/* single-figure motion: walk / run follow a circular path, dance locks to the beat */
enum { B1U_SOLO_IDLE = 1, B1U_SOLO_WALK, B1U_SOLO_RUN, B1U_SOLO_DANCE, B1U_SOLO_TALK };
/* a conversation: how much figure `who` of `n` is speaking at time t (0 listening, 1 speaking,
 * with soft edges). Speakers take turns; a lone speaker talks with pauses. The pose, the
 * mouth and the voice all follow this one schedule. */
float b1u_talk_level(uint64_t seed, int who, int n, float t);
/* the mouth of a speaking figure: 0 closed .. 1 wide open, shaped by the vowel of the mora
 * the voice is saying at time t */
float b1u_talk_mouth(uint64_t seed, int who, int n, float t);
/* a mora's length in seconds: the voice reads one in this time (a word gap in half of it) */
#define B1U_TALK_MORA 0.155f
/* the turns of speech up to time `until`: when each starts, how long it lasts, who speaks */
typedef struct {
    float t0, dur;
    int who, turn;
} b1u_talk_turn;
int b1u_talk_turns(uint64_t seed, int n, float until, b1u_talk_turn *out, int max);
/* the words of turn `turn` (dur seconds long), as romaji for b1u_voice_render */
int b1u_talk_phrase(uint64_t seed, int turn, float dur, char *out, size_t n);
/* a figure in a conversation, placed by the host: rests while listening, gestures while it
 * speaks */
void b1u_pose_talk(float t, uint64_t seed, int who, int n, const float root[3], float heading, float joints[16][3]);
/* body motion for a figure the host places: root on the ground, heading in radians (facing
 * (cos h, 0, sin h)); walk / run step in place */
void b1u_pose_at(int mode, float t, float bpm, uint64_t seed, const float root[3], float heading, float joints[16][3]);
void b1u_solo_pose(int mode, float t, float bpm, uint64_t seed, const float arena[3], float joints[16][3], float root[3],
                   float *heading);

#ifdef __cplusplus
}
#endif

#endif
