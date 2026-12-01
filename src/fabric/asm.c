/*
 * B1U assembly (.b1a)
 *
 *   ; comment            // comment
 *   .seed 1234           program seed (drives noise tables + hash ops)
 *   .planes 12           memory-stack planes required
 *   .meta key "value"    provenance metadata (not part of the executable digest)
 *   .pool 1.0 0.5 ...    pre-populate the constant pool (keeps disassembly round-trips exact)
 *   .def name operand    textual alias, use as $name
 *   label:
 *       add r1, r0, #0.5      ; r = register, # = constant, @name = uniform
 *       ldn r2, 4, -1, 0      ; plane / integer immediates are bare numbers
 *       jnone r3, done        ; labels by name
 *       loop k0, top
 */
#include "b1u/fabric.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char name[64];
    int pc;
} label_t;

typedef struct {
    char name[64];
    char value[64];
} def_t;

typedef struct {
    label_t *labels;
    int nlabels, cap;
    def_t defs[256];
    int ndefs;
} asm_state;

static char *trim(char *s) {
    while (*s && isspace((unsigned char)*s)) s++;
    char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1])) *--e = 0;
    return s;
}

static void strip_comment(char *s) {
    int inq = 0;
    for (char *p = s; *p; p++) {
        if (*p == '"' && (p == s || p[-1] != '\\')) inq = !inq;
        if (inq) continue;
        if (*p == ';' || (p[0] == '/' && p[1] == '/')) {
            *p = 0;
            return;
        }
    }
}

static int find_label(asm_state *st, const char *name) {
    for (int i = 0; i < st->nlabels; i++)
        if (strcmp(st->labels[i].name, name) == 0) return st->labels[i].pc;
    return -1;
}

static const char *resolve_def(asm_state *st, const char *tok) {
    if (tok[0] != '$') return tok;
    for (int i = 0; i < st->ndefs; i++)
        if (strcmp(st->defs[i].name, tok + 1) == 0) return st->defs[i].value;
    return NULL;
}

static int parse_int(const char *s, long *out) {
    char *end;
    long v = strtol(s, &end, 0);
    if (end == s || *end) return -1;
    *out = v;
    return 0;
}

static int parse_float(const char *s, float *out) {
    char *end;
    float v = strtof(s, &end);
    if (end == s || *end) return -1;
    *out = v;
    return 0;
}

static int parse_operand(asm_state *st, b1u_program *p, int kind, const char *raw, int *out, char *err, size_t errn,
                         int line) {
    const char *tok = resolve_def(st, raw);
    if (!tok) {
        snprintf(err, errn, "line %d: unknown alias '%s'", line, raw);
        return -1;
    }
    long iv;
    float fv;
    switch (kind) {
    case K_DREG:
        if (tok[0] == 'r' && parse_int(tok + 1, &iv) == 0 && iv >= 0 && iv < B1U_NREG) {
            *out = (int)iv;
            return 0;
        }
        snprintf(err, errn, "line %d: expected register r0..r63, got '%s'", line, tok);
        return -1;
    case K_KREG:
        if (tok[0] == 'k' && parse_int(tok + 1, &iv) == 0 && iv >= 0 && iv < B1U_NK) {
            *out = (int)iv;
            return 0;
        }
        snprintf(err, errn, "line %d: expected k0..k15, got '%s'", line, tok);
        return -1;
    case K_SLOT:
        if (tok[0] == 'r' && parse_int(tok + 1, &iv) == 0 && iv >= 0 && iv < B1U_NREG) {
            *out = (int)iv;
            return 0;
        }
        if (tok[0] == '@') {
            int u = b1u_uniform_lookup(tok + 1);
            if (u < 0) {
                snprintf(err, errn, "line %d: unknown uniform '%s'", line, tok);
                return -1;
            }
            *out = B1U_SLOT_UNIFORM + u;
            return 0;
        }
        if (parse_float(tok[0] == '#' ? tok + 1 : tok, &fv) == 0) {
            int s = b1u_program_const(p, fv);
            if (s < 0) {
                snprintf(err, errn, "line %d: constant pool full", line);
                return -1;
            }
            *out = s;
            return 0;
        }
        snprintf(err, errn, "line %d: bad operand '%s' (expected rN, #const or @uniform)", line, tok);
        return -1;
    case K_PLANE:
    case K_INT:
        if (parse_int(tok[0] == '#' ? tok + 1 : tok, &iv) == 0) {
            if (kind == K_PLANE && (iv < 0 || iv >= B1U_MAX_PLANES)) {
                snprintf(err, errn, "line %d: plane %ld out of range", line, iv);
                return -1;
            }
            if (kind == K_INT && (iv < -32768 || iv > 65535)) {
                snprintf(err, errn, "line %d: immediate %ld out of 16-bit range", line, iv);
                return -1;
            }
            *out = (int)(iv & 0xFFFF);
            return 0;
        }
        snprintf(err, errn, "line %d: expected integer, got '%s'", line, tok);
        return -1;
    case K_LABEL: {
        int pc = find_label(st, tok);
        if (pc < 0) {
            if (parse_int(tok, &iv) == 0 && iv >= 0) {
                *out = (int)iv;
                return 0;
            }
            snprintf(err, errn, "line %d: unknown label '%s'", line, tok);
            return -1;
        }
        *out = pc;
        return 0;
    }
    default: *out = 0; return 0;
    }
}

