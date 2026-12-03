/* SYNTH options as text, spelled as the CLI spells them ("--k 2 --grade 0 --fill-holes").
 *
 * The CLI and every binding (include/b1u/ffi.h) parse options here, so one option string
 * means the same synthesiser everywhere: the same names, the same ranges, the same rounding
 * (every value is read as a float, as strtof gives it, and integer options truncate it). */
#include "b1u/synth.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { O_INT, O_FLOAT, O_SWITCH, O_PLATE };

static const struct {
    const char *flag;
    int kind;
    size_t off;
    float lo, hi;
} OPTS[] = {
    {"--k", O_INT, offsetof(b1u_synth_opts, k), 1, 16},
    {"--iters", O_INT, offsetof(b1u_synth_opts, rounds), 1, 64},
    {"--synth-mix", O_FLOAT, offsetof(b1u_synth_opts, guide_mix), 0, 1},
    {"--coherence", O_FLOAT, offsetof(b1u_synth_opts, coherence), 0, 0.9f},
    {"--structure", O_FLOAT, offsetof(b1u_synth_opts, structure), 0.001f, 100},
    {"--blur", O_INT, offsetof(b1u_synth_opts, blur), 0, 256},
    {"--place", O_FLOAT, offsetof(b1u_synth_opts, place), 0, 100},
    {"--sharp", O_FLOAT, offsetof(b1u_synth_opts, sharp), 0.001f, 1e9f},
    {"--subject", O_FLOAT, offsetof(b1u_synth_opts, subject), 0, 100},
    {"--chroma", O_FLOAT, offsetof(b1u_synth_opts, chroma), 0.001f, 10},
    {"--grade", O_FLOAT, offsetof(b1u_synth_opts, grade), 0, 1},
    {"--energy", O_FLOAT, offsetof(b1u_synth_opts, energy), 0, 100},
    {"--anchor", O_FLOAT, offsetof(b1u_synth_opts, anchor), 0, 1e6f},
    {"--fill-holes", O_SWITCH, offsetof(b1u_synth_opts, fill_holes), 0, 0},
    {"--plate", O_PLATE, offsetof(b1u_synth_opts, plate), 0, 1},
    /* the synthesiser's own worker threads; the CLI takes --threads as a common option */
    {"--threads", O_INT, offsetof(b1u_synth_opts, threads), 0, 4096},
};

static int find(const char *flag) {
    if (!flag) return -1;
    for (int i = 0; i < (int)(sizeof OPTS / sizeof OPTS[0]); i++)
        if (!strcmp(flag, OPTS[i].flag)) return i;
    return -1;
}

int b1u_synth_opt_arity(const char *flag) {
    int i = find(flag);
    return i < 0 ? -1 : OPTS[i].kind != O_SWITCH;
}

int b1u_synth_opt_set(b1u_synth_opts *o, const char *flag, const char *value, char *err, size_t errn) {
    int i = find(flag);
    if (i < 0) {
        snprintf(err, errn, "unknown synth option %s", flag ? flag : "(null)");
        return -1;
    }
    char *field = (char *)o + OPTS[i].off;
    if (OPTS[i].kind == O_SWITCH) {
        *(int *)field = 1;
        return 0;
    }
    if (!value) {
        snprintf(err, errn, "missing value for %s", flag);
        return -1;
    }
    if (OPTS[i].kind == O_PLATE && !strcmp(value, "auto")) {
        *(float *)field = -1.0f;
        return 0;
    }
    char *end;
    float x = strtof(value, &end);
    if (end == value || *end || !(x >= OPTS[i].lo && x <= OPTS[i].hi)) {
        snprintf(err, errn, "%s expects a number in [%g, %g], got '%s'", flag, (double)OPTS[i].lo, (double)OPTS[i].hi,
                 value);
        return -1;
    }
    if (OPTS[i].kind == O_INT) *(int *)field = (int)x;
    else *(float *)field = x;
    return 0;
}

int b1u_synth_opts_parse(b1u_synth_opts *o, const char *text, char *err, size_t errn) {
    if (!text) return 0;
    size_t n = strlen(text);
    char *buf = malloc(n + 1);
    if (!buf) {
        snprintf(err, errn, "out of memory");
        return -1;
    }
    memcpy(buf, text, n + 1);
    int rc = 0;
    const char *ws = " \t\r\n";
    for (char *save = NULL, *tok = strtok_r(buf, ws, &save); tok && !rc; tok = strtok_r(NULL, ws, &save)) {
        int ar = b1u_synth_opt_arity(tok);
        if (ar < 0) {
            snprintf(err, errn, "unknown synth option '%s'", tok);
            rc = -1;
        } else {
            rc = b1u_synth_opt_set(o, tok, ar ? strtok_r(NULL, ws, &save) : NULL, err, errn);
        }
    }
    free(buf);
    return rc;
}
