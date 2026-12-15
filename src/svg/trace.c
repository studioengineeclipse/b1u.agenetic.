/*
 * B1U trace: images and video frames into SVG through the Unlimited-SVG sidecar
 * (tools/usvg/vectorize.py), with a content-addressed cache. See include/b1u/svg.h.
 *
 * The model runs in Python (PyTorch); this side finds the script, the interpreter and
 * the model, skips images already traced (cache key: the image's bytes and the options
 * that change the output), runs every remaining image through ONE sidecar process (the
 * 6.7 GB model loads once), reads its JSON lines, checks each SVG with the native
 * reader, and keeps it in the cache. Video frames come from ffmpeg.
 */
#define _GNU_SOURCE
#include "b1u/svg.h"
#include "b1u/codec.h"
#include "b1u/core.h"

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define TRACE_VERSION "usvg-1" /* bump when the sidecar's output for the same input changes */

void b1u_trace_defaults(b1u_trace_opts *o) {
    memset(o, 0, sizeof *o);
    o->device = "auto";
    o->max_tokens = 30000;
}

static int is_file(const char *p) {
    struct stat st;
    return p && !stat(p, &st) && S_ISREG(st.st_mode);
}

static int is_dir(const char *p) {
    struct stat st;
    return p && !stat(p, &st) && S_ISDIR(st.st_mode);
}

int b1u_mkdirs(const char *path) {
    char buf[PATH_MAX];
    size_t n = strlen(path);
    if (!n || n >= sizeof buf) return -1;
    memcpy(buf, path, n + 1);
    for (size_t i = 1; i <= n; i++) {
        if (buf[i] == '/' || buf[i] == 0) {
            char c = buf[i];
            buf[i] = 0;
            if (mkdir(buf, 0755) && errno != EEXIST) return -1;
            buf[i] = c;
        }
    }
    return is_dir(path) ? 0 : -1;
}

static const char *home_dir(void) {
    const char *h = getenv("HOME");
    return h && *h ? h : "/tmp";
}

/* the sidecar script: the option, $B1U_USVG_SCRIPT, next to the binary (../tools/usvg),
 * or under the working directory */
static int find_script(const b1u_trace_opts *o, char *out, size_t n) {
    const char *env = getenv("B1U_USVG_SCRIPT");
    if (o->script && is_file(o->script)) return snprintf(out, n, "%s", o->script), 0;
    if (env && is_file(env)) return snprintf(out, n, "%s", env), 0;
    char exe[PATH_MAX];
    ssize_t k = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (k > 0) {
        exe[k] = 0;
        char *sl = strrchr(exe, '/');
        if (sl) {
            *sl = 0;
            snprintf(out, n, "%s/../tools/usvg/vectorize.py", exe);
            if (is_file(out)) return 0;
            snprintf(out, n, "%s/tools/usvg/vectorize.py", exe);
            if (is_file(out)) return 0;
        }
    }
    snprintf(out, n, "tools/usvg/vectorize.py");
    return is_file(out) ? 0 : -1;
}

static void resolve(const b1u_trace_opts *o, const char **python, char *model, size_t mn, char *cache, size_t cn) {
    const char *py = o->python ? o->python : getenv("B1U_USVG_PYTHON");
    *python = py && *py ? py : "python3";
    const char *m = o->model ? o->model : getenv("B1U_USVG_MODEL");
    if (m && *m) snprintf(model, mn, "%s", m);
    else snprintf(model, mn, "%s/.cache/b1u/models/Unlimited-SVG", home_dir());
    const char *c = o->cache_dir ? o->cache_dir : getenv("B1U_USVG_CACHE");
    if (c && *c) snprintf(cache, cn, "%s", c);
    else snprintf(cache, cn, "%s/.cache/b1u/usvg", home_dir());
}

