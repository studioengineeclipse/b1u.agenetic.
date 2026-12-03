/*
 * B1U live server (HTTP/1.1, POSIX sockets, one thread per connection).
 *
 *   GET  /                      web studio
 *   GET  /stream?prompt=..      live MJPEG (multipart/x-mixed-replace) rendered in real time
 *   GET  /frame.png|.jpg?prompt=..&t=..
 *   GET  /video.avi|.gif?prompt=..&dur=..
 *   GET  /audio.wav?prompt=..&dur=..
 *   GET  /scene?prompt=..       scene IR (.b1s)
 *   GET  /asm?prompt=..         atom program (.b1a)
 *   POST /quantum               .b1q circuit in body -> report
 *   GET  /game/new, /game/stream?sid=.., /game/input?sid=..&key=left&down=1
 *   GET  /api/info
 */
#define _GNU_SOURCE
#include "b1u/serve.h"
#include "b1u/b1u.h"
#include "b1u/game.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int g_w = 640, g_h = 360, g_threads = 0, g_max_seconds = 120;
static b1u_synth *g_synth; /* corpus loaded at start (b1u_serve_set_corpus); sessions share it */

int b1u_serve_set_corpus(const char *path, const b1u_synth_opts *opts, char *err, size_t errn) {
    b1u_tpack pk;
    if (b1u_tpack_load(&pk, path, err, errn)) return -1;
    b1u_synth_opts o;
    if (opts) o = *opts;
    else {
        b1u_synth_defaults(&o);
        o.threads = g_threads;
    }
    g_synth = b1u_synth_new(&pk, &o, err, errn);
    b1u_tpack_free(&pk);
    return g_synth ? 0 : -1;
}

extern const char *b1u_studio_html;

/* ------------------------------------------------------------------ http helpers */

static int send_all(int fd, const void *p, size_t n) {
    const uint8_t *b = p;
    while (n > 0) {
        ssize_t w = send(fd, b, n, MSG_NOSIGNAL);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        b += w;
        n -= (size_t)w;
    }
    return 0;
}

static void send_resp(int fd, int code, const char *ctype, const void *body, size_t n, const char *extra) {
    char hdr[768];
    const char *msg = code == 200 ? "OK" : code == 400 ? "Bad Request" : code == 404 ? "Not Found" : "Server Error";
    int hl = snprintf(hdr, sizeof hdr,
                      "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nCache-Control: no-store\r\n"
                      "Access-Control-Allow-Origin: *\r\nX-Content-Type-Options: nosniff\r\n%sConnection: close\r\n\r\n",
                      code, msg, ctype, n, extra ? extra : "");
    send_all(fd, hdr, (size_t)hl);
    if (n) send_all(fd, body, n);
}

static void send_text(int fd, int code, const char *text) { send_resp(fd, code, "text/plain; charset=utf-8", text, strlen(text), NULL); }

static void url_decode(char *s) {
    char *o = s;
    for (; *s; s++) {
        if (*s == '+') *o++ = ' ';
        else if (*s == '%' && isxdigit((unsigned char)s[1]) && isxdigit((unsigned char)s[2])) {
            char hx[3] = {s[1], s[2], 0};
            *o++ = (char)strtol(hx, NULL, 16);
            s += 2;
        } else *o++ = *s;
    }
    *o = 0;
}