static int split_operands(char *s, char **toks, int maxt) {
    int n = 0;
    char *p = s;
    while (*p && n < maxt) {
        while (*p && (isspace((unsigned char)*p) || *p == ',')) p++;
        if (!*p) break;
        toks[n++] = p;
        while (*p && *p != ',' && !isspace((unsigned char)*p)) p++;
        if (*p) *p++ = 0;
    }
    return n;
}

static int parse_quoted(const char *s, char *out, size_t outn) {
    const char *p = s;
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p != '"') {
        snprintf(out, outn, "%s", p);
        return 0;
    }
    p++;
    size_t o = 0;
    while (*p && *p != '"' && o + 1 < outn) {
        if (*p == '\\' && p[1]) {
            p++;
            out[o++] = *p == 'n' ? '\n' : *p;
        } else {
            out[o++] = *p;
        }
        p++;
    }
    out[o] = 0;
    return *p == '"' ? 0 : -1;
}

/* Is this line an instruction?  Returns pointer past a label definition if any. */
static char *take_label(char *line, char *label, size_t ln) {
    label[0] = 0;
    char *c = line;
    while (*c && (isalnum((unsigned char)*c) || *c == '_' || *c == '.')) c++;
    if (*c == ':' && c > line && line[0] != '.') {
        size_t n = (size_t)(c - line);
        if (n >= ln) n = ln - 1;
        memcpy(label, line, n);
        label[n] = 0;
        return trim(c + 1);
    }
    return line;
}