/* run argv; the child's stdout into *out (malloc'd, NUL-terminated) when out is given */
static int run(char *const argv[], char **out) {
    int fd[2] = {-1, -1};
    if (out && pipe(fd)) return -1;
    fflush(NULL);
    pid_t pid = fork();
    if (pid < 0) {
        if (out) {
            close(fd[0]);
            close(fd[1]);
        }
        return -1;
    }
    if (pid == 0) {
        if (out) {
            dup2(fd[1], 1);
            close(fd[0]);
            close(fd[1]);
        }
        execvp(argv[0], argv);
        fprintf(stderr, "b1u: cannot run %s: %s\n", argv[0], strerror(errno));
        _exit(127);
    }
    size_t len = 0, cap = 0;
    char *buf = NULL;
    if (out) {
        close(fd[1]);
        char tmp[4096];
        ssize_t r;
        while ((r = read(fd[0], tmp, sizeof tmp)) > 0 || (r < 0 && errno == EINTR)) {
            if (r <= 0) continue;
            if (len + (size_t)r + 1 > cap) {
                cap = (len + (size_t)r + 1) * 2;
                char *nb = realloc(buf, cap);
                if (!nb) break;
                buf = nb;
            }
            memcpy(buf + len, tmp, (size_t)r);
            len += (size_t)r;
        }
        close(fd[0]);
        if (!buf) buf = calloc(1, 1);
        else buf[len] = 0;
        *out = buf;
    }
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
    }
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128;
}

static int copy_file(const char *from, const char *to) {
    size_t n;
    uint8_t *d = b1u_read_file(from, &n);
    if (!d) return -1;
    int rc = b1u_write_file(to, d, n);
    free(d);
    return rc;
}

/* the cache key of an image: its bytes and the options that change the output */
static int cache_key(const char *img, const b1u_trace_opts *o, char hex[65]) {
    size_t n;
    uint8_t *d = b1u_read_file(img, &n);
    if (!d) return -1;
    b1u_sha256 c;
    b1u_sha256_init(&c);
    b1u_sha256_update(&c, TRACE_VERSION, strlen(TRACE_VERSION));
    char opt[64];
    snprintf(opt, sizeof opt, "|tok=%d|pad=%d|", o->max_tokens, o->keep_pad);
    b1u_sha256_update(&c, opt, strlen(opt));
    b1u_sha256_update(&c, d, n);
    uint8_t h[32];
    b1u_sha256_final(&c, h);
    free(d);
    for (int i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", h[i]);
    return 0;
}

/* a field of one flat JSON line: a string into buf, or a number/bool as text */
static int json_field(const char *line, const char *key, char *buf, size_t n) {
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\":", key);
    const char *p = strstr(line, pat);
    if (!p) return 0;
    p += strlen(pat);
    while (*p == ' ') p++;
    size_t k = 0;
    if (*p == '"') {
        p++;
        while (*p && *p != '"' && k + 1 < n) {
            if (*p == '\\' && p[1]) p++;
            buf[k++] = *p++;
        }
    } else {
        while (*p && *p != ',' && *p != '}' && k + 1 < n) buf[k++] = *p++;
    }
    buf[k] = 0;
    return 1;
}

int b1u_trace_check(const b1u_trace_opts *o, char *report, size_t rn) {
    const char *py;
    char model[PATH_MAX], cache[PATH_MAX], script[PATH_MAX];
    resolve(o, &py, model, sizeof model, cache, sizeof cache);
    if (find_script(o, script, sizeof script)) {
        snprintf(report, rn, "sidecar script tools/usvg/vectorize.py not found (set B1U_USVG_SCRIPT)");
        return -1;
    }
    char *argv[] = {(char *)py, "-I", script, "--check", "--model", model, NULL};
    char *out = NULL;
    int rc = run(argv, &out);
    snprintf(report, rn, "python %s\nscript %s\nmodel %s\ncache %s\n%s", py, script, model, cache, out ? out : "");
    free(out);
    return rc == 0 ? 0 : -1;
}

