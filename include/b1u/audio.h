/*
 * B1U audio: deterministic synthesis (no samples, no models).
 *   - music: seeded arrangement (drums, bass, chords, lead) from tempo/mode/energy
 *   - SFX: impact, scrape, whoosh, crack synthesised from the choreography contact list
 *   - voice: Japanese CV-syllable formant synthesiser (romaji input)
 * The same music clock drives the visual uniforms (beat, bar, kick, snare, hat, energy).
 */
#ifndef B1U_AUDIO_H
#define B1U_AUDIO_H

#include "b1u/scene.h"
#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int16_t *pcm;   /* interleaved */
    size_t frames;
    int rate, channels;
} b1u_audio;

typedef struct {
    float bpm, beat, bar, kick, snare, hat, energy;
    int section, step;
} b1u_music_state;

int  b1u_audio_render(const b1u_scene *s, float duration, int rate, b1u_audio *out);
void b1u_audio_free(b1u_audio *a);
void b1u_music_state_at(const b1u_scene *s, float t, b1u_music_state *ms);

/* mono float voice, appended to *out (caller frees). Returns sample count. */
size_t b1u_voice_render(const char *romaji, float base_hz, int rate, uint64_t seed, float **out);

#ifdef __cplusplus
}
#endif

#endif