static int qparam(const char *query, const char *key, char *out, size_t on) {
    if (!query) return 0;
    size_t kl = strlen(key);
    const char *p = query;
    while (p && *p) {
        if (!strncmp(p, key, kl) && p[kl] == '=') {
            const char *v = p + kl + 1;
            const char *e = strchr(v, '&');
            size_t n = e ? (size_t)(e - v) : strlen(v);
            if (n >= on) n = on - 1;
            memcpy(out, v, n);
            out[n] = 0;
            url_decode(out);
            return 1;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    return 0;
}

static float qfloat(const char *q, const char *k, float def, float lo, float hi) {
    char b[64];
    if (!qparam(q, k, b, sizeof b)) return def;
    float v = strtof(b, NULL);
    return b1u_clampf(v, lo, hi);
}

/* &seed=, default 0: the CLI's default, so a request without a seed is `b1u render` without one */
static uint64_t qseed(const char *q) {
    char b[64];
    return qparam(q, "seed", b, sizeof b) ? strtoull(b, NULL, 10) : 0;
}

static b1u_engine *engine_for(const char *q, int *w, int *h, char *err, size_t errn) {
    char prompt[600] = "";
    qparam(q, "prompt", prompt, sizeof prompt);
    *w = (int)qfloat(q, "w", (float)g_w, 64, 1920);
    *h = (int)qfloat(q, "h", (float)g_h, 64, 1080);
    b1u_engine *e = b1u_engine_new(*w, *h, g_threads);
    if (!e) { snprintf(err, errn, "bad size"); return NULL; }
    b1u_scene *s = malloc(sizeof *s);
    uint64_t seed = qseed(q);
    b1u_scene_from_prompt(s, prompt, seed);
    char qb[8];
    if (qparam(q, "quality", qb, sizeof qb)) s->quality = atoi(qb);
    float dur = qfloat(q, "dur", 0, 0, (float)g_max_seconds);
    if (dur > 0) s->duration = dur;
    b1u_scene_finalize(s);
    int rc = b1u_engine_set_scene(e, s, err, errn);
    /* with a corpus, the final pixels are generated from it (unless &synth=0) */
    char sy[8] = "1";
    qparam(q, "synth", sy, sizeof sy);
    if (rc == 0 && g_synth && atoi(sy) != 0) {
        b1u_synth *ss = b1u_synth_share(g_synth);
        b1u_synth_set_seed(ss, b1u_synth_seed_for(seed)); /* as the CLI seeds it for this render */
        b1u_synth_set_prompt(ss, prompt);
        b1u_engine_set_post_owned(e, b1u_synth_post, ss, b1u_synth_free_void);
    }
    free(s);
    if (rc) { b1u_engine_free(e); return NULL; }
    return e;
}

/* ------------------------------------------------------------------ handlers */

static void h_stream(int fd, const char *q) {
    char err[256];
    int w, h;
    b1u_engine *e = engine_for(q, &w, &h, err, sizeof err);
    if (!e) { send_text(fd, 400, err); return; }
    float fps = qfloat(q, "fps", 24, 1, 60);
    const char *hdr = "HTTP/1.1 200 OK\r\nContent-Type: multipart/x-mixed-replace; boundary=b1uframe\r\n"
                      "Cache-Control: no-store\r\nAccess-Control-Allow-Origin: *\r\nConnection: close\r\n\r\n";
    if (send_all(fd, hdr, strlen(hdr))) { b1u_engine_free(e); return; }
    uint8_t *out = malloc((size_t)w * h * 3);
    uint8_t *rgb = malloc((size_t)w * h * 3);
    /* dynamic resolution: the fabric size adapts so the stream keeps its frame rate */
    static const float scales[] = {1.0f, 1.25f, 1.5f, 2.0f, 2.5f, 3.0f, 4.0f};
    int si = 0;
    double budget = 1000.0 / fps, avg = budget;
    double start = b1u_now_ms();
    int frame = 0, settle = 0;
    for (;;) {
        double now = b1u_now_ms();
        float t = (float)((now - start) / 1000.0);
        if (t > (float)g_max_seconds) break;
        int iw = b1u_engine_width(e), ih = b1u_engine_height(e);
        if (b1u_engine_render(e, t, frame, rgb, err, sizeof err)) break;
        double spent = b1u_now_ms() - now;
        avg = avg * 0.7 + spent * 0.3;
        b1u_resize_rgb(rgb, iw, ih, out, w, h);
        b1u_buf j;
        b1u_buf_init(&j);
        b1u_jpeg_encode(out, w, h, 82, &j);
        char ph[200];
        int pl = snprintf(ph, sizeof ph,
                          "--b1uframe\r\nContent-Type: image/jpeg\r\nContent-Length: %zu\r\nX-B1U-Time: %.3f\r\nX-B1U-Fabric: %dx%d\r\n\r\n",
                          j.len, t, iw, ih);
        int bad = send_all(fd, ph, (size_t)pl) || send_all(fd, j.data, j.len) || send_all(fd, "\r\n", 2);
        b1u_buf_free(&j);
        if (bad) break;
        frame++;
        if (++settle > 4) {
            int nsi = si;
            if (avg > budget * 1.15 && si < (int)(sizeof scales / sizeof scales[0]) - 1) nsi = si + 1;
            else if (avg < budget * 0.45 && si > 0) nsi = si - 1;
            if (nsi != si) {
                si = nsi;
                int nw = (int)((float)w / scales[si]) & ~1, nh = (int)((float)h / scales[si]) & ~1;
                if (nw < 64) nw = 64;
                if (nh < 36) nh = 36;
                b1u_engine_resize(e, nw, nh);
                settle = 0;
                avg = budget;
            }
        }
        double total = b1u_now_ms() - now;
        if (total < budget) {
            struct timespec ts = {0, (long)((budget - total) * 1e6)};
            nanosleep(&ts, NULL);
        }
    }
    free(out);
    free(rgb);
    b1u_engine_free(e);
}

static void h_frame(int fd, const char *q, int jpeg) {
    char err[256];
    int w, h;
    b1u_engine *e = engine_for(q, &w, &h, err, sizeof err);
    if (!e) { send_text(fd, 400, err); return; }
    uint8_t *rgb = malloc((size_t)w * h * 3);
    float t = qfloat(q, "t", 0, 0, 3600);
    if (b1u_engine_render(e, t, b1u_engine_frame_at(e, t), rgb, err, sizeof err)) {
        send_text(fd, 500, err);
    } else {
        b1u_buf b;
        b1u_buf_init(&b);
        if (jpeg) b1u_jpeg_encode(rgb, w, h, 90, &b);
        else b1u_png_encode(rgb, w, h, 3, 6, NULL, 0, &b);
        send_resp(fd, 200, jpeg ? "image/jpeg" : "image/png", b.data, b.len, NULL);
        b1u_buf_free(&b);
    }
    free(rgb);
    b1u_engine_free(e);
}

/* a private file for one export to write: an unpredictable name, created exclusively (mode
 * 0600) in $TMPDIR or /tmp, so no other user can plant a link there and no two requests
 * share one (the old name, pid + truncated thread id, allowed both) */
static int temp_file(char *path, size_t n, const char *ext) {
    const char *dir = getenv("TMPDIR");
    if (!dir || !*dir) dir = "/tmp";
    if ((size_t)snprintf(path, n, "%s/b1u-XXXXXX.%s", dir, ext) >= n) return -1;
    int tfd = mkstemps(path, (int)strlen(ext) + 1);
    if (tfd < 0) return -1;
    close(tfd);
    return 0;
}

static void h_file_render(int fd, const char *q, int fmt) {
    char err[256];
    int w, h;
    b1u_engine *e = engine_for(q, &w, &h, err, sizeof err);
    if (!e) { send_text(fd, 400, err); return; }
    char path[4096];
    if (temp_file(path, sizeof path, fmt == B1U_FMT_GIF ? "gif" : (fmt == B1U_FMT_AVI ? "avi" : "wav"))) {
        send_text(fd, 500, "cannot create a temporary file (TMPDIR)");
        b1u_engine_free(e);
        return;
    }
    float dur = qfloat(q, "dur", b1u_engine_scene(e)->duration, 0.5f, (float)g_max_seconds);
    float fps = qfloat(q, "fps", fmt == B1U_FMT_GIF ? 15 : 30, 1, 60);
    int rc = fmt == 99 ? b1u_export_audio(e, path, dur, err, sizeof err) : b1u_export_video(e, path, fmt, dur, fps, 1, NULL, NULL, err, sizeof err);
    if (rc) {
        send_text(fd, 500, err);
    } else {
        size_t n;
        uint8_t *d = b1u_read_file(path, &n);
        const char *ct = fmt == B1U_FMT_GIF ? "image/gif" : (fmt == B1U_FMT_AVI ? "video/x-msvideo" : "audio/wav");
        const char *disp = fmt == B1U_FMT_AVI ? "Content-Disposition: attachment; filename=\"b1u.avi\"\r\n" : NULL;
        if (d) send_resp(fd, 200, ct, d, n, disp); else send_text(fd, 500, "render output missing");
        free(d);
    }
    unlink(path);
    b1u_engine_free(e);
}

static void h_scene(int fd, const char *q, int asm_out) {
    char err[256];
    int w, h;
    if (!asm_out) {
        char prompt[600] = "";
        qparam(q, "prompt", prompt, sizeof prompt);
        b1u_scene *s = malloc(sizeof *s);
        b1u_scene_from_prompt(s, prompt, qseed(q));
        b1u_scene_finalize(s);
        b1u_buf b;
        b1u_buf_init(&b);
        b1u_scene_write(s, &b);
        send_resp(fd, 200, "text/plain; charset=utf-8", b.data, b.len, NULL);
        b1u_buf_free(&b);
        free(s);
        return;
    }
    b1u_engine *e = engine_for(q, &w, &h, err, sizeof err);
    if (!e) { send_text(fd, 400, err); return; }
    b1u_buf b;
    b1u_buf_init(&b);
    b1u_disassemble(b1u_engine_program(e), &b);
    send_resp(fd, 200, "text/plain; charset=utf-8", b.data, b.len, NULL);
    b1u_buf_free(&b);
    b1u_engine_free(e);
}

/* ------------------------------------------------------------------ game sessions */

#define MAX_GAMES 8
typedef struct {
    int used;
    uint32_t sid;
    b1u_game *g;
    pthread_mutex_t mu;
    double last_seen;
} game_slot;
static game_slot games[MAX_GAMES];
static pthread_mutex_t games_mu = PTHREAD_MUTEX_INITIALIZER;

static game_slot *game_find(uint32_t sid) {
    for (int i = 0; i < MAX_GAMES; i++)
        if (games[i].used && games[i].sid == sid) return &games[i];
    return NULL;
}

static void h_game_new(int fd, const char *q) {
    pthread_mutex_lock(&games_mu);
    int slot = -1;
    double oldest = 1e300;
    for (int i = 0; i < MAX_GAMES; i++) {
        if (!games[i].used) { slot = i; break; }
        if (games[i].last_seen < oldest) { oldest = games[i].last_seen; slot = i; }
    }
    if (games[slot].used) {
        pthread_mutex_lock(&games[slot].mu);
        b1u_game_free(games[slot].g);
        games[slot].g = NULL;
        pthread_mutex_unlock(&games[slot].mu);
    } else {
        pthread_mutex_init(&games[slot].mu, NULL);
    }
    char err[256];
    int w = (int)qfloat(q, "w", 640, 160, 1280), h = (int)qfloat(q, "h", 360, 90, 720);
    b1u_game *g = b1u_game_new(qseed(q), w, h, g_threads, err, sizeof err);
    if (!g) {
        games[slot].used = 0;
        pthread_mutex_unlock(&games_mu);
        send_text(fd, 500, err);
        return;
    }
    static uint32_t counter = 1;
    games[slot].used = 1;
    games[slot].g = g;
    games[slot].sid = (uint32_t)b1u_hash_u32(counter++ ^ (uint32_t)time(NULL)) | 1u;
    games[slot].last_seen = b1u_now_ms();
    uint32_t sid = games[slot].sid;
    pthread_mutex_unlock(&games_mu);
    char body[64];
    snprintf(body, sizeof body, "{\"sid\":%u}", sid);
    send_resp(fd, 200, "application/json", body, strlen(body), NULL);
}

static void h_game_input(int fd, const char *q) {
    char sb[32] = "", kb[16] = "", db[8] = "1";
    qparam(q, "sid", sb, sizeof sb);
    qparam(q, "key", kb, sizeof kb);
    qparam(q, "down", db, sizeof db);
    uint32_t sid = (uint32_t)strtoul(sb, NULL, 10);
    int key = !strcmp(kb, "left") ? B1U_KEY_LEFT : !strcmp(kb, "right") ? B1U_KEY_RIGHT : !strcmp(kb, "jump") ? B1U_KEY_JUMP
              : !strcmp(kb, "restart") ? B1U_KEY_RESTART : 0;
    pthread_mutex_lock(&games_mu);
    game_slot *gs = game_find(sid);
    if (gs && key) {
        pthread_mutex_lock(&gs->mu);
        b1u_game_key(gs->g, key, atoi(db));
        gs->last_seen = b1u_now_ms();
        pthread_mutex_unlock(&gs->mu);
    }
    pthread_mutex_unlock(&games_mu);
    send_text(fd, gs ? 200 : 404, gs ? "ok" : "no such game");
}

static void h_game_stream(int fd, const char *q) {
    char sb[32] = "";
    qparam(q, "sid", sb, sizeof sb);
    uint32_t sid = (uint32_t)strtoul(sb, NULL, 10);
    pthread_mutex_lock(&games_mu);
    game_slot *gs = game_find(sid);
    pthread_mutex_unlock(&games_mu);
    if (!gs) { send_text(fd, 404, "no such game"); return; }
    const char *hdr = "HTTP/1.1 200 OK\r\nContent-Type: multipart/x-mixed-replace; boundary=b1uframe\r\n"
                      "Cache-Control: no-store\r\nConnection: close\r\n\r\n";
    if (send_all(fd, hdr, strlen(hdr))) return;
    double last = b1u_now_ms(), start = last;
    char err[256];
    for (;;) {
        double now = b1u_now_ms();
        if ((now - start) / 1000.0 > g_max_seconds * 5) break;
        pthread_mutex_lock(&games_mu);
        int alive = gs->used && gs->sid == sid;
        pthread_mutex_unlock(&games_mu);
        if (!alive) break;
        pthread_mutex_lock(&gs->mu);
        b1u_game_step(gs->g, (float)((now - last) / 1000.0));
        last = now;
        int w = b1u_game_width(gs->g), h = b1u_game_height(gs->g);
        uint8_t *rgb = malloc((size_t)w * h * 3);
        int rc = b1u_game_render(gs->g, rgb, err, sizeof err);
        pthread_mutex_unlock(&gs->mu);
        if (rc) { free(rgb); break; }
        b1u_buf j;
        b1u_buf_init(&j);
        b1u_jpeg_encode(rgb, w, h, 80, &j);
        free(rgb);
        char ph[128];
        int pl = snprintf(ph, sizeof ph, "--b1uframe\r\nContent-Type: image/jpeg\r\nContent-Length: %zu\r\n\r\n", j.len);
        int bad = send_all(fd, ph, (size_t)pl) || send_all(fd, j.data, j.len) || send_all(fd, "\r\n", 2);
        b1u_buf_free(&j);
        if (bad) break;
        double spent = b1u_now_ms() - now;
        if (spent < 33.0) {
            struct timespec ts = {0, (long)((33.0 - spent) * 1e6)};
            nanosleep(&ts, NULL);
        }
    }
}

/* ------------------------------------------------------------------ dispatch */

typedef struct { int fd; } conn_arg;

static void *conn_main(void *arg) {
    int fd = ((conn_arg *)arg)->fd;
    free(arg);
    char req[16384];
    size_t n = 0;
    ssize_t r;
    char *body = NULL;
    size_t body_len = 0;
    while (n < sizeof req - 1 && (r = recv(fd, req + n, sizeof req - 1 - n, 0)) > 0) {
        n += (size_t)r;
        req[n] = 0;
        char *hend = strstr(req, "\r\n\r\n");
        if (hend) {
            char *cl = strcasestr(req, "Content-Length:");
            size_t want = cl ? (size_t)strtoul(cl + 15, NULL, 10) : 0;
            size_t have = n - (size_t)(hend + 4 - req);
            if (want > 1 << 20) want = 1 << 20;
            body_len = want;
            body = malloc(want + 1);
            memcpy(body, hend + 4, have < want ? have : want);
            while (have < want && (r = recv(fd, body + have, want - have, 0)) > 0) have += (size_t)r;
            body[want] = 0;
            *hend = 0;
            break;
        }
    }
    if (n == 0) { close(fd); free(body); return NULL; }
    char method[8] = "", target[8192] = "";
    sscanf(req, "%7s %8191s", method, target);
    char *query = strchr(target, '?');
    if (query) *query++ = 0;
    const char *path = target;
    if (!strcmp(path, "/") || !strcmp(path, "/index.html")) {
        send_resp(fd, 200, "text/html; charset=utf-8", b1u_studio_html, strlen(b1u_studio_html), NULL);
    } else if (!strcmp(path, "/stream")) h_stream(fd, query);
    else if (!strcmp(path, "/frame.png")) h_frame(fd, query, 0);
    else if (!strcmp(path, "/frame.jpg")) h_frame(fd, query, 1);
    else if (!strcmp(path, "/video.avi")) h_file_render(fd, query, B1U_FMT_AVI);
    else if (!strcmp(path, "/video.gif")) h_file_render(fd, query, B1U_FMT_GIF);
    else if (!strcmp(path, "/audio.wav")) h_file_render(fd, query, 99);
    else if (!strcmp(path, "/scene")) h_scene(fd, query, 0);
    else if (!strcmp(path, "/asm")) h_scene(fd, query, 1);
    else if (!strcmp(path, "/quantum")) {
        char src[8192] = "";
        if (body && body_len) snprintf(src, sizeof src, "%s", body);
        else qparam(query, "src", src, sizeof src);
        b1u_buf rep;
        b1u_buf_init(&rep);
        char err[256];
        char jb[8];
        int json = qparam(query, "json", jb, sizeof jb);
        if (b1u_quantum_run(src, qseed(query), g_threads, &rep, json, err, sizeof err)) send_text(fd, 400, err);
        else send_resp(fd, 200, json ? "application/json" : "text/plain; charset=utf-8", rep.data, rep.len, NULL);
        b1u_buf_free(&rep);
    } else if (!strcmp(path, "/game/new")) h_game_new(fd, query);
    else if (!strcmp(path, "/game/input")) h_game_input(fd, query);
    else if (!strcmp(path, "/game/stream")) h_game_stream(fd, query);
    else if (!strcmp(path, "/api/info")) {
        char js[512];
        snprintf(js, sizeof js,
                 "{\"engine\":\"B1U\",\"version\":\"%s\",\"fabric\":{\"tile\":[%d,%d],\"registers\":%d,\"max_planes\":%d,"
                 "\"uniforms\":%d,\"atom_pitch_um\":%.1f,\"isa_ops\":%d},\"default_size\":[%d,%d],\"threads\":%d}",
                 b1u_version(), B1U_TILE_W, B1U_TILE_H, B1U_NREG, B1U_MAX_PLANES, B1U_NUNIFORM, B1U_ATOM_PITCH_UM,
                 B1U_OP_COUNT, g_w, g_h, g_threads ? g_threads : b1u_cpu_count());
        send_resp(fd, 200, "application/json", js, strlen(js), NULL);
    } else send_text(fd, 404, "not found");
    free(body);
    close(fd);
    return NULL;
}

int b1u_serve(const char *host, int port, int w, int h, int threads, int max_seconds) {
    g_w = w > 1280 ? 640 : w;
    g_h = h > 720 ? 360 : h;
    g_threads = threads;
    g_max_seconds = max_seconds > 0 ? max_seconds : 120;
    signal(SIGPIPE, SIG_IGN);
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) { perror("socket"); return 1; }
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &a.sin_addr) != 1) { fprintf(stderr, "bad host %s\n", host); close(s); return 1; }
    if (bind(s, (struct sockaddr *)&a, sizeof a) < 0) { perror("bind"); close(s); return 1; }
    if (listen(s, 64) < 0) { perror("listen"); close(s); return 1; }
    fprintf(stderr, "B1U %s live studio on http://%s:%d/  (default %dx%d, %d threads)\n", b1u_version(), host, port, g_w, g_h,
            threads ? threads : b1u_cpu_count());
    for (;;) {
        int c = accept(s, NULL, NULL);
        if (c < 0) {
            if (errno == EINTR) continue;
            perror("accept");
            break;
        }
        setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        conn_arg *ca = malloc(sizeof *ca);
        ca->fd = c;
        pthread_t th;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&th, &at, conn_main, ca) != 0) {
            close(c);
            free(ca);
        }
        pthread_attr_destroy(&at);
    }
    close(s);
    return 0;
}