int b1u_trace_images(const b1u_trace_opts *o, const char *const *in, const char *const *out, int n, b1u_trace_result *res,
                     char *err, size_t errn) {
    if (err && errn) err[0] = 0;
    if (n <= 0) return 0;
    const char *py;
    char model[PATH_MAX], cache[PATH_MAX], script[PATH_MAX];
    resolve(o, &py, model, sizeof model, cache, sizeof cache);
    int use_cache = !o->no_cache && !b1u_mkdirs(cache);
    char (*keys)[65] = calloc((size_t)n, 65);
    int *todo = calloc((size_t)n, sizeof(int));
    if (!keys || !todo) {
        free(keys);
        free(todo);
        return -1;
    }
    int ntodo = 0;
    for (int i = 0; i < n; i++) {
        memset(&res[i], 0, sizeof res[i]);
        if (!is_file(in[i])) {
            snprintf(res[i].error, sizeof res[i].error, "no such image");
            continue;
        }
        if (cache_key(in[i], o, keys[i])) {
            snprintf(res[i].error, sizeof res[i].error, "cannot read the image");
            continue;
        }
        char cp[PATH_MAX + 80];
        snprintf(cp, sizeof cp, "%s/%s.svg", cache, keys[i]);
        if (use_cache && is_file(cp) && !copy_file(cp, out[i])) {
            res[i].ok = res[i].cached = 1;
            continue;
        }
        todo[ntodo++] = i;
    }
    int rc = 0;
    if (ntodo) {
        if (find_script(o, script, sizeof script)) {
            snprintf(err, errn, "the sidecar tools/usvg/vectorize.py was not found (set B1U_USVG_SCRIPT)");
            free(keys);
            free(todo);
            return -1;
        }
        int argc = 0, cap = 16 + 3 * ntodo;
        char **argv = calloc((size_t)cap, sizeof(char *));
        char tok[32], thr[32];
        snprintf(tok, sizeof tok, "%d", o->max_tokens > 0 ? o->max_tokens : 30000);
        snprintf(thr, sizeof thr, "%d", o->threads);
        argv[argc++] = (char *)py;
        argv[argc++] = "-I";
        argv[argc++] = script;
        argv[argc++] = "--model";
        argv[argc++] = model;
        argv[argc++] = "--device";
        argv[argc++] = (char *)(o->device ? o->device : "auto");
        argv[argc++] = "--max-tokens";
        argv[argc++] = tok;
        if (o->threads > 0) {
            argv[argc++] = "--threads";
            argv[argc++] = thr;
        }
        if (o->keep_pad) argv[argc++] = "--keep-pad";
        for (int k = 0; k < ntodo; k++) {
            argv[argc++] = "--job";
            argv[argc++] = (char *)in[todo[k]];
            argv[argc++] = (char *)out[todo[k]];
        }
        argv[argc] = NULL;
        char *txt = NULL;
        int st = run(argv, &txt);
        free(argv);
        /* one JSON line per job, in order; any other line (something the model's code printed)
         * is passed over */
        const char *line = txt ? txt : "";
        for (int k = 0; k < ntodo; k++) {
            b1u_trace_result *r = &res[todo[k]];
            while (line && *line && *line != '{') {
                const char *skip = strchr(line, '\n');
                line = skip ? skip + 1 : NULL;
            }
            const char *nl = line ? strchr(line, '\n') : NULL;
            if (!line || !*line) {
                snprintf(r->error, sizeof r->error, "the sidecar stopped (status %d) before this image", st);
                continue;
            }
            size_t L = nl ? (size_t)(nl - line) : strlen(line);
            char *one = malloc(L + 1);
            memcpy(one, line, L);
            one[L] = 0;
            char v[512];
            if (json_field(one, "ok", v, sizeof v)) r->ok = !strcmp(v, "true");
            if (json_field(one, "tokens", v, sizeof v)) r->tokens = atoi(v);
            if (json_field(one, "seconds", v, sizeof v)) r->seconds = (float)atof(v);
            if (json_field(one, "prefill_seconds", v, sizeof v)) r->prefill_seconds = (float)atof(v);
            if (json_field(one, "tokens_per_second", v, sizeof v)) r->tokens_per_second = (float)atof(v);
            if (json_field(one, "complete", v, sizeof v)) r->complete = !strcmp(v, "true");
            if (json_field(one, "repaired", v, sizeof v)) r->repaired = !strcmp(v, "true");
            if (json_field(one, "error", v, sizeof v) && strcmp(v, "null")) snprintf(r->error, sizeof r->error, "%s", v);
            free(one);
            line = nl ? nl + 1 : NULL;
            if (r->ok && use_cache && r->complete) { /* only complete traces are cached */
                char cp[PATH_MAX + 80];
                snprintf(cp, sizeof cp, "%s/%s.svg", cache, keys[todo[k]]);
                copy_file(out[todo[k]], cp);
            }
        }
        free(txt);
        if (st == 127) snprintf(err, errn, "cannot run %s", py);
    }
    /* every result is read back with the native reader */
    for (int i = 0; i < n; i++) {
        if (!res[i].ok) {
            rc = -1;
            continue;
        }
        char e2[160];
        b1u_svg *s = b1u_svg_load(out[i], e2, sizeof e2);
        if (!s) {
            res[i].ok = 0;
            snprintf(res[i].error, sizeof res[i].error, "the SVG does not read: %s", e2);
            rc = -1;
            continue;
        }
        b1u_svg_stats(s, &res[i].info);
        b1u_svg_free(s);
    }
    free(keys);
    free(todo);
    return rc;
}