int b1u_assemble(const char *src, b1u_program *out, char *err, size_t errn) {
    b1u_program_init(out);
    asm_state st;
    memset(&st, 0, sizeof st);
    char *text = b1u_strdup(src);
    int rc = 0;
    /* pass 1: labels */
    {
        char *copy = b1u_strdup(src);
        int pc = 0;
        char *save = NULL;
        for (char *line = strtok_r(copy, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
            strip_comment(line);
            char *l = trim(line);
            char lab[64];
            l = take_label(l, lab, sizeof lab);
            if (lab[0]) {
                if (st.nlabels == st.cap) {
                    st.cap = st.cap ? st.cap * 2 : 32;
                    st.labels = b1u_xrealloc(st.labels, sizeof(label_t) * (size_t)st.cap);
                }
                snprintf(st.labels[st.nlabels].name, 64, "%s", lab);
                st.labels[st.nlabels].pc = pc;
                st.nlabels++;
            }
            if (*l && *l != '.') pc++;
        }
        free(copy);
    }
    /* pass 2: emit */
    int lineno = 0;
    char *save = NULL;
    char *cursor = text;
    while (cursor && rc == 0) {
        char *nl = strchr(cursor, '\n');
        if (nl) *nl = 0;
        char *line = cursor;
        cursor = nl ? nl + 1 : NULL;
        lineno++;
        strip_comment(line);
        char *l = trim(line);
        char lab[64];
        l = take_label(l, lab, sizeof lab);
        if (!*l) continue;
        if (*l == '.') {
            char dir[32];
            int n = 0;
            while (l[n] && !isspace((unsigned char)l[n]) && n < 31) {
                dir[n] = l[n];
                n++;
            }
            dir[n] = 0;
            char *rest = trim(l + n);
            if (strcmp(dir, ".seed") == 0) {
                out->seed = strtoull(rest, NULL, 0);
            } else if (strcmp(dir, ".planes") == 0) {
                long v;
                if (parse_int(rest, &v) || v < 1 || v > B1U_MAX_PLANES) {
                    snprintf(err, errn, "line %d: bad .planes", lineno);
                    rc = -1;
                } else out->nplanes = (int)v;
            } else if (strcmp(dir, ".meta") == 0) {
                char key[128];
                int kn = 0;
                while (rest[kn] && !isspace((unsigned char)rest[kn]) && kn < 127) {
                    key[kn] = rest[kn];
                    kn++;
                }
                key[kn] = 0;
                char *val = b1u_xmalloc(strlen(rest) + 1);
                if (parse_quoted(rest + kn, val, strlen(rest) + 1) != 0) {
                    snprintf(err, errn, "line %d: unterminated string", lineno);
                    rc = -1;
                } else b1u_program_meta(out, key, val);
                free(val);
            } else if (strcmp(dir, ".pool") == 0) {
                char *toks[256];
                int nt = split_operands(rest, toks, 256);
                for (int i = 0; i < nt; i++) {
                    float fv;
                    if (parse_float(toks[i], &fv)) {
                        snprintf(err, errn, "line %d: bad .pool value", lineno);
                        rc = -1;
                        break;
                    }
                    /* append even if duplicate so indices are preserved */
                    if (out->nconst == out->capconst) {
                        out->capconst = out->capconst ? out->capconst * 2 : 64;
                        out->consts = b1u_xrealloc(out->consts, sizeof(float) * (size_t)out->capconst);
                    }
                    out->consts[out->nconst++] = fv;
                }
            } else if (strcmp(dir, ".def") == 0) {
                char *toks[2];
                int nt = split_operands(rest, toks, 2);
                if (nt != 2 || st.ndefs >= 256) {
                    snprintf(err, errn, "line %d: .def needs name and operand", lineno);
                    rc = -1;
                } else {
                    snprintf(st.defs[st.ndefs].name, 64, "%s", toks[0]);
                    snprintf(st.defs[st.ndefs].value, 64, "%s", toks[1]);
                    st.ndefs++;
                }
            } else {
                snprintf(err, errn, "line %d: unknown directive %s", lineno, dir);
                rc = -1;
            }
            continue;
        }
        char mn[32];
        int n = 0;
        while (l[n] && !isspace((unsigned char)l[n]) && n < 31) {
            mn[n] = (char)tolower((unsigned char)l[n]);
            n++;
        }
        mn[n] = 0;
        int op = b1u_op_lookup(mn);
        if (op < 0) {
            snprintf(err, errn, "line %d: unknown instruction '%s'", lineno, mn);
            rc = -1;
            break;
        }
        char *toks[8];
        int nt = split_operands(l + n, toks, 8);
        const b1u_opinfo *oi = &b1u_ops[op];
        uint8_t kinds[4] = {oi->kd, oi->ka, oi->kb, oi->kc};
        int want = 0;
        for (int i = 0; i < 4; i++)
            if (kinds[i] != K_NONE) want++;
        if (nt != want) {
            snprintf(err, errn, "line %d: '%s' takes %d operand(s), got %d", lineno, mn, want, nt);
            rc = -1;
            break;
        }
        int vals[4] = {0, 0, 0, 0};
        int t = 0;
        for (int i = 0; i < 4 && rc == 0; i++) {
            if (kinds[i] == K_NONE) continue;
            rc = parse_operand(&st, out, kinds[i], toks[t++], &vals[i], err, errn, lineno);
        }
        if (rc == 0) b1u_program_emit(out, op, vals[0], vals[1], vals[2], vals[3]);
    }
    (void)save;
    free(text);
    free(st.labels);
    if (rc != 0) b1u_program_free(out);
    return rc;
}

static void fmt_slot(const b1u_program *p, int s, char *o, size_t on) {
    if (s < B1U_SLOT_UNIFORM) snprintf(o, on, "r%d", s);
    else if (s < B1U_SLOT_CONST) {
        int u = s - B1U_SLOT_UNIFORM;
        const char *nm = b1u_uniform_name(u);
        if (nm) snprintf(o, on, "@%s", nm);
        else snprintf(o, on, "@p%d", u - B1U_U_P0);
    } else {
        int ci = s - B1U_SLOT_CONST;
        if (ci < p->nconst) snprintf(o, on, "#%.9g", (double)p->consts[ci]);
        else snprintf(o, on, "#<bad%d>", ci);
    }
}

static void put_escaped(b1u_buf *out, const char *s) {
    b1u_buf_u8(out, '"');
    for (; *s; s++) {
        if (*s == '"' || *s == '\\') {
            b1u_buf_u8(out, '\\');
            b1u_buf_u8(out, (uint8_t)*s);
        } else if (*s == '\n') {
            b1u_buf_str(out, "\\n");
        } else b1u_buf_u8(out, (uint8_t)*s);
    }
    b1u_buf_u8(out, '"');
}

void b1u_disassemble(const b1u_program *p, b1u_buf *out) {
    uint8_t dg[32];
    char hex[65];
    b1u_program_digest(p, dg);
    b1u_hex(dg, 32, hex);
    b1u_buf_printf(out, "; B1U atom program  (%d instructions, %d constants)\n", p->ncode, p->nconst);
    b1u_buf_printf(out, "; sha256 %s\n", hex);
    b1u_buf_printf(out, ".seed %llu\n.planes %d\n", (unsigned long long)p->seed, p->nplanes);
    for (int i = 0; i < p->nmeta; i++) {
        b1u_buf_printf(out, ".meta %s ", p->meta_k[i]);
        put_escaped(out, p->meta_v[i]);
        b1u_buf_u8(out, '\n');
    }
    for (int i = 0; i < p->nconst; i += 8) {
        b1u_buf_str(out, ".pool");
        for (int j = i; j < i + 8 && j < p->nconst; j++) b1u_buf_printf(out, " %.9g", (double)p->consts[j]);
        b1u_buf_u8(out, '\n');
    }
    uint8_t *is_target = b1u_xcalloc((size_t)p->ncode + 1, 1);
    for (int i = 0; i < p->ncode; i++) {
        const b1u_opinfo *oi = &b1u_ops[p->code[i].op < B1U_OP_COUNT ? p->code[i].op : 0];
        if (oi->ka == K_LABEL && p->code[i].a < p->ncode) is_target[p->code[i].a] = 1;
        if (oi->kb == K_LABEL && p->code[i].b < p->ncode) is_target[p->code[i].b] = 1;
    }
    for (int i = 0; i < p->ncode; i++) {
        const b1u_ins *in = &p->code[i];
        if (is_target[i]) b1u_buf_printf(out, "L%d:\n", i);
        if (in->op >= B1U_OP_COUNT) {
            b1u_buf_printf(out, "    ; invalid opcode %u\n", in->op);
            continue;
        }
        const b1u_opinfo *oi = &b1u_ops[in->op];
        uint8_t kinds[4] = {oi->kd, oi->ka, oi->kb, oi->kc};
        int vals[4] = {in->dst, in->a, in->b, in->c};
        b1u_buf_printf(out, "    %-7s", oi->name);
        int first = 1;
        for (int f = 0; f < 4; f++) {
            if (kinds[f] == K_NONE) continue;
            char o[48];
            switch (kinds[f]) {
            case K_DREG: snprintf(o, sizeof o, "r%d", vals[f]); break;
            case K_KREG: snprintf(o, sizeof o, "k%d", vals[f]); break;
            case K_SLOT: fmt_slot(p, vals[f], o, sizeof o); break;
            case K_PLANE: snprintf(o, sizeof o, "%d", vals[f]); break;
            case K_INT: snprintf(o, sizeof o, "%d", (int)(int16_t)vals[f]); break;
            case K_LABEL: snprintf(o, sizeof o, "L%d", vals[f]); break;
            default: o[0] = 0;
            }
            b1u_buf_printf(out, "%s%s", first ? " " : ", ", o);
            first = 0;
        }
        b1u_buf_u8(out, '\n');
    }
    free(is_target);
}