static int is_video_name(const char *p) {
    const char *d = strrchr(p, '.');
    if (!d) return 0;
    static const char *ext[] = {".mp4", ".mov", ".mkv", ".webm", ".avi", ".m4v", ".gif", ".mpg", ".mpeg"};
    for (size_t i = 0; i < sizeof ext / sizeof ext[0]; i++)
        if (!strcasecmp(d, ext[i])) return 1;
    return 0;
}

int b1u_trace_is_video(const char *path) { return is_video_name(path); }

/* an image file as RGBA8: PNG read natively; JPEG, WebP, BMP and the rest converted by ffmpeg
 * to a temporary PNG first */
int b1u_image_load(const char *path, uint8_t **rgba, int *w, int *h, char *err, size_t errn) {
    *rgba = NULL;
    const char *d = strrchr(path, '.');
    char tmp[PATH_MAX];
    const char *src = path;
    tmp[0] = 0;
    if (!d || strcasecmp(d, ".png")) {
        const char *td = getenv("TMPDIR");
        snprintf(tmp, sizeof tmp, "%s/b1u-img-XXXXXX.png", td && *td ? td : "/tmp");
        int fd = mkstemps(tmp, 4);
        if (fd < 0) {
            snprintf(err, errn, "cannot make a temporary file for %s", path);
            return -1;
        }
        close(fd);
        char *argv[] = {"ffmpeg", "-nostdin", "-v", "error", "-y", "-i", (char *)path, "-frames:v", "1", tmp, NULL};
        int st = run(argv, NULL);
        if (st) {
            unlink(tmp);
            snprintf(err, errn, st == 127 ? "ffmpeg is not installed (it reads %s)" : "ffmpeg could not read %s", path);
            return -1;
        }
        src = tmp;
    }
    size_t n = 0;
    uint8_t *data = b1u_read_file(src, &n);
    int rc = data ? b1u_png_decode(data, n, rgba, w, h) : -1;
    free(data);
    if (tmp[0]) unlink(tmp);
    if (rc) {
        snprintf(err, errn, data ? "%s is not a PNG this reader can decode" : "cannot read %s", path);
        return -1;
    }
    return 0;
}

/* the native tracer on one image file, written to an SVG file */
int b1u_ntrace_file(const char *in, const char *out, const b1u_ntrace_opts *o, b1u_ntrace_stats *st, char *err, size_t errn) {
    uint8_t *rgba = NULL;
    int w = 0, h = 0;
    if (b1u_image_load(in, &rgba, &w, &h, err, errn)) return -1;
    size_t len = 0;
    char *svg = b1u_ntrace(rgba, w, h, o, &len, st);
    free(rgba);
    if (!svg) {
        snprintf(err, errn, "cannot trace %s (%dx%d)", in, w, h);
        return -1;
    }
    int rc = b1u_write_file(out, svg, len);
    free(svg);
    if (rc) {
        snprintf(err, errn, "cannot write %s", out);
        return -1;
    }
    return 0;
}

int b1u_video_extract(const char *video, const char *dir, float every, int max_frames, char *err, size_t errn) {
    if (b1u_mkdirs(dir)) {
        snprintf(err, errn, "cannot create %s", dir);
        return -1;
    }
    char vf[64], pat[PATH_MAX + 32], mx[32];
    snprintf(vf, sizeof vf, "fps=%.6g", every > 0 ? 1.0 / every : 1.0);
    snprintf(pat, sizeof pat, "%s/src_%%05d.png", dir);
    snprintf(mx, sizeof mx, "%d", max_frames > 0 ? max_frames : 100000);
    char *argv[] = {"ffmpeg", "-nostdin", "-v", "error", "-y", "-i", (char *)video, "-vf", vf, "-frames:v", mx, "-start_number", "0", pat, NULL};
    int st = run(argv, NULL);
    if (st) {
        snprintf(err, errn, st == 127 ? "ffmpeg is not installed" : "ffmpeg could not decode %s (status %d)", video, st);
        return -1;
    }
    int count = 0;
    for (;; count++) {
        char p[PATH_MAX + 32];
        snprintf(p, sizeof p, "%s/src_%05d.png", dir, count);
        if (!is_file(p)) break;
    }
    if (!count) snprintf(err, errn, "no frames decoded from %s", video);
    return count;
}
