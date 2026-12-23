/*
 * B1U unit + property tests. Run: ./bin/b1u-test (all), or ./bin/b1u-test svg carry (those with such names)
 */
#include <complex.h>
#include <dirent.h>
#include <pthread.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "b1u/b1u.h"
#include "b1u/carry.h"
#include "b1u/ffi.h"
#include "b1u/game.h"
#include "../src/core/cut.h"
#include "../src/svg/alike.h"
#include "test_carry.h"

static int g_fail = 0, g_pass = 0;
#define CHECK(cond, ...)                                                                          \
    do {                                                                                          \
        if (cond) g_pass++;                                                                       \
        else {                                                                                    \
            g_fail++;                                                                             \
            fprintf(stderr, "  FAIL %s:%d: ", __FILE__, __LINE__);                                \
            fprintf(stderr, __VA_ARGS__);                                                         \
            fputc('\n', stderr);                                                                  \
        }                                                                                         \
    } while (0)

static void section(const char *name) { fprintf(stderr, "[%s]\n", name); }

/* ------------------------------------------------------------------ core */
static void test_core(void) {
    section("core: digests + rng");
    char hx[65];
    uint8_t d[32];
    b1u_sha256_oneshot("abc", 3, d);
    b1u_hex(d, 32, hx);
    CHECK(!strcmp(hx, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"), "sha256(abc) = %s", hx);
    b1u_sha256_oneshot("", 0, d);
    b1u_hex(d, 32, hx);
    CHECK(!strcmp(hx, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"), "sha256('') = %s", hx);
    const char *long_in = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    b1u_sha256_oneshot(long_in, strlen(long_in), d);
    b1u_hex(d, 32, hx);
    CHECK(!strcmp(hx, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"), "sha256(448-bit) = %s", hx);
    CHECK(b1u_crc32(0, "123456789", 9) == 0xCBF43926u, "crc32 check value");
    CHECK(b1u_adler32(1, "Wikipedia", 9) == 0x11E60398u, "adler32 check value");
    b1u_rng a, b;
    b1u_rng_seed(&a, 12345);
    b1u_rng_seed(&b, 12345);
    int same = 1;
    double mean = 0;
    for (int i = 0; i < 100000; i++) {
        uint64_t x = b1u_rng_next(&a);
        if (x != b1u_rng_next(&b)) same = 0;
        mean += (double)(x >> 11) / 9007199254740992.0;
    }
    CHECK(same, "rng streams with equal seeds diverged");
    mean /= 100000;
    CHECK(fabs(mean - 0.5) < 0.01, "rng mean %.4f", mean);
    uint8_t perm1[512], perm2[512];
    b1u_perm_build(perm1, 99);
    b1u_perm_build(perm2, 99);
    CHECK(!memcmp(perm1, perm2, 512), "perm tables differ for equal seed");
    float mn = 1e9f, mx = -1e9f;
    for (int i = 0; i < 20000; i++) {
        float v = b1u_noise3(perm1, i * 0.137f, i * 0.071f, i * 0.031f);
        mn = fminf(mn, v);
        mx = fmaxf(mx, v);
    }
    CHECK(mn > -1.5f && mx < 1.5f && mx - mn > 0.8f, "noise range [%f, %f]", mn, mx);
}

/* ------------------------------------------------------------------ codecs */
static void test_codecs(void) {
    section("codecs: deflate / zlib / png");
    b1u_rng r;
    b1u_rng_seed(&r, 7);
    size_t n = 200000;
    uint8_t *data = malloc(n);
    for (size_t i = 0; i < n; i++) data[i] = (i % 3000) < 1500 ? (uint8_t)(i * 7 % 13) : (uint8_t)b1u_rng_next(&r);
    for (int level = 0; level <= 9; level += 3) {
        b1u_buf z, back;
        b1u_buf_init(&z);
        b1u_buf_init(&back);
        b1u_zlib_compress(data, n, &z, level);
        int rc = b1u_zlib_decompress(z.data, z.len, &back);
        CHECK(rc == 0 && back.len == n && !memcmp(back.data, data, n), "zlib round trip level %d", level);
        if (level >= 3) CHECK(z.len < n * 0.8, "level %d did not compress (%zu bytes)", level, z.len);
        b1u_buf_free(&z);
        b1u_buf_free(&back);
    }
    /* pathological inputs */
    uint8_t zeros[70000] = {0};
    b1u_buf z, back;
    b1u_buf_init(&z);
    b1u_buf_init(&back);
    b1u_zlib_compress(zeros, sizeof zeros, &z, 6);
    CHECK(b1u_zlib_decompress(z.data, z.len, &back) == 0 && back.len == sizeof zeros && !memcmp(back.data, zeros, sizeof zeros), "zeros round trip");
    CHECK(z.len < 600, "zeros compress to %zu", z.len);
    b1u_buf_free(&z);
    b1u_buf_free(&back);
    /* corrupt stream must fail cleanly */
    b1u_buf_init(&z);
    b1u_buf_init(&back);
    b1u_zlib_compress(data, 1000, &z, 6);
    z.data[z.len / 2] ^= 0x5A;
    int rc = b1u_zlib_decompress(z.data, z.len, &back);
    CHECK(rc != 0 || back.len != 1000 || memcmp(back.data, data, 1000) != 0, "corrupted stream accepted silently");
    b1u_buf_free(&z);
    b1u_buf_free(&back);
    /* png round trip */
    int w = 97, h = 61;
    uint8_t *img = malloc((size_t)w * h * 4);
    for (int i = 0; i < w * h * 4; i++) img[i] = (uint8_t)(b1u_rng_next(&r) & (i % 5 ? 0xFF : 0x0F));
    for (int ch = 3; ch <= 4; ch++) {
        b1u_buf png;
        b1u_buf_init(&png);
        b1u_png_encode(img, w, h, ch, 6, NULL, 0, &png);
        uint8_t *dec;
        int dw, dh;
        int ok = b1u_png_decode(png.data, png.len, &dec, &dw, &dh) == 0 && dw == w && dh == h;
        for (int i = 0; ok && i < w * h; i++)
            for (int c = 0; c < ch; c++)
                if (dec[i * 4 + c] != img[i * ch + c]) ok = 0;
        CHECK(ok, "png round trip with %d channels", ch);
        if (ok) free(dec);
        b1u_buf_free(&png);
    }
    /* jpeg structure */
    b1u_buf jp;
    b1u_buf_init(&jp);
    b1u_jpeg_encode(img, 33, 17, 80, &jp);
    CHECK(jp.len > 200 && jp.data[0] == 0xFF && jp.data[1] == 0xD8 && jp.data[jp.len - 2] == 0xFF && jp.data[jp.len - 1] == 0xD9,
          "jpeg SOI/EOI markers");
    b1u_buf_free(&jp);
    /* wav header */
    int16_t pcm[8] = {0, 100, -100, 32767, -32768, 5, 6, 7};
    b1u_buf wv;
    b1u_buf_init(&wv);
    b1u_wav_encode(pcm, 4, 2, 44100, &wv);
    CHECK(wv.len == 44 + 16 && !memcmp(wv.data, "RIFF", 4) && !memcmp(wv.data + 8, "WAVE", 4), "wav header");
    b1u_buf_free(&wv);
    free(img);
    free(data);
}

/* ------------------------------------------------------------------ fabric / ISA */
static void test_asm(void) {
    section("fabric: assembler / binary / verifier");
    const char *src =
        ".seed 5\n.planes 4\n.meta who \"test \\\"quoted\\\"\"\n"
        ".def scale #2.5\n"
        "top:\n  attr r0, 0\n  mul r1, r0, $scale\n  kset k0, 3\nlp:\n  add r1, r1, #1\n  loop k0, lp\n"
        "  jnone r1, out\n  stp 0, r1\nout:\n  halt\n";
    b1u_program p, p2, p3;
    char err[256];
    CHECK(b1u_assemble(src, &p, err, sizeof err) == 0, "assemble: %s", err);
    CHECK(!strcmp(b1u_program_get_meta(&p, "who"), "test \"quoted\""), "meta string escapes");
    b1u_buf dis;
    b1u_buf_init(&dis);
    b1u_disassemble(&p, &dis);
    b1u_buf_u8(&dis, 0);
    CHECK(b1u_assemble((char *)dis.data, &p2, err, sizeof err) == 0, "reassemble: %s", err);
    uint8_t d1[32], d2[32];
    b1u_program_digest(&p, d1);
    b1u_program_digest(&p2, d2);
    CHECK(!memcmp(d1, d2, 32), "disassembly round trip changed the program digest");
    b1u_buf bx;
    b1u_buf_init(&bx);
    b1u_program_save(&p, &bx);
    CHECK(b1u_program_load(&p3, bx.data, bx.len, err, sizeof err) == 0, "load b1x: %s", err);
    bx.data[70] ^= 1; /* tamper with code */
    b1u_program p4;
    CHECK(b1u_program_load(&p4, bx.data, bx.len, err, sizeof err) != 0 && strstr(err, "digest"), "tampered binary accepted");
    /* verifier */
    b1u_program bad;
    CHECK(b1u_assemble("  stp 1, r0\n  ldn r1, 1, 1, 0\n", &bad, err, sizeof err) == 0, "asm hazard program");
    CHECK(b1u_verify(&bad, 4, err, sizeof err) != 0 && strstr(err, "race"), "plane hazard not detected");
    b1u_program_free(&bad);
    CHECK(b1u_assemble("  jmp L\n  barrier\nL:\n  halt\n", &bad, err, sizeof err) == 0, "asm barrier jump");
    CHECK(b1u_verify(&bad, 4, err, sizeof err) != 0 && strstr(err, "BARRIER"), "jump across barrier not detected");
    b1u_program_free(&bad);
    CHECK(b1u_assemble("  frobnicate r0\n", &bad, err, sizeof err) != 0 && strstr(err, "unknown instruction"), "bad mnemonic accepted");
    CHECK(b1u_assemble("  add r0, r1\n", &bad, err, sizeof err) != 0 && strstr(err, "operand"), "operand count not checked");
    CHECK(b1u_assemble("  add r0, r1, @nonexistent\n", &bad, err, sizeof err) != 0, "unknown uniform accepted");
    b1u_buf_free(&dis);
    b1u_buf_free(&bx);
    b1u_program_free(&p);
    b1u_program_free(&p2);
    b1u_program_free(&p3);
}

static float ref_op(int op, float x, float y, float z) {
    switch (op) {
    case B1U_OP_ADD: return x + y;
    case B1U_OP_SUB: return x - y;
    case B1U_OP_MUL: return x * y;
    case B1U_OP_DIV: return x / y;
    case B1U_OP_MIN: return fminf(x, y);
    case B1U_OP_MAX: return fmaxf(x, y);
    case B1U_OP_POW: return powf(fmaxf(x, 0), y);
    case B1U_OP_ATAN2: return atan2f(x, y);
    case B1U_OP_MOD: return x - y * floorf(x / y);
    case B1U_OP_STEP: return y < x ? 0.0f : 1.0f;
    case B1U_OP_LT: return x < y;
    case B1U_OP_LE: return x <= y;
    case B1U_OP_GT: return x > y;
    case B1U_OP_GE: return x >= y;
    case B1U_OP_EQ: return x == y;
    case B1U_OP_NE: return x != y;
    case B1U_OP_AND: return x > 0 && y > 0;
    case B1U_OP_OR: return x > 0 || y > 0;
    case B1U_OP_LEN2: return sqrtf(x * x + y * y);
    case B1U_OP_MAD: return x * y + z;
    case B1U_OP_CLAMP: return fminf(fmaxf(x, y), z);
    case B1U_OP_MIX: return x + (y - x) * z;
    case B1U_OP_SEL: return x > 0 ? y : z;
    case B1U_OP_LEN3: return sqrtf(x * x + y * y + z * z);
    case B1U_OP_ABS: return fabsf(x);
    case B1U_OP_NEG: return -x;
    case B1U_OP_FLOOR: return floorf(x);
    case B1U_OP_CEIL: return ceilf(x);
    case B1U_OP_FRACT: return x - floorf(x);
    case B1U_OP_ROUND: return floorf(x + 0.5f);
    case B1U_OP_SQRT: return sqrtf(fmaxf(x, 0));
    case B1U_OP_SIN: return sinf(x);
    case B1U_OP_COS: return cosf(x);
    case B1U_OP_EXP: return expf(x);
    case B1U_OP_SIGN: return x > 0 ? 1.0f : (x < 0 ? -1.0f : 0.0f);
    case B1U_OP_SAT: return fminf(fmaxf(x, 0), 1);
    case B1U_OP_NOT: return x > 0 ? 0.0f : 1.0f;
    default: return NAN;
    }
}

static void test_ops(void) {
    section("fabric: every arithmetic op vs C reference (vector and scalar operand forms)");
    int ops[] = {B1U_OP_ADD, B1U_OP_SUB, B1U_OP_MUL, B1U_OP_DIV, B1U_OP_MIN, B1U_OP_MAX, B1U_OP_POW, B1U_OP_ATAN2,
                 B1U_OP_MOD, B1U_OP_STEP, B1U_OP_LT, B1U_OP_LE, B1U_OP_GT, B1U_OP_GE, B1U_OP_EQ, B1U_OP_NE, B1U_OP_AND,
                 B1U_OP_OR, B1U_OP_LEN2, B1U_OP_MAD, B1U_OP_CLAMP, B1U_OP_MIX, B1U_OP_SEL, B1U_OP_LEN3, B1U_OP_ABS,
                 B1U_OP_NEG, B1U_OP_FLOOR, B1U_OP_CEIL, B1U_OP_FRACT, B1U_OP_ROUND, B1U_OP_SQRT, B1U_OP_SIN, B1U_OP_COS,
                 B1U_OP_EXP, B1U_OP_SIGN, B1U_OP_SAT, B1U_OP_NOT};
    int W = 40, H = 23; /* deliberately not a multiple of the tile size */
    b1u_fabric *f = b1u_fabric_new(W, H, 4, 3);
    for (size_t k = 0; k < sizeof ops / sizeof ops[0]; k++) {
        int op = ops[k];
        for (int form = 0; form < 2; form++) {
            b1u_program p;
            b1u_program_init(&p);
            /* x = (px - 20) * 0.37, y = (py - 11) * 0.29 + 0.5, z = 0.25 */
            b1u_program_emit(&p, B1U_OP_ATTR, 0, B1U_ATTR_X, 0, 0);
            b1u_program_emit(&p, B1U_OP_ATTR, 1, B1U_ATTR_Y, 0, 0);
            b1u_program_emit(&p, B1U_OP_SUB, 0, 0, b1u_program_const(&p, 20.5f), 0);
            b1u_program_emit(&p, B1U_OP_MUL, 0, 0, b1u_program_const(&p, 0.37f), 0);
            b1u_program_emit(&p, B1U_OP_SUB, 1, 1, b1u_program_const(&p, 11.5f), 0);
            b1u_program_emit(&p, B1U_OP_MAD, 1, 1, b1u_program_const(&p, 0.29f), b1u_program_const(&p, 0.5f));
            int ybslot = form == 0 ? 1 : b1u_program_const(&p, 1.75f);
            b1u_program_emit(&p, op, 2, 0, ybslot, b1u_program_const(&p, 0.25f));
            b1u_program_emit(&p, B1U_OP_STP, 0, 2, 0, 0);
            char err[256];
            int rc = b1u_fabric_run(f, &p, err, sizeof err);
            CHECK(rc == 0, "run op %s: %s", b1u_ops[op].name, err);
            int bad = 0;
            for (int y = 0; y < H && !bad; y++)
                for (int x = 0; x < W; x++) {
                    float xv = ((float)x + 0.5f - 20.5f) * 0.37f;
                    float yv = form == 0 ? ((float)y + 0.5f - 11.5f) * 0.29f + 0.5f : 1.75f;
                    float want = ref_op(op, xv, yv, 0.25f);
                    float got = f->planes[0][y * W + x];
                    if (isnan(want) && isnan(got)) continue;
                    if (isinf(want) && got == want) continue;
                    float tol = 1e-5f * fmaxf(1.0f, fabsf(want));
                    if (!(fabsf(got - want) <= tol)) {
                        CHECK(0, "op %s form %d at (%d,%d): got %g want %g", b1u_ops[op].name, form, x, y, got, want);
                        bad = 1;
                        break;
                    }
                }
            if (!bad) g_pass++;
            b1u_program_free(&p);
        }
    }
    b1u_fabric_free(f);
}

static void test_memory_ops(void) {
    section("fabric: neighbour / gather / sample / control flow");
    int W = 37, H = 29;
    b1u_fabric *f = b1u_fabric_new(W, H, 4, 2);
    const char *src =
        "  attr r0, 4\n  stp 0, r0\n  barrier\n"
        "  ldn r1, 0, -1, 2\n  stp 1, r1\n"
        "  attr r2, 4\n  mul r3, r2, #0\n  add r3, r3, #5\n  gather r4, 0, r3\n  stp 2, r4\n"
        "  kset k0, 10\n  mov r5, #0\nl:\n  add r5, r5, #1\n  loop k0, l\n"
        "  call sub\n  stp 3, r6\n  halt\nsub:\n  mul r6, r5, #3\n  ret\n";
    b1u_program p;
    char err[256];
    CHECK(b1u_assemble(src, &p, err, sizeof err) == 0, "asm: %s", err);
    CHECK(b1u_fabric_run(f, &p, err, sizeof err) == 0, "run: %s", err);
    int ok = 1;
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            int nx = x - 1 < 0 ? 0 : x - 1, ny = y + 2 >= H ? H - 1 : y + 2;
            if (f->planes[1][y * W + x] != (float)(ny * W + nx)) ok = 0;
            if (f->planes[2][y * W + x] != 5.0f) ok = 0;
            if (f->planes[3][y * W + x] != 30.0f) ok = 0;
        }
    CHECK(ok, "ldn/gather/loop/call semantics");
    b1u_program_free(&p);
    /* voro: 5-register cellular result must match the host function bit-for-bit */
    CHECK(b1u_assemble(".seed 9\n  attr r0, 0\n  attr r1, 1\n  mul r0, r0, #0.13\n  mul r1, r1, #0.11\n"
                       "  voro r10, r0, r1, #0.9\n  stp 0, r10\n  stp 1, r11\n  stp 2, r12\n  stp 3, r14\n", &p, err, sizeof err) == 0,
          "asm voro: %s", err);
    b1u_fabric_set_seed(f, 9);
    CHECK(b1u_fabric_run(f, &p, err, sizeof err) == 0, "run voro: %s", err);
    ok = 1;
    uint32_t hs = (uint32_t)(9ULL ^ (9ULL >> 32));
    for (int y = 0; y < H && ok; y++)
        for (int x = 0; x < W; x++) {
            float o[5];
            b1u_voro2(hs, ((float)x + 0.5f) * 0.13f, ((float)y + 0.5f) * 0.11f, 0.9f, o);
            float *P0 = f->planes[0], *P1 = f->planes[1], *P2 = f->planes[2], *P3 = f->planes[3];
            int k = y * W + x;
            if (P0[k] != o[0] || P1[k] != o[1] || P2[k] != o[2] || P3[k] != o[4] || o[1] < 0 || o[2] < 0 || o[2] >= 1) { ok = 0; break; }
        }
    CHECK(ok, "voro fabric vs host mismatch");
    b1u_program_free(&p);
    CHECK(b1u_assemble("  voro r60, r0, r0, #1\n", &p, err, sizeof err) == 0, "asm voro r60");
    CHECK(b1u_verify(&p, 4, err, sizeof err) != 0, "voro writing past r63 not rejected");
    b1u_program_free(&p);
    /* runaway loop is stopped by the instruction budget */
    CHECK(b1u_assemble("l:\n  jmp l\n", &p, err, sizeof err) == 0, "asm loop");
    CHECK(b1u_fabric_run(f, &p, err, sizeof err) != 0 && strstr(err, "budget"), "runaway loop not stopped");
    b1u_program_free(&p);
    b1u_fabric_free(f);
}

static void test_thread_invariance(void) {
    section("determinism: identical output for 1, 2, 4, 7 worker threads");
    const char *prompts[] = {"golden torus spinning in a studio", "abstract geometric motion graphics circles grid",
                             "two fighters duel in a dojo anime", "snowy pine forest at night with aurora"};
    for (int k = 0; k < 4; k++) {
        uint8_t ref[32];
        for (int ti = 0; ti < 4; ti++) {
            int threads[4] = {1, 2, 4, 7};
            b1u_engine *e = b1u_engine_new(160, 96, threads[ti]);
            char err[256];
            CHECK(b1u_engine_set_prompt(e, prompts[k], 3, err, sizeof err) == 0, "prompt '%s': %s", prompts[k], err);
            uint8_t *rgb = malloc(160 * 96 * 3);
            CHECK(b1u_engine_render(e, 1.25f, 37, rgb, err, sizeof err) == 0, "render: %s", err);
            uint8_t d[32];
            b1u_sha256_oneshot(rgb, 160 * 96 * 3, d);
            if (ti == 0) memcpy(ref, d, 32);
            else CHECK(!memcmp(ref, d, 32), "'%s' differs with %d threads", prompts[k], threads[ti]);
            free(rgb);
            b1u_engine_free(e);
        }
    }
}

/* ------------------------------------------------------------------ semantics */
static void test_scene(void) {
    section("semantic compiler + .b1s round trip");
    b1u_scene *a = malloc(sizeof *a), *b = malloc(sizeof *b), *c = malloc(sizeof *c);
    b1u_scene_from_prompt(a, "three red marble pillars in a misty forest at sunset", 11);
    b1u_scene_from_prompt(b, "three red marble pillars in a misty forest at sunset", 11);
    b1u_buf ta, tb;
    b1u_buf_init(&ta);
    b1u_buf_init(&tb);
    b1u_scene_write(a, &ta);
    b1u_scene_write(b, &tb);
    CHECK(ta.len == tb.len && !memcmp(ta.data, tb.data, ta.len), "same prompt+seed produced different scenes");
    CHECK(a->mode == B1U_MODE_PAINT && a->sky == B1U_SKY_SUNSET && a->fog_density > 0 && a->nobjs == 0,
          "sunset and mist bound in a painted scene (mode %d, sky %d, fog %g, %d objects)", a->mode, a->sky, a->fog_density, a->nobjs);
    b1u_buf_u8(&ta, 0);
    char err[256];
    CHECK(b1u_scene_read(c, (char *)ta.data, err, sizeof err) == 0, "read b1s: %s", err);
    b1u_buf tc;
    b1u_buf_init(&tc);
    b1u_scene_write(c, &tc);
    CHECK(tc.len + 1 == ta.len && !memcmp(tc.data, ta.data, tc.len), "b1s write/read/write not identical");
    b1u_scene_from_prompt(b, "three red marble pillars in a misty forest at sunset", 12);
    CHECK(b->seed != a->seed, "different seeds should give different scenes");
    b1u_scene_from_prompt(a, "abstract geometric motion graphics", 1);
    CHECK(a->mode == B1U_MODE_PAINT, "motion-graphics words still give a painted, animated scene (mode %d)", a->mode);
    b1u_scene_from_prompt(a, "two ninjas fighting on a rooftop", 1);
    CHECK(a->mode == B1U_MODE_PAINT && a->nfigures == 2 && a->fig_mode == 0,
          "a fight is two drawn fighters animated by the choreography (mode %d, figures %d, fig_mode %d)", a->mode, a->nfigures, a->fig_mode);
    b1u_scene_from_prompt(a, "red and blue fighters duel", 1);
    CHECK(a->nfigures == 2 && a->figs[0].cloth[0] > 0.6f && a->figs[0].cloth[2] < 0.3f && a->figs[1].cloth[2] > 0.6f &&
              a->figs[1].cloth[0] < 0.3f,
          "named colours dress the fighters in order");
    CHECK(a->mats[a->terrain_mat].albedo[0] < 0.8f && fabsf(a->mats[a->terrain_mat].albedo[0] - a->mats[a->terrain_mat].albedo[2]) < 0.2f,
          "fight colours do not tint the ground");
    b1u_scene_from_prompt(a, "a girl in red fights a man in a navy vest", 1);
    CHECK(a->nfigures == 2 && a->figs[0].cloth[0] > 0.6f && a->figs[0].cloth[2] < 0.3f && a->figs[1].cloth[2] > 0.25f &&
              a->figs[1].cloth[0] < 0.15f,
          "each fighter wears what the prompt gave that person (%.2f %.2f %.2f / %.2f %.2f %.2f)", a->figs[0].cloth[0],
          a->figs[0].cloth[1], a->figs[0].cloth[2], a->figs[1].cloth[0], a->figs[1].cloth[1], a->figs[1].cloth[2]);
    b1u_scene_from_prompt(a, "a xylophagous quokka", 1);
    CHECK(strstr(a->unbound, "quokka") != NULL, "unknown word recorded as unbound: '%s'", a->unbound);
    CHECK(b1u_scene_read(c, "b1u-scene 1\nsky banana\n", err, sizeof err) != 0, "bad enum accepted");
    b1u_buf_free(&ta);
    b1u_buf_free(&tb);
    b1u_buf_free(&tc);
    free(a);
    free(b);
    free(c);
}

/* ------------------------------------------------------------------ quantum vs independent reference */
typedef double complex dc;

static void ref_apply(dc *psi, int n, int target, uint32_t ctrl, dc u00, dc u01, dc u10, dc u11) {
    long N = 1L << n;
    for (long i = 0; i < N; i++) {
        if ((i >> target) & 1) continue;
        if ((i & ctrl) != ctrl) continue;
        long j = i | (1L << target);
        dc a = psi[i], b = psi[j];
        psi[i] = u00 * a + u01 * b;
        psi[j] = u10 * a + u11 * b;
    }
}

static void test_quantum(void) {
    section("quantum fabric vs independent double-precision simulator");
    char err[256];
    /* Bell state */
    b1u_qsim *q = b1u_qsim_new(2, 1, 2);
    int a0[1] = {0}, a01[2] = {0, 1};
    b1u_qsim_gate(q, "h", a0, 1, NULL, 0, err, sizeof err);
    b1u_qsim_gate(q, "cx", a01, 2, NULL, 0, err, sizeof err);
    double p[4];
    b1u_qsim_probabilities(q, p);
    CHECK(fabs(p[0] - 0.5) < 1e-6 && fabs(p[3] - 0.5) < 1e-6 && p[1] < 1e-9 && p[2] < 1e-9, "bell %.4f %.4f %.4f %.4f", p[0], p[1], p[2], p[3]);
    b1u_qsim_free(q);
    /* random circuits on 6 qubits compared amplitude-by-amplitude */
    b1u_rng r;
    b1u_rng_seed(&r, 2024);
    const char *g1[] = {"h", "x", "y", "z", "s", "t", "sdg", "tdg", "sx"};
    for (int trial = 0; trial < 5; trial++) {
        int n = 6;
        q = b1u_qsim_new(n, 5, 3);
        long N = 1L << n;
        dc *psi = calloc((size_t)N, sizeof(dc));
        psi[0] = 1;
        for (int gi = 0; gi < 60; gi++) {
            int kind = b1u_rng_int(&r, 0, 3);
            int t = b1u_rng_int(&r, 0, n - 1);
            int c = (t + b1u_rng_int(&r, 1, n - 1)) % n;
            if (kind == 0) {
                const char *g = g1[b1u_rng_int(&r, 0, 8)];
                int qs[1] = {t};
                b1u_qsim_gate(q, g, qs, 1, NULL, 0, err, sizeof err);
                dc s2 = 1.0 / sqrt(2.0);
                dc u00 = 1, u01 = 0, u10 = 0, u11 = 1;
                if (!strcmp(g, "h")) { u00 = s2; u01 = s2; u10 = s2; u11 = -s2; }
                else if (!strcmp(g, "x")) { u00 = 0; u01 = 1; u10 = 1; u11 = 0; }
                else if (!strcmp(g, "y")) { u00 = 0; u01 = -I; u10 = I; u11 = 0; }
                else if (!strcmp(g, "z")) { u11 = -1; }
                else if (!strcmp(g, "s")) { u11 = I; }
                else if (!strcmp(g, "sdg")) { u11 = -I; }
                else if (!strcmp(g, "t")) { u11 = cexp(I * M_PI / 4); }
                else if (!strcmp(g, "tdg")) { u11 = cexp(-I * M_PI / 4); }
                else if (!strcmp(g, "sx")) { u00 = 0.5 + 0.5 * I; u01 = 0.5 - 0.5 * I; u10 = 0.5 - 0.5 * I; u11 = 0.5 + 0.5 * I; }
                ref_apply(psi, n, t, 0, u00, u01, u10, u11);
            } else if (kind == 1) {
                float th = (float)b1u_rng_range(&r, -3.0f, 3.0f);
                const char *g = b1u_rng_int(&r, 0, 2) == 0 ? "rx" : (b1u_rng_int(&r, 0, 1) ? "ry" : "rz");
                int qs[1] = {t};
                b1u_qsim_gate(q, g, qs, 1, &th, 1, err, sizeof err);
                double c2 = cos(th / 2.0), s = sin(th / 2.0);
                if (!strcmp(g, "rx")) ref_apply(psi, n, t, 0, c2, -I * s, -I * s, c2);
                else if (!strcmp(g, "ry")) ref_apply(psi, n, t, 0, c2, -s, s, c2);
                else ref_apply(psi, n, t, 0, cexp(-I * th / 2.0), 0, 0, cexp(I * th / 2.0));
            } else if (kind == 2) {
                int qs[2] = {c, t};
                b1u_qsim_gate(q, "cx", qs, 2, NULL, 0, err, sizeof err);
                ref_apply(psi, n, t, 1u << c, 0, 1, 1, 0);
            } else {
                float th = (float)b1u_rng_range(&r, -3.0f, 3.0f);
                int qs[2] = {c, t};
                b1u_qsim_gate(q, "cp", qs, 2, &th, 1, err, sizeof err);
                ref_apply(psi, n, t, 1u << c, 1, 0, 0, cexp(I * (double)th));
            }
        }
        double *pq = malloc(sizeof(double) * (size_t)N);
        b1u_qsim_probabilities(q, pq);
        double maxerr = 0;
        for (long i = 0; i < N; i++) maxerr = fmax(maxerr, fabs(pq[i] - creal(psi[i] * conj(psi[i]))));
        CHECK(maxerr < 2e-5, "random circuit %d: max |p_fabric - p_ref| = %.2e", trial, maxerr);
        CHECK(fabs(b1u_qsim_norm(q) - 1.0) < 1e-4, "norm drift %.2e", fabs(b1u_qsim_norm(q) - 1.0));
        free(pq);
        free(psi);
        b1u_qsim_free(q);
    }
    /* Grover on 5 qubits: marked state should dominate */
    b1u_buf rep;
    b1u_buf_init(&rep);
    int rc = b1u_quantum_run("qubits 5\ngrover marked=19\n", 1, 2, &rep, 1, err, sizeof err);
    CHECK(rc == 0 && strstr((char *)rep.data, "\"state\":\"10011\""), "grover report");
    if (rc == 0) {
        char *pp = strstr((char *)rep.data, "\"p\":");
        double pm = pp ? atof(pp + 4) : 0;
        CHECK(pm > 0.95, "grover success probability %.4f", pm);
    }
    b1u_buf_free(&rep);
    /* QFT then inverse QFT returns the basis state */
    b1u_buf_init(&rep);
    rc = b1u_quantum_run("qubits 4\nx 0\nx 2\nqft\niqft\n", 1, 2, &rep, 1, err, sizeof err);
    CHECK(rc == 0 && strstr((char *)rep.data, "\"state\":\"0101\",\"index\":5,\"p\":0.99"), "qft*iqft identity: %s", rc ? err : (char *)rep.data);
    b1u_buf_free(&rep);
    b1u_buf_init(&rep);
    CHECK(b1u_quantum_run("qubits 2\nfoo 0\n", 1, 1, &rep, 0, err, sizeof err) != 0 && strstr(err, "unknown gate"), "bad gate accepted");
    b1u_buf_free(&rep);
}

/* ------------------------------------------------------------------ audio */
static void test_audio(void) {
    section("audio: deterministic synthesis");
    b1u_scene *s = malloc(sizeof *s);
    b1u_scene_from_prompt(s, "two fighters duel in a dojo", 4);
    b1u_audio a1, a2;
    CHECK(b1u_audio_render(s, 3.0f, 22050, &a1) == 0, "audio render");
    CHECK(b1u_audio_render(s, 3.0f, 22050, &a2) == 0, "audio render 2");
    CHECK(a1.frames == a2.frames && !memcmp(a1.pcm, a2.pcm, a1.frames * 4), "audio not deterministic");
    int peak = 0;
    double rms = 0;
    for (size_t i = 0; i < a1.frames * 2; i++) {
        int v = abs(a1.pcm[i]);
        if (v > peak) peak = v;
        rms += (double)a1.pcm[i] * a1.pcm[i];
    }
    rms = sqrt(rms / (a1.frames * 2));
    CHECK(peak <= 32767 * 0.9 && peak > 10000, "peak %d", peak);
    CHECK(rms > 1000, "rms %.0f (silent?)", rms);
    b1u_audio_free(&a1);
    b1u_audio_free(&a2);
    float *v = NULL;
    size_t n = b1u_voice_render("konnichiwa sekai", 200.0f, 22050, 1, &v);
    CHECK(n > 22050 / 2 && v != NULL, "voice length %zu", n);
    free(v);
    b1u_music_state ms;
    b1u_music_state_at(s, 1.0f, &ms);
    CHECK(ms.bpm > 30 && ms.beat >= 0 && ms.beat < 1, "music clock");
    free(s);
}

/* ------------------------------------------------------------------ choreography */
static void test_choreo(void) {
    section("choreography: overlap law, IK lengths, separation");
    static b1u_choreo c;
    float arena[3] = {0, 0, 0};
    b1u_choreo_plan(&c, 77, 10.0f, 1.0f, arena);
    CHECK(c.nev > 20, "events %d", c.nev);
    float first = 1e9f;
    for (int i = 0; i < c.nev; i++)
        if (c.ev[i].who < 2 && c.ev[i].t0 < first) first = c.ev[i].t0;
    CHECK(first < 0.0f, "first action starts at %.2f (should already be in progress at t=0)", first);
    /* every attack (type < 10) is followed by another attack that starts before it ends */
    int attacks = 0, overlapped = 0;
    for (int i = 0; i < c.nev; i++) {
        const b1u_cevent *e = &c.ev[i];
        if (e->who > 1 || e->type >= 10 || e->t0 + e->dur > 9.5f) continue;
        attacks++;
        for (int j = 0; j < c.nev; j++) {
            const b1u_cevent *f = &c.ev[j];
            if (j == i || f->who > 1 || f->type >= 10) continue;
            if (f->t0 > e->t0 && f->t0 < e->t0 + e->dur) { overlapped++; break; }
        }
    }
    CHECK(attacks > 5 && overlapped == attacks, "overlap law: %d/%d attacks overlapped by the next", overlapped, attacks);
    float J[2][16][3];
    int lenok = 1, sepok = 1;
    for (int k = 0; k <= 300; k++) {
        float t = k * 0.033f;
        b1u_choreo_pose(&c, t, J, NULL, NULL, NULL);
        for (int fg = 0; fg < 2; fg++) {
            int pairs[4][3] = {{4, 5, 29}, {5, 6, 27}, {10, 11, 45}, {11, 12, 44}};
            for (int pi = 0; pi < 4; pi++) {
                float dx = J[fg][pairs[pi][0]][0] - J[fg][pairs[pi][1]][0];
                float dy = J[fg][pairs[pi][0]][1] - J[fg][pairs[pi][1]][1];
                float dz = J[fg][pairs[pi][0]][2] - J[fg][pairs[pi][1]][2];
                float l = sqrtf(dx * dx + dy * dy + dz * dz);
                if (fabsf(l - pairs[pi][2] / 100.0f) > 0.01f) lenok = 0;
            }
        }
        float dx = J[0][0][0] - J[1][0][0], dz = J[0][0][2] - J[1][0][2];
        if (sqrtf(dx * dx + dz * dz) < 0.6f) sepok = 0;
    }
    CHECK(lenok, "IK changed bone lengths");
    CHECK(sepok, "fighters interpenetrated");
}

static void test_solo(void) {
    section("solo figures: walk / run / dance / idle bindings and IK");
    b1u_scene *s = malloc(sizeof *s);
    const char *prompts[4] = {"a woman walking in the rain", "a runner on a road at dawn", "a dancer at sunset", "a man standing in a field"};
    int modes[4] = {B1U_SOLO_WALK, B1U_SOLO_RUN, B1U_SOLO_DANCE, B1U_SOLO_IDLE};
    for (int k = 0; k < 4; k++) {
        b1u_scene_from_prompt(s, prompts[k], 1);
        CHECK(s->nfigures == 1 && s->fig_mode == modes[k], "'%s' -> figures %d mode %d", prompts[k], s->nfigures, s->fig_mode);
        float J[16][3], root[3], hd;
        int lenok = 1, ground = 1;
        float prev_root[3] = {0, 0, 0};
        float travelled = 0;
        for (int f = 0; f < 120; f++) {
            float t = f / 30.0f;
            b1u_solo_pose(modes[k], t, 120.0f, 3, NULL, J, root, &hd);
            int pairs[4][3] = {{4, 5, 29}, {5, 6, 27}, {10, 11, 45}, {11, 12, 44}};
            for (int pi = 0; pi < 4; pi++) {
                float dx = J[pairs[pi][0]][0] - J[pairs[pi][1]][0], dy = J[pairs[pi][0]][1] - J[pairs[pi][1]][1],
                      dz = J[pairs[pi][0]][2] - J[pairs[pi][1]][2];
                if (fabsf(sqrtf(dx * dx + dy * dy + dz * dz) - pairs[pi][2] / 100.0f) > 0.01f) lenok = 0;
            }
            if (J[12][1] < 0.0f || J[15][1] < 0.0f) ground = 0;
            if (f) travelled += sqrtf((root[0] - prev_root[0]) * (root[0] - prev_root[0]) + (root[2] - prev_root[2]) * (root[2] - prev_root[2]));
            memcpy(prev_root, root, sizeof root);
        }
        CHECK(lenok, "'%s': IK changed bone lengths", prompts[k]);
        CHECK(ground, "'%s': a foot went below the ground", prompts[k]);
        if (modes[k] == B1U_SOLO_WALK) CHECK(travelled > 4.0f && travelled < 7.0f, "walk distance in 4 s: %.2f m", travelled);
        if (modes[k] == B1U_SOLO_RUN) CHECK(travelled > 10.0f, "run distance in 4 s: %.2f m", travelled);
    }
    free(s);
}

/* ------------------------------------------------------------------ game */
/* ------------------------------------------------------------------ dense painter */
static void test_paint(void) {
    section("PAINT: prompt routing, verified programs, thread-invariant dense frames");
    b1u_scene *s = malloc(sizeof *s);
    b1u_scene_from_prompt(s, "an anime school hallway at sunset", 1);
    CHECK(s->mode == B1U_MODE_PAINT && s->paint_tmpl == B1U_PT_CORRIDOR, "hallway -> paint/corridor (%d/%d)", s->mode, s->paint_tmpl);
    b1u_scene_from_prompt(s, "a forest path with stone ruins", 1);
    CHECK(s->mode == B1U_MODE_PAINT && s->paint_tmpl == B1U_PT_FOREST, "forest ruins -> paint/forest");
    b1u_scene_from_prompt(s, "three red marble pillars in a misty forest at sunset", 1);
    CHECK(s->mode == B1U_MODE_PAINT && s->nobjs == 0, "named objects give a painted scene, never 3D primitives");
    b1u_scene_from_prompt(s, "two fighters duel in a forest", 1);
    CHECK(s->mode == B1U_MODE_PAINT && s->paint_tmpl == B1U_PT_FOREST && s->nfigures == 2 && s->fig_mode == 0,
          "a fight is drawn into the painted forest");
    b1u_scene_from_prompt(s, "two fighters battle in a school hallway", 1);
    CHECK(s->mode == B1U_MODE_PAINT && s->paint_tmpl == B1U_PT_CORRIDOR && s->nfigures == 2 && s->fig_mode == 0,
          "a fight indoors is drawn into the hall");
    /* scenery, an interior, and fights in both: verified programs, real detail, thread-invariant */
    const char *prompts[4] = {"overgrown forest glade at sunset", "an anime school hallway at sunset",
                              "a girl in red fights a man in a navy vest in stone ruins", "two fighters battle in a school hallway"};
    for (int k = 0; k < 4; k++) {
        b1u_scene_from_prompt(s, prompts[k], 5);
        b1u_program prog;
        char err[256];
        CHECK(b1u_compile_paint(s, &prog, err, sizeof err) == 0, "compile '%s': %s", prompts[k], err);
        CHECK(b1u_verify(&prog, B1U_ENGINE_PLANES, err, sizeof err) == 0, "verify '%s': %s", prompts[k], err);
        CHECK(prog.ncode > 500, "'%s' program is substantial (%d instr)", prompts[k], prog.ncode);
        b1u_program_free(&prog);
        uint8_t ref[32];
        const int W = 96, H = 64;
        uint8_t *rgb = malloc(W * H * 3);
        for (int ti = 0; ti < 3; ti++) {
            int threads[3] = {1, 3, 5};
            b1u_engine *e = b1u_engine_new(W, H, threads[ti]);
            CHECK(b1u_engine_set_prompt(e, prompts[k], 5, err, sizeof err) == 0, "prompt: %s", err);
            CHECK(b1u_engine_render(e, 2.0f, 48, rgb, err, sizeof err) == 0, "render: %s", err);
            uint8_t d[32];
            b1u_sha256_oneshot(rgb, W * H * 3, d);
            if (ti == 0) {
                memcpy(ref, d, 32);
                /* the frame must carry real detail: many distinct values, no NaN-black hole */
                int hist[64] = {0}, distinct = 0, dark = 0;
                for (int i = 0; i < W * H; i++) {
                    int l = (rgb[i * 3] * 3 + rgb[i * 3 + 1] * 6 + rgb[i * 3 + 2]) / 10;
                    hist[l >> 2]++;
                    if (l < 4) dark++;
                }
                for (int i = 0; i < 64; i++) distinct += hist[i] > 0;
                CHECK(distinct >= 24, "'%s' tonal range too narrow (%d bins)", prompts[k], distinct);
                CHECK(dark < W * H / 4, "'%s' too many black pixels (%d)", prompts[k], dark);
            } else {
                CHECK(!memcmp(ref, d, 32), "'%s' differs with %d threads", prompts[k], threads[ti]);
            }
            b1u_engine_free(e);
        }
        free(rgb);
    }
    free(s);
}

/* ------------------------------------------------------------------ tensors + parameters */
static void test_tensors(void) {
    section("tensors: exhaustive f16, rounding vs reference, ULP, quantisation, sealed packs");
    /* every binary16 pattern survives f16 -> f32 -> f16 exactly (NaN stays NaN) */
    int bad = 0;
    for (uint32_t h = 0; h < 65536; h++) {
        float x = b1u_f16_to_f32((uint16_t)h);
        uint16_t back = b1u_f32_to_f16(x);
        int isnan16 = ((h >> 10) & 0x1F) == 31 && (h & 0x3FF);
        if (isnan16 ? !(x != x && ((back >> 10) & 0x1F) == 31 && (back & 0x3FF)) : back != h) bad++;
    }
    CHECK(bad == 0, "f16 round trip failed for %d of 65536 patterns", bad);
    /* f32 -> f16 is the correctly rounded (nearest, ties-to-even) binary16 value */
    b1u_rng r;
    b1u_rng_seed(&r, 99);
    int wrong = 0;
    for (int i = 0; i < 300000; i++) {
        uint32_t u = (uint32_t)b1u_rng_next(&r);
        uint32_t e = 100 + (uint32_t)(b1u_rng_next(&r) % 46); /* 2^-27 .. 2^18: subnormal, normal, overflow */
        u = (u & 0x807FFFFFu) | (e << 23);
        float x = b1u_bits_f32(u);
        uint16_t h = b1u_f32_to_f16(x);
        double ax = fabs((double)x);
        if (ax >= 65520.0) { if ((h & 0x7FFF) != 0x7C00) wrong++; continue; }
        double y = fabs((double)b1u_f16_to_f32(h));
        uint16_t m = h & 0x7FFF;
        double dn = m > 0 ? fabs((double)b1u_f16_to_f32((uint16_t)(m - 1))) : -1.0;
        double up = m < 0x7BFF ? fabs((double)b1u_f16_to_f32((uint16_t)(m + 1))) : 1e30;
        double e0 = fabs(y - ax), e1 = dn >= 0 ? fabs(dn - ax) : 1e30, e2 = fabs(up - ax);
        if (e0 > e1 || e0 > e2) wrong++;
        else if ((e0 == e1 || e0 == e2) && (m & 1)) wrong++; /* ties must land on even */
        if ((h & 0x8000) != ((u >> 16) & 0x8000) && m) wrong++;
    }
    CHECK(wrong == 0, "f32->f16 not correctly rounded in %d of 300000 cases", wrong);
    CHECK(b1u_f32_to_f16(65504.0f) == 0x7BFF && b1u_f32_to_f16(65520.0f) == 0x7C00, "f16 max / overflow boundary");
    CHECK(b1u_f32_to_f16(ldexpf(1.0f, -24)) == 0x0001 && b1u_f32_to_f16(ldexpf(1.0f, -25)) == 0x0000 &&
              b1u_f32_to_f16(ldexpf(3.0f, -26)) == 0x0001,
          "f16 smallest subnormal and tie-to-even at 2^-25");
    CHECK(b1u_f32_to_f16(-0.0f) == 0x8000 && b1u_f32_to_f16(INFINITY) == 0x7C00, "f16 signed zero / inf");
    CHECK(b1u_ulp_distance(1.0f, nextafterf(1.0f, 2.0f)) == 1 && b1u_ulp_distance(-0.0f, 0.0f) == 0 &&
              b1u_ulp_distance(-ldexpf(1.0f, -149), ldexpf(1.0f, -149)) == 2,
          "ULP distance");
    /* affine u8 quantisation error is bounded by half a step */
    b1u_tensor t, q;
    uint32_t sh[2] = {37, 53};
    b1u_tensor_init(&t, "x", B1U_DT_F32, 2, sh);
    for (size_t i = 0; i < b1u_tensor_numel(&t); i++) b1u_tensor_set(&t, i, (float)(b1u_rng_unit(&r) * 7.0 - 2.5));
    b1u_tensor_convert(&t, &q, B1U_DT_U8);
    b1u_tdiff d;
    b1u_tensor_diff(&t, &q, &d);
    CHECK(d.max_abs <= q.qscale * 0.5 + 1e-6, "u8 quantisation error %.6g > half step %.6g", d.max_abs, q.qscale * 0.5);
    b1u_tensor_free(&q);
    /* packs: all dtypes round-trip byte-identically; any modification breaks the seal */
    b1u_tpack pk, pk2;
    b1u_tpack_init(&pk);
    b1u_tensor *a = b1u_tpack_add(&pk, "a.f32", B1U_DT_F32, 2, sh);
    memcpy(a->data, t.data, b1u_tensor_nbytes(&t));
    b1u_tensor *f16 = b1u_tpack_add(&pk, "a.f16", B1U_DT_F32, 0, NULL);
    b1u_tensor_free(f16);
    b1u_tensor_convert(&t, f16, B1U_DT_F16);
    b1u_tensor *u8 = b1u_tpack_add(&pk, "a.u8", B1U_DT_F32, 0, NULL);
    b1u_tensor_free(u8);
    b1u_tensor_convert(&t, u8, B1U_DT_U8);
    uint32_t sh1[1] = {5};
    b1u_tensor *ii = b1u_tpack_add(&pk, "ints", B1U_DT_I32, 1, sh1);
    for (int i = 0; i < 5; i++) ((int32_t *)ii->data)[i] = -2147483647 + i * 100000007;
    snprintf(ii->meta, sizeof ii->meta, "unit=count\n");
    b1u_tpack_meta(&pk, "kind", "test");
    b1u_buf w1, w2;
    b1u_buf_init(&w1);
    b1u_buf_init(&w2);
    b1u_tpack_write(&pk, &w1);
    char err[256];
    CHECK(b1u_tpack_read(&pk2, w1.data, w1.len, err, sizeof err) == 0, "pack read: %s", err);
    b1u_tpack_write(&pk2, &w2);
    CHECK(w1.len == w2.len && !memcmp(w1.data, w2.data, w1.len), "pack write/read/write not byte-identical");
    char mv[32];
    CHECK(b1u_meta_get(pk2.meta, "kind", mv, sizeof mv) && !strcmp(mv, "test"), "pack metadata");
    CHECK(pk2.n == 4 && !strcmp(pk2.t[3].meta, "unit=count\n") && ((int32_t *)pk2.t[3].data)[4] == -2147483647 + 4 * 100000007,
          "pack tensors and per-tensor metadata");
    b1u_tpack_free(&pk2);
    int caught = 0;
    for (size_t at = 4; at < w1.len; at += w1.len / 23) {
        w1.data[at] ^= 0x10;
        if (b1u_tpack_read(&pk2, w1.data, w1.len, err, sizeof err) != 0) caught++;
        else b1u_tpack_free(&pk2);
        w1.data[at] ^= 0x10;
    }
    CHECK(caught >= 23, "seal missed a flipped bit (%d caught)", caught);
    CHECK(b1u_tpack_read(&pk2, w1.data, w1.len - 1, err, sizeof err) != 0, "truncated pack accepted");
    b1u_buf_free(&w1);
    b1u_buf_free(&w2);
    b1u_tpack_free(&pk);
    b1u_tensor_free(&t);
}

static void test_params_snapshot(void) {
    section("parameters: overrides in the scene IR, PAINT registry, exact frame snapshots");
    b1u_scene *s = malloc(sizeof *s), *s2 = malloc(sizeof *s2);
    b1u_scene_from_prompt(s, "an anime school hallway at sunset", 4);
    b1u_param ps[96];
    int n = b1u_paint_params(s, ps, 96);
    CHECK(n >= 25 && b1u_paint_param_known(s, "corr.sun") == 3 && !b1u_paint_param_known(s, "pal.moss"), "corridor registry (%d)", n);
    float sun[3] = {3.0f, 0.5f, 0.2f};
    CHECK(b1u_scene_param_set(s, "corr.sun", 3, sun) == 0, "set param");
    n = b1u_paint_params(s, ps, 96);
    int seen = 0;
    for (int i = 0; i < n; i++)
        if (!strcmp(ps[i].name, "corr.sun")) seen = ps[i].v[0] == 3.0f && ps[i].v[2] == 0.2f;
    CHECK(seen, "override resolved by the registry");
    b1u_buf o;
    b1u_buf_init(&o);
    b1u_scene_write(s, &o);
    b1u_buf_u8(&o, 0);
    char err[256];
    CHECK(b1u_scene_read(s2, (char *)o.data, err, sizeof err) == 0 && s2->nparams == 1 && s2->params[0].v[1] == 0.5f,
          ".b1s param round trip: %s", err);
    b1u_buf_free(&o);
    /* the override reaches the pixels; the same override reproduces them exactly */
    b1u_scene_from_prompt(s2, "an anime school hallway at sunset", 4);
    uint8_t d0[32], d1[32], d2[32];
    const int W = 80, H = 48;
    uint8_t *rgb = malloc(W * H * 3);
    for (int k = 0; k < 3; k++) {
        b1u_engine *e = b1u_engine_new(W, H, 2);
        CHECK(b1u_engine_set_scene(e, k == 0 ? s2 : s, err, sizeof err) == 0, "set scene: %s", err);
        b1u_tpack pk;
        b1u_tpack_init(&pk);
        CHECK(b1u_engine_snapshot(e, 1.5f, 36, &pk, err, sizeof err) == 0, "snapshot: %s", err);
        const b1u_tensor *fr = b1u_tpack_find(&pk, "frame.rgb");
        b1u_engine_render(e, 1.5f, 36, rgb, err, sizeof err);
        CHECK(fr && !memcmp(fr->data, rgb, W * H * 3), "snapshot frame equals render");
        CHECK(b1u_tpack_find(&pk, "plane.13") && b1u_tpack_find(&pk, "param.corr.sun"), "snapshot carries planes + params");
        const b1u_tensor *pr = b1u_tpack_find(&pk, "program.b1x");
        b1u_program p;
        uint8_t pd[32], ed[32];
        CHECK(pr && b1u_program_load(&p, pr->data, b1u_tensor_numel(pr), err, sizeof err) == 0, "embedded program loads: %s", err);
        b1u_program_digest(&p, pd);
        b1u_program_digest(b1u_engine_program(e), ed);
        CHECK(!memcmp(pd, ed, 32), "embedded program digest matches");
        b1u_program_free(&p);
        b1u_sha256_oneshot(rgb, W * H * 3, k == 0 ? d0 : k == 1 ? d1 : d2);
        b1u_tpack_free(&pk);
        b1u_engine_free(e);
    }
    CHECK(memcmp(d0, d1, 32) != 0, "parameter override did not change the frame");
    CHECK(!memcmp(d1, d2, 32), "same overrides gave different frames");
    free(rgb);
    free(s);
    free(s2);
}

static void test_trace(void) {
    section("atom trace: exact per-instruction record, no effect on output");
    /* hand-written program: known values at a known atom */
    const char *src = ".planes 4\nattr r0, 0\nattr r1, 1\nmul r2, r0, #0.5\nadd r3, r2, r1\njnone r3, skip\nsqrt r4, r3\n"
                      "skip:\nstp 0, r4\nhalt\n";
    b1u_program p;
    char err[256];
    CHECK(b1u_assemble(src, &p, err, sizeof err) == 0, "assemble: %s", err);
    b1u_fabric *f = b1u_fabric_new(40, 20, 4, 3);
    b1u_trace tr = {37, 18, 64, 0, 0, malloc(sizeof(b1u_trace_rec) * 64)};
    f->trace = &tr;
    CHECK(b1u_fabric_run(f, &p, err, sizeof err) == 0, "run: %s", err);
    f->trace = NULL;
    CHECK(tr.n == 7, "traced %d records (expected 7)", tr.n);
    float x = 37.5f, y = 18.5f, a = x * 0.5f, s3 = a + y;
    CHECK(tr.rec[0].vd == x && tr.rec[1].vd == y, "attr values");
    CHECK(tr.rec[2].va == x && tr.rec[2].vb == 0.5f && tr.rec[2].vd == a, "mul operands and result");
    CHECK(tr.rec[3].vd == s3 && tr.rec[4].op == B1U_OP_JNONE && tr.rec[4].next == 5, "add result + branch not taken");
    CHECK(tr.rec[5].vd == sqrtf(s3), "sqrt result");
    float pl[800];
    b1u_fabric_read_plane(f, 0, pl);
    CHECK(tr.rec[6].op == B1U_OP_STP && tr.rec[6].vd == pl[18 * 40 + 37], "stp records the plane cell");
    b1u_program_free(&p);
    b1u_fabric_free(f);
    free(tr.rec);
    /* on a real PAINT program: tracing leaves every pixel identical, and the last write to
     * the colour plane matches the plane */
    const int W = 64, H = 40;
    uint8_t *a1 = malloc(W * H * 3), *a2 = malloc(W * H * 3);
    b1u_engine *e = b1u_engine_new(W, H, 3);
    CHECK(b1u_engine_set_prompt(e, "an anime school hallway at sunset", 2, err, sizeof err) == 0, "prompt: %s", err);
    b1u_engine_render(e, 1.0f, 24, a1, err, sizeof err);
    b1u_trace t2 = {41, 17, 1 << 16, 0, 0, malloc(sizeof(b1u_trace_rec) << 16)};
    b1u_engine_fabric(e)->trace = &t2;
    b1u_engine_render(e, 1.0f, 24, a2, err, sizeof err);
    b1u_engine_fabric(e)->trace = NULL;
    CHECK(!memcmp(a1, a2, W * H * 3), "tracing changed the frame");
    CHECK(t2.n > 500 && !t2.dropped, "paint trace length %d", t2.n);
    float *p4 = malloc(sizeof(float) * W * H);
    b1u_fabric_read_plane(b1u_engine_fabric(e), 4, p4);
    int last = -1;
    for (int i = 0; i < t2.n; i++)
        if (t2.rec[i].op == B1U_OP_STP && t2.rec[i].dst == 4) last = i;
    CHECK(last >= 0 && t2.rec[last].vd == p4[17 * W + 41], "last plane-4 write equals plane 4");
    free(p4);
    /* a still at time t is the frame on the scene's own timeline: a 24 fps scene's t=1 is
     * frame 24, not 30 (the HTTP server once assumed 30 and disagreed with the CLI) */
    {
        b1u_engine *e24 = b1u_engine_new(W, H, 1);
        CHECK(b1u_engine_set_prompt(e24, "snowy mountains at dawn", 1, err, sizeof err) == 0, "prompt: %s", err);
        CHECK(b1u_engine_scene(e24)->fps == 24, "snowy mountains is a 24 fps scene (%g)", (double)b1u_engine_scene(e24)->fps);
        CHECK(b1u_engine_frame_at(e24, 1.0f) == 24 && b1u_engine_frame_at(e24, 2.5f) == 60 && b1u_engine_frame_at(e24, 0) == 0,
              "frame_at follows the scene's fps (%d, %d)", b1u_engine_frame_at(e24, 1.0f), b1u_engine_frame_at(e24, 2.5f));
        b1u_engine *e0 = b1u_engine_new(W, H, 1);
        CHECK(b1u_engine_frame_at(e0, 1.0f) == 30, "frame_at without a scene: 30 fps");
        b1u_engine_free(e0);
        b1u_engine_free(e24);
    }
    free(t2.rec);
    free(a1);
    free(a2);
    b1u_engine_free(e);
}

static void test_worlds(void) {
    section("world grammar: prompts compose painted worlds; objects, fights and motion keep their paths");
    b1u_scene *s = malloc(sizeof *s);
    b1u_scene_from_prompt(s, "snowy mountains at dawn", 1);
    CHECK(s->mode == B1U_MODE_PAINT && s->season == B1U_SEASON_WINTER && (s->wfeat & B1U_WF_MOUNTAINS), "snowy mountains -> winter world with ranges");
    b1u_scene_from_prompt(s, "cherry blossoms by a lake", 1);
    CHECK(s->mode == B1U_MODE_PAINT && s->season == B1U_SEASON_SPRING && s->biome == B1U_BIOME_SHORE && (s->wfeat & B1U_WF_WATER),
          "cherry blossoms by a lake -> spring shore");
    b1u_scene_from_prompt(s, "autumn meadow at sunset", 1);
    CHECK(s->mode == B1U_MODE_PAINT && s->season == B1U_SEASON_AUTUMN && s->biome == B1U_BIOME_MEADOW && s->sky == B1U_SKY_SUNSET,
          "autumn meadow at sunset");
    b1u_scene_from_prompt(s, "", 1);
    CHECK(s->mode == B1U_MODE_PAINT, "an empty prompt paints a world, not primitives");
    b1u_scene_from_prompt(s, "a xylophagous quokka", 1);
    CHECK(s->mode == B1U_MODE_PAINT && s->nobjs == 0, "unbound words seed a world instead of a sculpture");
    b1u_scene_from_prompt(s, "golden torus spinning in a studio", 1);
    CHECK(s->mode == B1U_MODE_PAINT && s->nobjs == 0, "explicit objects give a painted scene, never primitives");
    b1u_scene_from_prompt(s, "abstract geometric motion graphics", 1);
    CHECK(s->mode == B1U_MODE_PAINT, "motion-graphics words give a painted scene, never shapes");
    /* different seeds compose different worlds; every world renders thread-invariantly */
    int distinct = 0, prev = -1;
    for (int seed = 1; seed <= 12; seed++) {
        b1u_scene_from_prompt(s, "", (uint64_t)seed);
        int sig = s->biome * 1000 + s->season * 100 + s->wfeat;
        if (sig != prev) distinct++;
        prev = sig;
    }
    CHECK(distinct >= 6, "seeds should compose varied worlds (%d changes in 12)", distinct);
    const char *prompts[3] = {"cherry blossoms by a lake", "snowy mountains at dawn", "autumn meadow at sunset"};
    const int W = 80, H = 48;
    uint8_t *rgb = malloc(W * H * 3);
    char err[256];
    for (int k = 0; k < 3; k++) {
        uint8_t ref[32];
        for (int ti = 0; ti < 2; ti++) {
            b1u_engine *e = b1u_engine_new(W, H, ti ? 5 : 1);
            CHECK(b1u_engine_set_prompt(e, prompts[k], 9, err, sizeof err) == 0, "prompt: %s", err);
            CHECK(b1u_engine_render(e, 2.0f, 48, rgb, err, sizeof err) == 0, "render: %s", err);
            uint8_t d[32];
            b1u_sha256_oneshot(rgb, W * H * 3, d);
            if (ti == 0) memcpy(ref, d, 32);
            else CHECK(!memcmp(ref, d, 32), "'%s' differs across thread counts", prompts[k]);
            b1u_engine_free(e);
        }
    }
    free(rgb);
    free(s);
}

static void test_characters(void) {
    section("generated characters: genome from words + seed, rendered inside painted worlds");
    b1u_scene *s = malloc(sizeof *s);
    b1u_scene_from_prompt(s, "a catgirl with koi pants by a lake", 3);
    CHECK(s->mode == B1U_MODE_PAINT && s->nfigures == 1, "a described character lives in a painted world");
    const b1u_figure_look *L = &s->figs[0];
    int koi = 0, pants = 0;
    for (int g = 0; g < L->ngarm; g++)
        if ((int)L->garm[g].type == B1U_GARM_PANTS) { pants = 1; koi = (int)L->garm[g].pattern == B1U_CPAT_KOI; }
    CHECK(pants && koi && L->ears == B1U_EARS_CAT && L->tail > 0, "koi pants, cat ears and a tail bound from the words");
    b1u_scene_from_prompt(s, "a samurai girl in a cherry blossom forest", 3);
    int robe = 0, skirt = 0;
    for (int g = 0; g < s->figs[0].ngarm; g++) {
        robe |= (int)s->figs[0].garm[g].type == B1U_GARM_ROBE;
        skirt |= (int)s->figs[0].garm[g].type == B1U_GARM_SKIRT;
    }
    CHECK(s->nfigures == 1 && robe && skirt && s->season == B1U_SEASON_SPRING, "samurai girl: one person, kimono + hakama, spring");
    b1u_scene_from_prompt(s, "a red robe", 3);
    CHECK(s->nfigures == 1 && s->figs[0].garm[0].color[0] > 0.6f, "a garment implies a wearer; its colour binds to it");
    /* seeds sample different people */
    int distinct = 0;
    float prev = -1;
    for (int seed = 1; seed <= 8; seed++) {
        b1u_scene_from_prompt(s, "a girl in a meadow", (uint64_t)seed);
        float sig = s->figs[0].hair[0] + s->figs[0].cloth[1] * 3 + s->figs[0].hair_style * 7;
        if (sig != prev) distinct++;
        prev = sig;
    }
    CHECK(distinct >= 6, "seeds should generate varied characters (%d)", distinct);
    /* .b1s keeps the whole genome */
    b1u_scene_from_prompt(s, "a catgirl with koi pants by a lake", 3);
    b1u_buf o;
    b1u_buf_init(&o);
    b1u_scene_write(s, &o);
    b1u_buf_u8(&o, 0);
    b1u_scene *s2 = malloc(sizeof *s2);
    char err[256];
    CHECK(b1u_scene_read(s2, (char *)o.data, err, sizeof err) == 0 && s2->figs[0].ngarm == s->figs[0].ngarm &&
              !memcmp(s2->figs[0].garm, s->figs[0].garm, sizeof s->figs[0].garm) && s2->figs[0].ears == s->figs[0].ears,
          "genome round-trips through .b1s");
    b1u_buf_free(&o);
    /* renders: the character changes the frame; thread counts agree bit for bit */
    const int W = 96, H = 64;
    uint8_t *a = malloc(W * H * 3), *c = malloc(W * H * 3);
    uint8_t ref[32];
    for (int ti = 0; ti < 2; ti++) {
        b1u_engine *e = b1u_engine_new(W, H, ti ? 4 : 1);
        CHECK(b1u_engine_set_scene(e, s, err, sizeof err) == 0, "set scene: %s", err);
        CHECK(b1u_engine_render(e, 2.0f, 48, a, err, sizeof err) == 0, "render: %s", err);
        uint8_t d[32];
        b1u_sha256_oneshot(a, W * H * 3, d);
        if (ti == 0) memcpy(ref, d, 32);
        else CHECK(!memcmp(ref, d, 32), "character world differs across thread counts");
        b1u_engine_free(e);
    }
    s->nfigures = 0;
    b1u_engine *e = b1u_engine_new(W, H, 2);
    b1u_engine_set_scene(e, s, err, sizeof err);
    b1u_engine_render(e, 2.0f, 48, c, err, sizeof err);
    b1u_engine_free(e);
    long diff = 0;
    for (int i = 0; i < W * H * 3; i++) diff += abs((int)a[i] - (int)c[i]);
    CHECK(diff > W * H * 3, "the character should appear in the frame (mean |d| %.2f)", (double)diff / (W * H * 3));
    int nonfinite_rows = 0;
    for (int y = 1; y < H - 1; y++) {
        long r0 = 0, r1 = 0, r2 = 0;
        for (int x = 0; x < W; x++) { r0 += a[((y - 1) * W + x) * 3]; r1 += a[(y * W + x) * 3]; r2 += a[((y + 1) * W + x) * 3]; }
        if (r1 * 10 < (r0 < r2 ? r0 : r2) * 6) nonfinite_rows++;
    }
    CHECK(nonfinite_rows == 0, "no dark streak rows (NaN propagation)");
    free(a);
    free(c);
    free(s);
    free(s2);
}

static void test_smears(void) {
    section("strike smears: fast limbs leave projected trails, idle limbs do not");
    b1u_scene *s = malloc(sizeof *s);
    b1u_scene_from_prompt(s, "two fighters duel in a dojo anime", 5);
    b1u_scene_finalize(s);
    b1u_fabric *f = b1u_fabric_new(64, 36, 4, 1);
    int strikes = 0, frames = 0, bad = 0;
    for (float t = 0.2f; t < 9.5f; t += 0.05f) {
        b1u_animate_3d(s, f, t, frames++);
        for (int i = 0; i < B1U_R3_NTRAIL; i++) {
            const float *T = &f->uniforms[B1U_R3_TRAIL + i * B1U_R3_TRAILSZ];
            float st = T[B1U_R3_TRAILPTS * 2], w = T[B1U_R3_TRAILPTS * 2 + 1];
            if (st > 0.5f) {
                strikes++;
                if (!(w > 0 && w < 1.0f) || fabsf(T[0]) > 6.0f || fabsf(T[1]) > 6.0f) bad++;
            }
            if (!(st >= 0 && st <= 1)) bad++;
        }
    }
    CHECK(strikes > 10, "only %d strong trails over the fight", strikes);
    CHECK(strikes < frames * B1U_R3_NTRAIL / 2, "trails should be occasional (%d of %d)", strikes, frames * B1U_R3_NTRAIL);
    CHECK(bad == 0, "%d malformed trails", bad);
    b1u_fabric_free(f);
    free(s);
}

static void test_finish(void) {
    section("STROKE finish: oil strokes and sketch over any compiler, verified, thread-invariant");
    b1u_scene *s = malloc(sizeof *s);
    b1u_scene_from_prompt(s, "two fighters duel in a dojo oil painting", 3);
    CHECK(s->finish == B1U_FINISH_OIL, "oil painting -> oil finish");
    b1u_scene_from_prompt(s, "a forest path with stone ruins pencil", 3);
    CHECK(s->finish == B1U_FINISH_GRAPHITE && s->mode == B1U_MODE_PAINT, "pencil -> graphite finish over PAINT");
    b1u_scene_from_prompt(s, "a castle sketch", 3);
    CHECK(s->finish == B1U_FINISH_SKETCH && s->style != B1U_STYLE_INK, "sketch draws over a shaded render");
    b1u_buf o;
    b1u_buf_init(&o);
    b1u_scene_write(s, &o);
    b1u_buf_u8(&o, 0);
    b1u_scene *s2 = malloc(sizeof *s2);
    char err[256];
    CHECK(b1u_scene_read(s2, (char *)o.data, err, sizeof err) == 0 && s2->finish == B1U_FINISH_SKETCH, ".b1s finish round trip");
    b1u_buf_free(&o);
    b1u_scene_from_prompt(s, "an anime school hallway at sunset 35mm film", 3);
    CHECK(s->finish == B1U_FINISH_FILM, "35mm film -> film finish");
    const char *prompts[4] = {"two fighters duel in a dojo oil painting", "an anime school hallway at sunset sketch",
                              "abstract geometric motion graphics oil painting", "golden torus spinning in a studio film grain"};
    const int W = 96, H = 56;
    uint8_t *rgb = malloc(W * H * 3), *plain = malloc(W * H * 3);
    for (int k = 0; k < 4; k++) {
        uint8_t ref[32];
        for (int ti = 0; ti < 2; ti++) {
            b1u_engine *e = b1u_engine_new(W, H, ti ? 4 : 1);
            CHECK(b1u_engine_set_prompt(e, prompts[k], 7, err, sizeof err) == 0, "prompt '%s': %s", prompts[k], err);
            const char *fm = b1u_program_get_meta(b1u_engine_program(e), "finish");
            CHECK(fm != NULL, "'%s' carries a finish stage", prompts[k]);
            CHECK(b1u_engine_render(e, 1.5f, 36, rgb, err, sizeof err) == 0, "render: %s", err);
            uint8_t d[32];
            b1u_sha256_oneshot(rgb, W * H * 3, d);
            if (ti == 0) memcpy(ref, d, 32);
            else CHECK(!memcmp(ref, d, 32), "'%s' differs across thread counts", prompts[k]);
            b1u_engine_free(e);
        }
        /* the finish really repaints the frame */
        b1u_scene_from_prompt(s, prompts[k], 7);
        s->finish = B1U_FINISH_NONE;
        b1u_engine *e = b1u_engine_new(W, H, 2);
        CHECK(b1u_engine_set_scene(e, s, err, sizeof err) == 0, "plain: %s", err);
        b1u_engine_render(e, 1.5f, 36, plain, err, sizeof err);
        b1u_engine_free(e);
        long diff = 0;
        for (int i = 0; i < W * H * 3; i++) diff += abs((int)rgb[i] - (int)plain[i]);
        CHECK(diff > (long)W * H * 3 * (k == 3 ? 1 : 4), "'%s' finish barely changed the frame (mean |d| %.2f)", prompts[k],
              (double)diff / (W * H * 3));
    }
    free(rgb);
    free(plain);
    free(s);
    free(s2);
}

static void test_game(void) {
    section("game: deterministic replay");
    char err[256];
    uint8_t d[2][32];
    int scores[2];
    for (int run = 0; run < 2; run++) {
        b1u_game *g = b1u_game_new(9, 160, 90, run ? 3 : 1, err, sizeof err);
        CHECK(g != NULL, "game: %s", err);
        if (!g) return;
        b1u_game_autopilot(g, 1);
        uint8_t *rgb = malloc(160 * 90 * 3);
        b1u_sha256 h;
        b1u_sha256_init(&h);
        for (int f = 0; f < 90; f++) {
            b1u_game_step(g, 1.0f / 30.0f);
            b1u_game_render(g, rgb, err, sizeof err);
            b1u_sha256_update(&h, rgb, 160 * 90 * 3);
        }
        b1u_sha256_final(&h, d[run]);
        b1u_game_status st;
        b1u_game_status_get(g, &st);
        scores[run] = st.score;
        CHECK(st.z > -1200.0f + 10.0f || st.deaths >= 0, "player moved");
        free(rgb);
        b1u_game_free(g);
    }
    CHECK(!memcmp(d[0], d[1], 32) && scores[0] == scores[1], "replay differs (1 vs 3 threads)");
}

/* SYNTH: learn a corpus from frames B1U itself rendered, then generate from it */
static int write_png(const char *path, const uint8_t *rgb, int w, int h) {
    b1u_buf pb;
    b1u_buf_init(&pb);
    b1u_png_encode(rgb, w, h, 3, 6, NULL, 0, &pb);
    int rc = b1u_write_file(path, pb.data, pb.len);
    b1u_buf_free(&pb);
    return rc;
}

static void test_synth(void) {
    section("synth: corpus learning + PatchMatch generation on the fabric");
    char err[256] = {0};
    const int W = 192, H = 108;
    /* corpus: two painted worlds (PNG, so no external decoder is involved) */
    const char *srcp[2] = {"a forest path with stone ruins", "snowy mountains over a lake"};
    char paths[2][128];
    uint8_t *rgb = malloc((size_t)W * H * 3);
    for (int i = 0; i < 2; i++) {
        b1u_engine *e = b1u_engine_new(W, H, 0);
        CHECK(b1u_engine_set_prompt(e, srcp[i], 11 + i, err, sizeof err) == 0, "corpus prompt: %s", err);
        b1u_engine_render(e, 0.5f, 0, rgb, err, sizeof err);
        snprintf(paths[i], sizeof paths[i], "%s/b1u-synth-%d-%d.png", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp", (int)getpid(), i);
        CHECK(write_png(paths[i], rgb, W, H) == 0, "write corpus png");
        b1u_engine_free(e);
    }
    const char *pp[2] = {paths[0], paths[1]};
    const char *tags[2] = {"forest ruins path stone", "mountains lake snow"};
    b1u_tpack pk;
    b1u_tpack_init(&pk);
    int rc = b1u_corpus_learn(pp, tags, 2, W, H, 0.5f, 0, &pk, err, sizeof err);
    CHECK(rc == 0, "learn: %s", err);
    const b1u_tensor *fr = b1u_tpack_find(&pk, "frames"), *sj = b1u_tpack_find(&pk, "subject");
    CHECK(fr && fr->rank == 4 && fr->shape[0] == 2 && fr->shape[1] == (uint32_t)H && fr->shape[2] == (uint32_t)W, "frames tensor shape");
    CHECK(sj && sj->rank == 3 && sj->shape[0] == 2, "subject tensor present");
    char tv[128];
    CHECK(b1u_meta_get(pk.meta, "tags.0", tv, sizeof tv) && !strcmp(tv, tags[0]), "captions stored");
    /* sealed round trip */
    b1u_buf wb;
    b1u_buf_init(&wb);
    b1u_tpack_write(&pk, &wb);
    b1u_tpack pk2;
    b1u_tpack_init(&pk2);
    CHECK(b1u_tpack_read(&pk2, wb.data, wb.len, err, sizeof err) == 0, "corpus reload: %s", err);
    wb.data[wb.len / 2] ^= 1;
    b1u_tpack pk3;
    b1u_tpack_init(&pk3);
    CHECK(b1u_tpack_read(&pk3, wb.data, wb.len, err, sizeof err) != 0, "flipped corpus bit accepted");
    b1u_tpack_free(&pk3);
    b1u_buf_free(&wb);
    /* guide: a different world */
    b1u_engine *eg = b1u_engine_new(W, H, 0);
    b1u_engine_set_prompt(eg, "a forest glade with old ruins in autumn", 5, err, sizeof err);
    uint8_t *guide = malloc((size_t)W * H * 3);
    b1u_engine_render(eg, 1.0f, 0, guide, err, sizeof err);
    uint8_t *out[2];
    b1u_synth_stats st[2];
    for (int run = 0; run < 2; run++) {
        b1u_synth_opts o;
        b1u_synth_defaults(&o);
        o.k = 2;
        o.threads = run ? 4 : 1;
        o.sharp = 1e6f; /* each atom shows its own match: pixels are exact corpus pixels */
        o.grade = 0.0f;
        b1u_synth *s = b1u_synth_new(&pk2, &o, err, sizeof err);
        CHECK(s != NULL, "synth_new: %s", err);
        if (!s) return;
        b1u_synth_set_prompt(s, "a forest glade with old ruins in autumn");
        out[run] = malloc((size_t)W * H * 3);
        CHECK(b1u_synth_frame(s, guide, NULL, W, H, out[run], 0, err, sizeof err) == 0, "synth_frame: %s", err);
        b1u_synth_get_stats(s, &st[run]);
        /* continuing the field (video) works and stays finite */
        uint8_t *o2 = malloc((size_t)W * H * 3);
        CHECK(b1u_synth_frame(s, guide, NULL, W, H, o2, 1, err, sizeof err) == 0, "continue: %s", err);
        free(o2);
        b1u_synth_free(s);
    }
    CHECK(!memcmp(out[0], out[1], (size_t)W * H * 3), "synth output differs between 1 and 4 threads");
    CHECK(st[0].mean_err == st[0].mean_err && st[0].mean_err >= 0, "match error is finite");
    CHECK(st[0].coherence > 0.05, "field has coherent regions (%.3f)", st[0].coherence);
    CHECK(st[0].levels >= 1 && st[0].lane_ops > 0, "ran on the fabric");
    /* the caption ranked the forest frame first */
    CHECK(st[0].chosen[0] == 0, "caption ranking chose frame %d", st[0].chosen[0]);
    /* provenance: every generated pixel is a pixel of the learned corpus (in its own colour space,
     * before grading) */
    {
        uint8_t *seen = calloc(1 << 21, 1); /* 24-bit colour set */
        const uint8_t *cp = fr->data;
        for (size_t i = 0; i < (size_t)2 * W * H; i++) {
            uint32_t c = (uint32_t)cp[i * 3] << 16 | (uint32_t)cp[i * 3 + 1] << 8 | cp[i * 3 + 2];
            seen[c >> 3] |= (uint8_t)(1u << (c & 7));
        }
        size_t miss = 0;
        for (size_t i = 0; i < (size_t)W * H; i++) {
            uint32_t c = (uint32_t)out[0][i * 3] << 16 | (uint32_t)out[0][i * 3 + 1] << 8 | out[0][i * 3 + 2];
            if (!(seen[c >> 3] & (1u << (c & 7)))) miss++;
        }
        CHECK(miss == 0, "%zu generated pixels are not corpus pixels", miss);
        free(seen);
    }
    size_t diff = 0;
    for (size_t i = 0; i < (size_t)W * H * 3; i++) diff += out[0][i] != guide[i];
    CHECK(diff > (size_t)W * H, "output is not the guide");
    /* a shared view seeded per request renders as a synthesiser built with that seed (the
     * server's request = the CLI's render), also when the view already built a frame */
    {
        b1u_synth_opts o;
        b1u_synth_defaults(&o);
        o.k = 2;
        o.seed = 7;
        b1u_synth *ref = b1u_synth_new(&pk2, &o, err, sizeof err);
        o.seed = 1;
        b1u_synth *proto = b1u_synth_new(&pk2, &o, err, sizeof err);
        b1u_synth *view = b1u_synth_share(proto);
        const char *pr = "a forest glade with old ruins in autumn";
        b1u_synth_set_prompt(ref, pr);
        b1u_synth_set_prompt(view, pr);
        uint8_t *a = malloc((size_t)W * H * 3), *b = malloc((size_t)W * H * 3), *c = malloc((size_t)W * H * 3);
        b1u_synth_frame(ref, guide, NULL, W, H, a, 0, err, sizeof err);
        b1u_synth_frame(view, guide, NULL, W, H, c, 0, err, sizeof err); /* seed 1, built */
        b1u_synth_set_seed(view, 7);
        b1u_synth_frame(view, guide, NULL, W, H, b, 0, err, sizeof err);
        CHECK(!memcmp(a, b, (size_t)W * H * 3), "a shared view seeded 7 differs from a synthesiser built with seed 7");
        CHECK(memcmp(a, c, (size_t)W * H * 3), "the synth seed has no effect on the frame");
        CHECK(b1u_synth_seed_for(0) == 1 && b1u_synth_seed_for(9) == 9, "synth seed for a render seed");
        free(a);
        free(b);
        free(c);
        b1u_synth_free(view);
        b1u_synth_free(proto);
        b1u_synth_free(ref);
    }
    /* engine post stage */
    {
        b1u_synth_opts o;
        b1u_synth_defaults(&o);
        o.k = 2;
        b1u_synth *s = b1u_synth_new(&pk2, &o, err, sizeof err);
        uint8_t *a = malloc((size_t)W * H * 3);
        b1u_engine_set_post(eg, b1u_synth_post, s);
        CHECK(b1u_engine_render(eg, 1.0f, 0, a, err, sizeof err) == 0, "render with post: %s", err);
        CHECK(memcmp(a, guide, (size_t)W * H * 3) != 0, "post stage changed the frame");
        b1u_engine_set_post(eg, NULL, NULL);
        free(a);
        b1u_synth_free(s);
    }
    b1u_engine_free(eg);
    free(out[0]);
    free(out[1]);
    free(guide);
    free(rgb);
    b1u_tpack_free(&pk);
    b1u_tpack_free(&pk2);
    remove(paths[0]);
    remove(paths[1]);

    /* subject maps: a red figure moving against a textured world the camera pans across */
    {
        const int w = 160, h = 96, nf = 3;
        uint8_t *fr = malloc((size_t)nf * w * h * 3);
        int src3[3] = {0, 0, 0};
        for (int f = 0; f < nf; f++)
            for (int y = 0; y < h; y++)
                for (int x = 0; x < w; x++) {
                    uint8_t *px = fr + (((size_t)f * h + y) * w + x) * 3;
                    float n = b1u_hash2f(7, (float)((x + 6 * f) / 3), (float)(y / 3)); /* world, panning 6 px/frame */
                    px[0] = (uint8_t)(40 + 60 * n);
                    px[1] = (uint8_t)(110 + 70 * n);
                    px[2] = (uint8_t)(60 + 40 * n);
                    int fx = 50 + 14 * f, fy = 30; /* the figure moves its own way */
                    if (x >= fx && x < fx + 22 && y >= fy && y < fy + 44) {
                        int edge = x == fx || x == fx + 21 || y == fy || y == fy + 43;
                        px[0] = edge ? 20 : 200;
                        px[1] = edge ? 10 : 30;
                        px[2] = edge ? 15 : 40;
                    }
                }
        float *sm = malloc(sizeof(float) * w * h);
        b1u_synth_subject_map(fr, src3, nf, 1, w, h, sm);
        double in = 0, outv = 0;
        int ni = 0, no = 0;
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                int fx = 64;
                if (x >= fx + 3 && x < fx + 19 && y >= 33 && y < 71) { in += sm[y * w + x]; ni++; }
                else if (x < fx - 12 || x > fx + 34 || y > 86) { outv += sm[y * w + x]; no++; }
            }
        in /= ni;
        outv /= no;
        CHECK(in > 0.5 && outv < 0.15, "subject map: figure %.2f, world %.2f", in, outv);
        free(sm);
        free(fr);
    }
    /* characters: a corpus character lands on B1U's figure, whole, in its own colours */
    {
        const int w = 192, h = 108;
        b1u_tpack cp;
        b1u_tpack_init(&cp);
        const int nfr = 4; /* frame 0: the world; frames 1-3: one clip of a red figure stepping right */
        uint32_t s4[4] = {nfr, (uint32_t)h, (uint32_t)w, 3}, s3[3] = {nfr, (uint32_t)h, (uint32_t)w}, s2[2] = {nfr, 2};
        b1u_tensor *fr = b1u_tpack_add(&cp, "frames", B1U_DT_U8, 4, s4);
        b1u_tensor *sj = b1u_tpack_add(&cp, "subject", B1U_DT_U8, 3, s3);
        b1u_tensor *so = b1u_tpack_add(&cp, "source", B1U_DT_I32, 2, s2);
        fr->qscale = sj->qscale = 1.0f / 255.0f;
        uint8_t *F = fr->data, *S = sj->data;
        for (int f = 0; f < nfr; f++)
            for (int y = 0; y < h; y++)
                for (int x = 0; x < w; x++) {
                    size_t i = ((size_t)f * h + y) * w + x;
                    float n = b1u_hash2f(3 + f, (float)(x / 2), (float)(y / 2));
                    F[i * 3] = (uint8_t)(50 + 40 * n);
                    F[i * 3 + 1] = (uint8_t)(120 + 60 * n);
                    F[i * 3 + 2] = (uint8_t)(70 + 40 * n);
                    S[i] = 0;
                    int fx0 = 74 + 6 * f;
                    if (f >= 1 && x >= fx0 && x < fx0 + 30 && y >= 20 && y < 90) { /* a red figure, drawn */
                        F[i * 3] = 220;
                        F[i * 3 + 1] = (uint8_t)(30 + 10 * n);
                        F[i * 3 + 2] = 40;
                        S[i] = 255;
                    }
                }
        int32_t *SO = so->data;
        for (int f = 0; f < nfr; f++) {
            SO[f * 2] = f ? 1 : 0;
            SO[f * 2 + 1] = f ? (f - 1) * 250 : 0;
        }
        b1u_tpack_meta(&cp, "every_sec", "0.25");
        b1u_tpack_meta(&cp, "tags.0", "forest trees");
        b1u_tpack_meta(&cp, "tags.1", "girl red fighter");
        b1u_engine *ec = b1u_engine_new(w, h, 0);
        CHECK(b1u_engine_set_prompt(ec, "a girl in a red kimono standing in a forest", 4, err, sizeof err) == 0, "char prompt: %s", err);
        uint8_t *g = malloc((size_t)w * h * 3), *o = malloc((size_t)w * h * 3);
        b1u_engine_render(ec, 1.0f, 0, g, err, sizeof err);
        const float *sub = b1u_engine_fabric(ec)->planes[B1U_PL_SUBJECT];
        b1u_synth_opts so2;
        b1u_synth_defaults(&so2);
        so2.k = 3;
        b1u_synth *sy = b1u_synth_new(&cp, &so2, err, sizeof err);
        CHECK(sy != NULL, "char synth: %s", err);
        if (sy) {
            b1u_synth_set_prompt(sy, "a girl in a red kimono standing in a forest");
            CHECK(b1u_synth_frame(sy, g, sub, w, h, o, 0, err, sizeof err) == 0, "char frame: %s", err);
            b1u_synth_stats st2;
            b1u_synth_get_stats(sy, &st2);
            CHECK(st2.nsubj >= 1, "a subject slot was used (%d)", st2.nsubj);
            /* on B1U's figure, the output is the corpus character's red */
            int nf = 0, red = 0;
            for (int i = 0; i < w * h; i++)
                if (sub[i] > 0.5f) {
                    nf++;
                    red += o[i * 3] > 150 && o[i * 3 + 1] < 110 && o[i * 3 + 2] < 120;
                }
            CHECK(nf > 20 && red > nf / 2, "figure region is the corpus character (%d of %d red)", red, nf);
            /* and it follows the figure through continued frames, stepping through its own clip
             * as time advances (direct API: b1u_synth_set_time) */
            int first = st2.chosen[st2.k - 1], moved = 0;
            for (int f = 1; f < 4; f++) {
                b1u_synth_set_time(sy, 0.3f * f);
                b1u_engine_render(ec, 1.0f + f / 12.0f, f, g, err, sizeof err);
                CHECK(b1u_synth_frame(sy, g, sub, w, h, o, 1, err, sizeof err) == 0, "char continue: %s", err);
                b1u_synth_stats st3;
                b1u_synth_get_stats(sy, &st3);
                moved |= st3.chosen[st3.k - 1] != first;
            }
            CHECK(moved, "the character steps through its clip as time advances (stayed on frame %d)", first);
            /* when B1U's figure leaves the frame, its corpus character leaves too (no ghost) */
            {
                float *none = calloc((size_t)w * h, sizeof(float));
                int fx0 = w, fy0 = h, fx1 = 0, fy1 = 0;
                for (int y = 0; y < h; y++)
                    for (int x = 0; x < w; x++)
                        if (sub[y * w + x] > 0.5f) {
                            if (x < fx0) fx0 = x;
                            if (x > fx1) fx1 = x;
                            if (y < fy0) fy0 = y;
                            if (y > fy1) fy1 = y;
                        }
                b1u_synth_set_time(sy, 1.2f);
                CHECK(b1u_synth_frame(sy, g, none, w, h, o, 1, err, sizeof err) == 0, "figure gone: %s", err);
                int nb = 0, rb = 0;
                for (int y = fy0; y <= fy1; y++)
                    for (int x = fx0; x <= fx1; x++) {
                        nb++;
                        rb += o[(y * w + x) * 3] > 150 && o[(y * w + x) * 3 + 1] < 110 && o[(y * w + x) * 3 + 2] < 120;
                    }
                CHECK(nb > 0 && rb * 5 < nb, "a figure that left the frame leaves no ghost (%d of %d red)", rb, nb);
                free(none);
            }
            b1u_synth_free(sy);
        }
        free(g);
        free(o);
        b1u_engine_free(ec);
        b1u_tpack_free(&cp);
    }
    /* fighters write the subject mask that the post stage receives */
    {
        b1u_engine *ef = b1u_engine_new(160, 90, 0);
        CHECK(b1u_engine_set_prompt(ef, "two fighters duel in a dojo anime", 3, err, sizeof err) == 0, "fight prompt: %s", err);
        double best = 0;
        for (int k = 0; k < 6; k++) {
            b1u_engine_render(ef, 0.6f * k, k, NULL, err, sizeof err);
            const float *pl = b1u_engine_fabric(ef)->planes[B1U_PL_SUBJECT];
            double c = 0;
            for (int i = 0; i < 160 * 90; i++) c += pl[i] > 0.5f;
            if (c / (160 * 90) > best) best = c / (160 * 90);
        }
        CHECK(best > 0.01, "fighters cover %.3f of the subject plane", best);
        b1u_engine_free(ef);
    }
}

/* concurrency: what the server and the Java binding do from many threads at once must give
 * exactly the serial result. Two races found this way: a numeral in a prompt was returned
 * in one shared static (another thread's "3" could replace this thread's "5"), and the GIF
 * quantizer sorted through a global channel index (concurrent encodes changed each other's
 * palettes). */
#define CONC_THREADS 8
#define CONC_ITERS 200
static const char *conc_prompts[4] = {"5 golden spheres on a marble floor", "3 red cubes in a desert at noon",
                                      "12 glass rings floating in space", "7 stone pillars in a misty forest"};
static uint8_t conc_scene_ref[4][32], conc_gif_ref[2][32];
static uint8_t *conc_frames[2];
enum { CW = 96, CH = 54 };

static void conc_scene_digest(const char *prompt, uint8_t out[32]) {
    b1u_scene *sc = malloc(sizeof *sc);
    b1u_scene_from_prompt(sc, prompt, 1);
    b1u_scene_finalize(sc);
    b1u_buf b;
    b1u_buf_init(&b);
    b1u_scene_write(sc, &b);
    b1u_sha256_oneshot(b.data, b.len, out);
    b1u_buf_free(&b);
    free(sc);
}

static void conc_gif_digest(const uint8_t *frames, uint8_t out[32]) {
    b1u_buf b;
    b1u_buf_init(&b);
    b1u_gif *g = b1u_gif_begin(&b, CW, CH, 1);
    for (int f = 0; f < 3; f++) b1u_gif_frame(g, frames + (size_t)f * CW * CH * 3, 10);
    b1u_gif_end(g);
    b1u_sha256_oneshot(b.data, b.len, out);
    b1u_buf_free(&b);
}

typedef struct {
    int id, bad_scene, bad_gif;
} conc_arg;

static void *conc_worker(void *u) {
    conc_arg *a = u;
    for (int it = 0; it < CONC_ITERS; it++) {
        uint8_t d[32];
        int k = (a->id + it) % 4;
        conc_scene_digest(conc_prompts[k], d);
        a->bad_scene += memcmp(d, conc_scene_ref[k], 32) != 0;
        if (it % 8 == 0) {
            conc_gif_digest(conc_frames[it / 8 % 2], d);
            a->bad_gif += memcmp(d, conc_gif_ref[it / 8 % 2], 32) != 0;
        }
    }
    return NULL;
}

typedef struct {
    b1u_ffi_corpus *corpus;
    int w, h;
    const char *prompt;
    uint64_t seed;
    uint8_t *out;
    int rc;
    pthread_barrier_t *attached; /* every engine has attached: the owner may release its reference */
} ffi_job;

/* one engine on the shared corpus: attach (taking its own reference), render, free */
static void *ffi_render_job(void *arg) {
    ffi_job *j = arg;
    char err[256];
    b1u_ffi_engine *e = b1u_ffi_engine_new(j->w, j->h, 1, err, sizeof err);
    j->rc = !e || b1u_ffi_engine_prompt(e, j->prompt, j->seed, err, sizeof err) || b1u_ffi_engine_attach(e, j->corpus, err, sizeof err);
    if (j->attached) pthread_barrier_wait(j->attached);
    if (!j->rc)
        j->rc = b1u_ffi_engine_render(e, 1.0f, b1u_ffi_engine_frame_at(e, 1.0f), j->out, (size_t)j->w * j->h * 3, err, sizeof err);
    b1u_ffi_engine_free(e); /* the last engine to go frees the corpus */
    return NULL;
}

/* the flat ABI (b1u/ffi.h) every foreign binding uses: it must give the pixels of the C
 * pipeline the CLI runs, and keep its corpus alive for as long as any engine uses it */
static void test_ffi(void) {
    section("ffi: the flat C ABI of the C#, Dart and Swift bindings");
    char err[256] = "";
    const int W = 160, H = 90;
    const size_t N = (size_t)W * H * 3;

    /* options as the CLI spells them, parsed by the library for the CLI and the bindings alike */
    b1u_synth_opts d, o;
    b1u_synth_defaults(&d);
    o = d;
    CHECK(b1u_synth_opts_parse(&o, NULL, err, sizeof err) == 0 && b1u_synth_opts_parse(&o, " \n", err, sizeof err) == 0 &&
              !memcmp(&o, &d, sizeof o), "no options leave the defaults");
    CHECK(b1u_synth_opts_parse(&o, "--k 2 --grade 0 --coherence 0.45\t--fill-holes --plate 0.6 --iters 2.9", err, sizeof err) == 0 &&
              o.k == 2 && o.grade == 0 && o.coherence == 0.45f && o.fill_holes == 1 && o.plate == 0.6f && o.rounds == 2,
          "options parse as the CLI reads them (integers truncate): %s", err);
    CHECK(b1u_synth_opts_parse(&o, "--plate auto", err, sizeof err) == 0 && o.plate == -1.0f, "--plate auto");
    CHECK(b1u_synth_opts_parse(&o, "--k 0", err, sizeof err) && !strcmp(err, "--k expects a number in [1, 16], got '0'"),
          "out-of-range message: %s", err);
    CHECK(b1u_synth_opts_parse(&o, "--coherence", err, sizeof err) && strstr(err, "missing value"), "missing value: %s", err);
    CHECK(b1u_synth_opts_parse(&o, "--k 2 -w 3", err, sizeof err) && strstr(err, "-w"), "unknown option: %s", err);
    CHECK(b1u_synth_opt_arity("--k") == 1 && b1u_synth_opt_arity("--fill-holes") == 0 && b1u_synth_opt_arity("--seed") == -1,
          "option arity");

    CHECK(b1u_ffi_abi() == B1U_FFI_ABI && !strcmp(b1u_ffi_version(), B1U_VERSION_STRING), "abi and version");
    CHECK(b1u_ffi_engine_new(0, 90, 1, err, sizeof err) == NULL && strstr(err, "0x90"), "invalid size refused: %s", err);
    CHECK(b1u_ffi_engine_new(-1, 90, 1, NULL, 0) == NULL, "a NULL error buffer is allowed");

    /* a prompt renders what b1u_engine renders, and a scene what its prompt renders */
    const char *pr = "a forest glade with old ruins in autumn";
    uint8_t *a = malloc(N), *b = malloc(N), *c = malloc(N);
    b1u_engine *ref = b1u_engine_new(W, H, 2);
    b1u_engine_set_prompt(ref, pr, 5, err, sizeof err);
    b1u_engine_render(ref, 1.0f, b1u_engine_frame_at(ref, 1.0f), a, err, sizeof err);
    b1u_ffi_engine *fe = b1u_ffi_engine_new(W, H, 3, err, sizeof err);
    CHECK(fe && b1u_ffi_engine_width(fe) == W && b1u_ffi_engine_height(fe) == H, "engine: %s", err);
    CHECK(b1u_ffi_engine_prompt(fe, pr, 5, err, sizeof err) == 0, "prompt: %s", err);
    CHECK(b1u_ffi_engine_frame_at(fe, 1.0f) == b1u_engine_frame_at(ref, 1.0f), "frame_at");
    CHECK(b1u_ffi_engine_render(fe, 1.0f, b1u_ffi_engine_frame_at(fe, 1.0f), b, N, err, sizeof err) == 0 && !memcmp(a, b, N),
          "ffi render = engine render");
    CHECK(b1u_ffi_engine_render(fe, 1.0f, 0, b, N - 1, err, sizeof err) && strstr(err, "buffer"), "short buffer refused: %s", err);
    char *b1s = b1u_ffi_engine_scene_text(fe);
    b1u_ffi_engine *fs = b1u_ffi_engine_new(W, H, 1, err, sizeof err);
    CHECK(b1s && b1u_ffi_engine_scene(fs, b1s, err, sizeof err) == 0, "scene: %s", err);
    char *b1s2 = b1u_ffi_engine_scene_text(fs);
    CHECK(b1s2 && !strcmp(b1s, b1s2), "scene text round-trips");
    b1u_ffi_engine_render(fs, 1.0f, b1u_ffi_engine_frame_at(fs, 1.0f), c, N, err, sizeof err);
    CHECK(!memcmp(a, c, N), "a scene renders as the prompt it came from");
    CHECK(b1u_ffi_engine_scene(fs, "b1u-scene 1\nno_such_field 3\n", err, sizeof err) && err[0], "a bad scene is an error");
    b1u_ffi_free(b1s);
    b1u_ffi_free(b1s2);

    /* a corpus file, learned from two renders */
    char dir[200], paths[2][256], cpath[256];
    snprintf(dir, sizeof dir, "%s", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
    const char *srcp[2] = {"a forest path with stone ruins", "snowy mountains over a lake"};
    for (int i = 0; i < 2; i++) {
        b1u_engine *e = b1u_engine_new(W, H, 0);
        b1u_engine_set_prompt(e, srcp[i], 11 + i, err, sizeof err);
        b1u_engine_render(e, 0.5f, 0, c, err, sizeof err);
        snprintf(paths[i], sizeof paths[i], "%s/b1u-ffi-%d-%d.png", dir, (int)getpid(), i);
        write_png(paths[i], c, W, H);
        b1u_engine_free(e);
    }
    const char *pp[2] = {paths[0], paths[1]}, *tags[2] = {"forest ruins path stone", "mountains lake snow"};
    b1u_tpack pk;
    b1u_tpack_init(&pk);
    CHECK(b1u_corpus_learn(pp, tags, 2, W, H, 0.5f, 0, &pk, err, sizeof err) == 0, "learn: %s", err);
    b1u_buf wb;
    b1u_buf_init(&wb);
    b1u_tpack_write(&pk, &wb);
    snprintf(cpath, sizeof cpath, "%s/b1u-ffi-%d.b1w", dir, (int)getpid());
    b1u_write_file(cpath, wb.data, wb.len);
    b1u_buf_free(&wb);

    /* the CLI's pipeline for `render pr --seed 5 --corpus c --k 2 --grade 0`: a synthesiser
     * built with the request's seed, ranked by the prompt, as the engine's post stage */
    b1u_synth_defaults(&o);
    o.k = 2;
    o.grade = 0;
    o.seed = b1u_synth_seed_for(5);
    b1u_synth *cs = b1u_synth_new(&pk, &o, err, sizeof err);
    b1u_synth_set_prompt(cs, pr);
    b1u_engine_set_post_owned(ref, b1u_synth_post, cs, b1u_synth_free_void);
    b1u_engine_render(ref, 1.0f, b1u_engine_frame_at(ref, 1.0f), a, err, sizeof err);
    b1u_tpack_free(&pk);

    CHECK(b1u_ffi_corpus_load(cpath, "--k 2 --bogus", err, sizeof err) == NULL && strstr(err, "--bogus"), "bad options: %s", err);
    char missing[300];
    snprintf(missing, sizeof missing, "%s/b1u-ffi-missing.b1w", dir);
    CHECK(b1u_ffi_corpus_load(missing, NULL, err, sizeof err) == NULL && strstr(err, "b1u-ffi-missing"), "missing corpus: %s", err);
    b1u_ffi_corpus *corp = b1u_ffi_corpus_load(cpath, "--k 2 --grade 0 --threads 2", err, sizeof err);
    CHECK(corp != NULL, "corpus: %s", err);
    double st[4];
    CHECK(b1u_ffi_engine_synth_stats(fe, st) == -1, "no statistics without a corpus");
    CHECK(b1u_ffi_engine_attach(fe, corp, err, sizeof err) == 0, "attach: %s", err);
    b1u_ffi_engine_render(fe, 1.0f, b1u_ffi_engine_frame_at(fe, 1.0f), b, N, err, sizeof err);
    CHECK(!memcmp(a, b, N), "ffi synth render = the CLI's synth pipeline");
    CHECK(b1u_ffi_engine_synth_stats(fe, st) == 0 && st[0] >= 0 && st[1] > 0 && st[3] > 0, "statistics");

    /* re-targeting: a new prompt and seed on an attached engine = a fresh engine */
    b1u_ffi_engine *f2 = b1u_ffi_engine_new(W, H, 2, err, sizeof err);
    b1u_ffi_engine_prompt(f2, "neon city at night", 2, err, sizeof err);
    b1u_ffi_engine_attach(f2, corp, err, sizeof err);
    b1u_ffi_engine_render(f2, 0.5f, b1u_ffi_engine_frame_at(f2, 0.5f), c, N, err, sizeof err);
    b1u_ffi_engine_prompt(f2, pr, 5, err, sizeof err);
    b1u_ffi_engine_render(f2, 1.0f, b1u_ffi_engine_frame_at(f2, 1.0f), c, N, err, sizeof err);
    CHECK(!memcmp(a, c, N), "re-targeted engine = fresh engine");

    /* lifetimes: re-attaching the same corpus keeps it; released, it lives while engines use it */
    CHECK(b1u_ffi_engine_attach(f2, corp, err, sizeof err) == 0, "re-attach the same corpus");
    b1u_ffi_corpus_release(corp);
    b1u_ffi_engine_render(f2, 1.0f, b1u_ffi_engine_frame_at(f2, 1.0f), c, N, err, sizeof err);
    CHECK(!memcmp(a, c, N), "a released corpus still serves its engines");
    b1u_ffi_engine_free(f2);
    b1u_ffi_engine_render(fe, 1.0f, b1u_ffi_engine_frame_at(fe, 1.0f), b, N, err, sizeof err);
    CHECK(!memcmp(a, b, N), "the corpus outlives one of its engines");
    b1u_ffi_engine_detach(fe);
    CHECK(b1u_ffi_engine_synth_stats(fe, st) == -1, "detached");
    b1u_engine_set_post_owned(ref, NULL, NULL, NULL);
    b1u_engine_render(ref, 1.0f, b1u_engine_frame_at(ref, 1.0f), a, err, sizeof err);
    b1u_ffi_engine_render(fe, 1.0f, b1u_ffi_engine_frame_at(fe, 1.0f), b, N, err, sizeof err);
    CHECK(!memcmp(a, b, N), "a detached engine renders without the corpus");

    /* PNG in memory decodes back to the same pixels */
    uint8_t *png = NULL, *rgba = NULL;
    size_t plen = 0;
    int pw = 0, ph = 0;
    CHECK(b1u_ffi_png(b, W, H, &png, &plen, err, sizeof err) == 0 && b1u_png_decode(png, plen, &rgba, &pw, &ph) == 0 && pw == W && ph == H,
          "png: %s", err);
    int same = rgba != NULL;
    for (size_t i = 0; same && i < (size_t)W * H; i++) same = !memcmp(b + i * 3, rgba + i * 4, 3);
    CHECK(same, "png round trip");
    b1u_ffi_free(png);
    free(rgba);

    /* 8 threads attach one corpus while this thread drops its own reference: the corpus is
     * freed by whichever thread detaches last (atomic reference count; run under TSan) */
    {
        enum { NT = 8 };
        ffi_job jobs[NT];
        pthread_t th[NT];
        b1u_ffi_corpus *shared = b1u_ffi_corpus_load(cpath, "--k 2 --grade 0", err, sizeof err);
        CHECK(shared != NULL, "corpus: %s", err);
        uint8_t *want = malloc(N);
        ffi_job serial = {shared, W, H, pr, 5, want, 0, NULL};
        ffi_render_job(&serial);
        pthread_barrier_t attached;
        pthread_barrier_init(&attached, NULL, NT + 1);
        for (int i = 0; i < NT; i++) {
            jobs[i] = (ffi_job){shared, W, H, pr, 5, malloc(N), 0, &attached};
            pthread_create(&th[i], NULL, ffi_render_job, &jobs[i]);
        }
        pthread_barrier_wait(&attached);
        b1u_ffi_corpus_release(shared); /* while the threads render: their engines keep it alive */
        int ok = 1;
        for (int i = 0; i < NT; i++) {
            pthread_join(th[i], NULL);
            ok &= jobs[i].rc == 0 && !memcmp(jobs[i].out, want, N);
            free(jobs[i].out);
        }
        CHECK(serial.rc == 0 && ok, "8 threads over one corpus, released mid-flight = the serial render");
        pthread_barrier_destroy(&attached);
        free(want);
    }

    b1u_ffi_engine_free(fe);
    b1u_ffi_engine_free(fs);
    b1u_ffi_engine_free(NULL);
    b1u_ffi_corpus_release(NULL);
    b1u_engine_free(ref);
    unlink(paths[0]);
    unlink(paths[1]);
    unlink(cpath);
    free(a);
    free(b);
    free(c);
}

static void test_concurrency(void) {
    fprintf(stderr, "[concurrency: %d threads compiling prompts and encoding GIFs = the serial results]\n", CONC_THREADS);
    char err[256];
    for (int k = 0; k < 4; k++) conc_scene_digest(conc_prompts[k], conc_scene_ref[k]);
    for (int v = 0; v < 2; v++) {
        conc_frames[v] = malloc((size_t)3 * CW * CH * 3);
        b1u_engine *e = b1u_engine_new(CW, CH, 1);
        b1u_engine_set_prompt(e, v ? "neon city at night" : "an anime school hallway at sunset", 2, err, sizeof err);
        for (int f = 0; f < 3; f++) b1u_engine_render(e, f / 8.0f, f, conc_frames[v] + (size_t)f * CW * CH * 3, err, sizeof err);
        b1u_engine_free(e);
        conc_gif_digest(conc_frames[v], conc_gif_ref[v]);
    }
    /* the numerals reach the scene: 5 and 3 objects differ */
    CHECK(memcmp(conc_scene_ref[0], conc_scene_ref[1], 32) != 0, "numeral prompts compile alike");
    pthread_t th[CONC_THREADS];
    conc_arg args[CONC_THREADS];
    for (int i = 0; i < CONC_THREADS; i++) {
        args[i] = (conc_arg){i, 0, 0};
        pthread_create(&th[i], NULL, conc_worker, &args[i]);
    }
    int bad_scene = 0, bad_gif = 0;
    for (int i = 0; i < CONC_THREADS; i++) {
        pthread_join(th[i], NULL);
        bad_scene += args[i].bad_scene;
        bad_gif += args[i].bad_gif;
    }
    CHECK(bad_scene == 0, "%d of %d concurrent prompt compilations differ from the serial scene", bad_scene, CONC_THREADS * CONC_ITERS);
    CHECK(bad_gif == 0, "%d concurrent GIF encodes differ from the serial bytes", bad_gif);
    free(conc_frames[0]);
    free(conc_frames[1]);
}

static void test_conversation(void) {
    section("conversation: turns of speech, mouths, gestures, school words");
    /* one schedule: never two speakers at once, both speak within 12 s, deterministic */
    int overlap = 0, spoke[2] = {0, 0}, mouth_ok = 1, quiet_ok = 1, again = 1;
    for (int i = 0; i < 720; i++) {
        float t = i / 60.0f;
        float a = b1u_talk_level(42, 0, 2, t), c = b1u_talk_level(42, 1, 2, t);
        if (a > 0.01f && c > 0.01f) overlap++;
        spoke[0] |= a > 0.99f;
        spoke[1] |= c > 0.99f;
        for (int w = 0; w < 2; w++) {
            float m = b1u_talk_mouth(42, w, 2, t), lv = b1u_talk_level(42, w, 2, t);
            if (!(m >= 0 && m <= 1)) mouth_ok = 0;
            if (lv == 0 && m != 0) quiet_ok = 0;
        }
        again &= b1u_talk_level(42, 0, 2, t) == a;
    }
    CHECK(!overlap, "two figures speak at once in %d of 720 samples", overlap);
    CHECK(spoke[0] && spoke[1], "both figures take a turn within 12 s (%d %d)", spoke[0], spoke[1]);
    CHECK(mouth_ok && quiet_ok, "mouths open within 0..1 and only while speaking");
    CHECK(again, "the schedule is deterministic");
    int lone = 0, pause = 0;
    for (int i = 0; i < 600; i++) {
        float lv = b1u_talk_level(7, 0, 1, i / 50.0f);
        lone |= lv > 0.99f;
        pause |= lv == 0;
    }
    CHECK(lone && pause, "a lone speaker talks and pauses");
    /* the pose: bones keep their lengths, the gesturing hand comes up in front of the chest */
    float J[16][3], root[3] = {0, 0, 0};
    int lenok = 1;
    float top_hand = -1;
    for (int i = 0; i < 300; i++) {
        b1u_pose_talk(i / 30.0f, 42, 0, 2, root, -1.5708f, J);
        int pairs[4][3] = {{4, 5, 29}, {5, 6, 27}, {7, 8, 29}, {8, 9, 27}};
        for (int pi = 0; pi < 4; pi++) {
            float dx = J[pairs[pi][0]][0] - J[pairs[pi][1]][0], dy = J[pairs[pi][0]][1] - J[pairs[pi][1]][1],
                  dz = J[pairs[pi][0]][2] - J[pairs[pi][1]][2];
            if (fabsf(sqrtf(dx * dx + dy * dy + dz * dz) - pairs[pi][2] / 100.0f) > 0.01f) lenok = 0;
        }
        top_hand = fmaxf(top_hand, fmaxf(J[6][1], J[9][1]));
    }
    CHECK(lenok, "talking: IK keeps bone lengths");
    CHECK(top_hand > 1.05f && top_hand < 1.35f, "a speaking hand rises to chest height (%.2f m)", top_hand);
    /* standing: no hand rises above the waist when nobody speaks */
    b1u_pose_at(B1U_SOLO_IDLE, 1.0f, 120, 3, root, -1.5708f, J);
    CHECK(J[6][1] < 1.05f && J[9][1] < 1.05f, "standing hands rest low (%.2f %.2f)", J[6][1], J[9][1]);
    /* words */
    b1u_scene *s = malloc(sizeof *s);
    b1u_scene_from_prompt(s, "a boy and a girl talking in a school hallway at sunset", 1);
    CHECK(s->nfigures == 2 && s->fig_mode == B1U_SOLO_TALK, "a talking pair (figures %d mode %d)", s->nfigures, s->fig_mode);
    CHECK(s->figs[0].outfit != B1U_OUTFIT_NONE && s->figs[1].outfit != B1U_OUTFIT_NONE, "school words dress them in uniforms");
    b1u_scene_from_prompt(s, "an anime school hallway at sunset", 1);
    CHECK(s->nfigures == 0, "\"school\" alone is a place: the hall stays empty (%d)", s->nfigures);
    b1u_scene_from_prompt(s, "close-up of a girl talking in a forest", 1);
    CHECK(s->nfigures == 1 && s->fig_mode == B1U_SOLO_TALK && s->cam_dist > 0 && s->cam_dist < 0.6f, "close-up of a lone speaker");
    free(s);
}

/* ------------------------------------------------------------------ robots */
static void test_robots(void) {
    section("robots: a machine character, drawn as one");
    b1u_scene *s = malloc(sizeof *s), *h = malloc(sizeof *h);
    /* words */
    b1u_scene_from_prompt(s, "a girl with a sword fights a robot in a city arena anime", 7);
    CHECK(s->nfigures == 2 && s->fig_mode == 0, "a girl fights a robot: two fighters (%d, mode %d)", s->nfigures, s->fig_mode);
    CHECK(s->figs[0].outfit != B1U_OUTFIT_ROBOT && s->figs[0].fem == 1, "the girl is a girl");
    CHECK(s->figs[1].outfit == B1U_OUTFIT_ROBOT && s->figs[1].hair_style == B1U_HAIR_BALD && s->figs[1].height > 1.9f,
          "the robot is a tall machine with no hair (outfit %d, %.2f m)", s->figs[1].outfit, s->figs[1].height);
    CHECK(!strstr(s->unbound, "robot"), "\"robot\" is understood");
    b1u_scene_from_prompt(s, "a robot walking in a forest", 1);
    CHECK(s->nfigures == 1 && s->figs[0].outfit == B1U_OUTFIT_ROBOT && s->fig_mode == B1U_SOLO_WALK, "a lone robot walks");
    b1u_scene_from_prompt(s, "two robots fight", 1);
    CHECK(s->nfigures == 2 && s->figs[0].outfit == B1U_OUTFIT_ROBOT && s->figs[1].outfit == B1U_OUTFIT_ROBOT, "two robots");
    const char *words[4] = {"a mecha in a forest", "an android in a forest", "a cyborg in a forest", "a droid in a forest"};
    int all = 1;
    for (int k = 0; k < 4; k++) {
        b1u_scene_from_prompt(s, words[k], 1);
        all &= s->nfigures == 1 && s->figs[0].outfit == B1U_OUTFIT_ROBOT;
    }
    CHECK(all, "mecha, android, cyborg and droid are robots");
    b1u_scene_from_prompt(s, "a white robot walking in a city", 1);
    CHECK(s->figs[0].cloth[0] > 0.9f && s->figs[0].cloth[2] > 0.9f, "a white robot has white plates (%.2f %.2f %.2f)",
          s->figs[0].cloth[0], s->figs[0].cloth[1], s->figs[0].cloth[2]);
    b1u_scene_from_prompt(s, "a girl and a red robot talking", 1);
    CHECK(s->figs[0].outfit != B1U_OUTFIT_ROBOT && s->figs[1].outfit == B1U_OUTFIT_ROBOT && s->figs[1].cloth[0] > 0.7f &&
              s->figs[1].cloth[2] < 0.3f && s->fig_mode == B1U_SOLO_TALK,
          "the colour before \"robot\" is the robot's, not the girl's");
    b1u_scene_from_prompt(s, "a robot girl talking with a boy in a school hallway", 1);
    CHECK(s->figs[0].outfit == B1U_OUTFIT_ROBOT && s->figs[0].fem == 1 && s->figs[1].outfit != B1U_OUTFIT_ROBOT,
          "a robot girl is one android girl, and the boy is in uniform");
    /* drawing: the robot's program compiles and verifies in the hall (its tightest registers) and
     * the forest, renders the same on any thread count, and is drawn differently from a person */
    const char *prompts[2] = {"a robot girl talking with a boy in a school hallway", "a girl with a sword fights a robot in a forest"};
    char err[256];
    for (int k = 0; k < 2; k++) {
        b1u_scene_from_prompt(s, prompts[k], 5);
        b1u_program prog;
        CHECK(b1u_compile_paint(s, &prog, err, sizeof err) == 0, "compile '%s': %s", prompts[k], err);
        CHECK(b1u_verify(&prog, B1U_ENGINE_PLANES, err, sizeof err) == 0, "verify '%s': %s", prompts[k], err);
        b1u_program_free(&prog);
    }
    const int W = 160, H = 90;
    uint8_t *a = malloc(W * H * 3), *c = malloc(W * H * 3);
    b1u_scene_from_prompt(h, "close-up of a girl talking in a forest", 3);
    b1u_scene_from_prompt(s, "close-up of a robot talking in a forest", 3);
    b1u_figure_look robot = s->figs[0];
    memcpy(s, h, sizeof *s);
    s->figs[0] = robot; /* the same world and shot, a robot in her place */
    uint8_t d1[32], d2[32];
    for (int ti = 0; ti < 2; ti++) {
        b1u_engine *e = b1u_engine_new(W, H, ti ? 4 : 1);
        CHECK(b1u_engine_set_scene(e, s, err, sizeof err) == 0, "robot scene: %s", err);
        CHECK(b1u_engine_render(e, 2.0f, 48, ti ? c : a, err, sizeof err) == 0, "render: %s", err);
        b1u_engine_free(e);
    }
    b1u_sha256_oneshot(a, W * H * 3, d1);
    b1u_sha256_oneshot(c, W * H * 3, d2);
    CHECK(!memcmp(d1, d2, 32), "the robot renders the same on 1 and 4 threads");
    {
        b1u_engine *e = b1u_engine_new(W, H, 2);
        CHECK(b1u_engine_set_scene(e, h, err, sizeof err) == 0, "girl scene: %s", err);
        CHECK(b1u_engine_render(e, 2.0f, 48, c, err, sizeof err) == 0, "render: %s", err);
        b1u_engine_free(e);
    }
    int differ = 0, n = 0;
    for (int y = H / 6; y < H; y++)
        for (int x = W / 4; x < W * 3 / 4; x++, n++) {
            const uint8_t *p = a + (y * W + x) * 3, *q = c + (y * W + x) * 3;
            differ += abs(p[0] - q[0]) + abs(p[1] - q[1]) + abs(p[2] - q[2]) > 60;
        }
    CHECK(differ > n / 5, "a robot is drawn differently from a person in the same shot (%d of %d pixels)", differ, n);
    free(a);
    free(c);
    /* its voice: a machine's, not hers */
    b1u_audio va, vb;
    memset(&va, 0, sizeof va);
    memset(&vb, 0, sizeof vb);
    CHECK(b1u_audio_render(s, 6.0f, 22050, &va) == 0 && b1u_audio_render(h, 6.0f, 22050, &vb) == 0, "voices render");
    double dsum = 0;
    for (size_t i = 0; i < va.frames * va.channels && i < vb.frames * vb.channels; i++) dsum += abs(va.pcm[i] - vb.pcm[i]);
    CHECK(va.frames == vb.frames && dsum > 1e5, "the robot speaks in its own voice (difference %.0f)", dsum);
    b1u_audio_free(&va);
    b1u_audio_free(&vb);
    free(s);
    free(h);
}

static void test_weapons(void) {
    section("weapons: a sword in the hand, cuts, slashes and the ring of steel");
    b1u_scene *s = malloc(sizeof *s), *h = malloc(sizeof *h);
    /* words: who holds what */
    b1u_scene_from_prompt(s, "a girl with a sword fights a robot in a city arena anime", 7);
    CHECK(s->figs[0].weapon == B1U_WPN_KATANA && s->figs[1].weapon == B1U_WPN_NONE && !strstr(s->unbound, "sword"),
          "the girl holds the sword, not the robot (%d, %d)", s->figs[0].weapon, s->figs[1].weapon);
    b1u_scene_from_prompt(s, "a robot fights a girl with a sword", 7);
    CHECK(s->figs[0].weapon == B1U_WPN_NONE && s->figs[1].weapon == B1U_WPN_KATANA, "after the second person, the sword is hers");
    b1u_scene_from_prompt(s, "a sword fight between two girls", 1);
    CHECK(s->figs[0].weapon == B1U_WPN_KATANA && s->figs[1].weapon == B1U_WPN_KATANA && s->figs[0].fem == 1 && s->figs[1].fem == 1,
          "a sword fight arms both, and two girls are both girls");
    b1u_scene_from_prompt(s, "two samurai fight in a forest", 1);
    CHECK(s->figs[0].weapon == B1U_WPN_KATANA && s->figs[1].weapon == B1U_WPN_KATANA, "both samurai carry katanas");
    b1u_scene_from_prompt(s, "a robot with a beam sword fights a knight", 1);
    CHECK(s->figs[0].weapon == B1U_WPN_BEAM && s->figs[1].weapon == B1U_WPN_SWORD, "a beam sword, and a knight's sword (%d, %d)",
          s->figs[0].weapon, s->figs[1].weapon);
    b1u_scene_from_prompt(s, "a girl with a glowing sword in a forest", 1);
    CHECK(s->figs[0].weapon == B1U_WPN_BEAM, "a glowing sword is a blade of light");
    b1u_scene_from_prompt(s, "two girls with spears fight", 1);
    CHECK(s->figs[0].weapon == B1U_WPN_SPEAR && s->figs[1].weapon == B1U_WPN_SPEAR, "spears arm both");
    b1u_scene_from_prompt(s, "a monk with a staff walks in a forest", 1);
    CHECK(s->nfigures == 1 && s->figs[0].weapon == B1U_WPN_STAFF, "a monk with a staff");
    b1u_scene_from_prompt(s, "a girl in a forest", 1);
    CHECK(s->figs[0].weapon == B1U_WPN_NONE, "no weapon unless one is named");
    {
        /* the scene file keeps it */
        b1u_scene_from_prompt(s, "a robot with a beam sword fights a knight", 1);
        b1u_buf o;
        b1u_buf_init(&o);
        b1u_scene_write(s, &o);
        b1u_buf_u8(&o, 0);
        char err[128];
        CHECK(b1u_scene_read(h, (const char *)o.data, err, sizeof err) == 0 && h->figs[0].weapon == B1U_WPN_BEAM &&
                  h->figs[1].weapon == B1U_WPN_SWORD && strstr((const char *)o.data, "weapon=beam"),
              "the scene file carries the weapon by name");
        b1u_buf_free(&o);
    }
    /* the choreography: an armed fighter holds the blade in both hands through the whole
     * exchange, the pair stands farther apart, and every contact keeps its time */
    {
        b1u_choreo a, c;
        float arena[3] = {0, 0, 0};
        b1u_choreo_plan(&a, 42, 10.0f, 1.0f, arena);
        b1u_choreo_plan(&c, 42, 10.0f, 1.0f, arena);
        c.armed[0] = B1U_WPN_KATANA;
        int same = a.ncontact == c.ncontact, two = 1;
        for (int i = 0; i < a.ncontact && same; i++) same = a.contact[i].t == c.contact[i].t;
        float da = 0, dc = 0;
        int n = 0;
        for (float t = 0; t < 10.0f; t += 0.05f, n++) {
            float J[2][16][3], cen[3], th, pa, pc;
            b1u_choreo_pose(&a, t, J, cen, &th, &pa);
            b1u_choreo_pose(&c, t, J, cen, &th, &pc);
            float dx = J[0][9][0] - J[0][6][0], dy = J[0][9][1] - J[0][6][1], dz = J[0][9][2] - J[0][6][2];
            two &= sqrtf(dx * dx + dy * dy + dz * dz) < 0.25f; /* the painter holds it two-handed below 0.24 m */
            da += pa;
            dc += pc;
        }
        CHECK(same, "arming a fighter keeps every contact's time (the audio stays on the hits)");
        CHECK(two, "the armed fighter's hands stay together on the grip");
        CHECK(dc / n > da / n + 0.15f, "a blade keeps the pair apart (%.2f m vs %.2f m)", dc / n, da / n);
    }
    /* the weapon's points: in the fist, a katana's blade its length, nothing without one */
    {
        b1u_scene_from_prompt(s, "a girl with a sword fights a robot in a forest", 7);
        b1u_scene_finalize(s);
        b1u_fabric *f = b1u_fabric_new(64, 36, 4, 1);
        b1u_animate_paint(s, f, 1.0f, 0);
        const float *O = &f->uniforms[B1U_R3_FIGPTS];
        const float *g = &O[B1U_FP_WPNG * 3], *tp = &O[B1U_FP_WPNT * 3], *fr = &O[B1U_FP_FISTR * 3];
        float hs = s->figs[0].height / 1.75f;
        float bl = sqrtf((tp[0] - g[0]) * (tp[0] - g[0]) + (tp[1] - g[1]) * (tp[1] - g[1]) + (tp[2] - g[2]) * (tp[2] - g[2]));
        float gf = sqrtf((fr[0] - g[0]) * (fr[0] - g[0]) + (fr[1] - g[1]) * (fr[1] - g[1]) + (fr[2] - g[2]) * (fr[2] - g[2]));
        CHECK(fabsf(bl - 0.72f * hs) < 0.01f && gf < 0.1f, "the katana's blade is %.2f m from a guard at the fist (%.2f m)", bl, gf);
        const float *O1 = &f->uniforms[B1U_R3_FIGPTS + B1U_R3_FIGPTS_SZ];
        CHECK(O1[B1U_FP_WPNT * 3] == O1[B1U_FP_FISTR * 3] && O1[B1U_FP_WPNT * 3 + 1] == O1[B1U_FP_FISTR * 3 + 1],
              "the robot holds nothing");
        /* the slash: only while a cut swings, never in the guard */
        b1u_choreo ch;
        b1u_choreo_plan(&ch, s->seed, s->duration, s->music_energy / 3.0f, s->arena_center);
        int swings = 0, lit = 0, still = 0, bad = 0;
        for (int i = 0; i < ch.nev; i++) {
            const b1u_cevent *e = &ch.ev[i];
            if (e->who != 0 || !(e->type == B1U_ACT_CROSS || e->type == B1U_ACT_ELBOW) || e->t0 < 0.5f || e->t0 > 8.0f) continue;
            swings++;
            b1u_animate_paint(s, f, e->t0 + e->dur * 0.5f, 0);
            const float *T = &f->uniforms[B1U_R3_TRAIL];
            lit += T[12] > 0.5f;
            bad += !(T[13] > 0 && T[13] < 0.2f);
            b1u_animate_paint(s, f, e->t0 + e->dur * 0.2f, 0); /* the wind-up */
            still += T[12] == 0;
        }
        CHECK(swings > 0 && lit == swings && still == swings && !bad, "a slash in every swing (%d of %d), none in the wind-up (%d)",
              lit, swings, still);
        b1u_fabric_free(f);
    }
    /* drawing: compiles and verifies in the hall and the forest, the same on any thread count,
     * and the sword is seen */
    const char *prompts[3] = {"a robot with a beam sword fights a samurai in a school hallway", "two girls with spears fight in a forest",
                              "a knight with a sword walks in a school hallway"};
    char err[256];
    for (int k = 0; k < 3; k++) {
        b1u_scene_from_prompt(s, prompts[k], 5);
        b1u_program prog;
        CHECK(b1u_compile_paint(s, &prog, err, sizeof err) == 0, "compile '%s': %s", prompts[k], err);
        CHECK(b1u_verify(&prog, B1U_ENGINE_PLANES, err, sizeof err) == 0, "verify '%s': %s", prompts[k], err);
        b1u_program_free(&prog);
    }
    const int W = 160, H = 90;
    uint8_t *a = malloc(W * H * 3), *c = malloc(W * H * 3);
    b1u_scene_from_prompt(s, "a girl with a sword fights a robot in a forest", 7);
    memcpy(h, s, sizeof *h);
    h->figs[0].weapon = B1U_WPN_NONE;
    uint8_t d1[32], d2[32];
    for (int ti = 0; ti < 2; ti++) {
        b1u_engine *e = b1u_engine_new(W, H, ti ? 4 : 1);
        CHECK(b1u_engine_set_scene(e, s, err, sizeof err) == 0, "sword scene: %s", err);
        CHECK(b1u_engine_render(e, 1.0f, 30, ti ? c : a, err, sizeof err) == 0, "render: %s", err);
        b1u_engine_free(e);
    }
    b1u_sha256_oneshot(a, W * H * 3, d1);
    b1u_sha256_oneshot(c, W * H * 3, d2);
    CHECK(!memcmp(d1, d2, 32), "the sword fight renders the same on 1 and 4 threads");
    {
        b1u_engine *e = b1u_engine_new(W, H, 2);
        CHECK(b1u_engine_set_scene(e, h, err, sizeof err) == 0, "bare scene: %s", err);
        CHECK(b1u_engine_render(e, 1.0f, 30, c, err, sizeof err) == 0, "render: %s", err);
        b1u_engine_free(e);
    }
    CHECK(memcmp(a, c, W * H * 3) != 0, "the sword changes the picture");
    free(a);
    free(c);
    /* the sound: blades ring and swish where fists thudded */
    b1u_audio va, vb;
    memset(&va, 0, sizeof va);
    memset(&vb, 0, sizeof vb);
    CHECK(b1u_audio_render(s, 6.0f, 22050, &va) == 0 && b1u_audio_render(h, 6.0f, 22050, &vb) == 0, "fight audio renders");
    double dsum = 0;
    for (size_t i = 0; i < va.frames * va.channels && i < vb.frames * vb.channels; i++) dsum += abs(va.pcm[i] - vb.pcm[i]);
    CHECK(va.frames == vb.frames && dsum > 1e5, "the blade sounds unlike the fists (difference %.0f)", dsum);
    b1u_audio_free(&va);
    b1u_audio_free(&vb);
    free(s);
    free(h);
}

/* a figure seen from behind: long hair falls over the back and hides it; seen from the front,
 * the same hair stays behind the body */
static int is_magenta(const uint8_t *p) {
    int r = p[0], g = p[1], bl = p[2];
    return g < 50 && r > 100 && bl > 100 && abs(r - bl) < 80;
}

static void test_backview(void) {
    section("a figure seen from behind: hair over the back, parted at the crown");
    b1u_scene *s = malloc(sizeof *s), *h = malloc(sizeof *h);
    b1u_scene_from_prompt(s, "a girl with a sword fights a robot in a city arena anime", 7);
    b1u_scene_finalize(s);
    /* a moment when the girl stands upright with her face turned away, and one when her face
     * is toward us */
    float t_away = -1, t_front = -1;
    {
        b1u_fabric *f = b1u_fabric_new(64, 36, 4, 1);
        for (int i = 2; i < 80 && (t_away < 0 || t_front < 0); i++) {
            float t = 0.1f * i;
            b1u_animate_paint(s, f, t, 0);
            const float *O = &f->uniforms[B1U_R3_FIG2D];
            float fz = O[B1U_FIG2D_NPT * 2 + 8];
            float dx = O[1 * 2] - O[0], dy = O[1 * 2 + 1] - O[1];
            if (fz > 0.6f && fabsf(dx) < 0.35f * fabsf(dy) && t_away < 0) t_away = t;
            if (fz < 0.1f && t_front < 0) t_front = t;
        }
        b1u_fabric_free(f);
    }
    CHECK(t_away > 0 && t_front > 0, "the fight shows the girl from behind (%.1f s) and from the front (%.1f s)", t_away, t_front);
    /* her top in a colour nothing else in the shot has; long hair, then short */
    b1u_figure_look *L = &s->figs[0];
    for (int g = 0; g < L->ngarm; g++) {
        int ty = (int)L->garm[g].type;
        if (ty == B1U_GARM_PANTS || ty == B1U_GARM_SKIRT) continue;
        for (int i = 0; i < 3; i++) L->garm[g].color[i] = L->garm[g].color2[i] = i == 1 ? 0.0f : 1.0f;
    }
    L->hair_style = B1U_HAIR_LONG;
    L->hair_len = 0.45f;
    memcpy(h, s, sizeof *h);
    h->figs[0].hair_style = B1U_HAIR_SHORT;
    const int W = 320, H = 180;
    uint8_t *a = malloc(W * H * 3), *c = malloc(W * H * 3);
    char err[256];
    int top[2] = {0, 0}, hid[2] = {0, 0};
    for (int k = 0; k < 2; k++) {
        for (int v = 0; v < 2; v++) {
            b1u_engine *e = b1u_engine_new(W, H, 4);
            CHECK(b1u_engine_set_scene(e, v ? h : s, err, sizeof err) == 0, "scene: %s", err);
            CHECK(b1u_engine_render(e, k ? t_front : t_away, 30, v ? c : a, err, sizeof err) == 0, "render: %s", err);
            b1u_engine_free(e);
        }
        /* her top as short hair leaves it, and how much of it long hair covers */
        for (int i = 0; i < W * H; i++)
            if (is_magenta(c + i * 3)) {
                top[k]++;
                hid[k] += !is_magenta(a + i * 3);
            }
    }
    CHECK(top[0] > 150 && hid[0] > 0.2f * top[0], "from behind, long hair hides her back (%d of %d pixels of her top)", hid[0], top[0]);
    CHECK(top[1] > 150 && hid[1] < 0.02f * top[1], "from the front, it stays behind her (%d of %d pixels covered)", hid[1], top[1]);
    free(a);
    free(c);
    free(s);
    free(h);
}

/* ---- native SVG renderer ---- */
static b1u_svg *svg_of(const char *txt) {
    char err[128];
    b1u_svg *s = b1u_svg_parse(txt, strlen(txt), err, sizeof err);
    if (!s) fprintf(stderr, "  svg parse: %s\n", err);
    return s;
}

/* render at the SVG's own size (viewBox mapped 1:1 when it matches) onto white */
static uint8_t *svg_draw(const char *txt, int w, int h) {
    b1u_svg *s = svg_of(txt);
    if (!s) return NULL;
    uint8_t *px = malloc((size_t)w * h * 3);
    memset(px, 255, (size_t)w * h * 3);
    float m[6];
    b1u_svg_fit(s, w, h, 0, m);
    b1u_svg_render(s, px, w, h, m, 1);
    b1u_svg_free(s);
    return px;
}

/* the summed darkness (0..1 per pixel) of channel c below white */
static double svg_ink(const uint8_t *px, int w, int h, int c) {
    double t = 0;
    for (int i = 0; i < w * h; i++) t += (255 - px[3 * i + c]) / 255.0;
    return t;
}

static void test_svg(void) {
    section("svg");
    /* an axis-aligned rect on pixel edges is exact; half-pixel edges are half covered */
    uint8_t *px = svg_draw("<svg xmlns='http://www.w3.org/2000/svg' width='20' height='10'>"
                           "<rect x='2' y='3' width='5' height='4' fill='#000'/>"
                           "<rect x='10.5' y='2' width='3' height='5' fill='black'/></svg>", 20, 10);
    CHECK(px, "svg rect parse");
    if (px) {
        CHECK(px[(3 * 20 + 2) * 3] == 0 && px[(6 * 20 + 6) * 3] == 0, "rect interior solid");
        CHECK(px[(3 * 20 + 7) * 3] == 255 && px[(2 * 20 + 2) * 3] == 255 && px[(7 * 20 + 2) * 3] == 255, "rect exterior untouched");
        int v = px[(4 * 20 + 10) * 3];
        CHECK(v >= 126 && v <= 129, "half-covered pixel at x=10.5 is mid grey: %d", v);
        CHECK(fabs(svg_ink(px, 20, 10, 0) - 35.0) < 0.05, "rect ink area 20 + 15 = %.3f", svg_ink(px, 20, 10, 0));
        free(px);
    }
    /* a circle's ink is pi r^2 */
    px = svg_draw("<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 100 100'><circle cx='50' cy='50' r='30'/></svg>", 100, 100);
    if (px) {
        double a = svg_ink(px, 100, 100, 0), want = 3.14159265 * 900;
        CHECK(fabs(a - want) / want < 0.005, "circle area %.1f vs %.1f", a, want);
        free(px);
    }
    /* fill rules: the hole of a same-direction ring shows only with evenodd */
    const char *ring = "<svg xmlns='http://www.w3.org/2000/svg' width='40' height='40'><path fill-rule='%s' d='M5 5H35V35H5Z M15 15H25V25H15Z'/></svg>";
    char buf[512];
    snprintf(buf, sizeof buf, ring, "evenodd");
    px = svg_draw(buf, 40, 40);
    if (px) { CHECK(px[(20 * 40 + 20) * 3] == 255 && px[(8 * 40 + 8) * 3] == 0, "evenodd leaves the hole"); free(px); }
    snprintf(buf, sizeof buf, ring, "nonzero");
    px = svg_draw(buf, 40, 40);
    if (px) { CHECK(px[(20 * 40 + 20) * 3] == 0, "nonzero fills the same-direction hole"); free(px); }
    /* relative commands, H/V, arcs: a relative square with a half-disc cap */
    px = svg_draw("<svg xmlns='http://www.w3.org/2000/svg' width='100' height='100'>"
                  "<path d='m20 20 h40 v40 h-40 z'/><path d='M20 90 a20 20 0 0 1 40 0 z'/></svg>", 100, 100);
    if (px) {
        double a = svg_ink(px, 100, 100, 0), want = 1600 + 3.14159265 * 400 / 2;
        CHECK(fabs(a - want) / want < 0.005, "square + half disc area %.1f vs %.1f", a, want);
        free(px);
    }
    /* a stroke covers width x length (butt caps) */
    px = svg_draw("<svg xmlns='http://www.w3.org/2000/svg' width='100' height='40'>"
                  "<line x1='10' y1='20' x2='90' y2='20' stroke='#000' stroke-width='6'/></svg>", 100, 40);
    if (px) { CHECK(fabs(svg_ink(px, 100, 40, 0) - 480) < 1, "stroke area %.2f vs 480", svg_ink(px, 100, 40, 0)); free(px); }
    /* round caps add a disc */
    px = svg_draw("<svg xmlns='http://www.w3.org/2000/svg' width='100' height='40'>"
                  "<line x1='10' y1='20' x2='90' y2='20' stroke='#000' stroke-width='10' stroke-linecap='round'/></svg>", 100, 40);
    if (px) {
        double want = 800 + 3.14159265 * 25;
        CHECK(fabs(svg_ink(px, 100, 40, 0) - want) / want < 0.01, "round-capped stroke %.1f vs %.1f", svg_ink(px, 100, 40, 0), want);
        free(px);
    }
    /* a dash array: 10 on, 10 off over 80 = 40 on */
    px = svg_draw("<svg xmlns='http://www.w3.org/2000/svg' width='100' height='40'>"
                  "<line x1='10' y1='20' x2='90' y2='20' stroke='#000' stroke-width='4' stroke-dasharray='10 10'/></svg>", 100, 40);
    if (px) { CHECK(fabs(svg_ink(px, 100, 40, 0) - 160) < 1, "dashed stroke %.2f vs 160", svg_ink(px, 100, 40, 0)); free(px); }
    /* a linear gradient from red to blue: the middle column is half and half */
    px = svg_draw("<svg xmlns='http://www.w3.org/2000/svg' width='101' height='10'><defs>"
                  "<linearGradient id='g'><stop offset='0' stop-color='#f00'/><stop offset='1' stop-color='#00f'/></linearGradient></defs>"
                  "<rect width='101' height='10' fill='url(#g)'/></svg>", 101, 10);
    if (px) {
        const uint8_t *m = px + (5 * 101 + 50) * 3;
        CHECK(abs(m[0] - 128) <= 2 && abs(m[2] - 128) <= 2 && m[1] == 0, "gradient middle %d,%d,%d", m[0], m[1], m[2]);
        CHECK(px[(5 * 101) * 3] > 250 && px[(5 * 101 + 100) * 3 + 2] > 250, "gradient ends");
        free(px);
    }
    /* transforms, a CSS class and <use>: a translated, scaled square in class colour */
    px = svg_draw("<svg xmlns='http://www.w3.org/2000/svg' xmlns:xlink='http://www.w3.org/1999/xlink' width='60' height='60'>"
                  "<style>.c{fill:#00ff00}</style><defs><rect id='r' width='5' height='5'/></defs>"
                  "<g transform='translate(10 20) scale(2)'><use xlink:href='#r' class='c'/></g>"
                  "<use href='#r' x='40' y='40' fill='rgb(0,0,255)'/></svg>", 60, 60);
    if (px) {
        const uint8_t *a = px + (25 * 60 + 15) * 3, *b = px + (42 * 60 + 42) * 3, *o = px + (35 * 60 + 25) * 3;
        CHECK(a[0] == 0 && a[1] == 255 && a[2] == 0, "use + class + transform: %d,%d,%d", a[0], a[1], a[2]);
        CHECK(b[0] == 0 && b[1] == 0 && b[2] == 255, "use x/y with own fill: %d,%d,%d", b[0], b[1], b[2]);
        CHECK(o[0] == 255 && o[1] == 255, "outside the scaled square stays white");
        CHECK(fabs(svg_ink(px, 60, 60, 0) - 100 - 25) < 0.1, "scaled square is 10x10 (+5x5)");
        free(px);
    }
    /* opacity multiplies; display:none hides; text is counted as not drawn */
    b1u_svg *s = svg_of("<svg xmlns='http://www.w3.org/2000/svg' width='10' height='10'>"
                        "<g opacity='0.5'><rect width='10' height='10' fill='#000' fill-opacity='0.5'/></g>"
                        "<rect width='10' height='10' style='display:none'/><image width='1' height='1'/></svg>");
    CHECK(s, "opacity svg parses");
    if (s) {
        b1u_svg_info inf;
        b1u_svg_stats(s, &inf);
        CHECK(inf.shapes == 1 && inf.skipped == 1 && !strcmp(inf.skipped_names, "image"), "shapes %d skipped %d (%s)", inf.shapes, inf.skipped,
              inf.skipped_names);
        uint8_t p3[300];
        memset(p3, 255, sizeof p3);
        float m[6];
        b1u_svg_fit(s, 10, 10, 0, m);
        b1u_svg_render(s, p3, 10, 10, m, 1);
        CHECK(abs(p3[0] - 191) <= 1, "0.5 x 0.5 black over white is 191: %d", p3[0]);
        /* RGBA onto transparent: alpha is the coverage times opacity */
        uint8_t p4[400];
        memset(p4, 0, sizeof p4);
        b1u_svg_render_rgba(s, p4, 10, 10, m, 1);
        CHECK(abs(p4[3] - 64) <= 1 && p4[0] == 0, "rgba alpha %d", p4[3]);
        /* determinism: the same input renders the same bytes */
        uint8_t q3[300];
        memset(q3, 255, sizeof q3);
        b1u_svg_render(s, q3, 10, 10, m, 1);
        CHECK(!memcmp(p3, q3, sizeof q3), "svg render is deterministic");
        b1u_svg_free(s);
    }
    /* fit: meet centres a wide viewBox in a square canvas */
    s = svg_of("<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 200 100'/>");
    if (s) {
        float m[6];
        b1u_svg_fit(s, 100, 100, 0, m);
        CHECK(fabsf(m[0] - 0.5f) < 1e-6f && fabsf(m[5] - 25) < 1e-4f, "meet fit %g %g", (double)m[0], (double)m[5]);
        b1u_svg_fit(s, 100, 100, 1, m);
        CHECK(fabsf(m[0] - 1) < 1e-6f && fabsf(m[4] + 50) < 1e-4f, "slice fit %g %g", (double)m[0], (double)m[4]);
        b1u_svg_free(s);
    }
    /* matrices: inverse round trip */
    float a[6] = {1.5f, 0.2f, -0.3f, 0.8f, 10, -4}, ai[6], r[6];
    CHECK(b1u_mat_inv(a, ai), "invertible");
    b1u_mat_mul(a, ai, r);
    CHECK(fabsf(r[0] - 1) < 1e-5f && fabsf(r[3] - 1) < 1e-5f && fabsf(r[1]) < 1e-5f && fabsf(r[4]) < 1e-4f && fabsf(r[5]) < 1e-4f, "a * a^-1 = I");
    /* errors: not SVG; and hostile input does not crash */
    char err[128];
    CHECK(!b1u_svg_parse("<html></html>", 13, err, sizeof err) && strstr(err, "svg"), "non-svg rejected: %s", err);
    const char *bad[] = {"<svg", "<svg><path d='M 1 2 L'/><rect width='-3'/></svg>", "<svg><path d='M1e999 1 L 2 2 Z'/></svg>",
                         "<svg><g id='a'><use href='#a'/><use href='#a'/></g></svg>", "<svg><circle r='1e30'/><path d='A'/></svg>"};
    for (int i = 0; i < 5; i++) {
        b1u_svg *h = b1u_svg_parse(bad[i], strlen(bad[i]), err, sizeof err);
        if (h) {
            uint8_t z[16 * 16 * 3];
            float m[6];
            b1u_svg_fit(h, 16, 16, 0, m);
            b1u_svg_render(h, z, 16, 16, m, 1);
            b1u_svg_free(h);
        }
        CHECK(1, "hostile svg %d", i);
    }
}

/* ---- vector scenes and the tracing plumbing ---- */
static void put_text(const char *path, const char *txt) {
    b1u_write_file(path, txt, strlen(txt));
}

/* one pixel of an RGB canvas */
static const uint8_t *svg_px(const uint8_t *px, int w, int x, int y) { return px + ((size_t)y * (size_t)w + (size_t)x) * 3; }


/* ------------------------------------------------------------------ svg text */

/* a TrueType font built here, so the text tests see the same font on every machine:
 * "B1U Test", 1000 units per em, ascent 800, descent 200; A is a 600 x 700 box advancing
 * 700, B a 400 x 700 box advancing 500, x a 500 x 500 box advancing 600, space advances 250,
 * the empty .notdef 500; the pair A B kerns by -100. "B1U Extra" is the same font with the
 * x box at U+0416 (Zhe) instead of x, for the fallback to a face that has a character. */
typedef struct {
    uint8_t *d;
    size_t n, cap;
} tf_buf;
static void tf_put(tf_buf *b, const void *p, size_t n) {
    if (b->n + n > b->cap) {
        b->cap = (b->n + n) * 2 + 64;
        b->d = realloc(b->d, b->cap);
    }
    memcpy(b->d + b->n, p, n);
    b->n += n;
}
static void tf_16(tf_buf *b, int v) {
    uint8_t t[2] = {(uint8_t)(v >> 8), (uint8_t)v};
    tf_put(b, t, 2);
}
static void tf_32(tf_buf *b, uint32_t v) {
    tf_16(b, (int)(v >> 16));
    tf_16(b, (int)(v & 0xFFFF));
}
static void tf_zero(tf_buf *b, size_t n) {
    while (n--) tf_put(b, "", 1);
}
static void tf_box(tf_buf *g, int w, int h) { /* one clockwise contour */
    tf_16(g, 1);
    tf_16(g, 0), tf_16(g, 0), tf_16(g, w), tf_16(g, h);
    tf_16(g, 3);
    tf_16(g, 0);
    for (int i = 0; i < 4; i++) tf_put(g, "\x01", 1);
    tf_16(g, 0), tf_16(g, 0), tf_16(g, w), tf_16(g, 0);  /* x: 0, 0, w, w */
    tf_16(g, 0), tf_16(g, h), tf_16(g, 0), tf_16(g, -h); /* y: 0, h, h, 0 */
}
static int write_test_font(const char *path, const char *fam, int third) {
    enum { NG = 5 };
    static const int adv[NG] = {500, 700, 500, 250, 600}, bw[NG] = {0, 600, 400, 0, 500}, bh[NG] = {0, 700, 700, 0, 500};
    tf_buf t[11];
    memset(t, 0, sizeof t);
    static const char *tags[11] = {"OS/2", "cmap", "glyf", "head", "hhea", "hmtx", "kern", "loca", "maxp", "name", "post"};
    tf_buf *os2 = &t[0], *cmap = &t[1], *glyf = &t[2], *head = &t[3], *hhea = &t[4], *hmtx = &t[5], *kern = &t[6], *loca = &t[7], *maxp = &t[8],
           *name = &t[9], *post = &t[10];
    for (int g = 0; g < NG; g++) {
        tf_16(loca, (int)(glyf->n / 2));
        if (bw[g]) tf_box(glyf, bw[g], bh[g]);
        tf_16(hmtx, adv[g]);
        tf_16(hmtx, 0);
    }
    tf_16(loca, (int)(glyf->n / 2));
    tf_32(head, 0x10000), tf_32(head, 0x10000), tf_32(head, 0), tf_32(head, 0x5F0F3CF5), tf_16(head, 0), tf_16(head, 1000);
    tf_zero(head, 16), tf_16(head, 0), tf_16(head, -200), tf_16(head, 700), tf_16(head, 800);
    tf_16(head, 0), tf_16(head, 8), tf_16(head, 2), tf_16(head, 0), tf_16(head, 0);
    tf_32(hhea, 0x10000), tf_16(hhea, 800), tf_16(hhea, -200), tf_16(hhea, 0), tf_16(hhea, 700);
    tf_zero(hhea, 22), tf_16(hhea, NG);
    tf_32(maxp, 0x10000), tf_16(maxp, NG), tf_zero(maxp, 26);
    /* cmap format 4: space -> 3, A B -> 1 2, x (or third) -> 4 */
    const int st[4] = {0x20, 0x41, third, 0xFFFF}, en[4] = {0x20, 0x42, third, 0xFFFF}, gl[4] = {3, 1, 4, 0};
    tf_16(cmap, 0), tf_16(cmap, 1), tf_16(cmap, 3), tf_16(cmap, 1), tf_32(cmap, 12);
    tf_16(cmap, 4), tf_16(cmap, 16 + 4 * 8), tf_16(cmap, 0), tf_16(cmap, 8), tf_16(cmap, 8), tf_16(cmap, 2), tf_16(cmap, 0);
    for (int i = 0; i < 4; i++) tf_16(cmap, en[i]);
    tf_16(cmap, 0);
    for (int i = 0; i < 4; i++) tf_16(cmap, st[i]);
    for (int i = 0; i < 4; i++) tf_16(cmap, i == 3 ? 1 : (gl[i] - st[i]) & 0xFFFF);
    for (int i = 0; i < 4; i++) tf_16(cmap, 0);
    tf_16(kern, 0), tf_16(kern, 1), tf_16(kern, 0), tf_16(kern, 14 + 6), tf_16(kern, 1), tf_16(kern, 1), tf_16(kern, 6), tf_16(kern, 0), tf_16(kern, 0);
    tf_16(kern, 1), tf_16(kern, 2), tf_16(kern, -100);
    tf_16(os2, 2), tf_16(os2, 500), tf_16(os2, 400), tf_16(os2, 5), tf_zero(os2, 18), tf_16(os2, 50), tf_16(os2, 250);
    tf_zero(os2, 32), tf_16(os2, 0x40), tf_16(os2, 0x20), tf_16(os2, third), tf_16(os2, 800), tf_16(os2, -200), tf_16(os2, 0);
    tf_16(os2, 800), tf_16(os2, 200), tf_zero(os2, 8), tf_16(os2, 500), tf_16(os2, 700), tf_zero(os2, 6);
    tf_16(name, 0), tf_16(name, 1), tf_16(name, 18), tf_16(name, 3), tf_16(name, 1), tf_16(name, 0x409), tf_16(name, 1);
    tf_16(name, (int)strlen(fam) * 2), tf_16(name, 0);
    for (const char *c = fam; *c; c++) tf_16(name, *c);
    tf_32(post, 0x30000), tf_32(post, 0), tf_16(post, -100), tf_16(post, 50), tf_zero(post, 20);
    tf_buf f = {0};
    tf_32(&f, 0x10000), tf_16(&f, 11), tf_16(&f, 128), tf_16(&f, 3), tf_16(&f, 11 * 16 - 128);
    uint32_t off = 12 + 11 * 16;
    for (int i = 0; i < 11; i++) {
        tf_put(&f, tags[i], 4), tf_32(&f, 0), tf_32(&f, off), tf_32(&f, (uint32_t)t[i].n);
        off += (uint32_t)((t[i].n + 3) & ~(size_t)3);
    }
    for (int i = 0; i < 11; i++) {
        tf_put(&f, t[i].d, t[i].n);
        tf_zero(&f, ((t[i].n + 3) & ~(size_t)3) - t[i].n);
        free(t[i].d);
    }
    FILE *fp = fopen(path, "wb");
    int ok = fp && fwrite(f.d, 1, f.n, fp) == f.n;
    if (fp) fclose(fp);
    free(f.d);
    return ok ? 0 : -1;
}

static char g_font_dir[512];
/* before anything reads fonts: only the test font, so the text tests are the same everywhere */
static void use_test_font(void) {
    snprintf(g_font_dir, sizeof g_font_dir, "%s/b1u-fonts-%d", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp", (int)getpid());
    mkdir(g_font_dir, 0755);
    char p[600], q[600];
    snprintf(p, sizeof p, "%s/b1u-test.ttf", g_font_dir);
    snprintf(q, sizeof q, "%s/b1u-zextra.ttf", g_font_dir); /* sorts after: not the default face */
    if (write_test_font(p, "B1U Test", 'x') == 0 && write_test_font(q, "B1U Extra", 0x416) == 0) {
        setenv("B1U_FONT_PATH", g_font_dir, 1);
        setenv("B1U_FONT_SYSTEM", "0", 1);
    }
}
static void drop_test_font(void) {
    char p[600];
    snprintf(p, sizeof p, "%s/b1u-test.ttf", g_font_dir);
    unlink(p);
    snprintf(p, sizeof p, "%s/b1u-zextra.ttf", g_font_dir);
    unlink(p);
    rmdir(g_font_dir);
}

#define TXT(body) "<svg xmlns='http://www.w3.org/2000/svg' width='200' height='100'><g font-family='B1U Test' font-size='100'>" body "</g></svg>"
static int svg_black(const uint8_t *px, int x, int y) { return svg_px(px, 200, x, y)[0] < 8; }
static int svg_white(const uint8_t *px, int x, int y) { return svg_px(px, 200, x, y)[0] > 247; }

static void test_svg_text(void) {
    section("svg text: font reader, layout, decoration");
    /* the font's boxes land on whole pixels: A from 10 to 70, kerned B from 70 to 110 */
    uint8_t *px = svg_draw(TXT("<text x='10' y='80'>AB</text>"), 200, 100);
    if (px) {
        CHECK(fabs(svg_ink(px, 200, 100, 0) - 7000) < 1, "A and B are 60x70 and 40x70: ink %.2f", svg_ink(px, 200, 100, 0));
        CHECK(svg_white(px, 9, 50) && svg_black(px, 10, 50) && svg_black(px, 69, 11) && svg_black(px, 70, 79) && svg_black(px, 109, 50) &&
                  svg_white(px, 110, 50) && svg_white(px, 50, 9),
              "box edges on the pixel grid, B kerned against A");
        free(px);
    }
    /* anchors: end and middle; a family that is not there falls back to the font we have */
    px = svg_draw(TXT("<text x='190' y='80' text-anchor='end'>A</text><text x='80' y='80' text-anchor='middle' font-family='Nope, serif'>B</text>"),
                  200, 100);
    if (px) {
        CHECK(svg_white(px, 119, 50) && svg_black(px, 120, 50) && svg_black(px, 179, 50) && svg_white(px, 180, 50), "text-anchor end: A from 120 to 180");
        CHECK(svg_white(px, 54, 50) && svg_black(px, 55, 50) && svg_black(px, 94, 50) && svg_white(px, 95, 50), "text-anchor middle, fallback family");
        free(px);
    }
    /* a tspan's own fill; letter-spacing after each character; kerning across the span */
    px = svg_draw(TXT("<text x='10' y='80' letter-spacing='10'>A<tspan fill='#ff0000'>B</tspan></text>"), 200, 100);
    if (px) {
        const uint8_t *r = svg_px(px, 200, 100, 50);
        CHECK(r[0] == 255 && r[1] == 0 && r[2] == 0 && svg_white(px, 79, 50) && svg_white(px, 120, 50), "red B from 80 to 120: %d,%d,%d", r[0], r[1],
              r[2]);
        free(px);
    }
    /* textLength spreads the gaps: A, space, A over 190 units; white space collapses; an entity */
    px = svg_draw(TXT("<text x='10' y='80' textLength='190'>  &#65;  \n A </text>"), 200, 100);
    if (px) {
        CHECK(svg_black(px, 69, 50) && svg_white(px, 129, 50) && svg_black(px, 130, 50) && svg_black(px, 189, 50) && svg_white(px, 190, 50),
              "textLength: the second A from 130 to 190");
        CHECK(fabs(svg_ink(px, 200, 100, 0) - 8400) < 1, "two As: ink %.2f", svg_ink(px, 200, 100, 0));
        free(px);
    }
    /* baselines: central puts the baseline (ascent - descent) / 2 below y; super raises by half the height */
    px = svg_draw(TXT("<text x='10' y='50' dominant-baseline='central'>A</text><text x='100' y='80'>x<tspan baseline-shift='super'>x</tspan></text>"),
                  200, 100);
    if (px) {
        CHECK(svg_white(px, 40, 9) && svg_black(px, 40, 10) && svg_black(px, 40, 79) && svg_white(px, 40, 80), "dominant-baseline central");
        CHECK(svg_white(px, 130, 29) && svg_black(px, 130, 30) && svg_black(px, 130, 79) && svg_white(px, 130, 80) && svg_black(px, 165, 29) &&
                  svg_white(px, 165, 30),
              "baseline-shift super: the second x 50 higher");
        free(px);
    }
    /* underline: a tenth of the size thick, half that below the baseline, the advance long */
    px = svg_draw(TXT("<text x='10' y='60' text-decoration='underline'>A</text>"), 200, 100);
    if (px) {
        CHECK(svg_white(px, 75, 64) && svg_black(px, 75, 65) && svg_black(px, 79, 74) && svg_white(px, 75, 75) && svg_white(px, 80, 70),
              "underline from y 65 to 75, x 10 to 80");
        free(px);
    }
    /* synthetic italic slants 1/4; synthetic bold grows by size/64 each side */
    px = svg_draw(TXT("<text x='10' y='80' font-style='italic'>A</text><text x='110' y='80' font-weight='900'>A</text>"), 200, 100);
    if (px) {
        CHECK(svg_white(px, 22, 15) && svg_black(px, 30, 15) && svg_black(px, 12, 78), "synthetic italic: the top leans right");
        double ink = 0;
        for (int y = 0; y < 100; y++)
            for (int x = 100; x < 200; x++) ink += (255 - svg_px(px, 200, x, y)[0]) / 255.0;
        double want = (60 + 100 / 32.0) * (70 + 100 / 32.0);
        CHECK(fabs(ink - want) / want < 0.005, "synthetic bold: ink %.1f vs %.1f", ink, want);
        free(px);
    }
    /* a clip path made of text; a missing glyph takes the .notdef advance; dx and dy */
    px = svg_draw(TXT("<defs><clipPath id='c'><text x='10' y='80'>A</text></clipPath></defs>"
                      "<rect width='100' height='100' fill='#0000ff' clip-path='url(#c)'/><text x='100' y='75' dx='5' dy='-5'>ZA</text>"),
                  200, 100);
    if (px) {
        const uint8_t *b = svg_px(px, 200, 40, 50);
        CHECK(b[0] == 0 && b[1] == 0 && b[2] == 255 && svg_white(px, 80, 50), "text as a clip path");
        CHECK(svg_white(px, 154, 50) && svg_black(px, 155, 50) && svg_black(px, 214 - 100, 69) == 0 && svg_black(px, 160, 69) &&
                  svg_white(px, 160, 70),
              "missing Z advances 50; dx 5, dy -5");
        free(px);
    }
    /* a character none of the chosen faces has comes from a face of the machine's that has it:
     * Zhe is only in "B1U Extra", where it is the 500 x 500 box */
    px = svg_draw(TXT("<text x='10' y='80'>A\xd0\x96</text>"), 200, 100);
    if (px) {
        CHECK(svg_white(px, 79, 50) && svg_black(px, 80, 50) && svg_black(px, 129, 50) && svg_white(px, 130, 50) && svg_white(px, 100, 29) &&
                  svg_black(px, 100, 30),
              "fallback by coverage: Zhe from 80 to 130, 50 high");
        free(px);
    }
    /* objectBoundingBox gradients span the text's box; the font shorthand */
    px = svg_draw("<svg xmlns='http://www.w3.org/2000/svg' width='200' height='100'><defs><linearGradient id='g'>"
                  "<stop offset='0' stop-color='#ff0000'/><stop offset='1' stop-color='#0000ff'/></linearGradient></defs>"
                  "<text x='10' y='80' style='font: 100px \"B1U Test\"' fill='url(#g)'>AA</text></svg>",
                  200, 100);
    if (px) {
        const uint8_t *l = svg_px(px, 200, 12, 50), *r = svg_px(px, 200, 135, 50);
        CHECK(l[0] > 240 && l[2] < 15 && r[2] > 200 && r[0] < 60, "gradient across the text box: %d,%d,%d .. %d,%d,%d", l[0], l[1], l[2], r[0], r[1],
              r[2]);
        free(px);
    }
    /* text counts as drawn, and draws the same in any number of bands */
    b1u_svg *s = svg_of(TXT("<text x='10' y='80' transform='rotate(10 100 50)' stroke='#0a0' stroke-width='3'>AxB</text>"));
    if (s) {
        b1u_svg_info inf;
        b1u_svg_stats(s, &inf);
        CHECK(inf.skipped == 0 && inf.shapes == 1, "text drawn: shapes %d skipped %d", inf.shapes, inf.skipped);
        float m[6];
        b1u_svg_fit(s, 200, 100, 0, m);
        uint8_t *a = malloc(200 * 100 * 3), *b = malloc(200 * 100 * 3);
        memset(a, 255, 200 * 100 * 3);
        memset(b, 255, 200 * 100 * 3);
        setenv("B1U_SVG_THREADS", "1", 1);
        b1u_svg_render(s, a, 200, 100, m, 1);
        setenv("B1U_SVG_THREADS", "7", 1);
        b1u_svg_render(s, b, 200, 100, m, 1);
        unsetenv("B1U_SVG_THREADS");
        CHECK(!memcmp(a, b, 200 * 100 * 3), "text: 7 bands draw what 1 band draws");
        free(a);
        free(b);
        b1u_svg_free(s);
    }
}

/* ------------------------------------------------------------------ svg hairlines */

/* strokes under a pixel wide, drawn as Chromium's Skia draws them on the CPU */
static void test_svg_hairlines(void) {
    section("svg hairlines: thin strokes as Skia draws them");
#define HL(w, h, body) "<svg xmlns='http://www.w3.org/2000/svg' width='" #w "' height='" #h "'>" body "</svg>"
    /* a horizontal hairline centred on a row covers that row alone, alpha scaled by the
     * width: 0.5 is 128/256 of 255, so 127 */
    uint8_t *px = svg_draw(HL(40, 20, "<line x1='10' y1='10.5' x2='30' y2='10.5' stroke='#000' stroke-width='0.5'/>"), 40, 20);
    if (px) {
        int row = 1, other = 1;
        for (int x = 0; x < 40; x++) {
            int want = x >= 10 && x < 30 ? 128 : 255;
            if (svg_px(px, 40, x, 10)[0] != want) row = 0;
            if (svg_px(px, 40, x, 9)[0] != 255 || svg_px(px, 40, x, 11)[0] != 255) other = 0;
        }
        CHECK(row && other, "0.5 wide line: row 10 at 128 across x 10..29, rows 9 and 11 untouched (%d %d)", svg_px(px, 40, 15, 10)[0],
              svg_px(px, 40, 15, 9)[0]);
        free(px);
    }
    /* a 45 degree hairline is one pixel per row (Skia's vertical walk), not a smear of three */
    px = svg_draw(HL(40, 40, "<line x1='10.5' y1='10.5' x2='30.5' y2='30.5' stroke='#000' stroke-width='0.6'/>"), 40, 40);
    if (px) {
        int one = 1;
        for (int y = 11; y < 30; y++)
            if (svg_px(px, 40, y, y)[0] != 103 || svg_px(px, 40, y - 1, y)[0] != 255 || svg_px(px, 40, y + 1, y)[0] != 255) one = 0;
        CHECK(one, "45 degree hairline: pixel (y, y) at 103 and its neighbours white (%d %d %d)", svg_px(px, 40, 19, 20)[0], svg_px(px, 40, 20, 20)[0],
              svg_px(px, 40, 21, 20)[0]);
        CHECK(svg_px(px, 40, 10, 10)[0] > 103 && svg_px(px, 40, 10, 10)[0] < 255, "the end pixel is half covered (%d)", svg_px(px, 40, 10, 10)[0]);
        free(px);
    }
    /* caps move a hairline's ends out: square by 1/2 pixel, round by pi/8 */
    double ink[3];
    const char *caps[3] = {"butt", "round", "square"};
    for (int k = 0; k < 3; k++) {
        char buf[256];
        snprintf(buf, sizeof buf, HL(40, 20, "<line x1='10' y1='10.5' x2='20' y2='10.5' stroke='#000' stroke-width='0.5' stroke-linecap='%s'/>"), caps[k]);
        px = svg_draw(buf, 40, 20);
        ink[k] = px ? svg_ink(px, 40, 20, 0) : 0;
        free(px);
    }
    CHECK(ink[0] < ink[1] && ink[1] < ink[2] && fabs(ink[2] - ink[0] - 127.0 / 255) < 0.02, "caps: butt %.3f < round %.3f < square %.3f (one more pixel)",
          ink[0], ink[1], ink[2]);
    /* a small circle is Chromium's conics cut into Skia's quads and lines: an octagon of
     * lines for r = 3, covering each pixel along it about once */
    px = svg_draw(HL(40, 40, "<circle cx='20' cy='20' r='3' fill='none' stroke='#000' stroke-width='0.5'/>"), 40, 40);
    if (px) {
        double c = svg_ink(px, 40, 40, 0);
        CHECK(c > 8.0 && c < 9.5, "r 3 hairline circle: ink %.2f (18 pixels of travel at alpha 127)", c);
        CHECK(svg_px(px, 40, 20, 20)[0] == 255 && svg_px(px, 40, 16, 16)[0] == 255, "the circle's inside and the corner outside are untouched");
        free(px);
    }
    /* a plain rect keeps its true width (Chromium frames it): the band 10.0..10.5 is in row 10
     * alone, where a hairline at 10.25 would reach row 9 (ink 30 less the rounding of 127.5) */
    px = svg_draw(HL(40, 30, "<rect x='10.25' y='10.25' width='20' height='10' fill='none' stroke='#000' stroke-width='0.5'/>"), 40, 30);
    if (px) {
        double c = svg_ink(px, 40, 30, 0);
        CHECK(fabs(c - 30) < 0.2 && svg_px(px, 40, 20, 9)[0] == 255 && abs(svg_px(px, 40, 20, 10)[0] - 128) <= 1,
              "plain rect frame: ink %.2f of 30, row 9 %d, row 10 %d", c, svg_px(px, 40, 20, 9)[0], svg_px(px, 40, 20, 10)[0]);
        free(px);
    }
    /* the test is Skia's, on the element's own axes: a unit stroke turned 25 degrees is
     * 1.12 by Skia's length estimate, so it is a true stroke, its outline filled with Skia's
     * analytic coverage: Chromium draws ink 25.83 there (measured; the band is thin and
     * slanted, so it comes out under its area of 30), where a hairline would travel 27.2 */
    px = svg_draw(HL(40, 40, "<g transform='rotate(25 20 20)'><line x1='5' y1='20' x2='35' y2='20' stroke='#000' stroke-width='1'/></g>"), 40, 40);
    if (px) {
        double c = svg_ink(px, 40, 40, 0);
        CHECK(fabs(c - 25.83) < 0.3, "turned unit stroke drawn at its width: ink %.2f of Chromium's 25.83", c);
        free(px);
    }
    /* a viewBox that fits exactly has no offset at all (computed in double, as Blink does) */
    b1u_svg *s = svg_of("<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 600 340'/>");
    if (s) {
        float m[6];
        b1u_svg_fit(s, 360, 204, 0, m);
        CHECK(m[4] == 0 && m[5] == 0 && m[0] == 0.6f && m[3] == 0.6f, "600x340 into 360x204: scale %.9g offset %g,%g", (double)m[0], (double)m[4],
              (double)m[5]);
        b1u_svg_free(s);
    }
    /* hairlines of every kind draw the same in any number of bands */
    s = svg_of(HL(120, 90, "<circle cx='30' cy='30' r='20' fill='none' stroke='#036' stroke-width='0.7'/>"
                           "<ellipse cx='80' cy='30' rx='30' ry='12' fill='#fd8' stroke='#000' stroke-width='0.4' stroke-linecap='round'/>"
                           "<rect x='10.3' y='55.6' width='40' height='25' rx='6' fill='none' stroke='#c00' stroke-width='0.9'/>"
                           "<path d='M60,85 C70,40 90,100 115,50' fill='none' stroke='#000' stroke-width='0.5' stroke-linecap='square'/>"
                           "<line x1='2' y1='88' x2='118' y2='60' stroke='#000' stroke-width='0.8' stroke-dasharray='5 3'/>"));
    if (s) {
        float m[6];
        b1u_svg_fit(s, 120, 90, 0, m);
        uint8_t *a = malloc(120 * 90 * 3), *b = malloc(120 * 90 * 3);
        memset(a, 255, 120 * 90 * 3);
        memset(b, 255, 120 * 90 * 3);
        setenv("B1U_SVG_THREADS", "1", 1);
        b1u_svg_render(s, a, 120, 90, m, 1);
        setenv("B1U_SVG_THREADS", "7", 1);
        b1u_svg_render(s, b, 120, 90, m, 1);
        unsetenv("B1U_SVG_THREADS");
        CHECK(!memcmp(a, b, 120 * 90 * 3) && svg_ink(a, 120, 90, 0) > 50, "hairlines: 7 bands draw what 1 band draws (ink %.1f)", svg_ink(a, 120, 90, 0));
        free(a);
        free(b);
        b1u_svg_free(s);
    }
#undef HL
}

/* ------------------------------------------------------------------ svg fill coverage */

/* the summed darkness (255 less channel 0) over columns x0..x1-1, rows y0..y1-1 */
static long svg_dark(const uint8_t *px, int w, int x0, int y0, int x1, int y1) {
    long t = 0;
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++) t += 255 - svg_px(px, w, x, y)[0];
    return t;
}

static void test_svg_coverage(void) {
    section("svg fill: Skia's analytic coverage");
    /* Black shapes on white, each with Chromium's own pixels: the darkness of each shape's box
     * and some edge pixels, measured from Chromium's rendering of this SVG. A path edge at
     * x = 10.3 (SkScan_AAAPath) and a <rect> edge at 40.3 (AntiFillRect) differ by one level;
     * the circle is SkPath::Oval's four conics on its box; Q and T stay quads; the rounded
     * rect's corners are conics; the ellipse sits under a transform list Blink composes in
     * double. */
    const char *svg = "<svg xmlns='http://www.w3.org/2000/svg' width='160' height='120'>"
                      "<path d='M10.3 2 L30 2 L30 20 L10.3 20 Z'/><rect x='40.3' y='2' width='20' height='18'/>"
                      "<circle cx='20.5' cy='40' r='7.3'/><path d='M45 34 L75 36 L50 48 Z'/>"
                      "<path d='M85 50 Q 100 2 115 50 Z'/><rect x='120.3' y='4.6' width='30.4' height='20.2' rx='6.7'/>"
                      "<g transform='translate(40 90) rotate(30) scale(1.3 0.8)'><ellipse rx='20' ry='10'/></g>"
                      "<path d='M90 70 q 20 30 40 0 t 20 20 z'/></svg>";
    uint8_t *px = svg_draw(svg, 160, 120);
    if (!px) return;
    static const struct {
        const char *what;
        int x0, y0, x1, y1;
        long dark;
    } box[] = {{"path edge", 0, 0, 35, 25, 90414},  {"rect edge", 36, 0, 65, 25, 91818},     {"circle", 10, 30, 32, 50, 41986},
               {"triangle", 42, 30, 80, 50, 52275}, {"quad", 82, 0, 118, 52, 121732},        {"rounded rect", 118, 0, 155, 28, 146504},
               {"turned ellipse", 5, 65, 80, 118, 166829}, {"smooth quads", 85, 55, 155, 95, 179403}};
    for (int i = 0; i < (int)(sizeof box / sizeof box[0]); i++) {
        long d = svg_dark(px, 160, box[i].x0, box[i].y0, box[i].x1, box[i].y1);
        CHECK(d == box[i].dark, "%s: darkness %ld, Chromium %ld", box[i].what, d, box[i].dark);
    }
    static const struct {
        int x, y, v;
    } pt[] = {{10, 10, 77}, {40, 10, 76}, {27, 38, 135}, {13, 38, 127}, {98, 26, 104}, {99, 26, 31},  {96, 27, 97}, {123, 5, 167},
              {122, 6, 88}, {124, 4, 248}, {120, 9, 127}, {53, 89, 121}, {19, 75, 138}, {149, 74, 180}, {149, 76, 130}};
    int bad = 0;
    for (int i = 0; i < (int)(sizeof pt / sizeof pt[0]); i++)
        if (svg_px(px, 160, pt[i].x, pt[i].y)[0] != pt[i].v) {
            if (!bad) fprintf(stderr, "  pixel %d,%d is %d, Chromium %d\n", pt[i].x, pt[i].y, svg_px(px, 160, pt[i].x, pt[i].y)[0], pt[i].v);
            bad++;
        }
    CHECK(!bad, "edge pixels as Chromium draws them (%d of %d differ)", bad, (int)(sizeof pt / sizeof pt[0]));
    free(px);
    /* the same in any number of bands, at a size where bands cut through every shape */
    b1u_svg *s = svg_of(svg);
    if (s) {
        float m[6];
        b1u_svg_fit(s, 480, 360, 0, m);
        uint8_t *a = malloc(480 * 360 * 3), *b = malloc(480 * 360 * 3);
        memset(a, 255, 480 * 360 * 3);
        memset(b, 255, 480 * 360 * 3);
        setenv("B1U_SVG_THREADS", "1", 1);
        b1u_svg_render(s, a, 480, 360, m, 1);
        setenv("B1U_SVG_THREADS", "7", 1);
        b1u_svg_render(s, b, 480, 360, m, 1);
        unsetenv("B1U_SVG_THREADS");
        CHECK(!memcmp(a, b, 480 * 360 * 3) && svg_ink(a, 480, 360, 0) > 8000, "fills: 7 bands draw what 1 band draws (ink %.1f)", svg_ink(a, 480, 360, 0));
        free(a);
        free(b);
        b1u_svg_free(s);
    }
    /* B1U_SVG_AAA=0 switches back to the area rasterizer: the exact area, 0.7 of the edge */
    setenv("B1U_SVG_AAA", "0", 1);
    px = svg_draw(svg, 160, 120);
    unsetenv("B1U_SVG_AAA");
    if (px) {
        CHECK(abs(svg_px(px, 160, 10, 10)[0] - 76) <= 1 && svg_dark(px, 160, 10, 30, 32, 50) != 41986, "B1U_SVG_AAA=0: area coverage (edge pixel %d)",
              svg_px(px, 160, 10, 10)[0]);
        free(px);
    }
}

static void test_svg_tiles(void) {
    section("svg fill: Chromium's raster tiles and Skia's edge clipper");
    /* A 600 x 400 page is drawn by Chromium in tiles of 256 that overlap by a border pixel:
     * the page shows columns 0..254 from the first tile, 255..508 from the second (its device
     * starting at 254) and the rest from the third, and the same for rows. Each shape here
     * crosses a seam, where Skia's edge clipper cuts it to the tile; the darkness of each
     * shape's box and the seam pixels are Chromium's own, measured from its rendering of this
     * SVG. Drawn as one device, the pixels at the seams come out up to 82 levels off. */
    const char *svg = "<svg xmlns='http://www.w3.org/2000/svg' width='600' height='400'>"
                      "<path d='M200.3 30.7 L330.6 90.2 L240.1 170.9 Z'/>"
                      "<path d='M465.7 51 C490.1 10.4 530.3 20.5 542.5 68.5 L490.2 120.3 Z'/>"
                      "<path d='M105.7 211 Q154.7 233.4 182.5 268.5 L130.2 320.3 Z'/>"
                      "<path d='M230.3 230.7 Q290.1 220.4 280.5 280.5 L240.2 290.3 Z'/>"
                      "<path d='M480.3 230.7 Q540.1 225.4 530.5 280.5 L490.2 290.3 Z'/></svg>";
    static const struct {
        const char *what;
        int x0, y0, x1, y1;
        long dark;
    } box[] = {{"triangle across x 255", 195, 25, 335, 175, 2026790},       {"cubic across x 509", 460, 5, 548, 125, 1096984},
               {"quad across y 255", 100, 205, 188, 325, 982405},           {"quad across x and y 255", 225, 215, 295, 295, 613555},
               {"quad across x 509 and y 255", 475, 220, 545, 295, 593481}};
    static const struct {
        int x, y, v;
    } pt[] = {{490, 27, 160}, {522, 33, 100}, {513, 234, 64},  {520, 238, 112}, {268, 234, 187}, {528, 248, 151},
              {509, 26, 168}, {276, 242, 215}, {531, 258, 215}, {267, 146, 143}, {256, 230, 51},  {535, 49, 183}};
    for (int pass = 0; pass < 2; pass++) {
        if (pass) setenv("B1U_SVG_TILES", "0", 1);
        uint8_t *px = svg_draw(svg, 600, 400);
        unsetenv("B1U_SVG_TILES");
        if (!px) return;
        int boxes_off = 0, bad = 0;
        for (int i = 0; i < (int)(sizeof box / sizeof box[0]); i++) {
            long d = svg_dark(px, 600, box[i].x0, box[i].y0, box[i].x1, box[i].y1);
            if (!pass) CHECK(d == box[i].dark, "%s: darkness %ld, Chromium %ld", box[i].what, d, box[i].dark);
            boxes_off += d != box[i].dark;
        }
        for (int i = 0; i < (int)(sizeof pt / sizeof pt[0]); i++)
            if (svg_px(px, 600, pt[i].x, pt[i].y)[0] != pt[i].v) {
                if (!bad && !pass) fprintf(stderr, "  pixel %d,%d is %d, Chromium %d\n", pt[i].x, pt[i].y, svg_px(px, 600, pt[i].x, pt[i].y)[0], pt[i].v);
                bad++;
            }
        if (!pass) CHECK(!bad, "seam pixels as Chromium draws them (%d of %d differ)", bad, (int)(sizeof pt / sizeof pt[0]));
        else CHECK(boxes_off == 5 && bad == (int)(sizeof pt / sizeof pt[0]), "B1U_SVG_TILES=0: one device, so every seam pixel differs (%d of %d)", bad,
                   (int)(sizeof pt / sizeof pt[0]));
        free(px);
    }
    /* the same in any number of bands: bands cut through tiles */
    b1u_svg *s = svg_of(svg);
    if (s) {
        float m[6];
        b1u_svg_fit(s, 600, 400, 0, m);
        uint8_t *a = malloc(600 * 400 * 3), *b = malloc(600 * 400 * 3);
        memset(a, 255, 600 * 400 * 3);
        memset(b, 255, 600 * 400 * 3);
        setenv("B1U_SVG_THREADS", "1", 1);
        b1u_svg_render(s, a, 600, 400, m, 1);
        setenv("B1U_SVG_THREADS", "7", 1);
        b1u_svg_render(s, b, 600, 400, m, 1);
        unsetenv("B1U_SVG_THREADS");
        CHECK(!memcmp(a, b, 600 * 400 * 3), "tiles: 7 bands draw what 1 band draws");
        free(a);
        free(b);
        b1u_svg_free(s);
    }
    /* a path reaching far beyond every tile is cut, not dropped: a band across the page from
     * x = -1e7 to 1e7, and a huge quad whose visible part is a band too (edge rows as
     * Chromium draws them) */
    uint8_t *px = svg_draw("<svg xmlns='http://www.w3.org/2000/svg' width='600' height='400'>"
                           "<path d='M-1e7 100.5 L1e7 100.5 L1e7 110.5 L-1e7 110.5 Z'/>"
                           "<path d='M-3e6 300 Q300 299 3e6 300 L3e6 320 L-3e6 320 Z'/></svg>",
                           600, 400);
    if (px) {
        int ok = 1;
        for (int x = 0; x < 600; x += 7) ok &= svg_px(px, 600, x, 105)[0] == 0 && svg_px(px, 600, x, 310)[0] == 0 && svg_px(px, 600, x, 200)[0] == 255;
        CHECK(ok && svg_px(px, 600, 300, 100)[0] == 127 && svg_px(px, 600, 300, 110)[0] == 127 && svg_px(px, 600, 300, 299)[0] == 127,
              "paths far beyond the tiles are cut to them (edge rows %d, %d, %d; Chromium 127)", svg_px(px, 600, 300, 100)[0], svg_px(px, 600, 300, 110)[0],
              svg_px(px, 600, 300, 299)[0]);
        free(px);
    }
}

static void test_svg_blend(void) {
    section("svg fill: colours blended as Skia's 32-bit blitters blend them");
    /* Opaque, translucent and overlapping colours: big curved shapes (runs and pairs of
     * coverage), shapes small enough for Skia's coverage mask, a rect, and two shapes across
     * the tile edge at x 255 (the page is 520 tall, so Chromium draws it in tiles of 256),
     * where Skia's clip blitter turns pairs into runs. The ink of each channel and the pixels
     * are Chromium's own, measured from its rendering of this SVG; a float blend comes out 1
     * off at 3,739 pixels here, and pairs blended as pairs across the tile edge at 97. */
    const char *svg = "<svg xmlns='http://www.w3.org/2000/svg' width='300' height='520'>"
                      "<path d='M10.3 20.7 Q60.1 0.4 90.5 50.5 L40.2 100.3 Z' fill='#70c618'/>"
                      "<ellipse cx='80.4' cy='60.6' rx='45.3' ry='30.2' fill='#d02a40' fill-opacity='0.6'/>"
                      "<path d='M100.2 10.4 L150.7 30.1 L120.3 90.8 Z' fill='#2050e0' fill-opacity='0.35'/>"
                      "<circle cx='135.5' cy='108.3' r='9.7' fill='#f0a010'/>"
                      "<path d='M160.4 95.2 L185.6 101.7 L170.1 121.3 Z' fill='#8030c0' fill-opacity='0.5'/>"
                      "<rect x='20.3' y='108.6' width='60.4' height='9.5' fill='#3080b0'/>"
                      "<path d='M230.3 20.7 Q290.1 10.4 280.5 70.5 L240.2 80.3 Z' fill='#70c618'/>"
                      "<path d='M200.6 60.2 Q250.3 140.8 290.2 90.4 L260.1 120.7 Z' fill='#c04020' fill-opacity='0.7'/></svg>";
    static const long ink[3] = {1144580, 1114328, 1856043};
    static const struct {
        const char *what;
        int x, y;
        uint8_t c[3];
    } pt[] = {{"opaque quad", 32, 14, {246, 252, 240}},
              {"opaque quad under the ellipse", 82, 54, {170, 104, 47}},
              {"translucent ellipse", 73, 30, {118, 186, 26}},
              {"translucent ellipse", 89, 90, {249, 229, 231}},
              {"translucent triangle", 100, 10, {235, 240, 253}},
              {"translucent triangle", 123, 55, {159, 110, 169}},
              {"small circle (mask)", 133, 98, {254, 246, 232}},
              {"small circle (mask)", 138, 117, {251, 226, 182}},
              {"small translucent triangle (mask)", 160, 95, {235, 223, 245}},
              {"small translucent triangle (mask)", 170, 105, {191, 151, 223}},
              {"rect", 20, 109, {109, 166, 199}},
              {"rect", 80, 118, {240, 246, 250}},
              {"opaque quad across x 255", 271, 26, {251, 254, 248}},
              {"opaque quad across x 255", 273, 29, {144, 211, 76}},
              {"translucent quad across x 255", 204, 64, {221, 152, 134}},
              {"translucent quad across x 255", 241, 102, {212, 126, 104}}};
    uint8_t *px = svg_draw(svg, 300, 520);
    if (px) {
        long got[3] = {0, 0, 0};
        for (size_t i = 0; i < (size_t)300 * 520 * 3; i++) got[i % 3] += 255 - px[i];
        CHECK(got[0] == ink[0] && got[1] == ink[1] && got[2] == ink[2], "ink per channel %ld %ld %ld, Chromium %ld %ld %ld", got[0], got[1], got[2], ink[0],
              ink[1], ink[2]);
        int bad = 0;
        for (int i = 0; i < (int)(sizeof pt / sizeof pt[0]); i++) {
            const uint8_t *p = svg_px(px, 300, pt[i].x, pt[i].y);
            if (memcmp(p, pt[i].c, 3)) {
                if (!bad) fprintf(stderr, "  %s at %d,%d: %d %d %d, Chromium %d %d %d\n", pt[i].what, pt[i].x, pt[i].y, p[0], p[1], p[2], pt[i].c[0], pt[i].c[1], pt[i].c[2]);
                bad++;
            }
        }
        CHECK(!bad, "edge pixels as Chromium blends them (%d of %d differ)", bad, (int)(sizeof pt / sizeof pt[0]));
        free(px);
    }
    /* Paint is rounded to 8 bits half up, as Chromium rounds it: an opacity of 0.7 is 178.5
     * of 255 in float and draws as 179, 0.3 as 77; rgb(0.5, 1.5, 2.5) is 1, 2, 3. hsl() in its
     * forms. Each value is Chromium's, inside a rect on white. */
    px = svg_draw("<svg xmlns='http://www.w3.org/2000/svg' width='100' height='40'><rect width='20' height='20' fill-opacity='0.7'/>"
                  "<rect x='20' width='20' height='20' fill-opacity='0.3'/><rect x='40' width='20' height='20' fill='#c04020' fill-opacity='0.7'/>"
                  "<rect x='60' width='20' height='20' fill='rgb(50%,30%,70%)'/><rect x='80' width='20' height='20' fill='rgb(0.5,1.5,2.5)'/>"
                  "<rect y='20' width='20' height='20' fill='hsl(120,50%,50%)'/><rect x='20' y='20' width='20' height='20' fill='hsl(200deg 60% 40% / 70%)'/>"
                  "<rect x='40' y='20' width='20' height='20' fill='hsl(0.5turn,40%,70%)'/><rect x='60' y='20' width='20' height='20' fill='hsla(150,60%,40%,.35)'/>"
                  "<rect x='80' y='20' width='20' height='20' fill='hsl(-60,70%,55%)'/></svg>",
                  100, 40);
    if (px) {
        static const uint8_t want[10][3] = {{76, 76, 76},    {178, 178, 178}, {211, 121, 98},  {128, 77, 179},  {1, 2, 3},
                                            {64, 191, 64},   {105, 162, 190}, {148, 209, 209}, {180, 223, 202}, {221, 60, 221}};
        static const char *what[10] = {"fill-opacity 0.7", "fill-opacity 0.3", "#c04020 at 0.7", "rgb(50%,30%,70%)", "rgb(0.5,1.5,2.5)",
                                       "hsl(120,50%,50%)", "hsl(200deg 60% 40% / 70%)", "hsl(0.5turn,40%,70%)", "hsla(150,60%,40%,.35)", "hsl(-60,70%,55%)"};
        for (int i = 0; i < 10; i++) {
            const uint8_t *p = svg_px(px, 100, 10 + 20 * (i % 5), 10 + 20 * (i / 5));
            CHECK(!memcmp(p, want[i], 3), "%s: %d %d %d, Chromium %d %d %d", what[i], p[0], p[1], p[2], want[i][0], want[i][1], want[i][2]);
        }
        free(px);
    }
}

static void test_svg_hair_edges(void) {
    section("svg thin strokes and page edges: blended, and clipped per tile, as Chromium draws them");
    /* Strokes a pixel wide or less, in colour and at part opacity: a horizontal and a vertical
     * line (Skia blends their coverage as runs), a shallow and a steep line (pairs), circles;
     * lines and a circle across the tile edge at x 511 (the page is 120 tall, so Chromium draws
     * it in tiles 512 wide), each tile clipping them for itself; and strokes and fills across the
     * page's right and bottom edges, where the tile is cut at the edge of the image. The ink of
     * each channel and the pixels are Chromium's own, measured from its rendering of this SVG.
     * Without the cut at the page's edge this comes out wrong at 40 pixels; without the clip at
     * the tile edge as well, at 343; with the strokes also blended in float, at 1,222. */
    const char *svg = "<svg xmlns='http://www.w3.org/2000/svg' width='520' height='120' fill='none'>"
                      "<path d='M10.3 20.4 H120.6' stroke='#70c618'/>"
                      "<path d='M20.3 30.2 V110.7' stroke='#d02a40' stroke-opacity='0.6' stroke-width='0.8'/>"
                      "<path d='M30.2 35.3 L200.7 60.9' stroke='#2050e0' stroke-opacity='0.7'/>"
                      "<path d='M40.4 40.1 L60.9 115.3' stroke='#806020' stroke-width='0.6'/>"
                      "<circle cx='100.5' cy='85.2' r='22.3' stroke='#d02a40' stroke-width='0.9'/>"
                      "<path d='M440.2 10.3 L580.6 50.1' stroke='#70c618'/>"
                      "<path d='M505.3 5.2 L515.9 115.7' stroke='#2050e0' stroke-opacity='0.6'/>"
                      "<path d='M470.1 60.3 L560.4 62.9' stroke='#000'/>"
                      "<circle cx='510.4' cy='80.6' r='25.2' stroke='#806020'/>"
                      "<path d='M380.5 100.2 H600' stroke='#d02a40' stroke-width='0.7'/>"
                      "<path d='M210.3 80.2 L290.6 145.1 L190.2 140.3 Z' fill='#c04020' fill-opacity='0.7'/>"
                      "<path d='M488.3 107.2 L560.7 112.9 L493.1 118.3 Z' fill='#30a0b0'/></svg>";
    static const long ink[3] = {216066, 319392, 354082};
    static const struct {
        const char *what;
        int x, y;
        uint8_t c[3];
    } pt[] = {{"horizontal line (a run)", 120, 19, {246, 252, 240}},
              {"vertical line, 0.8 wide (a run)", 20, 109, {238, 175, 183}},
              {"shallow line at 0.7 opacity (pairs)", 198, 61, {245, 247, 253}},
              {"steep line, 0.6 wide (pairs)", 60, 110, {248, 246, 243}},
              {"circle, 0.9 wide", 121, 80, {245, 213, 218}},
              {"circle, 0.9 wide", 123, 85, {244, 203, 208}},
              {"line across the tile edge at x 511", 509, 30, {194, 231, 156}},
              {"steep line across the tile edge", 510, 68, {238, 242, 253}},
              {"line across the page's edge", 519, 62, {203, 203, 203}},
              {"line across the page's edge", 515, 32, {234, 246, 222}},
              {"fill across the page's right edge", 519, 116, {196, 228, 233}},
              {"fill across the page's bottom edge", 197, 117, {246, 229, 225}},
              {"fill across the page's bottom edge", 197, 118, {232, 184, 171}}};
    uint8_t *px = svg_draw(svg, 520, 120);
    if (px) {
        long got[3] = {0, 0, 0};
        for (size_t i = 0; i < (size_t)520 * 120 * 3; i++) got[i % 3] += 255 - px[i];
        CHECK(got[0] == ink[0] && got[1] == ink[1] && got[2] == ink[2], "ink per channel %ld %ld %ld, Chromium %ld %ld %ld", got[0], got[1], got[2], ink[0],
              ink[1], ink[2]);
        int bad = 0;
        for (int i = 0; i < (int)(sizeof pt / sizeof pt[0]); i++) {
            const uint8_t *p = svg_px(px, 520, pt[i].x, pt[i].y);
            if (memcmp(p, pt[i].c, 3)) {
                if (!bad) fprintf(stderr, "  %s at %d,%d: %d %d %d, Chromium %d %d %d\n", pt[i].what, pt[i].x, pt[i].y, p[0], p[1], p[2], pt[i].c[0], pt[i].c[1], pt[i].c[2]);
                bad++;
            }
        }
        CHECK(!bad, "thin strokes and page edges as Chromium draws them (%d of %d differ)", bad, (int)(sizeof pt / sizeof pt[0]));
        free(px);
    }
    /* Caps: a contour that ends in a close has none (Skia's hair_path), so a closed path with
     * square caps and a rounded rect with round caps draw as with butt caps, while an open path
     * keeps its square caps. Chromium's ink and pixels; capping the closed contours too comes
     * out wrong at 231 pixels here. */
    px = svg_draw("<svg xmlns='http://www.w3.org/2000/svg' width='200' height='60' fill='none'>"
                  "<path d='M10.3 10.2 L60.6 20.7 L30.1 50.4 Z' stroke='#2050e0' stroke-linecap='square'/>"
                  "<rect x='80.3' y='10.6' width='40.4' height='30.2' rx='3' stroke='#806020' stroke-linecap='round'/>"
                  "<path d='M140.2 10.3 L190.7 14.2 L160.4 50.1' stroke='#000' stroke-linecap='square'/></svg>",
                  200, 60);
    if (px) {
        static const long cink[3] = {66023, 64582, 55812};
        static const struct {
            const char *what;
            int x, y;
            uint8_t c[3];
        } cp[] = {{"closed path's corner, square caps", 29, 50, {224, 231, 250}}, {"closed path's corner, square caps", 29, 48, {106, 138, 234}},
                  {"closed path's corner, square caps", 28, 48, {180, 196, 244}}, {"rounded rect's start, round caps", 83, 10, {160, 137, 89}},
                  {"rounded rect's start, round caps", 83, 11, {246, 244, 240}},  {"open path's square cap", 139, 10, {197, 197, 197}}};
        long got[3] = {0, 0, 0};
        for (size_t i = 0; i < (size_t)200 * 60 * 3; i++) got[i % 3] += 255 - px[i];
        CHECK(got[0] == cink[0] && got[1] == cink[1] && got[2] == cink[2], "caps: ink per channel %ld %ld %ld, Chromium %ld %ld %ld", got[0], got[1], got[2],
              cink[0], cink[1], cink[2]);
        int bad = 0;
        for (int i = 0; i < (int)(sizeof cp / sizeof cp[0]); i++) {
            const uint8_t *p = svg_px(px, 200, cp[i].x, cp[i].y);
            if (memcmp(p, cp[i].c, 3)) {
                if (!bad) fprintf(stderr, "  %s at %d,%d: %d %d %d, Chromium %d %d %d\n", cp[i].what, cp[i].x, cp[i].y, p[0], p[1], p[2], cp[i].c[0], cp[i].c[1], cp[i].c[2]);
                bad++;
            }
        }
        CHECK(!bad, "no caps on closed contours, as Chromium draws them (%d of %d differ)", bad, (int)(sizeof cp / sizeof cp[0]));
        free(px);
    }
}

static void test_svg_layers(void) {
    section("svg layers: group opacity in 8-bit premultiplied layers, as Skia's saveLayer keeps them");
    /* Groups at part opacity, each with two shapes, so each draws into a layer of its own: two
     * circles at 0.6 (one at fill opacity 0.7 as well), a group at 0.5 inside one at 0.7, a
     * group at 0.999 (its alpha rounds to 255, a plain source-over), and black and white at 0.3.
     * Skia keeps a layer as 8-bit premultiplied pixels and blends it back with the group's alpha
     * rounded to 8 bits. The ink of each channel and the pixels are Chromium's own, measured from
     * its rendering of this SVG; with the layers kept in float, 5,754 pixels come out wrong. */
    const char *svg = "<svg xmlns='http://www.w3.org/2000/svg' width='240' height='80'>"
                      "<g opacity='0.6'><circle cx='30.3' cy='30.7' r='22.2' fill='#d02a40'/>"
                      "<circle cx='50.6' cy='40.2' r='20.2' fill='#2050e0' fill-opacity='0.7'/></g>"
                      "<g opacity='0.7'><g opacity='0.5'><ellipse cx='110.4' cy='30.3' rx='25.2' ry='18.7' fill='#70c618'/>"
                      "<rect x='95.2' y='35.6' width='30.3' height='25.4' fill='#000'/></g>"
                      "<rect x='120.3' y='20.6' width='30.2' height='30.7' fill='#806020'/></g>"
                      "<g opacity='0.999'><circle cx='175.2' cy='30.3' r='18.4' fill='#2050e0'/>"
                      "<circle cx='195.5' cy='35.6' r='15.2' fill='#d02a40'/></g>"
                      "<g opacity='0.3'><circle cx='200.3' cy='60.4' r='15.6' fill='#000'/>"
                      "<circle cx='220.6' cy='55.3' r='12.4' fill='#fff' fill-opacity='0.8'/></g></svg>";
    static const long ink[3] = {615539, 779955, 644558};
    static const struct {
        const char *what;
        int x, y;
        uint8_t c[3];
    } pt[] = {{"circle at 0.6", 20, 20, {226, 126, 140}},
              {"two circles overlapping at 0.6", 40, 35, {152, 142, 207}},
              {"circle at fill opacity 0.7 in 0.6", 60, 45, {160, 181, 241}},
              {"circle's edge at 0.6", 30, 8, {241, 194, 200}},
              {"ellipse at 0.5 in 0.7", 105, 25, {204, 234, 173}},
              {"black over the ellipse at 0.5 in 0.7", 110, 45, {165, 165, 165}},
              {"rect over the inner group at 0.7", 122, 40, {165, 143, 98}},
              {"circle over circle at 0.999", 190, 35, {208, 42, 64}},
              {"circle's edge at 0.999", 176, 12, {52, 95, 226}},
              {"black at 0.3", 195, 60, {177, 177, 177}},
              {"white over black at 0.3", 208, 58, {202, 202, 202}}};
    uint8_t *px = svg_draw(svg, 240, 80);
    if (px) {
        long got[3] = {0, 0, 0};
        for (size_t i = 0; i < (size_t)240 * 80 * 3; i++) got[i % 3] += 255 - px[i];
        CHECK(got[0] == ink[0] && got[1] == ink[1] && got[2] == ink[2], "layers: ink per channel %ld %ld %ld, Chromium %ld %ld %ld", got[0], got[1], got[2],
              ink[0], ink[1], ink[2]);
        int bad = 0;
        for (int i = 0; i < (int)(sizeof pt / sizeof pt[0]); i++) {
            const uint8_t *p = svg_px(px, 240, pt[i].x, pt[i].y);
            if (memcmp(p, pt[i].c, 3)) {
                if (!bad) fprintf(stderr, "  %s at %d,%d: %d %d %d, Chromium %d %d %d\n", pt[i].what, pt[i].x, pt[i].y, p[0], p[1], p[2], pt[i].c[0], pt[i].c[1], pt[i].c[2]);
                bad++;
            }
        }
        CHECK(!bad, "group opacity as Chromium blends its layers (%d of %d differ)", bad, (int)(sizeof pt / sizeof pt[0]));
        free(px);
    }
    b1u_svg *s = svg_of(svg); /* at 480 x 160 the page is drawn in bands, each with its own layers */
    if (s) {
        float m[6];
        b1u_svg_fit(s, 480, 160, 0, m);
        uint8_t *a = malloc(480 * 160 * 3), *b = malloc(480 * 160 * 3);
        memset(a, 255, 480 * 160 * 3);
        memset(b, 255, 480 * 160 * 3);
        setenv("B1U_SVG_THREADS", "1", 1);
        b1u_svg_render(s, a, 480, 160, m, 1);
        setenv("B1U_SVG_THREADS", "7", 1);
        b1u_svg_render(s, b, 480, 160, m, 1);
        unsetenv("B1U_SVG_THREADS");
        CHECK(!memcmp(a, b, 480 * 160 * 3), "layers: 7 threads draw what 1 thread draws");
        free(a);
        free(b);
        b1u_svg_free(s);
    }
    /* One shape at part opacity needs no layer: Chromium folds the opacity into the shape's own
     * paint, a pattern's as well. Inside the stars Chromium draws 243 112 112; a layer blended
     * back would give 243 111 111. */
    px = svg_draw("<svg xmlns='http://www.w3.org/2000/svg' width='80' height='50'><defs>"
                  "<pattern id='p' width='30' height='30' patternUnits='userSpaceOnUse'><use href='#s' transform='scale(0.5)'/></pattern>"
                  "<path id='s' d='M30,2 L37,22 L58,22 L41,35 L48,56 L30,43 L12,56 L19,35 L2,22 L23,22 Z' fill='#e33'/></defs>"
                  "<rect x='5' y='5' width='70' height='40' fill='url(#p)' opacity='0.7'/></svg>",
                  80, 50);
    if (px) {
        static const int sp[][2] = {{15, 16}, {45, 16}, {16, 20}, {45, 40}, {15, 40}};
        int bad = 0;
        for (int i = 0; i < 5; i++) {
            const uint8_t *p = svg_px(px, 80, sp[i][0], sp[i][1]);
            if (p[0] != 243 || p[1] != 112 || p[2] != 112) {
                if (!bad) fprintf(stderr, "  inside a star at %d,%d: %d %d %d, Chromium 243 112 112\n", sp[i][0], sp[i][1], p[0], p[1], p[2]);
                bad++;
            }
        }
        CHECK(!bad, "a pattern-filled shape's opacity folds into its paint (%d of 5 differ)", bad);
        free(px);
    }
    /* Chromium folds only when no clip or transform comes between the opacity and the draw.
     * Black at 0.5 is 127 folded and 126 through a layer; these are Chromium's values. */
    px = svg_draw("<svg xmlns='http://www.w3.org/2000/svg' width='300' height='20'><defs><rect id='r' y='5' width='20' height='10'/></defs>"
                  "<g opacity='0.5'><rect x='5' y='5' width='20' height='10'/></g>"
                  "<g opacity='0.5'><rect x='30' y='5' width='20' height='10' transform='translate(5)'/></g>"
                  "<g opacity='0.5' transform='translate(5)'><rect x='60' y='5' width='20' height='10'/></g>"
                  "<rect x='90' y='5' width='20' height='10' transform='translate(5)' opacity='0.5'/>"
                  "<use href='#r' x='125' opacity='0.5'/>"
                  "<g opacity='0.5'><use href='#r' x='155'/></g>"
                  "<g opacity='0.5' transform='translate(185)'><svg><rect y='5' width='20' height='10'/></svg></g>"
                  "<g opacity='0.5'><g><rect x='215' y='5' width='20' height='10'/></g></g>"
                  "<g opacity='0.5'><rect x='245' y='5' width='20' height='10' transform='translate(0)'/></g>"
                  "<g opacity='0.5'><g transform='translate(5)'><rect x='270' y='5' width='20' height='10'/></g></g></svg>",
                  300, 20);
    if (px) {
        static const struct {
            const char *what;
            int v;
        } fc[] = {{"a rect alone in a group", 127},
                  {"a rect with a transform of its own, in a group", 126},
                  {"a rect in a transformed group", 127},
                  {"a rect with its own opacity and transform", 127},
                  {"a <use> with x and opacity", 127},
                  {"a <use> with x, in a group", 126},
                  {"a nested <svg> (a clip), in a group", 126},
                  {"a rect in a plain group, in a group", 127},
                  {"a rect with an identity transform, in a group", 127},
                  {"a rect in a transformed group, in a group", 126}};
        int bad = 0;
        for (int i = 0; i < 10; i++) {
            int v = svg_px(px, 300, 30 * i + 15, 10)[0];
            if (v != fc[i].v) {
                if (!bad) fprintf(stderr, "  %s: %d, Chromium %d\n", fc[i].what, v, fc[i].v);
                bad++;
            }
        }
        CHECK(!bad, "opacity folds into the paint only where Chromium folds it (%d of 10 differ)", bad);
        free(px);
    }
    /* A paint at alpha 0 is still a drawing to Chromium, and a group at opacity 0 still a layer:
     * beside a rect each keeps the group's layer (126), where a fill of none, a hidden rect or
     * one of no width does not (127). Chromium's values, at x = 15 + 30 i. */
    px = svg_draw("<svg xmlns='http://www.w3.org/2000/svg' width='200' height='20'>"
                  "<g opacity='0.5'><rect x='5' y='5' width='20' height='10'/><rect x='5' y='5' width='20' height='10' fill-opacity='0'/></g>"
                  "<g opacity='0.5'><rect x='35' y='5' width='20' height='10'/><rect x='35' y='5' width='20' height='10' fill='none'/></g>"
                  "<g opacity='0.5'><rect x='65' y='5' width='20' height='10'/><rect x='65' y='5' width='20' height='10' visibility='hidden'/></g>"
                  "<g opacity='0.5'><rect x='95' y='5' width='20' height='10'/><g opacity='0'><rect x='95' y='5' width='20' height='10'/></g></g>"
                  "<g opacity='0.5'><rect x='125' y='5' width='20' height='10'/>"
                  "<rect x='125' y='5' width='20' height='10' fill='#fff' fill-opacity='0' stroke='#000' stroke-opacity='0'/></g>"
                  "<g opacity='0.5'><rect x='155' y='5' width='20' height='10'/><rect x='155' y='5' width='0' height='10'/></g></svg>",
                  200, 20);
    if (px) {
        static const int want[6] = {126, 127, 127, 126, 126, 127};
        int bad = 0;
        for (int i = 0; i < 6; i++) {
            int v = svg_px(px, 200, 30 * i + 15, 10)[0];
            if (v != want[i]) {
                if (!bad) fprintf(stderr, "  group %d: %d, Chromium %d\n", i, v, want[i]);
                bad++;
            }
        }
        CHECK(!bad, "drawings at alpha 0 keep a layer as in Chromium (%d of 6 differ)", bad);
        free(px);
    }
    /* One shape whose fill or stroke is at alpha 0 draws twice, so its group keeps a layer
     * (126); a fill of none or a stroke of no width leaves one draw, folded (127). Chromium's
     * values, on the stroke (x = 6 + 30 i) and inside (x = 15 + 30 i). */
    px = svg_draw("<svg xmlns='http://www.w3.org/2000/svg' width='200' height='30'>"
                  "<g opacity='0.5'><rect x='5' y='5' width='20' height='20' fill-opacity='0' stroke='#000' stroke-width='6'/></g>"
                  "<g opacity='0.5'><rect x='35' y='5' width='20' height='20' stroke='#000' stroke-opacity='0' stroke-width='6'/></g>"
                  "<g opacity='0.5'><rect x='65' y='5' width='20' height='20' fill='none' stroke='#000' stroke-width='6'/></g>"
                  "<g opacity='0.5'><rect x='95' y='5' width='20' height='20' stroke='#000' stroke-width='0'/></g>"
                  "<g opacity='0.5'><rect x='125' y='5' width='20' height='20' fill='#000' fill-opacity='0'/></g>"
                  "<rect x='155' y='5' width='20' height='20' fill-opacity='0' stroke='#000' stroke-width='6' opacity='0.5'/></svg>",
                  200, 30);
    if (px) {
        static const int edge[6] = {126, 126, 127, 127, 255, 126}, in[6] = {255, 126, 255, 127, 255, 255};
        int bad = 0;
        for (int i = 0; i < 6; i++) {
            int e = svg_px(px, 200, 30 * i + 6, 15)[0], v = svg_px(px, 200, 30 * i + 15, 15)[0];
            if (e != edge[i] || v != in[i]) {
                if (!bad) fprintf(stderr, "  rect %d: stroke %d inside %d, Chromium %d %d\n", i, e, v, edge[i], in[i]);
                bad++;
            }
        }
        CHECK(!bad, "a paint at alpha 0 still counts as a draw for the fold (%d of 6 differ)", bad);
        free(px);
    }
}

/* A layer's bounds as Blink sets them (paint_chunks_to_cc_layer.cc): the union of its drawings'
 * visual rects, each the shape's box (its tight bounds) grown by half the stroke width, times
 * the miter limit on a path with miter joins or sqrt 2 for square caps on a path or line, and
 * rounded out in the shape's own space; Skia rounds the union out on the canvas and makes the
 * layer that big. Two quads in a group at 0.45 bulge right to x = 371.3 with a control point at
 * 380.6, and reach up to y = 119.1 with a control point at 110.4: unless the layer reaches past
 * both, Skia cuts the quads at their extremes against its edge (SkEdgeClipper), which moves
 * their edge pixels by up to 12. A faint rect at the start of the group widens the layer up and
 * left; what follows it decides the right edge. Chromium's pixels on the quads' edge: */
static void test_svg_layer_bounds(void) {
    section("svg layers: each layer as big as Blink bounds it");
    static const struct {
        int x, y, cut, whole;
    } qe[] = {{367, 150, 223, 235}, {336, 122, 238, 249}, {351, 130, 148, 159}, {325, 120, 185, 176}, {363, 142, 223, 215}, {346, 127, 144, 152}};
    static const struct {
        const char *what, *pre, *post;
        int cut;
    } sh[] = {
        {"the quads alone", "", "", 1},
        {"a path of one segment is a line: butt caps add half the width (376)", "F", "<path d='M360 230 L360 280' stroke='#246' stroke-width='32'/>", 1},
        {"a path of one segment with square caps: sqrt 2 (383)", "F", "<path d='M360 230 L360 280' stroke='#246' stroke-width='32' stroke-linecap='square'/>", 0},
        {"<line> with square caps (383)", "F", "<line x1='360' y1='240' x2='360' y2='280' stroke='#246' stroke-width='32' stroke-linecap='square'/>", 0},
        {"a path with miter joins, limit 4 (380)", "F", "<path d='M340 230 L360 250 L340 270' stroke='#246' stroke-width='10' fill='none'/>", 1},
        {"a path with miter joins, limit 4.2 (381)", "F",
         "<path d='M340 230 L360 250 L340 270' stroke='#246' stroke-width='10' fill='none' stroke-miterlimit='4.2'/>", 0},
        {"a <rect>'s stroke adds half its width, square caps or not (380)", "F",
         "<rect x='300' y='235' width='60' height='30' stroke='#246' stroke-width='40' fill='#9ab' stroke-linecap='square'/>", 1},
        {"rounded out in the rect's own space, before its scale (385)", "F", "<rect x='54.1' y='35' width='0.1' height='0.1' transform='scale(7)' fill='#246'/>", 0},
        {"a rect at fill opacity 0 counts (380)", "", "<rect x='370' y='280' width='10' height='10' fill='#246' fill-opacity='0'/>", 1},
        {"a rect at fill opacity 0 counts (390)", "F", "<rect x='370' y='280' width='20' height='10' fill='#246' fill-opacity='0'/>", 0},
        {"a group at opacity 0 counts (390)", "F", "<g opacity='0'><rect x='370' y='280' width='20' height='10' fill='#246'/></g>", 0},
        {"a rect with no paint does not (390)", "F", "<rect x='370' y='280' width='20' height='10' fill='none'/>", 1},
        {"a hidden rect does not (390)", "F", "<rect x='370' y='280' width='20' height='10' fill='#246' visibility='hidden'/>", 1},
        {"a layer inside bounds its own content", "", "<rect x='385' y='280' width='10' height='10' fill='#246'/>", -1},
    };
    const char *quads = "<path d='M290.3 120.2 Q380.6 110.4 370.2 190.7 L300.4 200.3 Z' fill='#000'/>"
                        "<path d='M310.4 140.3 Q350.2 130.2 360.6 180.4 Z' fill='#f0e010'/>";
    const char *faint = "<rect x='280' y='100' width='95' height='120' fill='#fff' fill-opacity='0.004'/>";
    int nsh = (int)(sizeof sh / sizeof sh[0]), wrong = 0;
    char svg[2048];
    for (int i = 0; i < nsh; i++) {
        if (sh[i].cut < 0) /* the quads in a layer of their own, inside one widened by a rect */
            snprintf(svg, sizeof svg, "<svg xmlns='http://www.w3.org/2000/svg' width='400' height='300'><g opacity='0.45'><g opacity='0.8'>%s</g>%s</g></svg>", quads,
                     sh[i].post);
        else
            snprintf(svg, sizeof svg, "<svg xmlns='http://www.w3.org/2000/svg' width='400' height='300'><g opacity='0.45'>%s%s%s</g></svg>", sh[i].pre[0] ? faint : "",
                     quads, sh[i].post);
        uint8_t *px = svg_draw(svg, 400, 300);
        if (!px) {
            wrong++;
            continue;
        }
        int bad = 0;
        for (int k = 0; k < 6 && sh[i].cut >= 0; k++) {
            int v = svg_px(px, 400, qe[k].x, qe[k].y)[0], want = sh[i].cut ? qe[k].cut : qe[k].whole;
            if (v != want) {
                if (!bad) fprintf(stderr, "  %s: %d at %d,%d, Chromium %d\n", sh[i].what, v, qe[k].x, qe[k].y, want);
                bad++;
            }
        }
        if (sh[i].cut < 0) { /* Chromium: the inner layer's quads cut by its own bounds, at 0.8 inside 0.45 (unbounded: 239 179 192 250 224 173) */
            static const struct {
                int x, y, v;
            } nl[] = {{367, 150, 230}, {351, 130, 170}, {325, 120, 199}, {336, 122, 242}, {363, 142, 230}, {346, 127, 166}};
            for (int k = 0; k < 6; k++)
                if (svg_px(px, 400, nl[k].x, nl[k].y)[0] != nl[k].v) {
                    if (!bad) fprintf(stderr, "  %s: %d at %d,%d, Chromium %d\n", sh[i].what, svg_px(px, 400, nl[k].x, nl[k].y)[0], nl[k].x, nl[k].y, nl[k].v);
                    bad++;
                }
        }
        wrong += bad > 0;
        free(px);
    }
    CHECK(!wrong, "layer bounds as Blink's: %d of %d sheets differ", wrong, nsh);
    /* bounded layers drawn in tiles and bands: the same on 1 thread as on 7 */
    snprintf(svg, sizeof svg, "<svg xmlns='http://www.w3.org/2000/svg' width='400' height='300'><g opacity='0.45'>%s%s<g opacity='0.7'>%s</g></g></svg>", faint, quads,
             "<rect x='54.1' y='35' width='0.1' height='0.1' transform='scale(7)' fill='#246'/>");
    b1u_svg *s = svg_of(svg);
    if (s) {
        float m[6];
        b1u_svg_fit(s, 1600, 1200, 0, m);
        uint8_t *a = malloc(1600 * 1200 * 3), *b = malloc(1600 * 1200 * 3);
        memset(a, 255, 1600 * 1200 * 3);
        memset(b, 255, 1600 * 1200 * 3);
        setenv("B1U_SVG_THREADS", "1", 1);
        b1u_svg_render(s, a, 1600, 1200, m, 1);
        setenv("B1U_SVG_THREADS", "7", 1);
        b1u_svg_render(s, b, 1600, 1200, m, 1);
        unsetenv("B1U_SVG_THREADS");
        CHECK(!memcmp(a, b, 1600 * 1200 * 3), "bounded layers: 7 threads draw what 1 thread draws");
        free(a);
        free(b);
        b1u_svg_free(s);
    }
}

/* ------------------------------------------------------------------ svg structure */
#define SV(w, h, body) "<svg xmlns='http://www.w3.org/2000/svg' xmlns:xlink='http://www.w3.org/1999/xlink' width='" #w "' height='" #h "'>" body "</svg>"
static int svg_k(const uint8_t *px, int w, int x, int y) { return svg_px(px, w, x, y)[0] < 8; }
static int svg_w(const uint8_t *px, int w, int x, int y) { return svg_px(px, w, x, y)[0] > 247; }

static void test_svg_structure(void) {
    section("svg structure: viewports, markers, patterns, pathLength");
    /* a nested <svg> clips to its viewport unless overflow is visible */
    uint8_t *px = svg_draw(SV(60, 60, "<svg x='10' y='10' width='20' height='20'><rect width='40' height='40'/></svg>"), 60, 60);
    if (px) {
        CHECK(fabs(svg_ink(px, 60, 60, 0) - 400) < 0.1, "nested svg clipped to 20x20: ink %.2f", svg_ink(px, 60, 60, 0));
        free(px);
    }
    px = svg_draw(SV(60, 60, "<svg x='10' y='10' width='20' height='20' overflow='visible'><rect width='40' height='40'/></svg>"), 60, 60);
    if (px) {
        CHECK(fabs(svg_ink(px, 60, 60, 0) - 1600) < 0.1, "overflow visible draws all 40x40: ink %.2f", svg_ink(px, 60, 60, 0));
        free(px);
    }
    /* preserveAspectRatio: a 10x10 viewBox in a 40x20 viewport */
    const char *par[4] = {"xMinYMin", "xMaxYMax meet", "none", "xMidYMid slice"};
    for (int k = 0; k < 4; k++) {
        char buf[512];
        snprintf(buf, sizeof buf, SV(40, 20, "<svg width='40' height='20' viewBox='0 0 10 10' preserveAspectRatio='%s'><rect width='10' height='10'/></svg>"),
                 par[k]);
        px = svg_draw(buf, 40, 20);
        if (!px) continue;
        double ink = svg_ink(px, 40, 20, 0);
        if (k == 0) CHECK(fabs(ink - 400) < 0.1 && svg_k(px, 40, 10, 10) && svg_w(px, 40, 30, 10), "xMinYMin meet: 20x20 on the left (ink %.1f)", ink);
        if (k == 1) CHECK(fabs(ink - 400) < 0.1 && svg_w(px, 40, 10, 10) && svg_k(px, 40, 30, 10), "xMaxYMax meet: 20x20 on the right (ink %.1f)", ink);
        if (k >= 2) CHECK(fabs(ink - 800) < 0.1, "%s fills the viewport (ink %.1f)", par[k], ink);
        free(px);
    }
    /* the root's preserveAspectRatio places the drawing in the canvas */
    b1u_svg *s = svg_of("<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 10 10' preserveAspectRatio='xMaxYMid'/>");
    if (s) {
        float m[6];
        b1u_svg_fit(s, 40, 20, 0, m);
        CHECK(fabsf(m[0] - 2) < 1e-6f && fabsf(m[4] - 20) < 1e-4f && fabsf(m[5]) < 1e-4f, "root xMaxYMid: scale %g at %g,%g", (double)m[0], (double)m[4],
              (double)m[5]);
        b1u_svg_free(s);
    }
    /* <symbol> through <use>: its viewBox scales, its viewport clips; a zero viewBox draws nothing */
    px = svg_draw(SV(60, 60, "<symbol id='y' viewBox='0 0 10 10'><rect width='20' height='20'/></symbol><use href='#y' x='5' y='5' width='20' height='20'/>"
                             "<svg x='40' y='40' width='10' height='10' viewBox='0 0 0 10'><rect width='10' height='10'/></svg>"),
                  60, 60);
    if (px) {
        CHECK(fabs(svg_ink(px, 60, 60, 0) - 400) < 0.1 && svg_k(px, 60, 6, 6) && svg_w(px, 60, 26, 6), "symbol scaled x2 and clipped to 20x20 (ink %.1f)",
              svg_ink(px, 60, 60, 0));
        free(px);
    }
    /* markers: one per vertex, at the vertex, in user units */
    px = svg_draw(SV(60, 60, "<marker id='m' markerUnits='userSpaceOnUse' markerWidth='4' markerHeight='4' refX='2' refY='2'><rect width='4' height='4'/></marker>"
                             "<path d='M10,10 L50,10 L50,50' fill='none' marker-start='url(#m)' marker-mid='url(#m)' marker-end='url(#m)'/>"),
                  60, 60);
    if (px) {
        CHECK(fabs(svg_ink(px, 60, 60, 0) - 48) < 0.1, "three 4x4 markers: ink %.2f", svg_ink(px, 60, 60, 0));
        CHECK(svg_k(px, 60, 8, 8) && svg_k(px, 60, 51, 11) && svg_k(px, 60, 48, 48) && svg_w(px, 60, 12, 12), "markers sit on the vertices");
        free(px);
    }
    /* orient auto turns the marker along the path; auto-start-reverse turns the start one back */
    px = svg_draw(SV(40, 50, "<marker id='a' markerUnits='userSpaceOnUse' markerWidth='6' markerHeight='2' refY='1' orient='auto-start-reverse' overflow='visible'>"
                             "<rect width='6' height='2'/></marker>"
                             "<path d='M20,10 L20,40' fill='none' marker-start='url(#a)' marker-end='url(#a)'/>"),
                  40, 50);
    if (px) {
        CHECK(svg_k(px, 40, 20, 44) && svg_w(px, 40, 23, 40) && svg_k(px, 40, 20, 6) && svg_w(px, 40, 20, 12), "end marker points down, start marker up");
        free(px);
    }
    /* stroke-width markers scale with the stroke; markers on a shape without a stroke still draw */
    px = svg_draw(SV(40, 40, "<marker id='w' markerWidth='2' markerHeight='2'><rect width='2' height='2'/></marker>"
                             "<line x1='10' y1='10' x2='30' y2='10' stroke-width='3' marker-end='url(#w)'/>"),
                  40, 40);
    if (px) {
        CHECK(fabs(svg_ink(px, 40, 40, 0) - 36) < 0.1, "a 2x2 marker at stroke width 3 is 6x6: ink %.2f", svg_ink(px, 40, 40, 0));
        free(px);
    }
    /* patterns: user-space tiles */
    px = svg_draw(SV(40, 40, "<pattern id='c' width='10' height='10' patternUnits='userSpaceOnUse'><rect width='5' height='5'/></pattern>"
                             "<rect width='40' height='40' fill='url(#c)'/>"),
                  40, 40);
    if (px) {
        CHECK(fabs(svg_ink(px, 40, 40, 0) - 400) < 0.1 && svg_k(px, 40, 2, 2) && svg_w(px, 40, 7, 7) && svg_k(px, 40, 12, 32), "checker tiles: ink %.2f",
              svg_ink(px, 40, 40, 0));
        free(px);
    }
    /* bounding-box tiles start at the box; bounding-box content scales with it */
    px = svg_draw(SV(80, 60, "<pattern id='o' width='0.5' height='0.5'><rect width='10' height='10'/></pattern>"
                             "<pattern id='u' width='1' height='1' patternContentUnits='objectBoundingBox'><rect width='0.5' height='0.5'/></pattern>"
                             "<rect x='20' y='20' width='40' height='40' fill='url(#o)'/><rect width='40' height='20' fill='url(#u)'/>"),
                  80, 60);
    if (px) {
        CHECK(svg_k(px, 80, 25, 25) && svg_w(px, 80, 35, 25) && svg_k(px, 80, 45, 45) && svg_w(px, 80, 55, 55), "bounding-box tiles 20x20 from 20,20");
        CHECK(svg_k(px, 80, 5, 5) && svg_w(px, 80, 25, 5) && svg_w(px, 80, 5, 15), "bounding-box content: 20x10 of 40x20");
        CHECK(fabs(svg_ink(px, 80, 60, 0) - 600) < 0.1, "ink 400 + 200: %.2f", svg_ink(px, 80, 60, 0));
        free(px);
    }
    /* a viewBox, patternTransform, href inheritance, and a pattern on a stroke */
    px = svg_draw(SV(100, 40, "<pattern id='v' width='20' height='20' patternUnits='userSpaceOnUse' viewBox='0 0 2 2'><rect width='1' height='1'/></pattern>"
                              "<pattern id='base'><rect width='5' height='5'/></pattern>"
                              "<pattern id='t' href='#base' width='10' height='10' patternUnits='userSpaceOnUse' patternTransform='translate(5 0)'/>"
                              "<rect width='40' height='40' fill='url(#v)'/><rect x='40' width='20' height='10' fill='url(#t)'/>"
                              "<line x1='60' y1='20' x2='100' y2='20' stroke='url(#c2)' stroke-width='10'/>"
                              "<pattern id='c2' width='20' height='40' patternUnits='userSpaceOnUse'><rect width='10' height='40'/></pattern>"),
                  100, 40);
    if (px) {
        CHECK(svg_k(px, 100, 5, 5) && svg_w(px, 100, 15, 5) && svg_k(px, 100, 25, 25), "viewBox 0 0 2 2 in a 20x20 tile: 10x10 squares");
        CHECK(svg_w(px, 100, 42, 2) && svg_k(px, 100, 47, 2) && svg_w(px, 100, 52, 2) && svg_k(px, 100, 57, 2), "href content, own size, moved by 5");
        CHECK(svg_k(px, 100, 65, 20) && svg_w(px, 100, 75, 20) && svg_k(px, 100, 85, 20) && svg_w(px, 100, 65, 10), "stroke painted with a pattern");
        CHECK(fabs(svg_ink(px, 100, 40, 0) - (400 + 50 + 200)) < 0.1, "pattern ink %.2f", svg_ink(px, 100, 40, 0));
        free(px);
    }
    /* no content or a zero tile: the fallback colour, or nothing; a pattern in its own content
     * takes its fallback there */
    px = svg_draw(SV(60, 20, "<pattern id='e' width='10' height='10' patternUnits='userSpaceOnUse'/>"
                             "<pattern id='z' width='0' height='10' patternUnits='userSpaceOnUse'><rect width='10' height='10'/></pattern>"
                             "<pattern id='r' width='20' height='20' patternUnits='userSpaceOnUse'><rect width='20' height='20' fill='url(#r) #ff0000'/></pattern>"
                             "<rect width='20' height='20' fill='url(#e) #000'/><rect x='20' width='20' height='20' fill='url(#z)'/>"
                             "<rect x='40' width='20' height='20' fill='url(#r)'/>"),
                  60, 20);
    if (px) {
        const uint8_t *r = svg_px(px, 60, 50, 10);
        CHECK(svg_k(px, 60, 10, 10) && svg_w(px, 60, 30, 10), "empty pattern: fallback colour; zero width: nothing");
        CHECK(r[0] == 255 && r[1] == 0 && r[2] == 0, "a pattern inside its own content uses the fallback: %d,%d,%d", r[0], r[1], r[2]);
        free(px);
    }
    /* tiles drawn at the device scale; the same bytes on any number of threads */
    const char *big = SV(64, 64, "<pattern id='d' width='8' height='8' patternUnits='userSpaceOnUse' patternTransform='rotate(20)'>"
                                 "<circle cx='4' cy='4' r='3' fill='#36c'/></pattern><rect width='64' height='64' fill='url(#d)'/>");
    s = svg_of(big);
    if (s) {
        int W = 640, H = 640;
        uint8_t *a = malloc((size_t)W * H * 3), *b = malloc((size_t)W * H * 3);
        float m[6];
        b1u_svg_fit(s, W, H, 0, m);
        const char *old = getenv("B1U_SVG_THREADS");
        char keep[16] = "";
        if (old) snprintf(keep, sizeof keep, "%s", old);
        setenv("B1U_SVG_THREADS", "1", 1);
        memset(a, 255, (size_t)W * H * 3);
        b1u_svg_render(s, a, W, H, m, 1);
        setenv("B1U_SVG_THREADS", "5", 1);
        memset(b, 255, (size_t)W * H * 3);
        b1u_svg_render(s, b, W, H, m, 1);
        if (old) setenv("B1U_SVG_THREADS", keep, 1);
        else unsetenv("B1U_SVG_THREADS");
        CHECK(!memcmp(a, b, (size_t)W * H * 3), "pattern render: 1 thread and 5 threads give the same bytes");
        double want = 3.14159265 * 9 / 64 * W * H, got = 0; /* ink of blue's red channel: 0x33 */
        for (int i = 0; i < W * H; i++) got += (255 - a[3 * i]) / (255.0 - 0x33);
        CHECK(fabs(got - want) / want < 0.01, "a circle per tile at x10: coverage %.0f vs %.0f", got, want);
        free(a);
        free(b);
        b1u_svg_free(s);
    }
    /* pathLength: dashes measured as if the path were that long */
    px = svg_draw(SV(100, 40, "<line x1='10' y1='20' x2='90' y2='20' stroke='#000' stroke-width='4' pathLength='8' stroke-dasharray='1 1'/>"), 100, 40);
    if (px) {
        CHECK(fabs(svg_ink(px, 100, 40, 0) - 160) < 1, "pathLength 8 of 80: dashes of 10, ink %.2f", svg_ink(px, 100, 40, 0));
        CHECK(svg_k(px, 100, 15, 20) && svg_w(px, 100, 25, 20) && svg_k(px, 100, 35, 20), "dash, gap, dash");
        free(px);
    }
}
#undef SV

static void test_svg_groups(void) {
    section("svg groups: opacity, clip paths, masks, filters");
    /* group opacity: two overlapping opaque squares at 0.5 show no darker overlap. Black at 0.5
     * on white is 126 in Chromium: the 8-bit layer is blended back at alpha 128 (SkBlendARGB32) */
    uint8_t *px = svg_draw("<svg xmlns='http://www.w3.org/2000/svg' width='30' height='10'><g opacity='0.5'>"
                           "<rect width='20' height='10' fill='#000'/><rect x='10' width='20' height='10' fill='#000'/></g></svg>", 30, 10);
    if (px) {
        int a = svg_px(px, 30, 5, 5)[0], b = svg_px(px, 30, 15, 5)[0];
        CHECK(a == 126 && b == 126, "group opacity: one layer %d, overlap %d, Chromium 126", a, b);
        free(px);
    }
    /* element opacity with fill and stroke: the fill does not show through the stroke */
    px = svg_draw("<svg xmlns='http://www.w3.org/2000/svg' width='40' height='40'>"
                  "<rect x='10' y='10' width='20' height='20' fill='#f00' stroke='#00f' stroke-width='6' opacity='0.5'/></svg>", 40, 40);
    if (px) {
        const uint8_t *e = svg_px(px, 40, 11, 20);
        CHECK(e[0] >= 126 && e[0] <= 129 && e[1] >= 126 && e[1] <= 129 && e[2] == 255, "stroke over fill at 0.5 is blue over white only: %d,%d,%d", e[0], e[1],
              e[2]);
        free(px);
    }
    /* a clip path in user space: a circle cut from a square */
    px = svg_draw("<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 100 100'><defs><clipPath id='c'><circle cx='50' cy='50' r='30'/></clipPath></defs>"
                  "<rect width='100' height='100' fill='#000' clip-path='url(#c)'/></svg>", 100, 100);
    if (px) {
        double ink = svg_ink(px, 100, 100, 0), want = 3.14159265 * 900;
        CHECK(fabs(ink - want) / want < 0.005, "circle clip leaves pi r^2: %.1f vs %.1f", ink, want);
        CHECK(svg_px(px, 100, 5, 5)[0] == 255 && svg_px(px, 100, 50, 50)[0] == 0, "clipped corner white, centre black");
        free(px);
    }
    /* objectBoundingBox clip units, a clip-rule hole, an empty clip path */
    px = svg_draw("<svg xmlns='http://www.w3.org/2000/svg' width='100' height='40'><defs>"
                  "<clipPath id='b' clipPathUnits='objectBoundingBox'><rect width='0.5' height='1'/></clipPath>"
                  "<clipPath id='h' clip-rule='evenodd'><path d='M40 0h20v40h-20z M45 15h10v10h-10z'/></clipPath><clipPath id='e'/></defs>"
                  "<rect x='0' y='0' width='40' height='40' fill='#000' clip-path='url(#b)'/>"
                  "<rect x='40' y='0' width='20' height='40' fill='#000' clip-path='url(#h)'/>"
                  "<rect x='60' y='0' width='40' height='40' fill='#000' clip-path='url(#e)'/></svg>", 100, 40);
    if (px) {
        CHECK(svg_px(px, 100, 10, 20)[0] == 0 && svg_px(px, 100, 30, 20)[0] == 255, "bounding-box clip keeps the left half");
        CHECK(svg_px(px, 100, 42, 5)[0] == 0 && svg_px(px, 100, 50, 20)[0] == 255, "evenodd clip-rule leaves the hole");
        CHECK(svg_px(px, 100, 80, 20)[0] == 255, "an empty clip path draws nothing");
        free(px);
    }
    /* <use> x and y move its clip path with it (as browsers do) */
    px = svg_draw("<svg xmlns='http://www.w3.org/2000/svg' width='60' height='20'><defs><rect id='r' width='20' height='20'/>"
                  "<clipPath id='c'><rect width='10' height='20'/></clipPath></defs>"
                  "<use href='#r' x='30' clip-path='url(#c)'/></svg>", 60, 20);
    if (px) {
        CHECK(svg_px(px, 60, 35, 10)[0] == 0 && svg_px(px, 60, 45, 10)[0] == 255, "use x/y translates its clip: %d %d", svg_px(px, 60, 35, 10)[0],
              svg_px(px, 60, 45, 10)[0]);
        free(px);
    }
    /* masks: luminance (white keeps, black hides, grey halves) and alpha */
    px = svg_draw("<svg xmlns='http://www.w3.org/2000/svg' width='60' height='20'><defs>"
                  "<mask id='l' maskUnits='userSpaceOnUse' x='0' y='0' width='60' height='20'><rect width='20' height='20' fill='#fff'/>"
                  "<rect x='20' width='20' height='20' fill='#000'/><rect x='40' width='20' height='20' fill='rgb(128,128,128)'/></mask>"
                  "<mask id='a' style='mask-type:alpha'><rect width='60' height='10' fill='#000'/></mask></defs>"
                  "<rect width='60' height='20' fill='#000' mask='url(#l)'/></svg>", 60, 20);
    if (px) {
        int g = svg_px(px, 60, 50, 10)[0];
        CHECK(svg_px(px, 60, 10, 10)[0] == 0 && svg_px(px, 60, 30, 10)[0] == 255 && abs(g - 127) <= 2, "luminance mask: white, black, grey -> %d", g);
        free(px);
    }
    px = svg_draw("<svg xmlns='http://www.w3.org/2000/svg' width='60' height='20'><defs><mask id='a' style='mask-type:alpha'>"
                  "<rect width='60' height='10' fill='#000'/></mask></defs><rect width='60' height='20' fill='#00f' mask='url(#a)'/></svg>", 60, 20);
    if (px) {
        CHECK(svg_px(px, 60, 30, 5)[2] == 255 && svg_px(px, 60, 30, 5)[0] == 0 && svg_px(px, 60, 30, 15)[0] == 255, "alpha mask: black keeps");
        free(px);
    }
    /* filters: a flood fills the default region (the box plus 10% each side) */
    px = svg_draw("<svg xmlns='http://www.w3.org/2000/svg' width='100' height='100'><defs><filter id='f'><feFlood flood-color='#000'/></filter></defs>"
                  "<rect x='25' y='25' width='50' height='50' fill='#fff' filter='url(#f)'/></svg>", 100, 100);
    if (px) {
        CHECK(fabs(svg_ink(px, 100, 100, 0) - 60 * 60) < 0.5, "flood covers 120%% of the box: %.1f", svg_ink(px, 100, 100, 0));
        free(px);
    }
    /* an offset moves by whole pixels; a blur keeps the ink and softens the edge */
    px = svg_draw("<svg xmlns='http://www.w3.org/2000/svg' width='60' height='60'><defs><filter id='o' x='-1' y='-1' width='3' height='3'><feOffset dx='7' dy='3'/></filter></defs>"
                  "<rect x='10' y='10' width='20' height='20' filter='url(#o)'/></svg>", 60, 60);
    if (px) {
        CHECK(svg_px(px, 60, 17, 13)[0] == 0 && svg_px(px, 60, 16, 20)[0] == 255 && svg_px(px, 60, 36, 32)[0] == 0 && svg_px(px, 60, 37, 32)[0] == 255,
              "offset 7, 3");
        free(px);
    }
    const char *blur = "<svg xmlns='http://www.w3.org/2000/svg' width='120' height='120'><defs><filter id='b' x='-1' y='-1' width='3' height='3'>"
                       "<feGaussianBlur stdDeviation='4'/></filter></defs><rect x='40' y='40' width='40' height='40' filter='url(#b)'/>"
                       "<circle cx='20' cy='20' r='5' fill='#00f'/></svg>";
    px = svg_draw(blur, 120, 120);
    if (px) {
        double ink = svg_ink(px, 120, 120, 2); /* the blue channel: the blurred black square without the blue disc */
        int edge = svg_px(px, 120, 40, 60)[0], in = svg_px(px, 120, 60, 60)[0];
        CHECK(fabs(ink - 1600) < 4, "blur keeps the ink: %.1f", ink);
        CHECK(edge > 100 && edge < 155 && in == 0, "blurred edge mid grey %d, centre black %d", edge, in);
        CHECK(svg_px(px, 120, 60, 40)[0] == svg_px(px, 120, 40, 60)[0] && svg_px(px, 120, 79, 60)[0] == svg_px(px, 120, 60, 79)[0], "blur is symmetric");
        free(px);
    }
    /* banded threads give the same bytes as one, with a blur crossing the bands */
    b1u_svg *s = svg_of(blur);
    if (s) {
        int W = 300, H = 300;
        uint8_t *a = malloc((size_t)W * H * 3), *b = malloc((size_t)W * H * 3);
        float m[6];
        b1u_svg_fit(s, W, H, 0, m);
        memset(a, 255, (size_t)W * H * 3);
        memset(b, 255, (size_t)W * H * 3);
        setenv("B1U_SVG_THREADS", "1", 1);
        b1u_svg_render(s, a, W, H, m, 1);
        setenv("B1U_SVG_THREADS", "7", 1);
        b1u_svg_render(s, b, W, H, m, 1);
        unsetenv("B1U_SVG_THREADS");
        CHECK(!memcmp(a, b, (size_t)W * H * 3), "blur: 7 bands = 1 band, byte for byte");
        free(a);
        free(b);
        b1u_svg_free(s);
    }
    /* colour matrix, component transfer, blend, composite, merge */
    px = svg_draw("<svg xmlns='http://www.w3.org/2000/svg' width='50' height='10'><defs>"
                  "<filter id='l2a' color-interpolation-filters='sRGB'><feColorMatrix type='luminanceToAlpha'/></filter>"
                  "<filter id='inv' color-interpolation-filters='sRGB'><feComponentTransfer><feFuncR type='table' tableValues='1 0'/></feComponentTransfer></filter>"
                  "<filter id='mul'><feFlood flood-color='#0f0' result='g'/><feBlend in='SourceGraphic' in2='g' mode='multiply'/></filter>"
                  "<filter id='in'><feFlood flood-color='#f00'/><feComposite in2='SourceAlpha' operator='in'/></filter>"
                  "<filter id='mg'><feFlood flood-color='#00f' result='b'/><feMerge><feMergeNode in='b'/><feMergeNode in='SourceGraphic'/></feMerge></filter></defs>"
                  "<rect width='10' height='10' fill='#fff' filter='url(#l2a)'/><rect x='10' width='10' height='10' fill='#000' filter='url(#inv)'/>"
                  "<rect x='20' width='10' height='10' fill='#ff0' filter='url(#mul)'/><rect x='32' y='2' width='6' height='6' fill='#000' filter='url(#in)'/>"
                  "<rect x='41' y='1' width='8' height='8' fill='none' stroke='#000' stroke-width='2' filter='url(#mg)'/></svg>", 50, 10);
    if (px) {
        const uint8_t *a = svg_px(px, 50, 5, 5), *b = svg_px(px, 50, 15, 5), *c = svg_px(px, 50, 25, 5), *d = svg_px(px, 50, 35, 5), *e = svg_px(px, 50, 45, 5);
        CHECK(a[0] == 0 && a[1] == 0 && a[2] == 0, "white to luminance alpha: black at full alpha %d,%d,%d", a[0], a[1], a[2]);
        CHECK(b[0] == 255 && b[1] == 0 && b[2] == 0, "table 1 0 inverts red: %d,%d,%d", b[0], b[1], b[2]);
        CHECK(c[0] == 0 && c[1] == 255 && c[2] == 0, "yellow multiply green = green: %d,%d,%d", c[0], c[1], c[2]);
        CHECK(d[0] == 255 && d[1] == 0 && svg_px(px, 50, 31, 5)[1] == 255, "flood in the source alpha: %d,%d,%d", d[0], d[1], d[2]);
        CHECK(e[0] == 0 && e[1] == 0 && e[2] == 255 && svg_px(px, 50, 41, 5)[2] == 0, "merge: flood under the source");
        free(px);
    }
    /* unknown primitives pass their input through and are reported; cycles do not loop */
    s = svg_of("<svg xmlns='http://www.w3.org/2000/svg' width='20' height='20'><defs><filter id='f'><feSpecularLighting/></filter>"
               "<clipPath id='c'><use href='#u'/></clipPath><rect id='u' width='5' height='5' clip-path='url(#c)'/>"
               "<mask id='m'><rect width='20' height='20' fill='#fff' mask='url(#m)'/></mask></defs>"
               "<rect width='10' height='10' filter='url(#f)'/><rect x='10' width='10' height='10' clip-path='url(#c)'/>"
               "<rect y='10' width='10' height='10' mask='url(#m)'/></svg>");
    CHECK(s, "filter, clip and mask cycles parse");
    if (s) {
        b1u_svg_info inf;
        b1u_svg_stats(s, &inf);
        CHECK(inf.skipped == 1 && !strcmp(inf.skipped_names, "feSpecularLighting"), "unknown primitive reported: %d (%s)", inf.skipped,
              inf.skipped_names);
        uint8_t p3[20 * 20 * 3];
        memset(p3, 255, sizeof p3);
        float m[6];
        b1u_svg_fit(s, 20, 20, 0, m);
        CHECK(!b1u_svg_render(s, p3, 20, 20, m, 1), "cycle document renders");
        CHECK(svg_px(p3, 20, 5, 5)[0] == 0 && svg_px(p3, 20, 5, 15)[0] == 0, "pass-through filter and self-referencing mask still draw");
        b1u_svg_free(s);
    }
}

/* remove a directory and everything in it: a test's scratch */
static void rm_tree(const char *path) {
    struct stat st;
    if (lstat(path, &st)) return;
    if (!S_ISDIR(st.st_mode)) {
        unlink(path);
        return;
    }
    DIR *d = opendir(path);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            char sub[1024];
            if (snprintf(sub, sizeof sub, "%s/%s", path, e->d_name) < (int)sizeof sub) rm_tree(sub);
        }
        closedir(d);
    }
    rmdir(path);
}

static void test_vscene(void) {
    section("vscene: SVG layers, keys, camera parallax, sequences, trace plumbing");
    /* a fresh directory each run: the trace cache in it must start empty */
    char dir[512];
    snprintf(dir, sizeof dir, "%s/b1u-vscene-XXXXXX", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
    CHECK(mkdtemp(dir) != NULL, "mkdtemp %s", dir);
    char p[700];
    /* a red full-frame layer (depth 0) and a small blue square in the middle (depth 1) */
    snprintf(p, sizeof p, "%s/red.svg", dir);
    put_text(p, "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 100 50'><rect width='100' height='50' fill='#ff0000'/></svg>");
    snprintf(p, sizeof p, "%s/blue.svg", dir);
    put_text(p, "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 100 50'><rect x='40' y='15' width='20' height='20' fill='#0000ff'/></svg>");
    char err[256];
    const char *txt = "# test scene\nsize 100 50\nfps 10\nbackground #00ff00\n"
                      "layer bg red.svg fit=fill depth=0\nlayer sq blue.svg depth=1\n"
                      "camera 2 zoom=2\nkey sq 2 opacity=1\n";
    b1u_vscene *v = b1u_vscene_parse(txt, dir, err, sizeof err);
    CHECK(v, "scene parses: %s", err);
    if (v) {
        b1u_vscene_info vi;
        b1u_vscene_stats(v, &vi);
        CHECK(vi.w == 100 && vi.h == 50 && vi.layers == 2 && vi.svgs == 2 && vi.background == 0x00ff00, "scene info");
        CHECK(fabsf(vi.duration - 2) < 1e-6f, "duration from the last key: %g", (double)vi.duration);
        uint8_t a[100 * 50 * 3], b[100 * 50 * 3], c[100 * 50 * 3];
        b1u_vscene_render(v, 0, a, 100, 50);
        b1u_vscene_render(v, 2, b, 100, 50);
        b1u_vscene_render(v, 2, c, 100, 50);
        CHECK(!memcmp(b, c, sizeof b), "a frame renders the same bytes twice");
        /* at t=0 the square is 20 px; the camera zooms 2x by t=2 for depth 1: 40 px wide.
         * The depth-0 red layer does not move: its corner pixel stays red. */
        int wa = 0, wb = 0;
        for (int x = 0; x < 100; x++) {
            wa += a[(25 * 100 + x) * 3 + 2] > 128;
            wb += b[(25 * 100 + x) * 3 + 2] > 128;
        }
        CHECK(wa == 20 && wb == 40, "parallax zoom: square %d px then %d px", wa, wb);
        CHECK(a[0] == 255 && b[0] == 255 && b[1] == 0, "depth-0 layer stays");
        /* the camera eases from zoom 1 at t=0 to 2 at t=2: halfway in time is halfway in zoom */
        b1u_vscene_render(v, 1, c, 100, 50);
        int wc = 0;
        for (int x = 0; x < 100; x++) wc += c[(25 * 100 + x) * 3 + 2] > 128;
        CHECK(wc == 30, "eased camera at t=1: %d px", wc);
        b1u_vscene_free(v);
    }
    /* opacity keys and the background: a fading layer is half mixed at its midpoint */
    v = b1u_vscene_parse("size 10 10\nbackground #000000\nlayer a red.svg fit=fill\nkey a 0 opacity=0\nkey a 1 opacity=1\n", dir, err, sizeof err);
    if (v) {
        uint8_t f[300];
        b1u_vscene_render(v, 0.5f, f, 10, 10);
        CHECK(abs(f[0] - 128) <= 1 && f[1] == 0, "half-faded layer %d", f[0]);
        b1u_vscene_free(v);
    }
    /* a sequence from frames.txt with a cross-fade */
    char sq[700];
    snprintf(sq, sizeof sq, "%s/seq", dir);
    b1u_mkdirs(sq);
    snprintf(p, sizeof p, "%s/seq/a.svg", dir);
    put_text(p, "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 10 10'><rect width='10' height='10' fill='#ffffff'/></svg>");
    snprintf(p, sizeof p, "%s/seq/b.svg", dir);
    put_text(p, "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 10 10'><rect width='10' height='10' fill='#000000'/></svg>");
    snprintf(p, sizeof p, "%s/seq/frames.txt", dir);
    put_text(p, "# frames\n0 a.svg\n1 b.svg\n");
    v = b1u_vscene_parse("size 10 10\nbackground #ff0000\nlayer s seq fade=0.5\n", dir, err, sizeof err);
    CHECK(v, "sequence parses: %s", err);
    if (v) {
        b1u_vscene_info vi;
        b1u_vscene_stats(v, &vi);
        CHECK(vi.svgs == 2 && fabsf(vi.duration - 2) < 1e-6f, "sequence: %d svgs, %g s", vi.svgs, (double)vi.duration);
        uint8_t f[300];
        b1u_vscene_render(v, 0.2f, f, 10, 10);
        CHECK(f[0] == 255 && f[1] == 255, "first frame shows");
        b1u_vscene_render(v, 0.75f, f, 10, 10);
        CHECK(abs(f[0] - 128) <= 1 && abs(f[1] - 128) <= 1, "cross-fade midway: %d,%d", f[0], f[1]);
        b1u_vscene_render(v, 1.5f, f, 10, 10);
        CHECK(f[0] == 0 && f[1] == 0, "second frame shows");
        b1u_vscene_free(v);
    }
    /* errors name the line */
    v = b1u_vscene_parse("size 10 10\nlayer a red.svg\nkey nope 1 x=0\n", dir, err, sizeof err);
    CHECK(!v && strstr(err, "line 3") && strstr(err, "nope"), "unknown layer: %s", err);
    v = b1u_vscene_parse("size 10 10\nlayer a red.svg wobble=2\n", dir, err, sizeof err);
    CHECK(!v && strstr(err, "wobble"), "unknown property: %s", err);
    v = b1u_vscene_parse("size 10 10\n", dir, err, sizeof err);
    CHECK(!v && strstr(err, "no layers"), "empty scene: %s", err);
    v = b1u_vscene_parse("size 10 10\nlayer a missing.svg\n", dir, err, sizeof err);
    CHECK(!v && strstr(err, "missing.svg"), "missing file: %s", err);
    /* export: a GIF of the scene */
    v = b1u_vscene_parse("size 16 8\nfps 5\nduration 1\nlayer a red.svg fit=fill\n", dir, err, sizeof err);
    if (v) {
        snprintf(p, sizeof p, "%s/out.gif", dir);
        CHECK(!b1u_vscene_export(v, p, B1U_FMT_GIF, 0, 0, 0, 0, 0, NULL, NULL, err, sizeof err), "gif export: %s", err);
        size_t n = 0;
        uint8_t *g = b1u_read_file(p, &n);
        CHECK(g && n > 20 && !memcmp(g, "GIF89a", 6), "gif written");
        free(g);
        b1u_vscene_free(v);
    }
    /* the tracing plumbing, with the test stub in place of the model (no weights here) */
    if (system("python3 -c '' >/dev/null 2>&1") == 0 && access("tests/fixtures/usvg_stub.py", R_OK) == 0) {
        b1u_trace_opts o;
        b1u_trace_defaults(&o);
        o.script = "tests/fixtures/usvg_stub.py";
        char cache[700], img[700], out[700];
        snprintf(cache, sizeof cache, "%s/cache", dir);
        o.cache_dir = cache;
        snprintf(img, sizeof img, "%s/in.png", dir);
        snprintf(out, sizeof out, "%s/in.svg", dir);
        uint8_t rgb[6 * 4 * 3] = {0};
        b1u_buf pb;
        b1u_buf_init(&pb);
        b1u_png_encode(rgb, 6, 4, 3, 1, NULL, 0, &pb);
        b1u_write_file(img, pb.data, pb.len);
        b1u_buf_free(&pb);
        const char *in1[1] = {img}, *out1[1] = {out};
        b1u_trace_result r;
        int rc = b1u_trace_images(&o, in1, out1, 1, &r, err, sizeof err);
        CHECK(rc == 0 && r.ok && !r.cached && r.tokens == 7 && r.complete, "stub trace: rc %d ok %d tokens %d %s", rc, r.ok, r.tokens, r.error);
        CHECK(r.info.shapes == 1 && fabsf(r.info.width - 6) < 1e-6f, "trace result read natively: %d shapes", r.info.shapes);
        rc = b1u_trace_images(&o, in1, out1, 1, &r, err, sizeof err);
        CHECK(rc == 0 && r.ok && r.cached, "second trace from the cache");
        const char *bad[1] = {"/nonexistent.png"};
        rc = b1u_trace_images(&o, bad, out1, 1, &r, err, sizeof err);
        CHECK(rc != 0 && !r.ok && strstr(r.error, "no such"), "missing image: %s", r.error);
    } else {
        fprintf(stderr, "  (python3 or the stub missing: trace plumbing not checked)\n");
    }
    rm_tree(dir);
}

/* ------------------------------------------------------------------ native tracer */

/* coverage of a pixel by a shape, 4x4 supersampled: inside(x, y) for the shape */
typedef int (*nt_shape)(double x, double y, const double *a);
static double nt_cover(nt_shape f, const double *a, int px, int py) {
    int n = 0;
    for (int j = 0; j < 4; j++)
        for (int i = 0; i < 4; i++) n += f(px + (i + 0.5) / 4, py + (j + 0.5) / 4, a);
    return n / 16.0;
}
static int nt_disc(double x, double y, const double *a) { return (x - a[0]) * (x - a[0]) + (y - a[1]) * (y - a[1]) < a[2] * a[2]; }
static int nt_ring(double x, double y, const double *a) {
    double d = sqrt((x - a[0]) * (x - a[0]) + (y - a[1]) * (y - a[1]));
    return fabs(d - a[2]) < a[3] / 2;
}
static int nt_seg(double x, double y, const double *a) { /* a segment a0,a1 -> a2,a3 of width a4 */
    double dx = a[2] - a[0], dy = a[3] - a[1], t = ((x - a[0]) * dx + (y - a[1]) * dy) / (dx * dx + dy * dy);
    t = t < 0 ? 0 : t > 1 ? 1 : t;
    double ex = a[0] + t * dx - x, ey = a[1] + t * dy - y;
    return ex * ex + ey * ey < a[4] * a[4] / 4;
}
static int nt_rect(double x, double y, const double *a) { return x >= a[0] && y >= a[1] && x < a[2] && y < a[3]; }
static void nt_paint(uint8_t *img, int w, int h, nt_shape f, const double *a, int r, int g, int b) {
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            double c = nt_cover(f, a, x, y);
            if (c <= 0) continue;
            uint8_t *p = img + 4 * ((size_t)y * w + x);
            p[0] = (uint8_t)(p[0] + (r - p[0]) * c + 0.5);
            p[1] = (uint8_t)(p[1] + (g - p[1]) * c + 0.5);
            p[2] = (uint8_t)(p[2] + (b - p[2]) * c + 0.5);
        }
}
static double nt_back(const char *svg, size_t len, const uint8_t *img, int w, int h, uint8_t *px) {
    char err[256];
    b1u_svg *s = b1u_svg_parse(svg, len, err, sizeof err);
    if (!s) return -1;
    memset(px, 255, (size_t)w * h * 3);
    float m[6];
    b1u_svg_fit(s, w, h, 0, m);
    b1u_svg_render(s, px, w, h, m, 1);
    b1u_svg_free(s);
    double se = 0;
    for (size_t i = 0; i < (size_t)w * h; i++)
        for (int c = 0; c < 3; c++) {
            double d = (double)px[3 * i + c] - img[4 * i + c];
            se += d * d;
        }
    double mse = se / ((double)w * h * 3);
    return mse > 0 ? 10 * log10(255.0 * 255.0 / mse) : 99;
}

static void test_ntrace(void) {
    section("native tracer: cel frames to shaded regions, line art to strokes");
    /* a cel: a sky gradient, a red disc with an ink outline, a green block, anti-aliased */
    int w = 160, h = 120;
    uint8_t *img = malloc((size_t)w * h * 4), *px = malloc((size_t)w * h * 3);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint8_t *p = img + 4 * ((size_t)y * w + x);
            p[0] = (uint8_t)(110 + 90 * y / (h - 1)), p[1] = (uint8_t)(160 + 60 * y / (h - 1)), p[2] = (uint8_t)(225 + 25 * y / (h - 1)), p[3] = 255;
        }
    double disc[3] = {58, 60, 30}, ring[4] = {58, 60, 30, 2.2}, blk[4] = {104, 70, 146, 112};
    nt_paint(img, w, h, nt_rect, blk, 60, 150, 70);
    nt_paint(img, w, h, nt_disc, disc, 215, 45, 50);
    nt_paint(img, w, h, nt_ring, ring, 25, 20, 30);
    b1u_ntrace_opts o;
    b1u_ntrace_defaults(&o);
    b1u_ntrace_stats st;
    size_t len = 0, len2 = 0;
    char *svg = b1u_ntrace(img, w, h, &o, &len, &st);
    CHECK(svg && len > 100 && st.mode == B1U_NTRACE_COLOR, "cel traced in colour mode: mode %d", st.mode);
    CHECK(st.regions >= 3 && st.regions <= 40 && st.paths == st.regions, "a handful of regions: %d (%d paths)", st.regions, st.paths);
    CHECK(st.gradients >= 1 && svg && strstr(svg, "<linearGradient"), "the sky is shaded with a gradient: %d", st.gradients);
    CHECK(svg && strstr(svg, "native tracer"), "the SVG says which tracer made it");
    char *again = b1u_ntrace(img, w, h, &o, &len2, NULL);
    CHECK(again && len2 == len && !memcmp(svg, again, len), "the same picture gives the same bytes");
    free(again);
    double psnr = svg ? nt_back(svg, len, img, w, h, px) : -1;
    CHECK(psnr > 30, "drawn back within 30 dB of the picture: %.2f dB", psnr);
    const uint8_t *c = px + 3 * ((size_t)60 * w + 58);
    CHECK(abs(c[0] - 215) <= 6 && abs(c[1] - 45) <= 6 && abs(c[2] - 50) <= 6, "disc centre red: %d,%d,%d", c[0], c[1], c[2]);
    const uint8_t *k = px + 3 * ((size_t)60 * w + 88);
    CHECK(k[0] < 90 && k[1] < 90 && k[2] < 90, "the ink outline survives as its own region: %d,%d,%d", k[0], k[1], k[2]);
    const uint8_t *g = px + 3 * ((size_t)100 * w + 130);
    CHECK(abs(g[0] - 60) <= 6 && abs(g[1] - 150) <= 6 && abs(g[2] - 70) <= 6, "green block: %d,%d,%d", g[0], g[1], g[2]);
    const uint8_t *s0 = px + 3 * ((size_t)3 * w + 140), *s1 = px + 3 * ((size_t)116 * w + 3);
    CHECK(abs(s0[0] - 113) <= 8 && abs(s1[0] - 198) <= 8, "the sky's ramp kept, top %d bottom %d", s0[0], s1[0]);
    free(svg);
    /* line art: two ink strokes and a ring on paper */
    w = 200, h = 150;
    img = realloc(img, (size_t)w * h * 4);
    px = realloc(px, (size_t)w * h * 3);
    for (size_t i = 0; i < (size_t)w * h; i++) img[4 * i] = 250, img[4 * i + 1] = 248, img[4 * i + 2] = 244, img[4 * i + 3] = 255;
    double l1[5] = {20, 20, 180, 40, 3}, l2[5] = {30, 130, 90, 70, 2}, r2[4] = {140, 100, 28, 2};
    nt_paint(img, w, h, nt_seg, l1, 40, 40, 45);
    nt_paint(img, w, h, nt_seg, l2, 40, 40, 45);
    nt_paint(img, w, h, nt_ring, r2, 40, 40, 45);
    svg = b1u_ntrace(img, w, h, &o, &len, &st);
    CHECK(svg && st.mode == B1U_NTRACE_LINE, "a drawing on paper is traced as line art: mode %d", st.mode);
    CHECK(st.paths == 3, "three strokes: %d", st.paths);
    CHECK(svg && strstr(svg, "stroke-linecap=\"round\"") && strstr(svg, "Z\"/>"), "round strokes, the ring closed");
    /* widths near the drawn ones */
    int n3 = 0, n2 = 0;
    for (const char *q = svg; q && (q = strstr(q, "stroke-width=\"")); q += 14) {
        double v = atof(q + 14);
        n3 += v > 2.4 && v < 3.6;
        n2 += v > 1.5 && v < 2.6;
    }
    CHECK(n3 >= 1 && n2 >= 2, "stroke widths follow the ink: %d near 3 px, %d near 2 px", n3, n2);
    psnr = svg ? nt_back(svg, len, img, w, h, px) : -1;
    CHECK(psnr > 24, "line art drawn back within 24 dB: %.2f dB", psnr);
    const uint8_t *on = px + 3 * ((size_t)30 * w + 100), *off = px + 3 * ((size_t)100 * w + 100);
    CHECK(on[0] < 110 && off[0] > 240, "ink on the line (%d), paper off it (%d)", on[0], off[0]);
    free(svg);
    o.mode = B1U_NTRACE_COLOR;
    svg = b1u_ntrace(img, w, h, &o, &len, &st);
    CHECK(svg && st.mode == B1U_NTRACE_COLOR, "the mode can be forced");
    free(svg);
    /* odd pictures: one pixel, transparent */
    uint8_t one[4] = {10, 200, 30, 255}, clear[16] = {0};
    b1u_ntrace_defaults(&o);
    svg = b1u_ntrace(one, 1, 1, &o, &len, &st);
    char err[256];
    b1u_svg *sv = svg ? b1u_svg_parse(svg, len, err, sizeof err) : NULL;
    CHECK(sv != NULL, "a one-pixel picture traces to a valid SVG");
    b1u_svg_free(sv);
    free(svg);
    svg = b1u_ntrace(clear, 2, 2, &o, &len, &st);
    CHECK(svg != NULL, "a transparent picture traces (over white)");
    free(svg);
    CHECK(b1u_ntrace(one, 0, 1, &o, &len, &st) == NULL, "an empty picture is refused");
    /* the file path: a PNG in, an SVG out */
    char dir[512], ip[700], op[700];
    snprintf(dir, sizeof dir, "%s/b1u-ntrace-XXXXXX", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
    if (mkdtemp(dir)) {
        snprintf(ip, sizeof ip, "%s/in.png", dir);
        snprintf(op, sizeof op, "%s/in.svg", dir);
        b1u_buf pb;
        b1u_buf_init(&pb);
        b1u_png_encode(img, w, h, 4, 1, NULL, 0, &pb);
        b1u_write_file(ip, pb.data, pb.len);
        b1u_buf_free(&pb);
        CHECK(!b1u_ntrace_file(ip, op, &o, &st, err, sizeof err) && st.mode == B1U_NTRACE_LINE, "file traced: %s", err);
        b1u_svg_info info;
        b1u_svg *f = b1u_svg_load(op, err, sizeof err);
        CHECK(f != NULL, "the written SVG loads: %s", err);
        if (f) {
            b1u_svg_stats(f, &info);
            CHECK(fabsf(info.width - 200) < 1e-6f && fabsf(info.height - 150) < 1e-6f, "at the picture's size: %gx%g", (double)info.width,
                  (double)info.height);
            b1u_svg_free(f);
        }
        snprintf(ip, sizeof ip, "%s/missing.png", dir);
        CHECK(b1u_ntrace_file(ip, op, &o, &st, err, sizeof err) && strstr(err, "missing.png"), "a missing file is named: %s", err);
        rm_tree(dir);
    }
    free(img), free(px);
}

/* ---- the enlarger */

/* a small picture out of whole numbers: two flat fields, a ramp and a dark slanting line; rows repeat
 * after period (0: never) */
static uint8_t *en_picture(int w, int h, int period) {
    uint8_t *px = malloc((size_t)w * h * 4);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int yy = period ? y % period : y, d = abs(3 * x - 2 * yy - 7), k = d < 4 ? 40 + 50 * d : 255;
            uint8_t *p = px + 4 * ((size_t)y * w + x);
            p[0] = (uint8_t)((x < w / 2 ? 240 : 150) * k / 255), p[1] = (uint8_t)((yy < 9 ? 225 : 180) * k / 255);
            p[2] = (uint8_t)((200 + (x * 7 + yy * 5) % 23) * k / 255), p[3] = 255;
        }
    return px;
}

extern const uint8_t b1u_enlarge_pack[], b1u_enlarge_pack_end[];

/* the network as it is written down, in double precision and without any rearranging */
static uint8_t *en_direct(const uint8_t *px, int w, int h) {
    b1u_tpack p;
    char err[128];
    if (b1u_tpack_read(&p, b1u_enlarge_pack, (size_t)(b1u_enlarge_pack_end - b1u_enlarge_pack), err, sizeof err)) return NULL;
    int R = 10, W = (w + 2 * R + 3) / 4 * 4, H = (h + 2 * R + 3) / 4 * 4, s = W + 2;
    size_t pl = (size_t)s * (H + 2);
    double *a = calloc(pl * 64, sizeof(double)), *b = calloc(pl * 64, sizeof(double));
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++)
            for (int c = 0; c < 3; c++) {
                int xx = abs(x - R), yy = abs(y - R);
                while (xx >= w || yy >= h) { /* mirrored as often as it takes */
                    if (xx >= w) xx = abs(2 * (w - 1) - xx);
                    if (yy >= h) yy = abs(2 * (h - 1) - yy);
                }
                a[pl * c + (size_t)(y + 1) * s + x + 1] = px[4 * ((size_t)yy * w + xx) + c] / 255.0;
            }
    for (int l = 0, in = 3; l < 18; l++, in = 64) {
        char nk[32], nb[32], ns[32];
        snprintf(nk, sizeof nk, "conv%02d", l), snprintf(nb, sizeof nb, "bias%02d", l), snprintf(ns, sizeof ns, "slope%02d", l);
        const b1u_tensor *k = b1u_tpack_find(&p, nk), *bi = b1u_tpack_find(&p, nb), *sl = b1u_tpack_find(&p, ns);
        for (int o = 0; k && bi && o < (int)k->shape[0]; o++) {
            double *d = b + pl * o;
            for (size_t i = 0; i < pl; i++) d[i] = b1u_tensor_get(bi, (size_t)o);
            for (int i = 0; i < in; i++)
                for (int q = 0; q < 9; q++) {
                    double v = b1u_tensor_get(k, ((size_t)o * in + i) * 9 + q);
                    const double *e = a + pl * i + (q / 3 - 1) * s + (q % 3 - 1);
                    for (int y = 1; y <= H; y++)
                        for (size_t t = (size_t)y * s + 1; t <= (size_t)y * s + W; t++) d[t] += v * e[t];
                }
            for (int y = 0; y < H + 2; y++)
                for (int x = 0; x < s; x++) {
                    double *v = d + (size_t)y * s + x;
                    if (x < 1 || y < 1 || x > W || y > H) *v = 0;
                    else if (sl && *v < 0) *v *= b1u_tensor_get(sl, (size_t)o);
                }
        }
        double *t = a;
        a = b, b = t;
    }
    uint8_t *out = malloc((size_t)w * h * 16 * 4);
    for (int y = 0; y < 4 * h; y++)
        for (int x = 0; x < 4 * w; x++)
            for (int c = 0; c < 4; c++) {
                double v = c == 3 ? 1 : a[pl * (size_t)(c * 16 + (y & 3) * 4 + (x & 3)) + (size_t)(y / 4 + R + 1) * s + x / 4 + R + 1] + px[4 * ((size_t)(y / 4) * w + x / 4) + c] / 255.0;
                v = v * 255 + 0.5;
                out[4 * ((size_t)y * 4 * w + x) + c] = v < 0 ? 0 : v >= 255 ? 255 : (uint8_t)v;
            }
    free(a), free(b);
    b1u_tpack_free(&p);
    return out;
}

static int en_apart(const uint8_t *a, const uint8_t *b, size_t n) {
    int m = 0;
    for (size_t i = 0; i < n; i++)
        if (abs(a[i] - b[i]) > m) m = abs(a[i] - b[i]);
    return m;
}

static void test_enlarge(void) {
    section("enlarger: the anime network, the same bits on any thread count and vector width");
    char err[256] = "", about[256], hx[65];
    b1u_enlarger *m = b1u_enlarger_open(NULL, err, sizeof err);
    CHECK(m != NULL, "the built-in network opens: %s", err);
    if (!m) return;
    CHECK(!strcmp(b1u_enlarger_about(m, "name", about, sizeof about), "realesr-animevideov3"), "it says what it is: %s", about);
    CHECK(strstr(b1u_enlarger_about(m, "license", about, sizeof about), "BSD-3-Clause") != NULL, "and its licence: %s", about);
    CHECK(!strcmp(b1u_enlarger_about(m, "nothing", about, sizeof about), ""), "what the pack does not say is empty");
    /* the same numbers as the network written out plainly */
    int w = 9, h = 6;
    uint8_t *px = en_picture(w, h, 0), *a = NULL, *b = NULL, *d = en_direct(px, w, h);
    CHECK(!b1u_enlarge(m, px, w, h, 1, &a) && a && d, "a small picture is enlarged");
    if (a && d) CHECK(en_apart(a, d, (size_t)w * h * 64) <= 1, "within a level of the network computed directly: %d", en_apart(a, d, (size_t)w * h * 64));
    free(px), free(a), free(d), a = NULL;
    /* the same bits here as on every machine */
    w = 37, h = 22;
    px = en_picture(w, h, 0);
    CHECK(!b1u_enlarge(m, px, w, h, 1, &a) && !b1u_enlarge(m, px, w, h, 5, &b), "enlarged on one thread and on five");
    if (a && b) {
        uint8_t dg[32];
        CHECK(!memcmp(a, b, (size_t)w * h * 64), "the same bytes");
        b1u_sha256_oneshot(a, (size_t)w * h * 64, dg), b1u_hex(dg, 32, hx);
        CHECK(!strcmp(hx, "e04f6db8bbde0ad91eabe124c06c0e47eda09b3069d34fd4ac6024f13fdfe283"), "the bytes every build gives: %s", hx);
    }
    /* what is transparent lies over white */
    free(b), b = NULL;
    for (int i = 0; i < w * h; i++) px[4 * i] = px[4 * i + 1] = px[4 * i + 2] = 9, px[4 * i + 3] = 0;
    CHECK(!b1u_enlarge(m, px, w, h, 1, &b) && b && b[4 * (4 * w * 40 + 70)] > 250 && b[3] == 255, "an empty picture is white: %d", b ? b[4 * (4 * w * 40 + 70)] : -1);
    free(px), free(a), free(b), a = b = NULL;
    /* a tall picture is worked in bands: rows that repeat come out the same on both sides of a seam */
    w = 5, h = 700;
    px = en_picture(w, h, 40);
    CHECK(!b1u_enlarge(m, px, w, h, 0, &a), "a tall picture is enlarged");
    int most = 0;
    for (int y = 60; a && y < 600; y++) {
        int k = en_apart(a + (size_t)y * w * 64, a + (size_t)(y + 40) * w * 64, (size_t)w * 64);
        if (k > most) most = k;
    }
    CHECK(most <= 1, "no seam between bands: %d levels", most);
    CHECK(b1u_enlarge(m, px, 0, 5, 1, &b) && !b, "an empty size is refused");
    free(px), free(a);
    b1u_enlarger_close(m);
    /* packs that are not such a network */
    char dir[512], path[600];
    snprintf(dir, sizeof dir, "%s/b1u-enlarge-XXXXXX", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
    if (mkdtemp(dir)) {
        size_t n = (size_t)(b1u_enlarge_pack_end - b1u_enlarge_pack);
        uint8_t *c = malloc(n);
        memcpy(c, b1u_enlarge_pack, n);
        snprintf(path, sizeof path, "%s/net.b1w", dir);
        b1u_write_file(path, c, n);
        m = b1u_enlarger_open(path, err, sizeof err);
        CHECK(m != NULL, "a pack from a file opens: %s", err);
        b1u_enlarger_close(m);
        c[n / 2] ^= 1;
        b1u_write_file(path, c, n);
        CHECK(!b1u_enlarger_open(path, err, sizeof err) && strstr(err, "seal"), "a flipped bit is refused: %s", err);
        free(c);
        b1u_tpack p;
        b1u_tpack_init(&p);
        float v[3] = {1, 2, 3};
        b1u_tpack_add_f32(&p, "conv00", v, 3);
        b1u_tpack_save(&p, path);
        b1u_tpack_free(&p);
        CHECK(!b1u_enlarger_open(path, err, sizeof err) && strstr(err, "conv00"), "another pack is refused by name: %s", err);
        snprintf(path, sizeof path, "%s/none.b1w", dir);
        CHECK(!b1u_enlarger_open(path, err, sizeof err) && strstr(err, "none.b1w"), "a missing pack is named: %s", err);
        rm_tree(dir);
    }
}

/* ---- the motion network */

/* a small picture out of whole numbers: a patterned wall and before it a face about (cx, cy) */
static uint8_t *fl_picture(int w, int h, int cx, int cy) {
    uint8_t *px = malloc((size_t)w * h * 4);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint8_t *p = px + 4 * ((size_t)y * w + x);
            int r2 = (x - cx) * (x - cx) + (y - cy) * (y - cy);
#define FL(r, g, b) (p[0] = (uint8_t)(r), p[1] = (uint8_t)(g), p[2] = (uint8_t)(b))
            FL((200 + x * 7 + y * 3) % 19 + 190, 215 - (x / 9 + y / 7) % 3 * 14, 150 + y * 5 / 8), p[3] = 255;
            if (r2 < 23 * 23) FL(238, 200, 176);
            if (r2 >= 21 * 21 && r2 < 24 * 24) FL(24, 20, 30);
            for (int e = 0; e < 2; e++) {
                int ex = x - cx - (e ? 8 : -9), ey = y - cy + 3;
                if (4 * ex * ex + ey * ey < 49) FL(40, 60, 120);
            }
            if (abs(y - cy - 11) < 2 && abs(x - cx) < 7) FL(150, 40, 40);
#undef FL
        }
    return px;
}

extern const uint8_t b1u_flow_pack[], b1u_flow_pack_end[];

static void test_flow(void) {
    section("motion network: RIFE's numbers, the same bits on any thread count and vector width");
    char err[256] = "", about[256], hx[65];
    b1u_flow_net *m = b1u_flow_open(NULL, err, sizeof err);
    CHECK(m != NULL, "the built-in network opens: %s", err);
    if (!m) return;
    CHECK(!strcmp(b1u_flow_about(m, "name", about, sizeof about), "RIFE 4.25"), "it says what it is: %s", about);
    CHECK(strstr(b1u_flow_about(m, "license", about, sizeof about), "MIT") && strstr(about, "hzwer"), "and its licence: %s", about);
    CHECK(!strcmp(b1u_flow_about(m, "nothing", about, sizeof about), ""), "what the pack does not say is empty");
    /* what PyTorch makes of the published network with the pack's numbers: a face that moves 14 to the right
     * and 6 up; the motion to each picture and the first one's share at 25 places */
    static const b1u_flow_step ways[2][5] = {{{0, 16}, {1, 8}, {2, 4}, {3, 2}, {4, 1}}, {{0, 32}, {1, 8}, {1, 4}, {3, 1}}};
    static const float want[2][25][5] = {
        {
         {-0.9443f, 0.9904f, 3.362f, -2.326f, 0.9998f}, {-1.956f, 1.059f, 3.261f, -2.639f, 0.9997f}, {-2.044f, 1.066f, 4.323f, -2.664f, 0.9997f}, {-1.207f, 0.8795f, 3.431f, -2.476f, 0.9993f}, {0.007998f, -0.01775f, 0.06116f, -0.05057f, 0.9219f},
         {-0.99f, 1.045f, 2.432f, -2.264f, 0.9986f}, {-3.902f, 1.96f, 9.4f, -4.366f, 0.985f}, {-4.453f, 1.682f, 9.32f, -4.581f, 0.9353f}, {-3.992f, 2.131f, 9.269f, -4.637f, 0.9038f}, {0.002277f, -0.002083f, -0.003536f, -0.08657f, 0.9713f},
         {-0.9676f, 0.01455f, 1.759f, -1.17f, 0.9939f}, {-3.714f, 1.928f, 9.46f, -4.416f, 0.9943f}, {-4.281f, 1.983f, 8.874f, -4.346f, 0.9873f}, {-4.211f, 1.946f, 9.281f, -4.275f, 0.9873f}, {-0.0005394f, 0.00859f, 0.08424f, -0.05569f, 0.996f},
         {-0.457f, -0.002528f, 1.242f, -0.7619f, 0.9984f}, {-4.145f, 1.933f, 9.475f, -4.494f, 0.9752f}, {-4.05f, 1.866f, 9.14f, -4.404f, 0.987f}, {-4.231f, 1.945f, 9.241f, -4.278f, 0.995f}, {-0.009169f, 0.0002694f, 0.1275f, -0.08806f, 0.9802f},
         {-0.0431f, -0.02138f, 0.3168f, -0.365f, 0.9845f}, {-0.04703f, -0.02304f, 0.7118f, -0.2354f, 0.9998f}, {0.002585f, -0.06634f, 0.3894f, -0.1637f, 0.9997f}, {0.02109f, -0.0213f, 0.4112f, -0.4044f, 0.9975f}, {0.001707f, 0.0008252f, 0.2143f, -0.116f, 0.9905f}},
        {
         {0.2705f, 0.2384f, 0.007086f, -0.0117f, 0.05894f}, {-0.1297f, 0.6823f, -0.2267f, 0.006903f, 0.1424f}, {-1.161f, 0.8146f, -0.001328f, -0.04916f, 0.02616f}, {-1.362f, 0.6832f, 0.2069f, -0.04937f, 0.1028f}, {-0.5009f, -0.0006484f, 0.1164f, 0.05304f, 0.1133f},
         {0.1695f, 0.3632f, -0.07915f, -0.04681f, 0.03209f}, {-10.43f, 3.546f, 2.905f, -1.318f, 0.08934f}, {-10.83f, 4.287f, 3.275f, -1.564f, 0.05487f}, {-11.07f, 4.301f, 3.474f, -1.785f, 0.07961f}, {-0.3943f, -0.05159f, 0.07551f, 0.02316f, 0.1024f},
         {-0.1368f, 0.3875f, -0.05518f, -0.05815f, 0.0239f}, {-11.28f, 4.262f, 3.229f, -1.431f, 0.1591f}, {-10.92f, 4.688f, 3.402f, -1.701f, 0.02687f}, {-10.62f, 4.179f, 3.433f, -1.64f, 0.1066f}, {-0.4062f, -0.01601f, 0.04463f, 0.01066f, 0.07786f},
         {-0.3768f, 0.2866f, -0.04585f, -0.04048f, 0.03208f}, {-11.52f, 4.632f, 3.374f, -1.453f, 0.1347f}, {-11.06f, 4.655f, 3.446f, -1.527f, 0.03786f}, {-10.03f, 3.922f, 3.133f, -1.457f, 0.1568f}, {-0.1574f, -0.09143f, -0.01105f, 0.003364f, 0.08892f},
         {0.1522f, 0.08501f, -0.112f, -0.02265f, 0.0441f}, {-0.9452f, 0.4127f, 0.1282f, -0.09904f, 0.07408f}, {-1.143f, 0.3818f, 0.1354f, -0.095f, 0.01688f}, {-0.8325f, 0.2906f, 0.03483f, -0.03716f, 0.06297f}, {-0.2233f, -0.08194f, 0.01366f, 0.006299f, 0.09089f}}};
    enum { W = 150, H = 90, N = W * H };
    uint8_t *a = fl_picture(W, H, 50, 48), *b = fl_picture(W, H, 64, 42);
    float *f = malloc(sizeof(float) * 5 * N), *g = malloc(sizeof(float) * 5 * N);
    for (int k = 0; k < 2; k++) {
        float t = k ? 0.75f : 1.0f / 3, worst = 0, off = 0;
        int ok = 1;
        for (int th = 1; th <= 5; th += 4) {
            b1u_flow_pair *p = b1u_flow_start(m, a, b, W, H, th);
            float *o = th == 1 ? f : g;
            ok = ok && p && !b1u_flow_at(p, 0.5f, ways[!k], k ? 5 : 4, o, NULL) && !b1u_flow_at(p, t, ways[k], k ? 4 : 5, o, o + 4 * N);
            b1u_flow_end(p);
        }
        CHECK(ok, "the motion at t = %.2f, on one thread and on five, after another time and other steps", t);
        for (int i = 0; i < 25; i++) {
            static const int ys[5] = {4, 34, 46, 58, 86}, xs[5] = {3, 44, 57, 72, 146};
            for (int c = 0; c < 5; c++) worst = fmaxf(worst, fabsf(f[c * N + ys[i / 5] * W + xs[i % 5]] - want[k][i][c]));
        }
        CHECK(ok && worst < 0.01f, "PyTorch's numbers for it: %.5f apart at most", worst);
        float to[4] = {-14 * t, 6 * t, 14 * (1 - t), -6 * (1 - t)};
        for (int c = 0; c < 4; c++) off = fmaxf(off, fabsf(f[c * N + 46 * W + 57] - to[c]));
        CHECK(ok && off < 0.6f, "the face moves as it was drawn: %.2f pixels off", off);
        CHECK(ok && !memcmp(f, g, sizeof(float) * 5 * N), "the same bits on five threads");
        uint8_t dg[32];
        b1u_sha256_oneshot(f, sizeof(float) * 5 * N, dg), b1u_hex(dg, 32, hx);
        CHECK(ok && !strcmp(hx, k ? "65d12f90763d024294f2e8dd61245496cabd9beee0cd122b8219c6fcd14df742" : "55cbee3269302ea3d9e6282c97590453d0bf0210f3f90629c9e2e89c1588dd2d"), "the bits every build gives: %s", hx);
    }
    /* what is transparent lies over white */
    for (int i = 0; i < N; i++) a[4 * i] = a[4 * i + 1] = a[4 * i + 2] = 255, b[4 * i] = b[4 * i + 1] = b[4 * i + 2] = 9, b[4 * i + 3] = 0;
    b1u_flow_pair *p = b1u_flow_start(m, a, a, W, H, 2), *q = b1u_flow_start(m, a, b, W, H, 2);
    CHECK(p && q && !b1u_flow_at(p, 0.5f, ways[0], 5, f, f + 4 * N) && !b1u_flow_at(q, 0.5f, ways[0], 5, g, g + 4 * N) && !memcmp(f, g, sizeof(float) * 5 * N), "nothing drawn is white");
    /* steps that are not such */
    static const struct {
        int n;
        b1u_flow_step s[2];
        const char *what;
    } no[6] = {{0, {{0, 16}}, "no steps"}, {1, {{1, 8}}, "a first step that is not block 0"}, {2, {{0, 16}, {0, 8}}, "block 0 again"}, {2, {{0, 16}, {5, 1}}, "a sixth block"},
               {2, {{0, 16}, {1, 3}}, "a third of the size"}, {1, {{0, 64}}, "a 64th of it"}};
    for (int i = 0; i < 6; i++) CHECK(p && b1u_flow_at(p, 0.5f, no[i].s, no[i].n, g, NULL) == -1, "refused: %s", no[i].what);
    b1u_flow_end(p), b1u_flow_end(q);
    CHECK(!b1u_flow_start(m, a, b, 0, 5, 1) && !b1u_flow_start(m, a, b, 9000, 5, 1), "sizes it cannot take are refused");
    free(a), free(b), free(f), free(g);
    b1u_flow_close(m);
    /* packs that are not such a network */
    char dir[512], path[600];
    snprintf(dir, sizeof dir, "%s/b1u-flow-XXXXXX", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
    if (mkdtemp(dir)) {
        size_t n = (size_t)(b1u_flow_pack_end - b1u_flow_pack);
        uint8_t *c = malloc(n);
        memcpy(c, b1u_flow_pack, n);
        snprintf(path, sizeof path, "%s/net.b1w", dir);
        b1u_write_file(path, c, n);
        m = b1u_flow_open(path, err, sizeof err);
        CHECK(m != NULL, "a pack from a file opens: %s", err);
        b1u_flow_close(m);
        c[n / 2] ^= 1;
        b1u_write_file(path, c, n);
        CHECK(!b1u_flow_open(path, err, sizeof err) && strstr(err, "seal"), "a flipped bit is refused: %s", err);
        free(c);
        b1u_tpack t;
        b1u_tpack_init(&t);
        float v[3] = {1, 2, 3};
        b1u_tpack_add_f32(&t, "enc0.w", v, 3);
        b1u_tpack_save(&t, path);
        b1u_tpack_free(&t);
        CHECK(!b1u_flow_open(path, err, sizeof err) && strstr(err, "enc0.w"), "another pack is refused by name: %s", err);
        snprintf(path, sizeof path, "%s/none.b1w", dir);
        CHECK(!b1u_flow_open(path, err, sizeof err) && strstr(err, "none.b1w"), "a missing pack is named: %s", err);
        rm_tree(dir);
    }
}

/* ---- the least cut */

/* what it costs to have the places of set (bits) on the source's side */
static long cut_cost(const spot *g, int w, int h, unsigned set) {
    long c = 0;
    for (int i = 0; i < w * h; i++) {
        int in = set >> i & 1;
        if (g[i].e > 0 && !in) c += g[i].e;
        if (g[i].e < 0 && in) c -= g[i].e;
        for (int d = 0; d < 4 && in; d++)
            if (g[i].cap[d] && !(set >> (i + (d == 0 ? 1 : d == 1 ? w : d == 2 ? -1 : -w)) & 1)) c += g[i].cap[d];
    }
    return c;
}

static void test_cut(void) {
    section("least cut: against every way there is, on small grids");
    b1u_rng rng;
    b1u_rng_seed(&rng, 41);
    int wrong = 0, more = 0, split = 0, tries = 300;
    for (int t = 0; t < tries; t++) {
        spot g[12], was[12];
        int w = 1 + (int)(b1u_rng_next(&rng) % 4), h = 1 + (int)(b1u_rng_next(&rng) % 3), n = w * h, list[12], queue[12], most = t % 3 ? 9 : 3;
        int loose[12];
        memset(g, 0, sizeof g);
#define RND(k) ((int)(b1u_rng_next(&rng) % (unsigned)(k)))
        for (int i = 0; i < n; i++) {
            list[i] = i, g[i].e = t % 4 ? RND(2 * most + 1) - most : RND(5) ? 0 : RND(41) - 20;
            if (i % w + 1 < w) g[i].cap[0] = RND(most), g[i + 1].cap[2] = RND(most);
            if (i + w < n) g[i].cap[1] = RND(most), g[i + w].cap[3] = RND(most);
        }
#undef RND
        memcpy(was, g, sizeof g);
        cut(g, w, list, n, queue, loose);
        unsigned got = 0, common = (1u << n) - 1;
        long least = 1L << 40;
        for (int i = 0; i < n; i++) got |= (unsigned)(g[i].level >= 0) << i;
        for (unsigned s = 0; s < 1u << n; s++) {
            long c = cut_cost(was, w, h, s);
            if (c < least) least = c, common = s;
            else if (c == least) common &= s;
        }
        wrong += cut_cost(was, w, h, got) != least, more += got != common, split += got && got != (1u << n) - 1;
    }
    CHECK(!wrong, "%d grids of up to 12 places, %d of them parted: none costs more than the least", tries, split);
    CHECK(!more, "and of the least the one with the fewest places on the source's side: %d others", more);
}

static void test_rows_full(void) {
    section("maps: places in a window of seven by seven that is full");
    b1u_rng rng;
    b1u_rng_seed(&rng, 43);
    int wrong = 0, in = 0, tries = 400;
    for (int t = 0; t < tries; t++) {
        enum { MOST = 24 };
        uint8_t map[MOST * MOST], was[MOST * MOST], room[MOST * MOST], full[MOST * MOST];
        int w = 2 + (int)(b1u_rng_next(&rng) % (MOST - 1)), h = 1 + (int)(b1u_rng_next(&rng) % MOST), holes = 1 + (int)(b1u_rng_next(&rng) % 12);
        memset(map, 1, sizeof map);
        for (int i = 0; i < holes; i++) map[b1u_rng_next(&rng) % (unsigned)(w * h)] = 0;
        memcpy(was, map, sizeof map);
        rows_full(map, room, w, h);
#define NEAR3(m, how, to) \
    for (int y = 0; y < h; y++) \
        for (int x = 0; x < w; x++) { \
            int v = how; \
            for (int j = y < 3 ? 0 : y - 3; j <= y + 3 && j < h; j++) \
                for (int i = x < 3 ? 0 : x - 3; i <= x + 3 && i < w; i++) v = how ? v & (m)[j * w + i] : v | (m)[j * w + i]; \
            (to)[y * w + x] = (uint8_t)v; \
        }
        uint8_t want[MOST * MOST];
        NEAR3(was, 1, full)
        NEAR3(full, 0, want)
#undef NEAR3
        for (int i = 0; i < w * h; i++) wrong += map[i] != want[i], in += map[i];
    }
    CHECK(!wrong && in > 1000, "%d maps: %d places wrong, %d in such a window", tries, wrong, in);
}

/* ---- what stands still in a shot, drawn once */

/* the least square, of places round x0, with v in all three colours of a picture of w x h */
static void al_square(uint8_t *px, int w, int h, int x0, int y0, int x1, int y1, int v) {
    for (int c = 0; c < 3; c++)
        for (int y = y0; y < y1; y++)
            for (int x = x0; x < x1; x++) px[(size_t)c * w * h + (size_t)y * w + x] = (uint8_t)v;
}

static void test_ground_alike(void) {
    section("maps: where two drawings look the same");
    enum { W = 48, H = 40 };
    static uint8_t a[3 * W * H], b[3 * W * H], ok[W * H], room[ALIKE_ROOM(W, H)];
    static const struct {
        int by, reach, more, want;
        const char *what;
    } T[] = {{0, 1, 0, 1, "the same twice"},
             {0, 1, 12, 1, "colours 12 levels apart"},
             {0, 1, 13, 0, "colours 13 levels apart"},
             {1, 1, 0, 1, "an edge one place beside, one allowed"},
             {2, 1, 0, 0, "an edge two places beside, one allowed"},
             {2, 2, 0, 1, "an edge two places beside, two allowed"},
             {3, 2, 0, 0, "an edge three places beside, two allowed"},
             {3, 3, 0, 1, "an edge three places beside, three allowed"}};
    for (size_t k = 0; k < sizeof T / sizeof *T; k++) {
        al_square(a, W, H, 0, 0, W, H, 60), al_square(b, W, H, 0, 0, W, H, 60 + T[k].more);
        al_square(a, W, H, 20, 0, W, H, 180), al_square(b, W, H, 20 + T[k].by, 0, W, H, 180 + T[k].more);
        rows_alike(a, b, W, H, T[k].reach, ok, room);
        int n = 0;
        for (int i = 0; i < W * H; i++) n += ok[i];
        CHECK((n == W * H) == T[k].want, "%s: %d places of %d look the same", T[k].what, n, W * H);
        CHECK(T[k].more || ok[10 * W + 4] == 1, "and what is away from the edge does");
    }
    /* a line that only one of them has, one place wide, is seen whatever is allowed; and by the full window as wide as that */
    al_square(a, W, H, 0, 0, W, H, 60), al_square(b, W, H, 0, 0, W, H, 60), al_square(b, W, H, 24, 0, 25, H, 200);
    for (int reach = 1; reach < 4; reach++) {
        rows_alike(a, b, W, H, reach, ok, room);
        CHECK(!ok[20 * W + 24] && ok[20 * W + 20] && ok[20 * W + 28], "a line that only one of them has is seen, %d allowed", reach);
    }
    /* the least and the most round a place, against the plain way */
    b1u_rng rng;
    b1u_rng_seed(&rng, 44);
    int wrong = 0;
    for (int t = 0; t < 200; t++) {
        uint8_t lo[W], hi[W], up[W];
        int w = 1 + (int)(b1u_rng_next(&rng) % W), h = 1 + (int)(b1u_rng_next(&rng) % 9), r = 1 + (int)(b1u_rng_next(&rng) % 3), y = (int)(b1u_rng_next(&rng) % (unsigned)h);
        for (int i = 0; i < w * h; i++) a[i] = (uint8_t)b1u_rng_next(&rng);
        row_range(a, w, h, y, r, lo, hi, up);
        for (int x = 0; x < w; x++) {
            int l = 255, m = 0;
            for (int j = y - r; j <= y + r; j++)
                for (int i = x - r; i <= x + r; i++)
                    if (i >= 0 && j >= 0 && i < w && j < h) l = a[j * w + i] < l ? a[j * w + i] : l, m = a[j * w + i] > m ? a[j * w + i] : m;
            wrong += lo[x] != l || hi[x] != m;
        }
    }
    CHECK(!wrong, "the least and the most round each place: %d wrong", wrong);
}

/* A drawing of a shot, 160 x 100: a wall of panes between bars, each time traced a little off, and a disc before it. Its paint
 * is a gradient of the name that the ground's own would have too. */
static char *gd_drawing(double cx, double cy, int k) {
    static const double OFF[5] = {0, 0.12, -0.1, 0.06, -0.14};
    double o = OFF[k % 5], q = OFF[(k + 2) % 5];
    int v = k % 3 - 1;
    char *t = malloc(4096);
    snprintf(t, 4096,
             "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"160\" height=\"100\" viewBox=\"0 0 160 100\">\n"
             "<linearGradient id=\"g0\" gradientUnits=\"userSpaceOnUse\" x1=\"%g\" y1=\"0\" x2=\"%g\" y2=\"0\"><stop offset=\"0\" stop-color=\"#d03020\"/>"
             "<stop offset=\"1\" stop-color=\"#f0a040\"/></linearGradient>\n"
             "<rect width=\"100%%\" height=\"100%%\" fill=\"rgb(%d,%d,%d)\"/>\n"
             "<path fill=\"#845531\" d=\"M%g 0h5v100h-5zM%g 0h5v100h-5zM0 %gh160v5h-160zM0 %gh160v5h-160z\"/>\n"
             "<path fill=\"none\" stroke=\"#141218\" stroke-width=\"0.9\" d=\"M8 %gC40 %g 60 90 152 %g\"/>\n"
             "<circle cx=\"%g\" cy=\"%g\" r=\"14\" fill=\"url(#g0)\" stroke=\"#141218\" stroke-width=\"1.2\"/>\n</svg>\n",
             cx - 14, cx + 14, 238 + v, 226 + v, 205 - v, 40 + o, 110 + q, 28 + q, 70 + o, 60 + q, 40 + o, 52 + q, cx, cy);
    return t;
}

static void test_ground(void) {
    section("what stands still in a shot, drawn once");
    enum { N = 7, W = 640, H = 400 };
    static const double AT[N][2] = {{24, 50}, {42, 47}, {60, 45}, {80, 44}, {98, 45}, {118, 47}, {136, 50}};
    char *was[N], *a[N], *b[N], err[256] = "";
    uint8_t *own[N], *over[N];
    size_t na[N], nb[N];
    for (int i = 0; i < N; i++) {
        was[i] = gd_drawing(AT[i][0], AT[i][1], i), na[i] = nb[i] = strlen(was[i]);
        a[i] = strdup(was[i]), b[i] = strdup(was[i]), own[i] = svg_draw(was[i], W, H);
    }
    b1u_ground_opts o;
    b1u_ground_stats st;
    b1u_ground_defaults(&o), o.size = W, o.threads = 1;
    int rc = b1u_ground(a, na, N, &o, &st, err, sizeof err);
    CHECK(!rc && st.drawings == N && st.laid == N, "each drawing is laid over the ground: %d of %d %s", st.laid, st.drawings, err);
    CHECK(st.share > 0.75f && st.share < 0.99f, "most of the picture is ground: %.3f", (double)st.share);
    o.threads = 3;
    int same = !b1u_ground(b, nb, N, &o, NULL, err, sizeof err);
    for (int i = 0; i < N; i++) same = same && na[i] == nb[i] && na[i] == strlen(a[i]) && !memcmp(a[i], b[i], na[i]);
    CHECK(same, "the same bytes on three threads");
    for (int i = 0; i < N; i++) over[i] = svg_draw(a[i], W, H);
    long still = 0, moved = 0, before = 0, off = 0, in = 0, disc = 0;
    for (int i = 0; i < N; i++)
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++) {
                int j = (i + 1) % N;
                double u = (x + 0.5) / 4, v = (y + 0.5) / 4, d = hypot(u - AT[i][0], v - AT[i][1]), e = hypot(u - AT[j][0], v - AT[j][1]);
                const uint8_t *p = svg_px(over[i], W, x, y), *q = svg_px(over[j], W, x, y), *r = svg_px(own[i], W, x, y);
                if (d > 21 && e > 21) still++, moved += memcmp(p, q, 3) != 0, before += memcmp(r, svg_px(own[j], W, x, y), 3) != 0;
                if (d < 13) in++, disc += memcmp(p, r, 3) != 0;
                for (int c = 0; c < 3; c++) { /* as the drawing has it there, or right beside */
                    int l = 255, m = 0;
                    for (int g = y ? y - 1 : 0; g <= y + 1 && g < H; g++)
                        for (int f = x ? x - 1 : 0; f <= x + 1 && f < W; f++) {
                            int z = svg_px(own[i], W, f, g)[c];
                            l = z < l ? z : l, m = z > m ? z : m;
                        }
                    if (p[c] < l - 25 || p[c] > m + 25) {
                        off++;
                        break;
                    }
                }
            }
    CHECK(still > 1000000 && moved < still / 1000 && before > still / 2, "what stands still is the same in all of them: %ld places of %ld differ, before it was %ld", moved, still, before);
    CHECK(in > 50000 && !disc, "the disc is each drawing's own: %ld places of %ld differ", disc, in);
    CHECK(off < 100 * N, "and each looks as it did: %ld places are far off", off);
    int named = strstr(a[0], "<g id=\"ground\">") != NULL && strstr(a[0], "url(#g0)") != NULL;
    for (const char *p = a[0]; (p = strstr(p, " id=\"g")) != NULL; p++) named &= !strncmp(p, " id=\"g0\"", 8) || !strncmp(p, " id=\"ground", 11);
    CHECK(named, "the ground's names are not the drawing's");
    /* what lies over a ground stays as it is */
    for (int i = 0; i < N; i++) nb[i] = na[i];
    rc = b1u_ground(b, nb, N, &o, &st, err, sizeof err), same = !rc && !st.laid;
    for (int i = 0; i < N; i++) same = same && nb[i] == na[i] && !memcmp(a[i], b[i], na[i]);
    CHECK(same, "done twice it is as done once");
    /* two drawings do not tell what stands still; and what cannot be read is an error that changes nothing */
    for (int i = 0; i < N; i++) free(b[i]), b[i] = strdup(was[i]), nb[i] = strlen(was[i]);
    rc = b1u_ground(b, nb, 2, &o, &st, err, sizeof err);
    CHECK(!rc && !st.laid && !strcmp(b[0], was[0]) && !strcmp(b[1], was[1]), "with two drawings nothing is done");
    static const char *FILL[3] = {"#d03020", "#208040", "#3050c0"};
    char *d[3], *e[3];
    size_t nd[3];
    for (int i = 0; i < 3; i++) {
        char t[300];
        snprintf(t, sizeof t, "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"160\" height=\"100\"><rect width=\"160\" height=\"100\" fill=\"%s\"/>"
                              "<circle cx=\"%d\" cy=\"50\" r=\"30\" fill=\"#%d%d%d\"/></svg>", FILL[i], 40 + 40 * i, i, 9 - i, 5 * (i == 1));
        d[i] = strdup(t), e[i] = strdup(t), nd[i] = strlen(t);
    }
    rc = b1u_ground(d, nd, 3, &o, &st, err, sizeof err), same = !rc && !st.laid && st.share == 0;
    for (int i = 0; i < 3; i++) same = same && nd[i] == strlen(e[i]) && !strcmp(d[i], e[i]), free(d[i]), free(e[i]);
    CHECK(same, "nor with drawings that have nothing in common: %d, %.3f %s", st.laid, (double)st.share, err);
    free(b[3]), b[3] = strdup("no drawing"), nb[3] = 10;
    rc = b1u_ground(b, nb, N, &o, &st, err, sizeof err);
    CHECK(rc && err[0] && !strcmp(b[0], was[0]) && !strcmp(b[3], "no drawing"), "one that cannot be read: %s", err);
    for (int i = 0; i < N; i++) free(was[i]), free(a[i]), free(b[i]), free(own[i]), free(over[i]);
}

/* ---- a key drawing carried by the motion */

/* four times as large as one sees it: a wall of two colours, or one of panes between bars 12 wide, and before it a disc in
 * a black outline, 5 wide, with a bar on it */
static uint8_t *cy_wall(int w, int h, double cx, double cy, double r, int panes) {
    uint8_t *px = malloc((size_t)w * h * 4);
    static const double C[6][3] = {{240, 214, 150}, {170, 200, 226}, {214, 70, 60}, {20, 18, 24}, {250, 238, 224}, {132, 85, 49}};
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint8_t *p = px + 4 * ((size_t)y * w + x);
            double d = hypot(x + 0.5 - cx, y + 0.5 - cy) - r, c[3];
#define CY(k, by) \
    do { \
        double q = (by) + 0.5; \
        q = q < 0 ? 0 : q > 1 ? 1 : q; \
        for (int i = 0; i < 3; i++) c[i] += (C[k][i] - c[i]) * q; \
    } while (0)
            for (int i = 0; i < 3; i++) c[i] = C[0][i];
            if (panes) CY(5, 6 - fmin(fabs(fmod(x + 0.5, 100) - 40), fabs(fmod(y + 0.5, 110) - 60)));
            else {
                CY(1, x + 0.5 - 0.62 * w);
                CY(3, 2 - fabs(x + 0.5 - 0.62 * w));
            }
            CY(3, 2.5 - d);
            CY(2, -2.5 - d);
            CY(4, fmin(0.4 * r - fabs(x + 0.5 - cx), 0.12 * r - fabs(y + 0.5 - cy - 0.4 * r)));
#undef CY
            for (int i = 0; i < 3; i++) p[i] = (uint8_t)(c[i] + 0.5);
            p[3] = 255;
        }
    return px;
}

static uint8_t *cy_picture(int w, int h, double cx, double cy, double r) { return cy_wall(w, h, cx, cy, r, 0); }

/* how many of the n drawings look as p does, at half the size, 255 for all of them */
static void cy_seen(uint8_t *to, const uint8_t *p, uint8_t *const *d, int n, int w, int h) {
    for (int y = 0; y < h / 2; y++)
        for (int x = 0; x < w / 2; x++) {
            size_t at = 4 * ((size_t)(2 * y) * w + 2 * x);
            int m = 0;
            for (int k = 0; k < n; k++) m += abs(d[k][at] - p[at]) < 12 && abs(d[k][at + 1] - p[at + 1]) < 12 && abs(d[k][at + 2] - p[at + 2]) < 12;
            to[y * (w / 2) + x] = (uint8_t)(255 * m / n);
        }
}

/* places of the wall that are not as they are in the wall alone, away from the disc */
static int cy_bent(const uint8_t *px, const uint8_t *wall, int w, int h, double cx, double cy, double r) {
    int n = 0;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            size_t at = 4 * ((size_t)y * w + x);
            int most = 0;
            for (int c = 0; c < 3; c++) most = abs(px[at + c] - wall[at + c]) > most ? abs(px[at + c] - wall[at + c]) : most;
            n += most > 40 && hypot(x + 0.5 - cx, y + 0.5 - cy) > r + 6;
        }
    return n;
}

/* the disc in a picture: its middle, by its red; how far out its outline lies, 90 ways from there (least and most), and
 * how wide it is; 0 when some way does not cross one dark line */
static int cy_disc(const uint8_t *px, int w, int h, double *cx, double *cy, double *lo, double *hi, double *wide) {
    double n = 0, sx = 0, sy = 0;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const uint8_t *p = px + 4 * ((size_t)y * w + x);
            if (p[0] > 200 && p[1] < 90) n++, sx += x + 0.5, sy += y + 0.5;
        }
    if (n < 100) return 0;
    *cx = sx / n, *cy = sy / n, *lo = 1e9, *hi = *wide = 0;
    /* the bar pulls the middle up: the middle of the outline instead */
    for (int go = 0; go < 4; go++) {
        double mx = 0, my = 0, out[90], dark[90];
        for (int k = 0; k < 90; k++) {
            double a = k * M_PI / 45, in = 0, m = 0;
            int runs = 0, was = 0;
            for (double r = 0; r < 60; r += 0.25) {
                int x = (int)(*cx + r * cos(a)), y = (int)(*cy + r * sin(a));
                int on = x >= 0 && y >= 0 && x < w && y < h && px[4 * ((size_t)y * w + x) + 1] < 45;
                if (on && !was) runs++;
                if (on && runs == 1) in += 0.25, m += 0.25 * r;
                was = on;
            }
            if (!runs) return 0;
            out[k] = m / in, dark[k] = in, mx += out[k] * cos(a) / 45, my += out[k] * sin(a) / 45;
        }
        if (go < 3) *cx += mx, *cy += my;
        else
            for (int k = 0; k < 90; k++) *lo = fmin(*lo, out[k]), *hi = fmax(*hi, out[k]), *wide += dark[k] / 90;
    }
    return 1;
}

/* places that show none of the keys' colours nor a step between two of them: something shines through */
static int cy_ghosts(const uint8_t *px, int w, int h) {
    static const int C[5][3] = {{240, 214, 150}, {170, 200, 226}, {214, 70, 60}, {20, 18, 24}, {250, 238, 224}};
    int n = 0;
    for (int y = 3; y < h - 3; y++)
        for (int x = 3; x < w - 3; x++) {
            int flat = 1, own = 0;
            const uint8_t *p = px + 4 * ((size_t)y * w + x);
            for (int j = -3; j <= 3 && flat; j++)
                for (int i = -3; i <= 3 && flat; i++)
                    for (int c = 0; c < 3; c++) flat &= abs(p[4 * (j * w + i) + c] - p[c]) < 6;
            for (int k = 0; k < 5; k++) own |= abs(p[0] - C[k][0]) < 6 && abs(p[1] - C[k][1]) < 6 && abs(p[2] - C[k][2]) < 6;
            n += flat && !own;
        }
    return n;
}

static void test_carry(void) {
    section("carrying: the nearer key drawing moved whole, not a blend of the two");
    enum { W = 480, H = 320 };
    char err[256] = "", hx[65];
    b1u_flow_net *m = b1u_flow_open(NULL, err, sizeof err);
    CHECK(m != NULL, "the network opens: %s", err);
    if (!m) return;
    const double r = 44, x0 = 150, y0 = 180, dx = 60, dy = -36;
    uint8_t *a = cy_picture(W, H, x0, y0, r), *b = cy_picture(W, H, x0 + dx, y0 + dy, r), *o = malloc(W * H * 4), *q = malloc(W * H * 4);
    b1u_carry *c = b1u_carry_start(m, a, b, W, H, 1), *d = b1u_carry_start(m, a, b, W, H, 3);
    double cx = 0, cy = 0, lo = 0, hi = 0, wide = 0, w0 = 0;
    CHECK(cy_disc(a, W, H, &cx, &cy, &lo, &hi, &w0) && hypot(cx - x0, cy - y0) < 0.5, "the disc of the key is found where it is: %.1f, %.1f, its line %.1f wide", cx, cy, w0);
    static const float ts[5] = {1.0f / 3, 0.5f, 0.75f, -0.15f, 1.1f};
    for (int k = 0; k < 5; k++) {
        float t = ts[k];
        int ok = c && d && !b1u_carry_at(c, t, o) && !b1u_carry_at(d, t, q), found = ok && cy_disc(o, W, H, &cx, &cy, &lo, &hi, &wide), ghosts = ok ? cy_ghosts(o, W, H) : -1;
        CHECK(found && hypot(cx - x0 - dx * t, cy - y0 - dy * t) < 3, "at t = %.2f the disc is on its way: %.1f, %.1f (%.1f, %.1f)", t, cx, cy, x0 + dx * t, y0 + dy * t);
        CHECK(found && lo > r - 2.5 && hi < r + 2.5 && fabs(wide - w0) < 0.6, "round, in one whole line of its width: %.1f to %.1f from the middle, %.1f wide (%.1f)", lo, hi, wide, w0);
        CHECK(!ghosts, "and nothing shines through: %d places", ghosts);
        CHECK(ok && !memcmp(o, q, W * H * 4), "the same bytes on three threads");
        CHECK(ok && !carry_wide(m, a, b, W, H, NULL, 0, t, q) && !memcmp(o, q, W * H * 4), "and asked for alone, with registers of another width");
        if (k != 0 && k != 4) continue;
        uint8_t dg[32];
        b1u_sha256_oneshot(o, W * H * 4, dg), b1u_hex(dg, 32, hx);
        CHECK(ok && !strcmp(hx, k ? "ffb2b1d69f33884d34d2ff7744aa2e4a041576ec849d16115f187eb197c0ea20" : "3d455660f6acb5f2fce5859fc04f455ff5fdb62ffe2099f5064e934298647063"), "the bytes every build gives: %s", hx);
    }
    b1u_carry_end(c), b1u_carry_end(d);
    /* two keys that are the same */
    c = b1u_carry_start(m, a, a, W, H, 2);
    int most = 0, ok = c && !b1u_carry_at(c, 0.5f, o);
    for (int i = 0; ok && i < W * H * 4; i++) most = abs(o[i] - a[i]) > most ? abs(o[i] - a[i]) : most;
    CHECK(ok && most <= 24, "between two keys that are the same it is the same drawing: %d levels off at most", most);
    b1u_carry_end(c);
    CHECK(!b1u_carry_start(m, a, b, W - 1, H, 1) && !b1u_carry_start(m, a, b, 8, 8, 1), "odd and tiny sizes are refused");
    /* lines keep their shape: a dent in the motion of a line, below a thing that goes another way */
    for (int k = 0; k < 3; k++) {
        float dent = 0.25f * (float)(k ? k + 1 : 0), left = 99, line = 99, spark = 99;
        CHECK(!carry_dent(m, dent, &left, &line, &spark) && left < 4 * dent + 0.2f, "of a line said to be dented by %.0f places, %.1f are left", 8 * dent, left);
        CHECK(line < 1.2f && spark < 0.4f, "the rest of it goes its own way, and so does what is across the ground: %.2f, %.2f places off", line, spark);
    }
    /* a notch in a line, too wide to look bent at any one place of it */
    double sharp = 0, bent = 0, sharp0 = 0, bent0 = 0;
    CHECK(!carry_notch(m, 0, &sharp0, &bent0) && sharp0 < 0.02 && bent0 < 0.02, "a line that is only turned is not bent: %.3f, %.3f", sharp0, bent0);
    CHECK(!carry_notch(m, 10, &sharp, &bent) && bent > 0.2 && bent > 1.3 * sharp, "a wide notch in it is seen as one: %.2f (%.2f close by)", bent, sharp);
    /* Something comes in over the picture's edge, which still hides a part of it in the first key, and is painted another
     * colour in the second. Half-way it is all in sight, and of one key: not a cut one, and the rest of the other. */
    free(a), free(b);
    a = cy_picture(W, H, x0, H - 22, r), b = cy_picture(W, H, x0 + 12, H - 86, r);
    for (uint8_t *p = b; p < b + W * H * 4; p += 4)
        if (p[0] > 200 && p[1] < 90) p[0] = 120, p[1] = 96, p[2] = 176;
    c = b1u_carry_start(m, a, b, W, H, 2);
    ok = c && !b1u_carry_at(c, 0.5f, o);
    int red = 0, blue = 0;
    for (const uint8_t *p = o; ok && p < o + W * H * 4; p += 4) red += p[0] > 200 && p[1] < 90, blue += p[0] < 135 && p[1] < 110 && p[2] > 160;
    CHECK(ok && blue > 3000 && red < 40, "what the frame cuts in one key is all of the other half-way: %d pixels of its colour, %d of the first's", blue, red);
    b1u_carry_end(c);
    free(a), free(b);
    /* A wall of panes, with the disc going past its bars. Told what the other drawings of the shot have in common, the wall
     * stands as it is, right up to the disc. */
    a = cy_wall(W, H, 150, 190, r, 1), b = cy_wall(W, H, 236, 160, r, 1);
    uint8_t *wall = cy_wall(W, H, -900, -900, r, 1), *more[5] = {NULL, cy_wall(W, H, 60, 60, r, 1), cy_wall(W, H, 420, 250, r, 1), cy_wall(W, H, 330, 110, r, 1), cy_wall(W, H, 70, 280, r, 1)}, *in[2] = {malloc(W * H / 4), malloc(W * H / 4)};
    more[0] = b, cy_seen(in[0], a, more, 5, W, H), more[0] = a, cy_seen(in[1], b, more, 5, W, H);
    int bent2[2] = {-1, -1};
    for (int k = 0; k < 2; k++) {
        c = b1u_carry_start(m, a, b, W, H, 2), d = k ? b1u_carry_start(m, a, b, W, H, 1) : NULL;
        ok = c && (!k || (d && !b1u_carry_seen(c, in[0], in[1], 5) && !b1u_carry_seen(d, in[0], in[1], 5)));
        for (int i = 0; i < 3 && ok; i++) {
            float t = 0.25f * (float)(i + 1);
            ok = !b1u_carry_at(c, t, o) && cy_disc(o, W, H, &cx, &cy, &lo, &hi, &wide);
            int off = ok ? cy_bent(o, wall, W, H, cx, cy, r) : -1;
            bent2[k] = off > bent2[k] ? off : bent2[k];
            if (!k) continue;
            CHECK(ok && !off, "at t = %.2f the wall stands as it is: %d places do not", t, off);
            CHECK(ok && hypot(cx - 150 - 86 * t, cy - 190 + 30 * t) < 3 && lo > r - 2.5 && hi < r + 2.5 && fabs(wide - w0) < 0.6, "and the disc goes past it, round and whole: %.1f, %.1f, %.1f to %.1f from its middle", cx, cy, lo, hi);
            CHECK(d && !b1u_carry_at(d, t, q) && !memcmp(o, q, W * H * 4), "the same bytes on one thread");
            if (i == 0) CHECK(ok && !carry_wide(m, a, b, W, H, in, 5, t, q) && !memcmp(o, q, W * H * 4), "and asked for alone, with registers of another width");
        }
        b1u_carry_end(c), b1u_carry_end(d);
    }
    CHECK(bent2[0] > 0, "which it does not when that is not known: %d places", bent2[0]);
    for (int k = 1; k < 5; k++) free(more[k]);
    free(a), free(b), free(o), free(q), free(wall), free(in[0]), free(in[1]);
    b1u_flow_close(m);
}

/* ---- the ink tracer */

static int nt_taper(double x, double y, const double *a) { /* a line a0,a1 -> a2,a3 as wide as a4 there and a5 here */
    double dx = a[2] - a[0], dy = a[3] - a[1], t = ((x - a[0]) * dx + (y - a[1]) * dy) / (dx * dx + dy * dy);
    t = t < 0 ? 0 : t > 1 ? 1 : t;
    double ex = a[0] + t * dx - x, ey = a[1] + t * dy - y, r = (a[4] + (a[5] - a[4]) * t) / 2;
    return ex * ex + ey * ey < r * r;
}

/* where a middle line is a share u of the way along its commands' ends (they are near even) */
static void nt_mid_ends(const b1u_svg_shape *s, float *x0, float *y0, float *x1, float *y1) {
    const b1u_path_cmd *c = &s->mid[s->nmid - 1];
    *x0 = s->mid[0].p[0], *y0 = s->mid[0].p[1];
    *x1 = c->op == B1U_PATH_CUBIC ? c->p[4] : c->p[0], *y1 = c->op == B1U_PATH_CUBIC ? c->p[5] : c->p[1];
}

static double nt_apart(float x0, float y0, float x1, float y1, const double *a) { /* the ends against a line's, either way round */
    double p = hypot(x0 - a[0], y0 - a[1]) + hypot(x1 - a[2], y1 - a[3]), q = hypot(x0 - a[2], y0 - a[3]) + hypot(x1 - a[0], y1 - a[1]);
    return p < q ? p : q;
}

/* one drawing at any size, k pixels to its unit and 576 x 240 units: a tapering line, one across it, a
 * black disc and a field of colour */
static uint8_t *nt_sized(double k, int *w, int *h) {
    *w = (int)(576 * k + 0.5), *h = (int)(240 * k + 0.5);
    uint8_t *px = malloc((size_t)*w * *h * 4);
    static const double L[2][6] = {{60, 40, 300, 90, 4, 1.2}, {200, 30, 160, 200, 2, 2}};
    for (int y = 0; y < *h; y++)
        for (int x = 0; x < *w; x++) {
            double X = (x + 0.5) / k, Y = (y + 0.5) / k, d = sqrt((X - 430) * (X - 430) + (Y - 120) * (Y - 120)) - 40;
            for (int i = 0; i < 2; i++) {
                double dx = L[i][2] - L[i][0], dy = L[i][3] - L[i][1], t = ((X - L[i][0]) * dx + (Y - L[i][1]) * dy) / (dx * dx + dy * dy);
                t = t < 0 ? 0 : t > 1 ? 1 : t;
                double ex = L[i][0] + t * dx - X, ey = L[i][1] + t * dy - Y, e = sqrt(ex * ex + ey * ey) - (L[i][4] + (L[i][5] - L[i][4]) * t) / 2;
                if (e < d) d = e;
            }
            double ink = 0.5 - d * k, sky = (X - 350) * k + 0.5;
            ink = ink < 0 ? 0 : ink > 1 ? 1 : ink, sky = sky < 0 ? 0 : sky > 1 ? 1 : sky;
            uint8_t *p = px + 4 * ((size_t)y * *w + x);
            const double a[3] = {250, 236, 224}, b[3] = {150, 190, 230};
            for (int c = 0; c < 3; c++) p[c] = (uint8_t)((a[c] + (b[c] - a[c]) * sky) * (1 - ink) + 18 * ink + 0.5);
            p[3] = 255;
        }
    return px;
}

/* a wall with a round light on it that fades slowly, 576 x 240, a cast shadow with an edge from x = 470 on, and a red disc in
 * an ink line in front of it, its middle at cx, 150 */
static uint8_t *nt_lamp(int w, int h, double cx) {
    uint8_t *px = malloc((size_t)w * h * 4);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            double d2 = (x + 0.5 - 190) * (x + 0.5 - 190) + (y + 0.5 - 110) * (y + 0.5 - 110), g = 1 / ((1 + d2 / 14400) * (1 + d2 / 14400));
            double d = sqrt((x + 0.5 - cx) * (x + 0.5 - cx) + (y + 0.5 - 150) * (y + 0.5 - 150)) - 34, in = 0.5 - d, ink = 2 - fabs(d);
            static const double dark[3] = {120, 104, 116}, light[3] = {246, 230, 196}, red[3] = {214, 70, 60};
            in = in < 0 ? 0 : in > 1 ? 1 : in, ink = ink < 0 ? 0 : ink > 1 ? 1 : ink;
            uint8_t *p = px + 4 * ((size_t)y * w + x);
            for (int c = 0; c < 3; c++) {
                double v = (dark[c] + (light[c] - dark[c]) * g) * (x >= 470 ? 0.7 : 1);
                v += (red[c] - v) * in, v += (18 - v) * ink, p[c] = (uint8_t)(v + 0.5);
            }
            p[3] = 255;
        }
    return px;
}

/* px (3 to a pixel) against the lamp's picture: how far off on the average, on the lit wall clear of the disc, and how many
 * places there step by more than 3 levels from a pixel to the next; the picture's own steps are of 2 at most */
static double nt_lamp_off(const uint8_t *px, const uint8_t *img, int w, int h, double cx, int *steps) {
    double sum = 0;
    int n = 0;
    *steps = 0;
    for (int y = 6; y < h - 6; y++)
        for (int x = 6; x < 460; x++) {
            if (hypot(x + 0.5 - cx, y + 0.5 - 150) < 44) continue;
            int big = 0;
            for (int c = 0; c < 3; c++) {
                int i = 3 * (y * w + x) + c;
                sum += abs(px[i] - img[4 * (y * w + x) + c]) / 3.0, big |= abs(px[i] - px[i + 3]) > 3 || abs(px[i] - px[i + 3 * w]) > 3;
            }
            n++, *steps += big;
        }
    return sum / n;
}

static int nt_times(const char *s, const char *what) {
    int n = 0;
    for (; s && (s = strstr(s, what)); s += strlen(what)) n++;
    return n;
}

static void test_ntrace_soft(void) {
    section("ink tracer: what is shaded softly has no contours, what has an edge keeps it");
    enum { W = 576, H = 240 };
    char err[256] = "";
    uint8_t *img = nt_lamp(W, H, 330), *to = nt_lamp(W, H, 370), *px[2] = {malloc(W * H * 3), malloc(W * H * 3)}, *mid = malloc(W * H * 3);
    b1u_ntrace_opts o;
    b1u_ntrace_defaults(&o);
    CHECK(o.soft == 1, "soft borders are drawn soft unless that is turned off");
    o.mode = B1U_NTRACE_INK, o.enlarge = 0;
    b1u_ntrace_stats st[2];
    size_t len[2] = {0, 0}, n = 0;
    char *svg[2] = {NULL, NULL};
    double off[2] = {-1, -1};
    int steps[2] = {-1, -1};
    for (int k = 0; k < 2; k++) {
        o.soft = k, svg[k] = b1u_ntrace(img, W, H, &o, &len[k], &st[k]);
        double psnr = svg[k] ? nt_back(svg[k], len[k], img, W, H, px[k]) : -1;
        CHECK(psnr > 28, "%s: drawn back within 28 dB of the picture: %.2f dB", k ? "soft" : "flat", psnr);
        off[k] = nt_lamp_off(px[k], img, W, H, 330, &steps[k]);
        /* the shadow's edge and the disc's */
        int out = 0, line = 0;
        for (int y = 20; y < 230; y += 10)
            for (int x = 466; x < 474; x++)
                for (int c = 0; c < 3 && (x < 469 || x > 470); c++) out += abs(px[k][3 * (y * W + x) + c] - img[4 * (y * W + x) + c]) > 12;
        for (int i = 0; i < 60; i++) {
            double a = i * M_PI / 30;
            const uint8_t *in = px[k] + 3 * ((int)(150 + 30 * sin(a)) * W + (int)(330 + 30 * cos(a))), *on = px[k] + 3 * ((int)(150 + 34 * sin(a)) * W + (int)(330 + 34 * cos(a)));
            line += abs(in[0] - 214) > 8 || abs(in[1] - 70) > 8 || on[0] > 90;
        }
        CHECK(!out && !line, "the shadow's edge and the disc's are as sharp as they were: %d and %d places are not", out, line);
    }
    int areas = nt_times(svg[1], "<path fill="), blurs = nt_times(svg[1], "<filter id=\"blur-");
    CHECK(st[0].soft == 0 && nt_times(svg[0], "<filter") == 0 && nt_times(svg[0], "class=\"soft\"") == 0, "without softness every area has an edge");
    CHECK(st[1].soft > 1 && st[1].soft == blurs && nt_times(svg[1], "filter=\"url(#blur-") == blurs, "%d areas with a soft border, a blur for each: %d", st[1].soft, blurs);
    CHECK(nt_times(svg[1], "<g class=\"soft\">") == nt_times(svg[1], "<g class=\"flat\" display=\"none\">") && areas > st[1].regions, "the flat areas are kept beside them, not shown");
    CHECK(off[1] > 0 && off[1] < 0.9 * off[0], "the wall comes nearer to the picture: %.2f levels off, %.2f with edges", off[1], off[0]);
    CHECK(steps[1] >= 0 && steps[1] < 20 && steps[0] > 2000, "and no contour is left on it: %d places step by more than the picture does, %d with edges", steps[1], steps[0]);
    char *again = b1u_ntrace(img, W, H, &o, &n, NULL), hx[65] = "";
    uint8_t dg[32];
    CHECK(again && n == len[1] && !memcmp(again, svg[1], n), "the same bytes again");
    if (svg[1]) b1u_sha256_oneshot(svg[1], len[1], dg), b1u_hex(dg, 32, hx);
    CHECK(!strcmp(hx, "42b09b6b6d0c7707dfe5359fcb35db6b17946cf68983cf6fae16fc76b2647b41"), "the bytes every build gives: %s", hx);
    free(again);
    /* The in-between by lines reads the flat areas: the soft ones would go another way there. */
    size_t bn[2] = {0, 0}, in = 0;
    char *b[2] = {NULL, NULL};
    double lamp[2] = {-1, -1};
    b1u_ib_opts io;
    b1u_ib_defaults(&io);
    io.by = B1U_IB_BY_LINES;
    for (int k = 0; k < 2; k++) {
        o.soft = k, b[k] = b1u_ntrace(to, W, H, &o, &bn[k], NULL);
        char *m = svg[k] && b[k] ? b1u_ib_pair(svg[k], len[k], b[k], bn[k], &io, 0.5f, &in, NULL, err, sizeof err) : NULL;
        CHECK(m && !strstr(m, "<filter") && !strstr(m, "class=\"soft\""), "half-way to a second key, by lines, nothing is blurred %s", err);
        uint8_t *half = nt_lamp(W, H, 350);
        int most;
        if (m && nt_back(m, in, half, W, H, mid) > 0) lamp[k] = nt_lamp_off(mid, half, W, H, 350, &most);
        free(m), free(half);
    }
    CHECK(lamp[0] >= 0 && lamp[1] >= 0 && fabs(lamp[1] - lamp[0]) < 0.5, "from soft keys it is the same wall as from flat ones: %.2f and %.2f levels off", lamp[1], lamp[0]);
    for (int k = 0; k < 2; k++) free(svg[k]), free(b[k]), free(px[k]);
    /* a dark red ring on a black disc: the black in its middle is of the disc's colour, and not covered by the ring */
    for (int i = 0; i < W * H; i++) {
        double d = hypot(i % W + 0.5 - 200, i / W + 0.5 - 120);
        int c = d < 10 ? 0 : d < 30 ? 1 : d < 80 ? 0 : 2;
        static const uint8_t C[3][3] = {{16, 14, 18}, {80, 30, 40}, {236, 226, 214}};
        memcpy(img + 4 * i, C[c], 3);
    }
    for (int k = 0; k < 2; k++) {
        o.soft = k, svg[k] = b1u_ntrace(img, W, H, &o, &len[k], &st[k]), px[k] = malloc(W * H * 3);
        double psnr = svg[k] ? nt_back(svg[k], len[k], img, W, H, px[k]) : -1;
        const uint8_t *c = px[k] + 3 * (120 * W + 200), *r = px[k] + 3 * (120 * W + 220);
        CHECK(psnr > 26 && c[0] < 34 && abs(r[0] - 80) < 6 && abs(r[1] - 30) < 6, "%s: a ring drawn on a solid black leaves its middle black: %d,%d,%d, the ring %d,%d,%d, %.2f dB", k ? "soft" : "flat", c[0], c[1], c[2], r[0], r[1], r[2], psnr);
        free(svg[k]), free(px[k]);
    }
    free(img), free(to), free(mid);
}

static void test_ntrace_ink(void) {
    section("ink tracer: strokes that taper, solid blacks, colour areas under them");
    int w = 200, h = 140;
    uint8_t *img = malloc((size_t)w * h * 4), *px = malloc((size_t)w * h * 3);
    for (int i = 0; i < w * h; i++) img[4 * i] = 252, img[4 * i + 1] = 230, img[4 * i + 2] = 246, img[4 * i + 3] = 255;
    double skin[4] = {20, 20, 110, 120}, blue[4] = {110, 20, 180, 120}, wall[6] = {110, 14, 110, 126, 2, 2}, hair[6] = {30, 34, 98, 60, 3.4, 0.9};
    double c1[6] = {124, 40, 170, 70, 1.6, 1.6}, c2[6] = {130, 76, 162, 32, 1.6, 1.6}, black[3] = {60, 92, 17}, light[6] = {52, 98, 68, 86, 2.4, 2.4};
    nt_paint(img, w, h, nt_rect, skin, 250, 214, 190);
    nt_paint(img, w, h, nt_rect, blue, 120, 170, 215);
    nt_paint(img, w, h, nt_disc, black, 14, 12, 16);
    nt_paint(img, w, h, nt_taper, light, 235, 235, 240);
    nt_paint(img, w, h, nt_taper, wall, 20, 18, 22);
    nt_paint(img, w, h, nt_taper, hair, 20, 18, 22);
    nt_paint(img, w, h, nt_taper, c1, 20, 18, 22);
    nt_paint(img, w, h, nt_taper, c2, 20, 18, 22);
    b1u_ntrace_opts o;
    b1u_ntrace_defaults(&o);
    CHECK(o.enlarge == 1 && o.threads == 0, "the network is on unless turned off");
    o.mode = B1U_NTRACE_INK, o.enlarge = 0;
    b1u_ntrace_stats st;
    size_t len = 0, len2 = 0;
    char *svg = b1u_ntrace(img, w, h, &o, &len, &st), err[256];
    CHECK(svg && st.mode == B1U_NTRACE_INK && !st.enlarged, "traced in ink mode without the network: mode %d", st.mode);
    CHECK(st.strokes == 4 && st.blacks == 1, "four strokes, one solid black: %d, %d", st.strokes, st.blacks);
    CHECK(svg && strstr(svg, "ink tracer") && !strstr(svg, "Real-ESRGAN"), "the SVG says what made it");
    double psnr = svg ? nt_back(svg, len, img, w, h, px) : -1;
    CHECK(psnr > 28, "drawn back within 28 dB of the picture: %.2f dB", psnr);
    const uint8_t *l = px + 3 * (80 * w + 107), *r = px + 3 * (80 * w + 112), *on = px + 3 * (80 * w + 110), *hi = px + 3 * (92 * w + 60);
    CHECK(abs(l[0] - 250) < 6 && abs(l[2] - 190) < 6 && abs(r[0] - 120) < 6 && abs(r[2] - 215) < 6, "each colour runs up to the line: %d,%d and %d,%d", l[0], l[2], r[0], r[2]);
    CHECK(on[0] < 70, "the line between them is ink: %d", on[0]);
    CHECK(hi[0] > 150, "the light drawn on the black shows: %d", hi[0]);
    b1u_svg *s = svg ? b1u_svg_parse(svg, len, err, sizeof err) : NULL;
    int n = 0, found[4] = {0, 0, 0, 0}, taper = 0, straight = 0;
    b1u_svg_shape *sh = b1u_svg_shapes(s, &n);
    const double *want[4] = {wall, hair, c1, c2};
    int blacks = 0, lines = 0, areas = 0;
    for (int i = 0; i < n; i++) {
        blacks += !strcmp(sh[i].layer, "blacks"), lines += !strcmp(sh[i].layer, "lines"), areas += !strcmp(sh[i].layer, "areas");
        if (!sh[i].mid) continue;
        float x0, y0, x1, y1;
        nt_mid_ends(&sh[i], &x0, &y0, &x1, &y1);
        for (int k = 0; k < 4; k++) {
            if (nt_apart(x0, y0, x1, y1, want[k]) > 5) continue;
            found[k]++;
            float a = sh[i].width[sh[i].nwidth / 8], b = sh[i].width[sh[i].nwidth - 1 - sh[i].nwidth / 8];
            if (k == 1) taper = a > b ? a > 2.6 && b < 1.7 && b > 0.6 : b > 2.6 && a < 1.7 && a > 0.6;
            if (k == 0) straight = fabsf(x0 - 110) < 0.4f && fabsf(x1 - 110) < 0.4f && a > 1.5f && a < 2.6f && b > 1.5f && b < 2.6f;
        }
    }
    CHECK(blacks == 1 && lines == 4 && areas >= 2, "in their layers: %d black, %d lines, %d areas", blacks, lines, areas);
    CHECK(found[0] == 1 && found[1] == 1 && found[2] == 1 && found[3] == 1, "each line one stroke from end to end, crossings too: %d %d %d %d", found[0], found[1], found[2], found[3]);
    CHECK(taper, "the hair line's widths taper as it does");
    CHECK(straight, "the straight line's middle and width are where they were drawn");
    b1u_svg_shapes_free(sh, n), b1u_svg_free(s);
    char *again = b1u_ntrace(img, w, h, &o, &len2, NULL);
    CHECK(again && len2 == len && !memcmp(svg, again, len), "the same picture gives the same bytes");
    free(again), free(svg);
    /* through the network */
    o.enlarge = 1, o.threads = 1;
    svg = b1u_ntrace(img, w, h, &o, &len, &st);
    CHECK(svg && st.enlarged && strstr(svg, "Real-ESRGAN"), "enlarged by the network first, and the SVG says so");
    CHECK(st.strokes >= 4 && st.strokes <= 6 && st.blacks == 1, "the same drawing in it: %d strokes, %d blacks", st.strokes, st.blacks);
    psnr = svg ? nt_back(svg, len, img, w, h, px) : -1;
    CHECK(psnr > 26, "drawn back within 26 dB: %.2f dB", psnr);
    o.threads = 3;
    again = b1u_ntrace(img, w, h, &o, &len2, NULL);
    CHECK(again && len2 == len && !memcmp(svg, again, len), "the same bytes on three threads");
    free(again), free(svg);
    /* the same drawing whatever size the picture is: enlarged, less enlarged, made smaller */
    static const double size[3] = {1, 2.01, 6.01};
    for (int k = 0; k < 3; k++) {
        int bw, bh, ok = 0;
        uint8_t *big = nt_sized(size[k], &bw, &bh);
        o.enlarge = 0;
        svg = b1u_ntrace(big, bw, bh, &o, &len, &st);
        CHECK(svg && st.strokes == 2 && st.blacks == 1, "%d pixels wide: two strokes and a solid: %d, %d", bw, st.strokes, st.blacks);
        s = svg ? b1u_svg_parse(svg, len, err, sizeof err) : NULL;
        sh = b1u_svg_shapes(s, &n);
        for (int i = 0; i < n; i++) {
            static const double want[4] = {60, 40, 300, 90};
            float x0, y0, x1, y1, z = 1 / (float)size[k];
            if (!sh[i].mid) continue;
            nt_mid_ends(&sh[i], &x0, &y0, &x1, &y1);
            if (nt_apart(x0 * z, y0 * z, x1 * z, y1 * z, want) > 5) continue;
            float a = sh[i].width[sh[i].nwidth / 6] * z, b = sh[i].width[sh[i].nwidth - 1 - sh[i].nwidth / 6] * z;
            ok = fabsf(a + b - 5.2f) < 0.5f && fabsf(fabsf(a - b) - 1.87f) < 0.4f;
        }
        CHECK(ok, "%d pixels wide: the tapering line is where it was drawn and as wide", bw);
        b1u_svg_shapes_free(sh, n), b1u_svg_free(s), free(svg), free(big);
    }
    /* drawn six times as large as it is, and traced in its own units */
    {
        int bw, bh, ok = 0;
        uint8_t *big = nt_sized(6, &bw, &bh);
        o.zoom = 6;
        svg = b1u_ntrace(big, bw, bh, &o, &len, &st);
        CHECK(svg && strstr(svg, "width=\"576\" height=\"240\" viewBox=\"0 0 576 240\""), "a picture at six pixels a unit: the drawing has its own size: %.90s", svg ? svg : "none");
        s = svg ? b1u_svg_parse(svg, len, err, sizeof err) : NULL;
        sh = b1u_svg_shapes(s, &n);
        for (int i = 0; i < n; i++) {
            static const double want[4] = {60, 40, 300, 90};
            float x0, y0, x1, y1;
            if (!sh[i].mid) continue;
            nt_mid_ends(&sh[i], &x0, &y0, &x1, &y1);
            if (nt_apart(x0, y0, x1, y1, want) > 5) continue;
            float a = sh[i].width[sh[i].nwidth / 6], b = sh[i].width[sh[i].nwidth - 1 - sh[i].nwidth / 6];
            ok = fabsf(a + b - 5.2f) < 0.5f && fabsf(fabsf(a - b) - 1.87f) < 0.4f;
        }
        CHECK(ok && st.strokes == 2 && st.blacks == 1, "and its line is where it was drawn, as wide: %d strokes, %d blacks", st.strokes, st.blacks);
        b1u_svg_shapes_free(sh, n), b1u_svg_free(s), free(svg), free(big);
        o.zoom = 1;
    }
    /* grey ink, some of it broad: a line is a line however wide, and nothing of it is left to the areas */
    for (int k = 0; k < 2; k++) {
        double broad[6] = {30, 100, 170, 30, 4.6, 4.6}, ring[4] = {140, 95, 22, 3};
        int v = k ? 92 : 52;
        for (int i = 0; i < w * h; i++) img[4 * i] = 251, img[4 * i + 1] = 250, img[4 * i + 2] = 246, img[4 * i + 3] = 255;
        nt_paint(img, w, h, nt_taper, broad, v, v, v);
        nt_paint(img, w, h, nt_ring, ring, v, v, v);
        o.enlarge = 1, o.threads = 0;
        svg = b1u_ntrace(img, w, h, &o, &len, &st);
        CHECK(svg && st.strokes == 2 && st.blacks == 0 && st.regions <= 12, "ink at %d: two strokes and little else: %d, %d, %d areas", v, st.strokes, st.blacks, st.regions);
        psnr = svg ? nt_back(svg, len, img, w, h, px) : -1;
        CHECK(psnr > 27, "drawn back within 27 dB: %.2f dB", psnr);
        free(svg);
    }
    /* pictures with nothing to ink, and nothing but ink */
    for (int k = 0; k < 4; k++) {
        int ow = k < 2 ? 1 + k : 24, oh = k < 2 ? 1 : 17;
        for (int i = 0; i < ow * oh; i++) img[4 * i] = img[4 * i + 1] = img[4 * i + 2] = k == 3 ? 0 : 250, img[4 * i + 3] = k == 1 ? 0 : 255;
        o.enlarge = k & 1;
        svg = b1u_ntrace(img, ow, oh, &o, &len, &st);
        s = svg ? b1u_svg_parse(svg, len, err, sizeof err) : NULL;
        CHECK(s != NULL, "picture %d of %dx%d traces to a valid SVG", k, ow, oh);
        if (k > 1) CHECK(nt_back(svg, len, img, ow, oh, px) > 40, "and is drawn back as it was");
        b1u_svg_free(s), free(svg);
    }
    free(img), free(px);
    /* what a reader makes of a middle line: moved and scaled with its shape */
    const char *t = "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 90 90'><g id='lines'><g id='in' transform='translate(5 7) scale(2)'>"
                    "<path fill='#112233' d='M0 0L10 0 10 1 0 1Z' data-mid='M0 .5C3 .5 6 .5 10 .5' data-width='1 1.5 .5'/></g></g><circle r='3'/></svg>";
    s = b1u_svg_parse(t, strlen(t), err, sizeof err);
    sh = b1u_svg_shapes(s, &n);
    CHECK(n == 2 && sh[0].mid && sh[0].nmid == 2 && sh[0].nwidth == 3 && !sh[1].mid, "a stroke's middle line is read: %d shapes", n);
    if (n == 2 && sh[0].mid)
        CHECK(fabsf(sh[0].mid[0].p[1] - 8) < 1e-4f && fabsf(sh[0].mid[1].p[4] - 25) < 1e-4f && fabsf(sh[0].width[1] - 3) < 1e-4f, "in the drawing's units: %g %g, %g wide",
              (double)sh[0].mid[0].p[1], (double)sh[0].mid[1].p[4], (double)sh[0].width[1]);
    CHECK(n == 2 && !strcmp(sh[0].layer, "lines") && !sh[1].layer[0], "and the outermost group it is in: '%s'", n ? sh[0].layer : "");
    b1u_svg_shapes_free(sh, n), b1u_svg_free(s);
}

/* ---- the in-betweener */

/* a stroked shape's curve, sampled: its centre (by length), mean radius about it, the spread of
 * that radius, its length and its ends */
typedef struct {
    double cx, cy, r, rmin, rmax, len, x0, y0, x1, y1;
    int closed;
} ib_meas;

static void ib_measure(const b1u_svg_shape *sh, ib_meas *m) {
    memset(m, 0, sizeof *m);
    double px = 0, py = 0, fx = 0, fy = 0, sx = 0, sy = 0, L = 0;
    static double xs[200000], ys[200000], ws[200000];
    int n = 0;
    for (int c = 0; c < sh->ncmd; c++) {
        const b1u_path_cmd *k = &sh->cmd[c];
        if (k->op == B1U_PATH_MOVE) {
            px = fx = k->p[0], py = fy = k->p[1];
            if (c == 0) m->x0 = px, m->y0 = py;
            continue;
        }
        double ox = px, oy = py; /* the segment's start */
        for (int i = 1; i <= 32 && n < 200000; i++) {
            double t = i / 32.0, qx, qy;
            if (k->op == B1U_PATH_CUBIC) {
                double a = (1 - t) * (1 - t) * (1 - t), b = 3 * t * (1 - t) * (1 - t), cc = 3 * t * t * (1 - t), d = t * t * t;
                qx = a * ox + b * k->p[0] + cc * k->p[2] + d * k->p[4], qy = a * oy + b * k->p[1] + cc * k->p[3] + d * k->p[5];
            } else {
                double ex = k->op == B1U_PATH_LINE ? k->p[0] : fx, ey = k->op == B1U_PATH_LINE ? k->p[1] : fy;
                qx = ox + (ex - ox) * t, qy = oy + (ey - oy) * t;
            }
            double w = hypot(qx - px, qy - py);
            xs[n] = (qx + px) / 2, ys[n] = (qy + py) / 2, ws[n++] = w;
            sx += w * (qx + px) / 2, sy += w * (qy + py) / 2, L += w;
            px = qx, py = qy;
        }
        if (k->op == B1U_PATH_CLOSE) m->closed = 1;
    }
    m->x1 = px, m->y1 = py, m->len = L;
    if (L <= 0) return;
    m->cx = sx / L, m->cy = sy / L;
    double rs = 0;
    m->rmin = 1e9;
    for (int i = 0; i < n; i++) {
        double r = hypot(xs[i] - m->cx, ys[i] - m->cy);
        rs += r * ws[i];
        if (ws[i] > 0) m->rmin = fmin(m->rmin, r), m->rmax = fmax(m->rmax, r);
    }
    m->r = rs / L;
}

/* the stroked shapes of an SVG text, measured, in drawing order (up to max) */
static int ib_shapes(const char *svg, size_t n, ib_meas *out, int max) {
    char err[256];
    b1u_svg *s = b1u_svg_parse(svg, n, err, sizeof err);
    if (!s) return 0;
    int ns = 0, k = 0;
    b1u_svg_shape *sh = b1u_svg_shapes(s, &ns);
    for (int i = 0; i < ns && k < max; i++)
        if (sh[i].stroke) ib_measure(&sh[i], &out[k++]);
    b1u_svg_shapes_free(sh, ns);
    b1u_svg_free(s);
    return k;
}

/* a shape's curve sampled, 32 points a segment, into xy (at most max points); returns how many */
static int ib_points(const b1u_svg_shape *sh, double *xy, int max) {
    double px = 0, py = 0, fx = 0, fy = 0;
    int n = 0;
    for (int c = 0; c < sh->ncmd; c++) {
        const b1u_path_cmd *k = &sh->cmd[c];
        double ox = px, oy = py;
        for (int i = k->op == B1U_PATH_MOVE ? 32 : 1; i <= 32 && n < max; i++) {
            double t = i / 32.0, qx, qy;
            if (k->op == B1U_PATH_MOVE) qx = fx = k->p[0], qy = fy = k->p[1];
            else if (k->op == B1U_PATH_CUBIC) {
                double a = (1 - t) * (1 - t) * (1 - t), b = 3 * t * (1 - t) * (1 - t), cc = 3 * t * t * (1 - t), d = t * t * t;
                qx = a * ox + b * k->p[0] + cc * k->p[2] + d * k->p[4], qy = a * oy + b * k->p[1] + cc * k->p[3] + d * k->p[5];
            } else {
                double ex = k->op == B1U_PATH_LINE ? k->p[0] : fx, ey = k->op == B1U_PATH_LINE ? k->p[1] : fy;
                qx = ox + (ex - ox) * t, qy = oy + (ey - oy) * t;
            }
            xy[2 * n] = qx, xy[2 * n + 1] = qy, n++;
            px = qx, py = qy;
        }
    }
    return n;
}

/* a shape's sampled curve: its bounds in bx[0 .. 3] (x0, y0, x1, y1), and in bx[4], bx[5] the
 * lowest and highest y of it between x = xa and x = xb (the top of a lid over the eye's middle) */
static void ib_extent(const b1u_svg_shape *sh, double *bx, double xa, double xb) {
    static double xy[2 * 8192];
    int n = ib_points(sh, xy, 8192);
    bx[0] = bx[1] = bx[5] = 1e9, bx[2] = bx[3] = bx[4] = -1e9;
    for (int i = 0; i < n; i++) {
        double qx = xy[2 * i], qy = xy[2 * i + 1];
        bx[0] = fmin(bx[0], qx), bx[1] = fmin(bx[1], qy), bx[2] = fmax(bx[2], qx), bx[3] = fmax(bx[3], qy);
        if (qx >= xa && qx <= xb) bx[4] = fmax(bx[4], qy), bx[5] = fmin(bx[5], qy);
    }
}

/* a polyline (closed: and back) of n points xy as a path element with paint attributes */
static void ib_poly(char *o, size_t cap, size_t *L, const double *xy, int n, int closed, const char *paint) {
    *L += (size_t)snprintf(o + *L, cap - *L, "<path d=\"");
    for (int i = 0; i < n; i++) *L += (size_t)snprintf(o + *L, cap - *L, "%s%.3f %.3f", i ? " L" : "M", xy[2 * i], xy[2 * i + 1]);
    *L += (size_t)snprintf(o + *L, cap - *L, "%s\" %s/>\n", closed ? "Z" : "", paint);
}

/* an eye key's lid, centred on cx: its corners at (cx -+ 24, 150), its top `apex` over cx */
static double ib_lid_y(double cx, double apex, double x) {
    double t = (x - cx) / 24;
    return 150 - (150 - apex) * (1 - t * t);
}

/* the part of the closed polygon xy (n points, at most 64) on or below the lid, closed along it;
 * returns how many points went to out */
static int ib_clip_below(const double *xy, int n, double cx, double apex, double *out) {
    double p[2 * 128];
    int kind[128], m = 0, k = 0;
    for (int i = 0; i < n; i++) {
        double ax = xy[2 * i], ay = xy[2 * i + 1], bx = xy[2 * ((i + 1) % n)], by = xy[2 * ((i + 1) % n) + 1];
        int ain = ay >= ib_lid_y(cx, apex, ax), bin = by >= ib_lid_y(cx, apex, bx);
        if (ain) p[2 * m] = ax, p[2 * m + 1] = ay, kind[m++] = 0;
        if (ain != bin) { /* where the edge crosses the lid, found by halving */
            double lo = 0, hi = 1;
            for (int it = 0; it < 50; it++) {
                double t = (lo + hi) / 2, x = ax + (bx - ax) * t;
                if ((ay + (by - ay) * t >= ib_lid_y(cx, apex, x)) == ain) lo = t;
                else hi = t;
            }
            double x = ax + (bx - ax) * lo;
            p[2 * m] = x, p[2 * m + 1] = ib_lid_y(cx, apex, x), kind[m++] = ain ? 1 : 2; /* 1: goes in under the lid, 2: comes out */
        }
    }
    for (int i = 0; i < m; i++) {
        out[2 * k] = p[2 * i], out[2 * k + 1] = p[2 * i + 1], k++;
        if (kind[i] != 1) continue;
        int j = (i + 1) % m;
        while (kind[j] != 2) j = (j + 1) % m;
        for (int t = 1; t < 12; t++) { /* along the lid to where it comes out */
            double x = p[2 * i] + (p[2 * j] - p[2 * i]) * t / 12;
            out[2 * k] = x, out[2 * k + 1] = ib_lid_y(cx, apex, x), k++;
        }
    }
    return k;
}

/* a face round two eyes, drawn in light lines: the top of its head, its jaw, locks of hair, brows,
 * nose and mouth */
static void ib_face(char *o, size_t cap, size_t *L) {
    const char *light = "fill=\"none\" stroke=\"#8a8890\" stroke-width=\"1.5\"";
    double xy[2 * 64];
    for (int i = 0; i <= 40; i++) {
        double a = (200 + 140.0 * i / 40) * M_PI / 180;
        xy[2 * i] = 200 + 120 * cos(a), xy[2 * i + 1] = 150 + 135 * sin(a);
    }
    ib_poly(o, cap, L, xy, 41, 0, light);
    static const double jaw[] = {82, 120, 88, 190, 120, 250, 200, 290, 280, 250, 312, 190, 318, 120};
    ib_poly(o, cap, L, jaw, 7, 0, light);
    for (int k = 0; k < 5; k++) {
        static const double bx[6] = {110, 150, 185, 215, 250, 290};
        double s[6] = {bx[k], 40, (bx[k] + bx[k + 1]) / 2 + 6, 90, bx[k + 1] - 4, 112};
        ib_poly(o, cap, L, s, 3, 0, light);
    }
    static const double brows[] = {135, 108, 155, 101, 178, 104, 222, 104, 245, 101, 265, 108}, nose[] = {200, 165, 196, 190, 204, 192},
                        mouth[] = {185, 230, 200, 233, 215, 230};
    ib_poly(o, cap, L, brows, 3, 0, light), ib_poly(o, cap, L, brows + 6, 3, 0, light);
    ib_poly(o, cap, L, nose, 3, 0, light), ib_poly(o, cap, L, mouth, 3, 0, light);
}

/* a key of two eyes on a face that holds still, as an animator draws one. state 0: shut (a heavy
 * line curving down between the corners, a short lash). 1: open (a heavy lid 20 high from corner
 * to corner, a lash, a light lower lid, an iris and a pupil). 2: half open (the lid 9 high; under
 * it, drawn first, the iris cut along the lid, and the pupil, which the lid just clears). 3:
 * squeezed shut, low (a heavy line nearly straight at y 154 to 155.5, where the lower lid is). 4:
 * open with the lid's ends free (a heavy arch 18 either side of the middle, its top at 136 and its
 * ends at 142, short of the corners and well above the squeezed line; a light lower lid below
 * that line; the iris and pupil toward the outer corner, reaching 4 past the lid's end). 5:
 * squeezed, drawn as an animator draws it anew (a short heavy lid 18 long, the bottom of the
 * iris peeking under it). 6: open, drawn anew (a heavy lash line arching 40 long over the eye,
 * the iris looking aside under it, a heavy bar of a pupil, a light lower lid). 7: open, the lid's
 * heavy end running on down round the iris. 8: shut low, the lid shaded above its line. 9: 7 with
 * a short pencil line beside the iris, just under where 8 draws the shadow on the lid. dx: the
 * eyes moved along the face */
static char *ib_eye_key_at(int state, double dx) {
    size_t cap = 64000, L = 0;
    char *o = malloc(cap);
    double xy[2 * 64], cut[2 * 128];
    L += (size_t)snprintf(o + L, cap - L, "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"400\" height=\"300\" viewBox=\"0 0 400 300\">\n"
                                          "<rect width=\"100%%\" height=\"100%%\" fill=\"#fdfdfe\"/>\n");
    const char *light = "fill=\"none\" stroke=\"#8a8890\" stroke-width=\"1.5\"", *heavy = "fill=\"none\" stroke=\"#2a2930\" stroke-width=\"3\"";
    const char *iris = "fill=\"#d9dcef\" stroke=\"#6a6870\" stroke-width=\"1.5\"", *pupil = "fill=\"#202024\" stroke=\"#202024\" stroke-width=\"1\"";
    ib_face(o, cap, &L);
    for (int e = 0; e < 2; e++) {
        double cx = (e ? 245 : 155) + dx, side = e ? 1 : -1, apex = state == 1 ? 130 : 141, ix = cx + 2 * side;
        if (state == 5) {
            for (int i = 0; i < 10; i++) {
                double t = (2.0 * i - 9) / 9;
                xy[2 * i] = cx - 9 + 2.0 * i, xy[2 * i + 1] = 147 - 0.5 * (1 - t * t);
            }
            ib_poly(o, cap, &L, xy, 10, 0, heavy);
            for (int i = 0; i <= 12; i++) xy[2 * i] = cx + 5 * cos(M_PI * i / 12), xy[2 * i + 1] = 148.5 + 3 * sin(M_PI * i / 12);
            ib_poly(o, cap, &L, xy, 13, 0, light);
            continue;
        }
        if (state == 6) {
            for (int i = 0; i <= 20; i++) {
                double t = (2.0 * i - 20) / 20;
                xy[2 * i] = cx - 20 + 2.0 * i, xy[2 * i + 1] = 142 - 10 * (1 - t * t);
            }
            ib_poly(o, cap, &L, xy, 21, 0, heavy);
            double jx = cx + 4 * side, bar[4] = {jx, 142, jx, 150};
            for (int i = 0; i < 48; i++) xy[2 * i] = jx + 8 * cos(i * M_PI / 24), xy[2 * i + 1] = 146 + 5 * sin(i * M_PI / 24);
            ib_poly(o, cap, &L, xy, 48, 1, light);
            ib_poly(o, cap, &L, bar, 2, 0, heavy);
            for (int i = 0; i <= 12; i++) xy[2 * i] = cx - 12 + 2.0 * i, xy[2 * i + 1] = 157 + 1.2 * sin(M_PI * i / 12);
            ib_poly(o, cap, &L, xy, 13, 0, "fill=\"none\" stroke=\"#77767c\" stroke-width=\"1.4\"");
            continue;
        }
        if (state == 7 || state == 9) { /* open, the lid's end running on down round the iris, as heavy as the lid */
            static const double curl[] = {1, 3, 1.5, 6, 1, 9, -1, 12, -4, 14, -8, 15, -12, 15, -15, 13.5};
            double lid[2 * 19];
            int nl = 0;
            for (int i = 0; i <= 18; i++) {
                double x = cx - 18 + 2.0 * i, t = (x - cx) / 18;
                lid[2 * i] = x, lid[2 * i + 1] = 136 - 8 * (1 - t * t);
            }
            double ex = side > 0 ? lid[36] : lid[0], ey = side > 0 ? lid[37] : lid[1];
            if (side < 0)
                for (int k = 7; k >= 0; k--) xy[2 * nl] = ex + side * curl[2 * k], xy[2 * nl + 1] = ey + curl[2 * k + 1], nl++;
            for (int i = 0; i <= 18; i++) xy[2 * nl] = lid[2 * i], xy[2 * nl + 1] = lid[2 * i + 1], nl++;
            if (side > 0)
                for (int k = 0; k < 8; k++) xy[2 * nl] = ex + side * curl[2 * k], xy[2 * nl + 1] = ey + curl[2 * k + 1], nl++;
            ib_poly(o, cap, &L, xy, nl, 0, heavy);
            for (int i = 0; i < 48; i++) xy[2 * i] = ix + 8 * cos(i * M_PI / 24), xy[2 * i + 1] = 144 + 10 * sin(i * M_PI / 24);
            ib_poly(o, cap, &L, xy, 48, 1, iris);
            for (int i = 0; i < 20; i++) xy[2 * i] = ix + 3.5 * cos(i * M_PI / 10), xy[2 * i + 1] = 145 + 4.5 * sin(i * M_PI / 10);
            ib_poly(o, cap, &L, xy, 20, 1, pupil);
            for (int i = 0; i <= 12; i++) xy[2 * i] = cx - 12 + 2.0 * i, xy[2 * i + 1] = 161 + 1.2 * sin(M_PI * i / 12);
            ib_poly(o, cap, &L, xy, 13, 0, "fill=\"none\" stroke=\"#77767c\" stroke-width=\"1.4\"");
            if (state == 9) {
                double in[4] = {cx - 15, 139, cx - 7, 139.2};
                ib_poly(o, cap, &L, in, 2, 0, "fill=\"none\" stroke=\"#7c7b7b\" stroke-width=\"1.5\"");
            }
            continue;
        }
        if (state == 8) { /* shut low, the lid shaded above the line: a shadow's edge in colour, a highlight */
            for (int i = 0; i <= 18; i++) {
                double x = cx - 18 + 2.0 * i, t = (x - cx) / 18;
                xy[2 * i] = x, xy[2 * i + 1] = 156 + 1.5 * (1 - t * t);
            }
            ib_poly(o, cap, &L, xy, 19, 0, heavy);
            for (int i = 0; i <= 20; i++) xy[2 * i] = cx - 15 + 1.5 * i, xy[2 * i + 1] = 140 + 6.0 * i / 20 - 2 * sin(M_PI * i / 20);
            ib_poly(o, cap, &L, xy, 21, 0, "fill=\"none\" stroke=\"#9794a1\" stroke-width=\"1.5\"");
            for (int i = 0; i < 48; i++) xy[2 * i] = cx + 12 * cos(i * M_PI / 24), xy[2 * i + 1] = 149 + 3.5 * sin(i * M_PI / 24);
            ib_poly(o, cap, &L, xy, 48, 1, "fill=\"#fbf9fe\"");
            continue;
        }
        if (state >= 3) {
            int nl = 0;
            if (state == 3)
                for (int i = 0; i <= 24; i++) xy[2 * nl] = cx - 22 + 44.0 * i / 24, xy[2 * nl + 1] = 154 + 1.5 * sin(M_PI * i / 24), nl++;
            else
                for (int i = 0; i <= 18; i++) {
                    double x = cx - 18 + 2.0 * i, t = (x - cx) / 18;
                    xy[2 * nl] = x, xy[2 * nl + 1] = 142 - 6 * (1 - t * t), nl++;
                }
            ib_poly(o, cap, &L, xy, nl, 0, heavy);
            if (state == 3) continue;
            for (int i = 0; i <= 12; i++) xy[2 * i] = cx - 12 + 2.0 * i, xy[2 * i + 1] = 161 + 1.5 * sin(M_PI * i / 12);
            ib_poly(o, cap, &L, xy, 13, 0, "fill=\"none\" stroke=\"#77767c\" stroke-width=\"1.4\"");
            double jx = cx + 14 * side;
            for (int i = 0; i < 48; i++) xy[2 * i] = jx + 8 * cos(i * M_PI / 24), xy[2 * i + 1] = 148 + 9 * sin(i * M_PI / 24);
            ib_poly(o, cap, &L, xy, 48, 1, iris);
            for (int i = 0; i < 20; i++) xy[2 * i] = jx + 3.5 * cos(i * M_PI / 10), xy[2 * i + 1] = 149 + 4.5 * sin(i * M_PI / 10);
            ib_poly(o, cap, &L, xy, 20, 1, pupil);
            continue;
        }
        if (state == 2) {
            for (int i = 0; i < 48; i++) xy[2 * i] = ix + 9 * cos(i * M_PI / 24), xy[2 * i + 1] = 145 + 12 * sin(i * M_PI / 24);
            ib_poly(o, cap, &L, cut, ib_clip_below(xy, 48, cx, apex, cut), 1, iris);
            for (int i = 0; i < 20; i++) xy[2 * i] = ix + 4 * cos(i * M_PI / 10), xy[2 * i + 1] = 147 + 5.5 * sin(i * M_PI / 10);
            ib_poly(o, cap, &L, xy, 20, 1, pupil);
        }
        int nl = 25;
        for (int i = 0; i < nl; i++) {
            if (state) /* open or half open: a lid from corner to corner */
                xy[2 * i] = cx - 24 + 2.0 * i, xy[2 * i + 1] = ib_lid_y(cx, apex, xy[2 * i]);
            else { /* shut: a line curving down between the corners */
                double a = (20 + 140.0 * i / 24) * M_PI / 180;
                xy[2 * i] = cx + 22 * cos(a), xy[2 * i + 1] = 147 + 7 * sin(a);
            }
        }
        ib_poly(o, cap, &L, xy, nl, 0, heavy);
        int end = (state ? side > 0 : side < 0) ? nl - 1 : 0;
        double lash[4] = {xy[2 * end], xy[2 * end + 1], xy[2 * end] + (state ? 8 : 7) * side, xy[2 * end + 1] - (state ? 8 : 4)};
        ib_poly(o, cap, &L, lash, 2, 0, "fill=\"none\" stroke=\"#2a2930\" stroke-width=\"2.6\"");
        if (!state) continue;
        for (int i = 0; i <= 12; i++) {
            double a = (30 + 10.0 * i) * M_PI / 180;
            xy[2 * i] = cx + 16 * cos(a), xy[2 * i + 1] = 150 + 6 * sin(a);
        }
        ib_poly(o, cap, &L, xy, 13, 0, "fill=\"none\" stroke=\"#77767c\" stroke-width=\"1.4\"");
        if (state != 1) continue;
        for (int i = 0; i < 48; i++) xy[2 * i] = ix + 9 * cos(i * M_PI / 24), xy[2 * i + 1] = 145 + 12 * sin(i * M_PI / 24);
        ib_poly(o, cap, &L, xy, 48, 1, iris);
        for (int i = 0; i < 20; i++) xy[2 * i] = ix + 4 * cos(i * M_PI / 10), xy[2 * i + 1] = 147 + 5.5 * sin(i * M_PI / 10);
        ib_poly(o, cap, &L, xy, 20, 1, pupil);
    }
    snprintf(o + L, cap - L, "</svg>\n");
    return o;
}

static char *ib_eye_key(int state) { return ib_eye_key_at(state, 0); }

/* the stroked lines of an SVG text wholly in the box b (x0, y0, x1, y1), sampled into xy (at most
 * max points); returns how many. *len: their length, *nl: how many lines */
static int ib_box_lines(const char *svg, size_t n, const double *b, double *xy, int max, double *len, int *nl) {
    static double pts[2 * 8192];
    char err[256];
    int k = 0, ns = 0;
    *len = 0, *nl = 0;
    b1u_svg *s = b1u_svg_parse(svg, n, err, sizeof err);
    if (!s) return 0;
    b1u_svg_shape *sh = b1u_svg_shapes(s, &ns);
    for (int i = 0; i < ns; i++) {
        double bx[6];
        if (!sh[i].stroke) continue;
        ib_extent(&sh[i], bx, 0, 0);
        if (bx[0] < b[0] || bx[2] > b[2] || bx[1] < b[1] || bx[3] > b[3]) continue;
        (*nl)++;
        int np = ib_points(&sh[i], pts, 8192);
        for (int j = 0; j < np && k < max; j++, k++) {
            double step = j ? hypot(pts[2 * j] - pts[2 * j - 2], pts[2 * j + 1] - pts[2 * j - 1]) : 0;
            if (step < 3) *len += step; /* not across a move to another piece */
            xy[2 * k] = pts[2 * j], xy[2 * k + 1] = pts[2 * j + 1];
        }
    }
    b1u_svg_shapes_free(sh, ns);
    b1u_svg_free(s);
    return k;
}

/* the y extents of the stroked lines of an SVG text wholly in the box b (x0, y0, x1, y1), the
 * first max of them in lo and hi; returns how many lines there are */
static int ib_box_spans(const char *svg, size_t n, const double *b, double *lo, double *hi, int max) {
    char err[256];
    int ns = 0, k = 0;
    b1u_svg *s = b1u_svg_parse(svg, n, err, sizeof err);
    if (!s) return 0;
    b1u_svg_shape *sh = b1u_svg_shapes(s, &ns);
    for (int i = 0; i < ns; i++) {
        double bx[6];
        if (!sh[i].stroke) continue;
        ib_extent(&sh[i], bx, 0, 0);
        if (bx[0] < b[0] || bx[2] > b[2] || bx[1] < b[1] || bx[3] > b[3]) continue;
        if (k < max) lo[k] = bx[1], hi[k] = bx[3];
        k++;
    }
    b1u_svg_shapes_free(sh, ns);
    b1u_svg_free(s);
    return k;
}

/* the left eye's stroked lines in an SVG text (the lines wholly in its box) */
static int ib_eye_lines(const char *svg, size_t n, double *xy, int max, double *len) {
    static const double box[4] = {120, 115, 190, 170};
    int nl = 0;
    return ib_box_lines(svg, n, box, xy, max, len, &nl);
}

/* a fold (a collar's or a sleeve's): a line that runs out along a gentle curve, turns round and
 * runs back 4 below it, moved dy down; its points into xy, how many returned. The first 65 run
 * out to the middle of the turn */
static int ib_fold_pts(double *xy, double dy) {
    int n = 0;
    for (int i = 0; i <= 60; i++) xy[2 * n] = 240 + i, xy[2 * n + 1] = 200 + dy + 6 * sin(M_PI * i / 60), n++;
    for (int i = 1; i < 8; i++) {
        double a = -M_PI / 2 + M_PI * i / 8;
        xy[2 * n] = 300 + 2 * cos(a), xy[2 * n + 1] = 202 + dy + 2 * sin(a), n++;
    }
    for (int i = 0; i <= 60; i++) xy[2 * n] = 300 - i, xy[2 * n + 1] = 204 + dy + 6 * sin(M_PI * (60 - i) / 60), n++;
    return n;
}

/* a drawing (the top of a head, hair, eyes, a neck, a collar), dx to the right, on a 400 by 300
 * page, stroked with ink */
static void ib_head_at(char *o, size_t cap, size_t *L, const char *ink, double dx) {
    double xy[2 * 64];
    *L += (size_t)snprintf(o + *L, cap - *L, "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"400\" height=\"300\" viewBox=\"0 0 400 300\">\n"
                                             "<rect width=\"400\" height=\"300\" fill=\"#ffffff\"/>\n");
    for (int i = 0; i <= 48; i++) xy[2 * i] = 200 + dx + 80 * cos(M_PI + M_PI * i / 48), xy[2 * i + 1] = 150 + 80 * sin(M_PI + M_PI * i / 48);
    ib_poly(o, cap, L, xy, 49, 0, ink);
    for (int k = 0; k < 3; k++) {
        for (int i = 0; i <= 12; i++) xy[2 * i] = 150 + 50 * k + 2.5 * i + dx, xy[2 * i + 1] = 85 + 40 * i / 12.0 - 25 * sin(M_PI * i / 12);
        ib_poly(o, cap, L, xy, 13, 0, ink);
    }
    static const double parts[] = {160, 140, 185, 138, 215, 138, 240, 140, 182, 228, 178, 295, 218, 228, 222, 295,
                                   120, 250, 160, 262, 178, 262, 222, 262, 240, 262, 280, 250};
    static const int at[] = {0, 2, 4, 6, 8, 11, 14}; /* eyes, neck, collar: where each line's points start */
    for (int l = 0; l < 6; l++) {
        for (int i = at[l]; i < at[l + 1]; i++) xy[2 * (i - at[l])] = parts[2 * i] + dx, xy[2 * (i - at[l]) + 1] = parts[2 * i + 1];
        ib_poly(o, cap, L, xy, at[l + 1] - at[l], 0, ink);
    }
}

/* a drawing that holds still (ib_head_at, where it is) */
static void ib_still_head(char *o, size_t cap, size_t *L, const char *ink) { ib_head_at(o, cap, L, ink, 0); }

/* a drawing that holds still (ib_still_head) with a fold below it: drawn as one line in the first
 * key, and in the second as two, broken in its turn (as a tracer may break it), and moved dy
 * down */
static char *ib_fold_key(int second, double dy) {
    size_t cap = 64000, L = 0;
    char *o = malloc(cap);
    double xy[2 * 160];
    const char *ink = "fill=\"none\" stroke=\"#202020\" stroke-width=\"2\"";
    ib_still_head(o, cap, &L, ink);
    int n = ib_fold_pts(xy, second ? dy : 0);
    if (second) ib_poly(o, cap, &L, xy, 65, 0, ink), ib_poly(o, cap, &L, xy + 2 * 65, n - 65, 0, ink);
    else ib_poly(o, cap, &L, xy, n, 0, ink);
    snprintf(o + L, cap - L, "</svg>\n");
    return o;
}

/* a mouth: a lip 40 long at y 170 + dy and its corner, 20 long, down from the lip's end in the
 * first key and up from it in the second; its 3 points into xy */
static void ib_mouth_pts(double *xy, int second, double dy) {
    double y = 170 + dy;
    xy[0] = 180, xy[1] = y, xy[2] = 220, xy[3] = y, xy[4] = 220, xy[5] = y + (second ? -20 : 20);
}

/* a drawing that holds still (ib_still_head) with a mouth below it (ib_mouth_pts), 14 lower in
 * the second key, its corner turned up */
static char *ib_mouth_key(int second) {
    size_t cap = 64000, L = 0;
    char *o = malloc(cap);
    double xy[6];
    const char *ink = "fill=\"none\" stroke=\"#202020\" stroke-width=\"2\"";
    ib_still_head(o, cap, &L, ink);
    ib_mouth_pts(xy, second, second ? 14 : 0);
    ib_poly(o, cap, &L, xy, 3, 0, ink);
    snprintf(o + L, cap - L, "</svg>\n");
    return o;
}

/* a ring of radius 12 about (200 + dx, 175): whole (49 points, the last on the first), or open on
 * its right, 120 degrees of it gone (41 points); its points into xy, how many returned */
static int ib_ring_pts(double *xy, int open, double dx) {
    int n = 0;
    for (int i = 0; i <= (open ? 40 : 48); i++) {
        double a = open ? M_PI / 3 + (4 * M_PI / 3) * i / 40 : 2 * M_PI * i / 48;
        xy[2 * n] = 200 + dx + 12 * cos(a), xy[2 * n + 1] = 175 + 12 * sin(a), n++;
    }
    return n;
}

/* a drawing that holds still (ib_still_head) with a ring below it (ib_ring_pts): closed in the
 * first key, open and 10 to the right in the second */
static char *ib_ring_key(int second) {
    size_t cap = 64000, L = 0;
    char *o = malloc(cap);
    double xy[2 * 49];
    const char *ink = "fill=\"none\" stroke=\"#202020\" stroke-width=\"2\"";
    ib_still_head(o, cap, &L, ink);
    int n = ib_ring_pts(xy, second, second ? 10 : 0);
    ib_poly(o, cap, &L, xy, second ? n : n - 1, !second, ink);
    snprintf(o + L, cap - L, "</svg>\n");
    return o;
}

/* a drawing that holds still (ib_still_head) with a line 36.5 long at y 180 below it, from x 150;
 * the second key draws it in three pieces: its first 4, a bar 1.5 long 2 below it 13 further on
 * with a leg 11 long down to the left from the bar's left end (a Γ), and its last 4 */
static char *ib_gamma_key(int second) {
    size_t cap = 64000, L = 0;
    char *o = malloc(cap);
    const char *ink = "fill=\"none\" stroke=\"#202020\" stroke-width=\"2\"";
    ib_still_head(o, cap, &L, ink);
    double a = 57 * M_PI / 180;
    double line[] = {150, 180, 186.5, 180}, x[] = {150, 180, 154, 180}, z[] = {182.5, 180, 186.5, 180},
           g[] = {168.5, 182, 167, 182, 167 - 11 * cos(a), 182 + 11 * sin(a)};
    if (!second) ib_poly(o, cap, &L, line, 2, 0, ink);
    else ib_poly(o, cap, &L, x, 2, 0, ink), ib_poly(o, cap, &L, g, 3, 0, ink), ib_poly(o, cap, &L, z, 2, 0, ink);
    snprintf(o + L, cap - L, "</svg>\n");
    return o;
}

/* a drawing that holds still (ib_still_head) with a line on its right, 90 long: one stroke in the
 * first key; in the second, 5 to the right, two strokes joined end to end half way down (a tracer
 * breaks lines where it will), the lower one bent 4 to the left. The line's x at sample i of 19
 * (5 apart down from y 140) in a key: ib_joint_x */
static double ib_joint_x(int second, int i) {
    double x = 300 + 2 * sin(M_PI * i / 18);
    return second ? x + 5 - (i > 9 ? 4 * sin(M_PI * (i - 9) / 9) : 0) : x;
}

static char *ib_joint_key(int second) {
    size_t cap = 64000, L = 0;
    char *o = malloc(cap);
    double xy[2 * 19];
    const char *ink = "fill=\"none\" stroke=\"#202020\" stroke-width=\"2\"";
    ib_still_head(o, cap, &L, ink);
    for (int i = 0; i < 19; i++) xy[2 * i] = ib_joint_x(second, i), xy[2 * i + 1] = 140 + 5 * i;
    if (second) ib_poly(o, cap, &L, xy, 10, 0, ink), ib_poly(o, cap, &L, xy + 2 * 9, 10, 0, ink);
    else ib_poly(o, cap, &L, xy, 19, 0, ink);
    snprintf(o + L, cap - L, "</svg>\n");
    return o;
}

/* a drawing (ib_head_at) with a line on its right that turns down at a corner (as the line under
 * a jaw turns down the side of the neck), and a line 3 to the left of the neck (a collar's edge).
 * The first key draws the line as one stroke (a Γ: from x 380 at y 150 to the corner at x 332,
 * then down to y 185); the second moves the drawing, the line's free end and the collar's edge
 * `move` along x, and the neck and the corner `nmove`, and draws the line as two strokes meeting
 * at the corner (as a tracer breaks lines at corners) */
static char *ib_neck_key(int second, double move, double nmove) {
    size_t cap = 64000, L = 0;
    char *o = malloc(cap);
    const char *ink = "fill=\"none\" stroke=\"#202020\" stroke-width=\"2\"";
    double dx = second ? move : 0, nx = 332 + (second ? nmove : 0);
    ib_head_at(o, cap, &L, ink, dx);
    double gam[] = {380, 150, 332, 150, 332, 185}, edge[] = {380 + dx, 150, nx, 150}, neck[] = {nx, 150, nx, 185},
           col[] = {329 + dx, 152, 329 + dx, 210};
    if (!second) ib_poly(o, cap, &L, gam, 3, 0, ink);
    else ib_poly(o, cap, &L, edge, 2, 0, ink), ib_poly(o, cap, &L, neck, 2, 0, ink);
    ib_poly(o, cap, &L, col, 2, 0, ink);
    snprintf(o + L, cap - L, "</svg>\n");
    return o;
}

/* a drawing that holds still (ib_still_head) with two lines on its right: one at x 300 - gap from
 * y 130 to 200 that holds still too, and beside it one at x 300 from y 140 to 180, which the
 * second key draws dx to the right and `extra` longer at its lower end (a lock or a fold drawn
 * longer in one key) */
static char *ib_long_key(int second, double gap, double dx, double extra) {
    size_t cap = 64000, L = 0;
    char *o = malloc(cap);
    const char *ink = "fill=\"none\" stroke=\"#202020\" stroke-width=\"2\"";
    ib_still_head(o, cap, &L, ink);
    double still[] = {300 - gap, 130, 300 - gap, 200}, line[] = {300, 140, 300, 180};
    if (second) line[0] += dx, line[2] += dx, line[3] += extra;
    ib_poly(o, cap, &L, still, 2, 0, ink), ib_poly(o, cap, &L, line, 2, 0, ink);
    snprintf(o + L, cap - L, "</svg>\n");
    return o;
}

/* a drawing that holds still (ib_still_head) with a line at x 300 from y 130 to 200 on its right:
 * the first key draws it as two dashes with a gap `gap` long round y 165 between them (a pencil
 * line the tracer broke, a contour drawn in strokes), the second whole, dx to the right */
static char *ib_dash_key(int second, double gap, double dx) {
    size_t cap = 64000, L = 0;
    char *o = malloc(cap);
    const char *ink = "fill=\"none\" stroke=\"#202020\" stroke-width=\"2\"";
    ib_still_head(o, cap, &L, ink);
    double whole[] = {300 + dx, 130, 300 + dx, 200}, up[] = {300, 130, 300, 165 - gap / 2}, down[] = {300, 165 + gap / 2, 300, 200};
    if (second) ib_poly(o, cap, &L, whole, 2, 0, ink);
    else ib_poly(o, cap, &L, up, 2, 0, ink), ib_poly(o, cap, &L, down, 2, 0, ink);
    snprintf(o + L, cap - L, "</svg>\n");
    return o;
}

/* a drawing that holds still (ib_still_head) with an iris on its right: a ring of radius 3.5 about
 * (310, 200) drawn as four short strokes with gaps of 10 degrees between them (a tracer breaks fine
 * detail into pieces). The second key moves it dx to the right and breaks it half a stroke round
 * from where the first does */
static char *ib_iris_key(int second, double dx) {
    size_t cap = 64000, L = 0;
    char *o = malloc(cap);
    double xy[2 * 11];
    const char *ink = "fill=\"none\" stroke=\"#202020\" stroke-width=\"2\"";
    ib_still_head(o, cap, &L, ink);
    double gap = 10 * M_PI / 180, cx = 310 + (second ? dx : 0), turn = second ? 0.5 : 0;
    for (int g = 0; g < 4; g++) {
        double a0 = M_PI / 2 * (g + turn) + gap / 2, a1 = M_PI / 2 * (g + 1 + turn) - gap / 2;
        for (int i = 0; i <= 10; i++) xy[2 * i] = cx + 3.5 * cos(a0 + (a1 - a0) * i / 10), xy[2 * i + 1] = 200 + 3.5 * sin(a0 + (a1 - a0) * i / 10);
        ib_poly(o, cap, &L, xy, 11, 0, ink);
    }
    snprintf(o + L, cap - L, "</svg>\n");
    return o;
}

/* a contour drawn twice: a frame, a line at y 150 from x 100 to 300 that holds still, and below
 * its right half a line from x 200 to 300 that comes up from y 190 to 8 below it (a lock of hair
 * that swings in under the line of a head). The second key draws the still line again, half a
 * unit below it, from x 70 to 330, past both its ends (the stroke an animator draws twice over a
 * line, or the tracer finds twice) */
static char *ib_double_key(int second) {
    size_t cap = 64000, L = 0;
    char *o = malloc(cap);
    double xy[2 * 64];
    const char *ink = "fill=\"none\" stroke=\"#303030\" stroke-width=\"2\"";
    L += (size_t)snprintf(o + L, cap - L, "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"400\" height=\"300\" viewBox=\"0 0 400 300\">\n"
                                          "<rect width=\"400\" height=\"300\" fill=\"#ffffff\"/>\n");
    static const double frame[] = {40, 40, 360, 40, 360, 260, 40, 260, 40, 40};
    ib_poly(o, cap, &L, frame, 5, 0, ink);
    for (int i = 0; i <= 20; i++) xy[2 * i] = 100 + 10 * i, xy[2 * i + 1] = 150;
    ib_poly(o, cap, &L, xy, 21, 0, ink);
    for (int i = 0; i <= 10; i++) xy[2 * i] = 200 + 10 * i, xy[2 * i + 1] = second ? 158 : 190;
    ib_poly(o, cap, &L, xy, 11, 0, ink);
    if (second) {
        for (int i = 0; i <= 52; i++) xy[2 * i] = 70 + 5 * i, xy[2 * i + 1] = 150.5;
        ib_poly(o, cap, &L, xy, 53, 0, "fill=\"none\" stroke=\"#404040\" stroke-width=\"1.5\"");
    }
    snprintf(o + L, cap - L, "</svg>\n");
    return o;
}

/* a teardrop loop (pointed at the top, 12 wide and 22 tall) among four still lines, at (200, 130)
 * in the first key and 16 lower in the second, which also draws a short stroke above and right
 * of where the loop was */
static char *ib_nose_key(int second) {
    static const double lp[2 * 48] = {
        200.00, 119.00, 200.42, 119.09, 200.85, 119.37, 201.29, 119.84, 201.76, 120.47, 202.25, 121.27, 202.76, 122.22, 203.28, 123.30,
        203.81, 124.50, 204.33, 125.79, 204.81, 127.15, 205.24, 128.56, 205.60, 130.00, 205.86, 131.44, 206.01, 132.85, 206.02, 134.21,
        205.89, 135.50, 205.60, 136.70, 205.16, 137.78, 204.57, 138.73, 203.84, 139.53, 202.99, 140.16, 202.05, 140.63, 201.04, 140.91,
        200.00, 141.00, 198.96, 140.91, 197.95, 140.63, 197.01, 140.16, 196.16, 139.53, 195.43, 138.73, 194.84, 137.78, 194.40, 136.70,
        194.11, 135.50, 193.98, 134.21, 193.99, 132.85, 194.14, 131.44, 194.40, 130.00, 194.76, 128.56, 195.19, 127.15, 195.67, 125.79,
        196.19, 124.50, 196.72, 123.30, 197.24, 122.22, 197.75, 121.27, 198.24, 120.47, 198.71, 119.84, 199.15, 119.37, 199.58, 119.09};
    size_t cap = 16000, L = 0;
    char *o = malloc(cap);
    const char *ink = "fill=\"none\" stroke=\"#202020\" stroke-width=\"2\"";
    L += (size_t)snprintf(o + L, cap - L, "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"400\" height=\"300\" viewBox=\"0 0 400 300\">\n"
                                          "<rect width=\"400\" height=\"300\" fill=\"#ffffff\"/>\n");
    static const int ly[4] = {40, 80, 220, 260};
    for (int k = 0; k < 4; k++)
        L += (size_t)snprintf(o + L, cap - L, "<path d=\"M40 %d C140 %d 260 %d 360 %d\" %s/>\n", ly[k], ly[k] - 6, ly[k] + 6, ly[k], ink);
    L += (size_t)snprintf(o + L, cap - L, "<path d=\"");
    for (int i = 0; i < 48; i++) L += (size_t)snprintf(o + L, cap - L, "%s%.2f %.2f", i ? " L" : "M", lp[2 * i], lp[2 * i + 1] + (second ? 16 : 0));
    L += (size_t)snprintf(o + L, cap - L, " Z\" %s/>\n", ink);
    if (second) L += (size_t)snprintf(o + L, cap - L, "<path d=\"M217.57 111.78 Q208.23 112.22 209.21 121.53\" %s/>\n", ink);
    snprintf(o + L, cap - L, "</svg>\n");
    return o;
}

/* the first stroked line of an SVG text that comes within r of (x, y): its sampled curve into xy
 * (at most max points), how many points returned (0: no such line) */
static int ib_line_near(const char *svg, size_t n, double x, double y, double r, double *xy, int max) {
    char err[256];
    int ns = 0, k = 0;
    b1u_svg *s = b1u_svg_parse(svg, n, err, sizeof err);
    if (!s) return 0;
    b1u_svg_shape *sh = b1u_svg_shapes(s, &ns);
    for (int i = 0; i < ns && !k; i++) {
        if (!sh[i].stroke) continue;
        int np = ib_points(&sh[i], xy, max);
        for (int j = 0; j < np && !k; j++)
            if (hypot(xy[2 * j] - x, xy[2 * j + 1] - y) < r) k = np;
    }
    b1u_svg_shapes_free(sh, ns);
    b1u_svg_free(s);
    return k;
}

/* the stroked lines of an SVG text that run from x <= xa to x >= xb within y 165 to 200: how many;
 * the first one's length and how far it goes back along x at worst (followed from its left end) */
static int ib_long_line(const char *svg, size_t n, double xa, double xb, double *len, double *back) {
    static double pts[2 * 8192];
    char err[256];
    int ns = 0, nl = 0;
    *len = 0, *back = 0;
    b1u_svg *s = b1u_svg_parse(svg, n, err, sizeof err);
    if (!s) return 0;
    b1u_svg_shape *sh = b1u_svg_shapes(s, &ns);
    for (int i = 0; i < ns; i++) {
        double bx[6];
        if (!sh[i].stroke) continue;
        ib_extent(&sh[i], bx, 0, 0);
        if (bx[0] > xa || bx[2] < xb || bx[1] < 165 || bx[3] > 200) continue;
        if (nl++) continue;
        int np = ib_points(&sh[i], pts, 8192), rev = np > 1 && pts[0] > pts[2 * np - 2];
        double mx = -1e300;
        for (int j = 0; j < np; j++) {
            int q = rev ? np - 1 - j : j;
            if (j) *len += hypot(pts[2 * q] - pts[2 * (rev ? q + 1 : q - 1)], pts[2 * q + 1] - pts[2 * (rev ? q + 1 : q - 1) + 1]);
            mx = fmax(mx, pts[2 * q]);
            *back = fmax(*back, mx - pts[2 * q]);
        }
    }
    b1u_svg_shapes_free(sh, ns);
    b1u_svg_free(s);
    return nl;
}

/* the cubics of an SVG text that go back along their chord: a hook where the line doubles back,
 * or a loop (the way along the chord, a quadratic in Bernstein form a1, chord - a1 - a2, a2,
 * goes below zero); -1 if it does not parse */
static int ib_hooks(const char *svg, size_t n) {
    char err[256];
    int ns = 0, hooks = 0;
    b1u_svg *s = b1u_svg_parse(svg, n, err, sizeof err);
    if (!s) return -1;
    b1u_svg_shape *sh = b1u_svg_shapes(s, &ns);
    for (int i = 0; i < ns; i++) {
        double px = 0, py = 0, fx = 0, fy = 0;
        for (int c = 0; c < sh[i].ncmd; c++) {
            const b1u_path_cmd *k = &sh[i].cmd[c];
            if (k->op == B1U_PATH_CUBIC) {
                double cx = k->p[4] - px, cy = k->p[5] - py, seg = hypot(cx, cy);
                if (seg > 1e-9) {
                    double a1 = ((k->p[0] - px) * cx + (k->p[1] - py) * cy) / seg, a2 = ((k->p[4] - k->p[2]) * cx + (k->p[5] - k->p[3]) * cy) / seg;
                    double m = a1 + a2 - seg;
                    hooks += a1 > 0 && a2 > 0 && m > 0 && m * m > a1 * a2;
                }
                px = k->p[4], py = k->p[5];
            } else if (k->op == B1U_PATH_MOVE) px = fx = k->p[0], py = fy = k->p[1];
            else if (k->op == B1U_PATH_LINE) px = k->p[0], py = k->p[1];
            else px = fx, py = fy;
        }
    }
    b1u_svg_shapes_free(sh, ns);
    b1u_svg_free(s);
    return hooks;
}

static char *ib_read(const char *path, size_t *n) {
    uint8_t *t = b1u_read_file(path, n);
    return (char *)t;
}

/* a circle as four cubics, started at its right */
static void ib_circle(char *o, size_t cap, double cx, double cy, double r, const char *paint) {
    double k = 0.5522847498 * r;
    size_t L = strlen(o);
    snprintf(o + L, cap - L,
             "<path d=\"M%.3f %.3f C%.3f %.3f %.3f %.3f %.3f %.3f C%.3f %.3f %.3f %.3f %.3f %.3f C%.3f %.3f %.3f %.3f %.3f %.3f "
             "C%.3f %.3f %.3f %.3f %.3f %.3fZ\" %s/>\n",
             cx + r, cy, cx + r, cy + k, cx + k, cy + r, cx, cy + r, cx - k, cy + r, cx - r, cy + k, cx - r, cy, cx - r, cy - k, cx - k, cy - r,
             cx, cy - r, cx + k, cy - r, cx + r, cy - k, cx + r, cy, paint);
}

/* the distance from (x, y) to the polyline xy (n points) */
static double ib_to_poly(double x, double y, const double *xy, int n) {
    double best = 1e300;
    for (int i = 0; i + 1 < n; i++) {
        double ax = xy[2 * i], ay = xy[2 * i + 1], dx = xy[2 * i + 2] - ax, dy = xy[2 * i + 3] - ay, l2 = dx * dx + dy * dy;
        double t = l2 > 0 ? ((x - ax) * dx + (y - ay) * dy) / l2 : 0;
        t = t < 0 ? 0 : t > 1 ? 1 : t;
        best = fmin(best, hypot(x - ax - t * dx, y - ay - t * dy));
    }
    return best;
}

/* a pendulum key: a ceiling bar, a rod from the pivot (200, 60), a ring bob 200 below at `deg` */
static char *ib_pendulum(double deg) {
    char *o = calloc(1, 4096);
    double a = deg * M_PI / 180, s = sin(a), c = cos(a), bx = 200 + 200 * s, by = 60 + 200 * c;
    snprintf(o, 4096,
             "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"480\" height=\"360\" viewBox=\"0 0 480 360\">\n"
             "<rect width=\"480\" height=\"360\" fill=\"#ffffff\"/>\n"
             "<path d=\"M150 60 L250 60\" fill=\"none\" stroke=\"#000\" stroke-width=\"3\"/>\n"
             "<path d=\"M200 60 L%.3f %.3f\" fill=\"none\" stroke=\"#000\" stroke-width=\"3\"/>\n",
             bx - 20 * s, by - 20 * c);
    ib_circle(o, 4096, bx, by, 20, "fill=\"none\" stroke=\"#000\" stroke-width=\"3\"");
    strcat(o, "</svg>\n");
    return o;
}

/* a ball (a filled, outlined circle) at x, y */
static char *ib_ball(double x, double y) {
    char *o = calloc(1, 4096);
    snprintf(o, 4096, "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"480\" height=\"360\" viewBox=\"0 0 480 360\">\n"
                      "<rect width=\"480\" height=\"360\" fill=\"#ffffff\"/>\n");
    ib_circle(o, 4096, x, y, 18, "fill=\"#e04030\" stroke=\"#000\" stroke-width=\"2\"");
    strcat(o, "</svg>\n");
    return o;
}

static double ib_dist(const ib_meas *m) { return hypot(m->cx - 200, m->cy - 60); }
static double ib_angle(const ib_meas *m) { return atan2(m->cx - 200, m->cy - 60) * 180 / M_PI; }

/* a pencil key as the tracer draws one: paper, tones (fills with no line), then the lines (blue,
 * so they are told from the tone). Two heads move 20 to the right. The first key has a patch of
 * tone low in the big head, a patch high on its left and a thin strip in the small head; the
 * second has the low patch cut in two (its right half a shade lighter) and a little taller, and a
 * patch high on the right. */
static char *ib_tone_key(int b) {
    char *o = calloc(1, 8192);
    snprintf(o, 8192, "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"320\" height=\"200\" viewBox=\"0 0 320 200\">\n"
                      "<rect width=\"100%%\" height=\"100%%\" fill=\"#fdfdfe\"/>\n");
    if (!b)
        strcat(o, "<path fill=\"#b4b4be\" d=\"M70 110H130V150H70Z\"/>\n<path fill=\"#b4b4be\" d=\"M60 60H80V80H60Z\"/>\n"
                  "<path fill=\"#b4b4be\" d=\"M240 40H246V90H240Z\"/>\n");
    else
        strcat(o, "<path fill=\"#b4b4be\" d=\"M90 110H120V152H90Z\"/>\n<path fill=\"#b8b8c2\" d=\"M120 110H150V152H120Z\"/>\n"
                  "<path fill=\"#b4b4be\" d=\"M150 60H170V80H150Z\"/>\n");
    ib_circle(o, 8192, 100 + (b ? 20 : 0), 100, 70, "fill=\"none\" stroke=\"#0000ff\" stroke-width=\"2\"");
    ib_circle(o, 8192, 250 + (b ? 20 : 0), 70, 35, "fill=\"none\" stroke=\"#0000ff\" stroke-width=\"2\"");
    strcat(o, "</svg>\n");
    return o;
}

/* a pencil key with a warm highlight: lavender shading in the big head, and over it a cream
 * highlight exactly as light as the first key's shading; in the second key the heads have moved 20
 * to the right and the shading is a level darker */
static char *ib_warm_key(int b) {
    char *o = calloc(1, 8192);
    snprintf(o, 8192,
             "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"320\" height=\"200\" viewBox=\"0 0 320 200\">\n"
             "<rect width=\"100%%\" height=\"100%%\" fill=\"#fdfdfe\"/>\n"
             "<path fill=\"%s\" d=\"M%d 65H%d V140H%d Z\"/>\n<path fill=\"#fbefd2\" d=\"M%d 75H%d V90H%d Z\"/>\n",
             b ? "#e2e0ea" : "#f0eef4", 55 + 20 * b, 145 + 20 * b, 55 + 20 * b, 75 + 20 * b, 105 + 20 * b, 75 + 20 * b);
    ib_circle(o, 8192, 100 + (b ? 20 : 0), 100, 70, "fill=\"none\" stroke=\"#0000ff\" stroke-width=\"2\"");
    ib_circle(o, 8192, 250 + (b ? 20 : 0), 70, 35, "fill=\"none\" stroke=\"#0000ff\" stroke-width=\"2\"");
    strcat(o, "</svg>\n");
    return o;
}

/* the tone of a drawing of those keys at u: how much of each place it covers (in pixels, a pixel
 * of #b4b4be on the paper counting one), where the low patch's centre is, its colour where it
 * covers whole pixels, and which pixels are more than half covered */
typedef struct {
    double all, low, left, right, strip, low_cx, low_rgb[3];
    uint8_t *mask;
} ib_tone;

static int ib_tone_measure(const char *svg, double u, ib_tone *t) {
    memset(t, 0, sizeof *t);
    uint8_t *px = svg ? svg_draw(svg, 320, 200) : NULL;
    if (!px) return -1;
    t->mask = calloc(320 * 200, 1);
    double sx = 0, nf = 0;
    for (int y = 0; y < 200; y++)
        for (int x = 0; x < 320; x++) {
            const uint8_t *p = px + 3 * (y * 320 + x);
            if (p[2] - p[0] > 20) continue; /* a line */
            double c = (253.0 - p[0]) / 73.0;
            c = c < 0 ? 0 : c > 1 ? 1 : c;
            t->all += c;
            t->mask[y * 320 + x] = c > 0.5;
            if (y >= 100 && x < 200) {
                t->low += c, sx += c * x;
                if (c > 0.97)
                    for (int k = 0; k < 3; k++) t->low_rgb[k] += p[k];
                nf += c > 0.97;
            } else if (x >= 200) t->strip += c;
            else if (x < 120 + 20 * u) t->left += c;
            else t->right += c;
        }
    t->low_cx = t->low > 0 ? sx / t->low : 0;
    for (int k = 0; k < 3; k++) t->low_rgb[k] /= nf > 0 ? nf : 1;
    free(px);
    return 0;
}

static double ib_tone_iou(const ib_tone *a, const ib_tone *b) {
    int in = 0, un = 0;
    for (int i = 0; i < 320 * 200; i++) in += a->mask[i] && b->mask[i], un += a->mask[i] || b->mask[i];
    return un ? (double)in / un : 1;
}

/* the stroked lines of an SVG text as segments, x0 y0 x1 y1 each, at most max of them; returns how many */
static int ib_segs(const char *svg, size_t n, double *sg, int max) {
    char err[256];
    int ns = 0, k = 0;
    b1u_svg *s = b1u_svg_parse(svg, n, err, sizeof err);
    if (!s) return 0;
    b1u_svg_shape *sh = b1u_svg_shapes(s, &ns);
    for (int i = 0; i < ns; i++) {
        double px = 0, py = 0, fx = 0, fy = 0;
        for (int c = 0; sh[i].stroke && c < sh[i].ncmd; c++) {
            const b1u_path_cmd *q = &sh[i].cmd[c];
            double ox = px, oy = py;
            if (q->op == B1U_PATH_MOVE) {
                px = fx = q->p[0], py = fy = q->p[1];
                continue;
            }
            int m = q->op == B1U_PATH_CUBIC ? 16 : 1;
            for (int z = 1; z <= m && k < max; z++, k++) {
                double t = (double)z / m, x = q->op == B1U_PATH_LINE ? q->p[0] : fx, y = q->op == B1U_PATH_LINE ? q->p[1] : fy;
                if (q->op == B1U_PATH_CUBIC) {
                    double a = (1 - t) * (1 - t) * (1 - t), b = 3 * t * (1 - t) * (1 - t), d = 3 * t * t * (1 - t), e = t * t * t;
                    x = a * ox + b * q->p[0] + d * q->p[2] + e * q->p[4], y = a * oy + b * q->p[1] + d * q->p[3] + e * q->p[5];
                }
                sg[4 * k] = px, sg[4 * k + 1] = py, sg[4 * k + 2] = px = x, sg[4 * k + 3] = py = y;
            }
        }
    }
    b1u_svg_shapes_free(sh, ns);
    b1u_svg_free(s);
    return k;
}

/* how far the stroked lines of the SVG text a, where they are in the box b (x0, y0, x1, y1), lie from
 * those of c at most (0: a has none there); where that is goes to at, when it is given */
static double ib_stray(const char *a, const char *c, const double *b, double *at) {
    static double sa[4 * 16384], sc[4 * 16384];
    int na = a ? ib_segs(a, strlen(a), sa, 16384) : 0, nc = c ? ib_segs(c, strlen(c), sc, 16384) : 0;
    double worst = 0;
    for (int i = 0; i < na; i++) {
        double lx = sa[4 * i + 2] - sa[4 * i], ly = sa[4 * i + 3] - sa[4 * i + 1];
        int m = (int)ceil(hypot(lx, ly) / 0.5) + 1;
        for (int z = 0; z <= m; z++) {
            double x = sa[4 * i] + lx * z / m, y = sa[4 * i + 1] + ly * z / m, best = 1e18;
            if (x < b[0] || y < b[1] || x > b[2] || y > b[3]) continue;
            for (int j = 0; j < nc; j++) {
                double ax = sc[4 * j], ay = sc[4 * j + 1], dx = sc[4 * j + 2] - ax, dy = sc[4 * j + 3] - ay, l2 = dx * dx + dy * dy;
                double t = l2 > 0 ? ((x - ax) * dx + (y - ay) * dy) / l2 : 0;
                t = t < 0 ? 0 : t > 1 ? 1 : t;
                double ex = x - ax - t * dx, ey = y - ay - t * dy, d = ex * ex + ey * ey;
                best = d < best ? d : best;
            }
            if (best > worst) {
                worst = best;
                if (at) at[0] = x, at[1] = y;
            }
        }
    }
    return sqrt(worst);
}

/* points along an arc of a circle, or of an ellipse (rx, ry) about (cx, cy), from a0 to a1 degrees, n + 1 of them */
static void ib_arc(double *xy, double cx, double cy, double rx, double ry, double a0, double a1, int n) {
    for (int i = 0; i <= n; i++) {
        double a = (a0 + (a1 - a0) * i / n) * M_PI / 180;
        xy[2 * i] = cx + rx * cos(a), xy[2 * i + 1] = cy + ry * sin(a);
    }
}

/* an empty page, 400 by 300 */
static void ib_page(char *o, size_t cap, size_t *L) {
    *L += (size_t)snprintf(o + *L, cap - *L, "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"400\" height=\"300\" viewBox=\"0 0 400 300\">\n"
                                             "<rect width=\"400\" height=\"300\" fill=\"#ffffff\"/>\n");
}

/* a head that nods: its outline, its hair, its ears and its neck hold still, and the face (brows,
 * eyes, nose, mouth) is dy down from where the first key has it. 14 down, the brows are where the
 * first key draws the upper lines of the eyes */
static char *ib_nod_key(double dy) {
    size_t cap = 64000, L = 0;
    char *o = malloc(cap);
    double xy[2 * 64];
    const char *ink = "fill=\"none\" stroke=\"#404040\" stroke-width=\"1.5\"";
    ib_page(o, cap, &L);
    ib_arc(xy, 200, 130, 90, 125, -15, 195, 60), ib_poly(o, cap, &L, xy, 61, 0, ink); /* cheeks and chin */
    ib_arc(xy, 200, 110, 105, 90, 180, 360, 60), ib_poly(o, cap, &L, xy, 61, 0, ink); /* hair */
    for (int k = 0; k < 11; k++) { /* the fringe: its teeth reach down to the brows */
        double x = 118 + 15 * k, tip = 112 + 6 * (k % 3), tooth[10] = {x, 58, x + 4, 88, x + 9, tip, x + 12, 90, x + 14, 66};
        ib_poly(o, cap, &L, tooth, 5, 0, ink);
    }
    for (int e = -1; e <= 1; e += 2) {
        double neck[4] = {200 + 28 * e, 252, 200 + 31 * e, 298}, c = 200 + 38 * e;
        ib_poly(o, cap, &L, neck, 2, 0, ink);
        ib_arc(xy, 200 + 96 * e, 150, 8, 18, e > 0 ? -90 : 90, e > 0 ? 90 : 270, 24), ib_poly(o, cap, &L, xy, 25, 0, ink); /* ear */
        ib_arc(xy, c, 126 + dy, 22, 8, 200, 340, 24), ib_poly(o, cap, &L, xy, 25, 0, ink);  /* brow */
        ib_arc(xy, c, 142 + dy, 20, 10, 190, 350, 24), ib_poly(o, cap, &L, xy, 25, 0, ink); /* the eye's upper line */
        ib_arc(xy, c, 146 + dy, 15, 5, 25, 155, 24), ib_poly(o, cap, &L, xy, 25, 0, ink);   /* its lower line */
        ib_arc(xy, c, 142 + dy, 6, 7, 0, 360, 36), ib_poly(o, cap, &L, xy, 36, 1, ink);     /* its iris */
    }
    double nose[6] = {199, 158 + dy, 194, 178 + dy, 202, 181 + dy};
    ib_poly(o, cap, &L, nose, 3, 0, ink);
    ib_arc(xy, 200, 196 + dy, 22, 7, 20, 160, 24), ib_poly(o, cap, &L, xy, 25, 0, ink);
    snprintf(o + L, cap - L, "</svg>\n");
    return o;
}

/* a drawing that holds still (ib_still_head) with a row of n creases on its right, 40 long and 9
 * apart, each bent a little more than the last, dy down from where the first key has them */
static char *ib_crease_key(int n, double dy) {
    size_t cap = 64000, L = 0;
    char *o = malloc(cap);
    double xy[2 * 32];
    const char *ink = "fill=\"none\" stroke=\"#202020\" stroke-width=\"2\"";
    ib_still_head(o, cap, &L, ink);
    for (int k = 0; k < n; k++) {
        for (int i = 0; i <= 20; i++) xy[2 * i] = 310 + 2 * i, xy[2 * i + 1] = 150 + dy + 9 * k + 2 * sin(M_PI * i / 20);
        ib_poly(o, cap, &L, xy, 21, 0, ink);
    }
    snprintf(o + L, cap - L, "</svg>\n");
    return o;
}

/* a drawing that holds still (ib_still_head) with a line 140 long on its right, at y 180 from x 250:
 * one stroke in the first key; in the second two, the left one where the line was, to x 330, and the
 * right one, from x 300 on, dy lower */
static char *ib_part_key(int second, double dy) {
    size_t cap = 64000, L = 0;
    char *o = malloc(cap);
    const char *ink = "fill=\"none\" stroke=\"#202020\" stroke-width=\"2\"";
    double whole[4] = {250, 180, 390, 180}, left[4] = {250, 180, 330, 180}, right[4] = {300, 180 + dy, 390, 180 + dy};
    ib_still_head(o, cap, &L, ink);
    if (!second) ib_poly(o, cap, &L, whole, 2, 0, ink);
    else ib_poly(o, cap, &L, left, 2, 0, ink), ib_poly(o, cap, &L, right, 2, 0, ink);
    snprintf(o + L, cap - L, "</svg>\n");
    return o;
}

/* a drawing that holds still (ib_still_head) with a brow on its right, 60 long, from (300, 180): one
 * stroke of one weight in the first key; in the second, 6 lower, two that meet at its middle, the
 * left one heavy and dark, the right one light */
static char *ib_brow_key(int second) {
    size_t cap = 64000, L = 0;
    char *o = malloc(cap);
    double xy[2 * 31];
    const char *ink = "fill=\"none\" stroke=\"#505050\" stroke-width=\"2\"";
    ib_still_head(o, cap, &L, ink);
    for (int i = 0; i <= 30; i++) xy[2 * i] = 300 + 2 * i, xy[2 * i + 1] = 180 + (second ? 6 : 0) - 5 * sin(M_PI * i / 30);
    if (!second) ib_poly(o, cap, &L, xy, 31, 0, ink);
    else {
        ib_poly(o, cap, &L, xy, 16, 0, "fill=\"none\" stroke=\"#101010\" stroke-width=\"4\"");
        ib_poly(o, cap, &L, xy + 30, 16, 0, "fill=\"none\" stroke=\"#909090\" stroke-width=\"1.5\"");
    }
    snprintf(o + L, cap - L, "</svg>\n");
    return o;
}

/* the weight and the shade (0 to 255) of the stroke of an SVG text drawn nearest to (x, y), within r
 * of it; returns whether there is one */
static int ib_look_at(const char *svg, double x, double y, double r, double *wt, double *shade) {
    static double xy[2 * 8192];
    char err[256];
    int ns = 0;
    double best = r;
    b1u_svg *s = svg ? b1u_svg_parse(svg, strlen(svg), err, sizeof err) : NULL;
    if (!s) return 0;
    b1u_svg_shape *sh = b1u_svg_shapes(s, &ns);
    for (int i = 0; i < ns; i++) {
        int n = sh[i].stroke ? ib_points(&sh[i], xy, 8192) : 0;
        for (int k = 0; k < n; k++) {
            double d = hypot(xy[2 * k] - x, xy[2 * k + 1] - y);
            if (d < best) best = d, *wt = sh[i].stroke_width, *shade = 255 * sh[i].stroke_rgba[1];
        }
    }
    b1u_svg_shapes_free(sh, ns);
    b1u_svg_free(s);
    return best < r;
}

/* how many pixels of the drawing a (an SVG text of a 400 by 300 page) in the box b have none like
 * them within a pixel and a half in the drawing c; -1 where either is no drawing */
static int ib_unlike(const char *a, const char *c, const double *b) {
    uint8_t *pa = a ? svg_draw(a, 400, 300) : NULL, *pc = c ? svg_draw(c, 400, 300) : NULL;
    int n = pa && pc ? 0 : -1;
    for (int y = (int)b[1]; n >= 0 && y < (int)b[3]; y++)
        for (int x = (int)b[0]; x < (int)b[2]; x++) {
            int best = 255;
            for (int k = 0; k < 9; k++) {
                const uint8_t *p = pa + 3 * (400 * y + x), *q = pc + 3 * (400 * (y + k / 3 - 1) + x + k % 3 - 1);
                int d = abs(p[0] - q[0]), e = abs(p[1] - q[1]), f = abs(p[2] - q[2]);
                d = e > d ? e : d, d = f > d ? f : d;
                best = d < best ? d : best;
            }
            n += best > 64;
        }
    free(pa), free(pc);
    return n;
}

/* a move drawn out: the two keys (SVG texts) at frames 0 and n, paired by shape, and the n - 1
 * in-betweens evenly spaced, into f[1] to f[n - 1] (ib_move_free); returns whether all are there */
static int ib_move(const char *a, const char *b, int n, char **f, b1u_ib_stats *st, char *err, size_t errn) {
    char dir[] = "/tmp/b1umvXXXXXX", kp[2][64], p[80];
    int ok = mkdtemp(dir) != NULL;
    b1u_ib_opts o;
    b1u_ib_defaults(&o);
    o.by = B1U_IB_BY_LINES;
    o.match = B1U_IB_MATCH_SHAPE, o.ease = B1U_IB_EVEN, o.on = 1;
    for (int i = 0; i <= n; i++) f[i] = NULL;
    if (!ok) return 0;
    for (int i = 0; i < 2; i++) {
        snprintf(kp[i], sizeof kp[i], "%s/key%d.svg", dir, i + 1);
        b1u_write_file(kp[i], i ? b : a, strlen(i ? b : a));
    }
    b1u_ib_key keys[2] = {{kp[0], 0, 0}, {kp[1], n, 0}};
    ok = !b1u_inbetween(keys, 2, &o, dir, st, err, errn);
    for (int i = 1; i < n && ok; i++) {
        size_t len = 0;
        snprintf(p, sizeof p, "%s/ib_%05d.svg", dir, i);
        char *t = ib_read(p, &len);
        ok = t && (f[i] = calloc(len + 1, 1));
        if (ok) memcpy(f[i], t, len);
        free(t);
    }
    rm_tree(dir);
    return ok;
}

static void ib_move_free(char **f, int n) {
    for (int i = 0; i <= n; i++) free(f[i]), f[i] = NULL;
}

/* the face of ib_eye_key_at with its eyes part open: each lid's top at apex (130: open, 141: half
 * open) and a crease over it, at 124 always; under it the iris and the pupil, look to the right of
 * the eye's middle, what the lid covers of them cut off along it. how 0: the iris outlined, along the
 * lid too where it is cut; 1: outlined in a wider, darker stroke that stops at the lid (whole where
 * it is not cut); 2: a tone, with no outline; 3: as 0, wide and dark; 4 more: the pupil cut off along
 * the lid as well */
static char *ib_lid_key(double apex, int how, double look) {
    size_t cap = 64000, L = 0;
    char *o = malloc(cap);
    double xy[2 * 64], cut[2 * 128];
    int low = how >= 4;
    how &= 3;
    ib_page(o, cap, &L);
    ib_face(o, cap, &L);
    for (int e = 0; e < 2; e++) {
        double cx = e ? 245 : 155, side = e ? 1 : -1, ix = cx + look;
        for (int i = 0; i < 48; i++) xy[2 * i] = ix + 9 * cos(i * M_PI / 24), xy[2 * i + 1] = 145 + 12 * sin(i * M_PI / 24);
        int n = ib_clip_below(xy, 48, cx, apex, cut), nl = 0;
        for (int i = 0; i < n; i++) nl += cut[2 * i + 1] <= ib_lid_y(cx, apex, cut[2 * i]) + 0.01;
        if (how == 1 && nl) { /* round from where it comes out from under the lid to where it goes in again */
            int k = 0, m = 0;
            while (cut[2 * k + 1] < ib_lid_y(cx, apex, cut[2 * k]) + 0.01 || cut[2 * ((k + n - 1) % n) + 1] > ib_lid_y(cx, apex, cut[2 * ((k + n - 1) % n)]) + 0.01) k = (k + 1) % n;
            for (; cut[2 * k + 1] > ib_lid_y(cx, apex, cut[2 * k]) + 0.01; k = (k + 1) % n) xy[2 * m] = cut[2 * k], xy[2 * m + 1] = cut[2 * k + 1], m++;
            ib_poly(o, cap, &L, xy, m, 0, "fill=\"none\" stroke=\"#3a3840\" stroke-width=\"2.3\"");
        } else
            ib_poly(o, cap, &L, cut, n, 1, how == 2 ? "fill=\"#b9bfe4\"" : how == 3 || how == 1 ? "fill=\"none\" stroke=\"#3a3840\" stroke-width=\"2.3\"" : "fill=\"none\" stroke=\"#6a6870\" stroke-width=\"1.5\"");
        for (int i = 0; i < 20; i++) xy[2 * i] = ix + 4 * cos(i * M_PI / 10), xy[2 * i + 1] = 147 + 5 * sin(i * M_PI / 10);
        n = low ? ib_clip_below(xy, 20, cx, apex, cut) : 20;
        ib_poly(o, cap, &L, low ? cut : xy, n, 1, "fill=\"#202024\" stroke=\"#202024\" stroke-width=\"1\"");
        for (int i = 0; i < 25; i++) xy[2 * i] = cx - 24 + 2.0 * i, xy[2 * i + 1] = ib_lid_y(cx, apex, xy[2 * i]);
        ib_poly(o, cap, &L, xy, 25, 0, "fill=\"none\" stroke=\"#2a2930\" stroke-width=\"3\"");
        double lash[4] = {cx + 24 * side, 150, cx + 32 * side, 142};
        ib_poly(o, cap, &L, lash, 2, 0, "fill=\"none\" stroke=\"#2a2930\" stroke-width=\"2.6\"");
        ib_arc(xy, cx, 150, 16, 8, 25, 155, 12), ib_poly(o, cap, &L, xy, 13, 0, "fill=\"none\" stroke=\"#77767c\" stroke-width=\"1.4\"");
        ib_arc(xy, cx, 142, 22, 18, 215, 325, 12), ib_poly(o, cap, &L, xy, 13, 0, "fill=\"none\" stroke=\"#8a8890\" stroke-width=\"1.5\""); /* the crease */
    }
    snprintf(o + L, cap - L, "</svg>\n");
    return o;
}

/* a drawing that holds still (ib_still_head) with something on its right.
 * 0: a heavy brow, 60 long, that comes down 12, past a short stroke the second key has not.
 * 1: a stroke 30 long in the open, which the second key has not.
 * 2: a line 60 long that turns off 70 degrees at its end, for 9 more, and moves 4 down; the second
 *    key draws the two legs as two strokes.
 * 3: a line that runs up to another across it; in the second key it stops 4 short.
 * at: where the moving parts are, 0 to 1 */
static char *ib_side_key(int kind, int second, double at) {
    size_t cap = 64000, L = 0;
    char *o = malloc(cap);
    double xy[2 * 40];
    const char *ink = "fill=\"none\" stroke=\"#202020\" stroke-width=\"2\"";
    ib_still_head(o, cap, &L, ink);
    if (kind == 0) {
        for (int i = 0; i <= 30; i++) xy[2 * i] = 310 + 2 * i, xy[2 * i + 1] = 150 + 12 * at - 5 * sin(M_PI * i / 30);
        ib_poly(o, cap, &L, xy, 31, 0, "fill=\"none\" stroke=\"#101010\" stroke-width=\"4.5\"");
        double lone[4] = {332, 153.5, 346, 154.5};
        if (!second) ib_poly(o, cap, &L, lone, 2, 0, ink);
    } else if (kind == 1) {
        double lone[4] = {330, 160, 356, 172};
        if (!second) ib_poly(o, cap, &L, lone, 2, 0, ink);
    } else if (kind == 2) {
        double a = 70 * M_PI / 180, y = 170 + 4 * at, v[6] = {310, y, 370, y, 370 + 9 * cos(a), y + 9 * sin(a)};
        if (!second) ib_poly(o, cap, &L, v, 3, 0, ink);
        else ib_poly(o, cap, &L, v, 2, 0, ink), ib_poly(o, cap, &L, v + 2, 2, 0, ink);
    } else {
        double v[4] = {300, 170, 360 - 4 * at, 170}, w[4] = {360, 140, 360, 200};
        ib_poly(o, cap, &L, v, 2, 0, ink), ib_poly(o, cap, &L, w, 2, 0, ink);
    }
    snprintf(o + L, cap - L, "</svg>\n");
    return o;
}

static void test_inbetween(void) {
    section("in-betweener: key drawings to in-betweens on arcs, with slow in and slow out");
    char err[512];
    b1u_ib_opts o;
    b1u_ib_defaults(&o);
    o.by = B1U_IB_BY_LINES;
    CHECK(o.on == 2 && o.ease == B1U_IB_SLOW_BOTH && o.arcs == 1 && fabsf(o.fps - 24) < 1e-6f, "defaults: on twos, both cushions, arcs");
    /* two keys of a pendulum, 0 and 80 degrees: the bob swings on its arc about the pivot, the
     * ceiling and the pivot stay put, the ring stays round */
    char *A = ib_pendulum(0), *B = ib_pendulum(80);
    size_t na = strlen(A), nb = strlen(B), len = 0;
    b1u_ib_stats st;
    double us[5] = {0, 0.25, 0.5, 0.75, 1};
    double worst_r = 0, worst_still = 0, worst_round = 0, worst_ang = 0;
    int ok = 1;
    for (int q = 0; q < 5; q++) {
        char *svg = b1u_ib_pair(A, na, B, nb, &o, (float)us[q], &len, &st, err, sizeof err);
        ib_meas m[4];
        if (!svg || ib_shapes(svg, len, m, 4) != 3) {
            ok = 0;
            free(svg);
            break;
        }
        worst_r = fmax(worst_r, fabs(ib_dist(&m[2]) - 200));
        worst_ang = fmax(worst_ang, fabs(ib_angle(&m[2]) - 80 * us[q]));
        worst_still = fmax(worst_still, fmax(fabs(m[0].y0 - 60), fabs(m[0].y1 - 60)));
        worst_still = fmax(worst_still, fmax(fabs(fmin(m[0].x0, m[0].x1) - 150), fabs(fmax(m[0].x0, m[0].x1) - 250)));
        worst_still = fmax(worst_still, hypot(m[1].x0 - 200, m[1].y0 - 60));
        worst_round = fmax(worst_round, m[2].rmax - m[2].rmin);
        if (q == 2) {
            char *again = b1u_ib_pair(A, na, B, nb, &o, 0.5f, &len, NULL, err, sizeof err);
            size_t l2 = again ? strlen(again) : 0;
            CHECK(again && l2 == strlen(svg) && !memcmp(again, svg, l2), "the same keys give the same bytes");
            free(again);
            CHECK(st.paired == 3 && st.by_order == 1 && st.appearing == 0 && st.vanishing == 0 && st.vertices > 10,
                  "paired by structure: %d lines, %d vertices", st.paired, st.vertices);
        }
        free(svg);
    }
    CHECK(ok, "in-betweens made: %s", err);
    CHECK(worst_r < 1.0, "the bob keeps its distance from the pivot (an arc): off by %.3f at worst", worst_r);
    CHECK(worst_ang < 1.0, "and turns evenly with u: %.3f degrees off at worst", worst_ang);
    CHECK(worst_still < 0.02, "the ceiling and the pivot stay where they are: %.4f", worst_still);
    CHECK(worst_round < 0.5, "the ring stays round: radius spread %.3f", worst_round);
    {
        b1u_ib_opts so = o;
        so.arcs = 0;
        char *svg = b1u_ib_pair(A, na, B, nb, &so, 0.5f, &len, NULL, err, sizeof err);
        ib_meas m[4];
        int k = svg ? ib_shapes(svg, len, m, 4) : 0;
        CHECK(k == 3 && ib_dist(&m[2]) < 160, "straight lines (--straight) cut the corner: the bob %.1f from the pivot", k == 3 ? ib_dist(&m[2]) : 0);
        free(svg);
    }
    {
        char *svg = b1u_ib_pair(A, na, B, nb, &o, 1.0f, &len, NULL, err, sizeof err);
        ib_meas m[4];
        int k = svg ? ib_shapes(svg, len, m, 4) : 0;
        CHECK(k == 3 && fabs(ib_angle(&m[2]) - 80) < 0.05 && fabs(ib_dist(&m[2]) - 200) < 0.05, "u = 1 is the second key");
        free(svg);
        char *bad = b1u_ib_pair(A, na, "hello", 5, &o, 0.5f, &len, NULL, err, sizeof err);
        CHECK(!bad && err[0], "a broken key is refused: %s", err);
        free(bad);
    }
    /* a line one key has: in the drawings of its key's half of the move, whole (an in-betweener
     * draws it there; it is never drawn on like a pen writing) */
    {
        const char *K1 = "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"200\" height=\"200\" viewBox=\"0 0 200 200\">"
                         "<path d=\"M20 100 L180 100\" fill=\"none\" stroke=\"#000\" stroke-width=\"3\"/></svg>";
        const char *K2 = "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"200\" height=\"200\" viewBox=\"0 0 200 200\">"
                         "<path d=\"M20 100 L180 100\" fill=\"none\" stroke=\"#000\" stroke-width=\"3\"/>"
                         "<path d=\"M100 100 L100 30\" fill=\"none\" stroke=\"#000\" stroke-width=\"3\"/></svg>";
        double lens[4] = {0, 0, 0, 0};
        int ns[4] = {0, 0, 0, 0};
        float uu[4] = {0.05f, 0.45f, 0.5f, 0.98f};
        for (int q = 0; q < 4; q++) {
            char *svg = b1u_ib_pair(K1, strlen(K1), K2, strlen(K2), &o, uu[q], &len, &st, err, sizeof err);
            ib_meas m[4];
            ns[q] = svg ? ib_shapes(svg, len, m, 4) : 0;
            if (ns[q] == 2) lens[q] = m[1].len;
            if (q == 2 && ns[q] == 2)
                CHECK(hypot(m[1].x0 - 100, m[1].y0 - 100) < 1.0, "it stands where it meets the line: starts at (%.2f, %.2f)", m[1].x0, m[1].y0);
            free(svg);
        }
        CHECK(st.appearing == 1 && st.paired == 1, "one line paired, one only in the second key: %d, %d", st.paired, st.appearing);
        CHECK(ns[0] == 1 && ns[1] == 1 && ns[2] == 2 && ns[3] == 2, "not in the first half, then there: %d %d %d %d lines", ns[0], ns[1], ns[2], ns[3]);
        CHECK(lens[2] > 69.5 && lens[3] > 69.5, "whole when it comes, never drawn on: %.1f half way, %.1f at the end (of 70)", lens[2], lens[3]);
    }
    /* a line one key has rides what it is drawn on, in one piece: a lid only the second key has,
     * just over an eye that moves 40 to the right under a hairline that stays. Half way it is over
     * the eye where the eye then is, straight and as long as drawn: not torn between the eye and
     * the hair, not bent */
    {
        char K1[2048] = "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"400\" height=\"200\" viewBox=\"0 0 400 200\">"
                        "<path d=\"M20 60 L380 60\" fill=\"none\" stroke=\"#000\" stroke-width=\"2\"/>";
        char K2[2048];
        strcpy(K2, K1);
        ib_circle(K1, sizeof K1, 150, 100, 12, "fill=\"none\" stroke=\"#000\" stroke-width=\"2\"");
        ib_circle(K2, sizeof K2, 190, 100, 12, "fill=\"none\" stroke=\"#000\" stroke-width=\"2\"");
        strcat(K2, "<path d=\"M175 84 L205 84\" fill=\"none\" stroke=\"#000\" stroke-width=\"2\"/>");
        strcat(K1, "</svg>"), strcat(K2, "</svg>");
        b1u_ib_opts so = o;
        so.match = B1U_IB_MATCH_SHAPE;
        so.ease = B1U_IB_EVEN;
        char *svg = b1u_ib_pair(K1, strlen(K1), K2, strlen(K2), &so, 0.5f, &len, &st, err, sizeof err);
        ib_meas m[4];
        int k = svg ? ib_shapes(svg, len, m, 4) : 0;
        CHECK(svg && k == 3 && st.paired == 2 && st.appearing == 1, "the hairline and the eye paired, the lid only in the second key: %d shapes (%s)", k, err);
        if (k == 3) {
            const ib_meas *e = &m[1], *l = &m[2];
            double cx = (l->x0 + l->x1) / 2, cy = (l->y0 + l->y1) / 2;
            CHECK(fabs(e->cx - 170) < 0.5 && fabs(cx - 170) < 2 && fabs(cy - 84) < 2,
                  "half way the lid is over the eye: eye at %.2f, lid centred at (%.2f, %.2f), both want 170", e->cx, cx, cy);
            CHECK(fabs(l->len - 30) < 0.6 && fabs(hypot(l->x1 - l->x0, l->y1 - l->y0) - l->len) < 0.1,
                  "and straight, as long as drawn: %.2f long, ends %.2f apart (30)", l->len, hypot(l->x1 - l->x0, l->y1 - l->y0));
        }
        free(svg);
    }
    /* the end of a line that stands on another in both keys stays on it: four stems on a bar that
     * bends between the keys, each foot on the bar in both (a little further along it in the
     * second, the stem leaning). Each line moves with its own vertices, and a foot carried with its
     * stem alone pokes through the bar or stops short of it; kept on the bar, it stays nearer */
    {
        static const char *pa[5] = {"M100 200 L500 200", "M160 200 L160 130", "M240 200 L240 130", "M330 200 L330 130", "M420 200 L420 130"};
        static const char *pb[5] = {"M100 200 C150 300 300 300 500 200", "M166 261.15 L162 191.15", "M246 274.99 L242 204.99",
                                    "M336 262.72 L332 192.72", "M426 233.39 L422 163.39"};
        char K1[1024], K2[1024];
        snprintf(K1, sizeof K1, "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"600\" height=\"400\" viewBox=\"0 0 600 400\">");
        strcpy(K2, K1);
        for (int i = 0; i < 5; i++) {
            size_t l1 = strlen(K1), l2 = strlen(K2);
            snprintf(K1 + l1, sizeof K1 - l1, "<path d=\"%s\" fill=\"none\" stroke=\"#000\" stroke-width=\"2\"/>", pa[i]);
            snprintf(K2 + l2, sizeof K2 - l2, "<path d=\"%s\" fill=\"none\" stroke=\"#000\" stroke-width=\"2\"/>", pb[i]);
        }
        strcat(K1, "</svg>"), strcat(K2, "</svg>");
        float uu[4] = {0.25f, 0.5f, 0.75f, 1.0f};
        double worst[4] = {1e9, 1e9, 1e9, 1e9};
        int nstem[4] = {0, 0, 0, 0};
        for (int q = 0; q < 4; q++) {
            char *svg = b1u_ib_pair(K1, strlen(K1), K2, strlen(K2), &o, uu[q], &len, &st, err, sizeof err);
            b1u_svg *s = svg ? b1u_svg_parse(svg, len, err, sizeof err) : NULL;
            int ns = 0, bi = -1;
            b1u_svg_shape *sh = s ? b1u_svg_shapes(s, &ns) : NULL;
            static double bar[2 * 4096], xy[2 * 4096];
            double wide = 0;
            for (int i = 0; i < ns; i++) { /* the bar: the widest line */
                double bx[6];
                ib_extent(&sh[i], bx, 0, 600);
                if (sh[i].stroke && bx[2] - bx[0] > wide) wide = bx[2] - bx[0], bi = i;
            }
            int nb = bi >= 0 ? ib_points(&sh[bi], bar, 4096) : 0;
            if (nb > 1) worst[q] = 0;
            for (int i = 0; i < ns && nb > 1; i++) {
                if (i == bi || !sh[i].stroke) continue;
                int n = ib_points(&sh[i], xy, 4096);
                if (n < 2) continue;
                int f = xy[1] > xy[2 * n - 1] ? 0 : n - 1; /* the foot: the lower end */
                worst[q] = fmax(worst[q], ib_to_poly(xy[2 * f], xy[2 * f + 1], bar, nb));
                nstem[q]++;
            }
            b1u_svg_shapes_free(sh, ns);
            b1u_svg_free(s);
            free(svg);
        }
        CHECK(st.paired == 5 && nstem[0] == 4 && nstem[1] == 4 && nstem[2] == 4 && nstem[3] == 4, "the bar and four stems, paired: %d paired (%s)", st.paired, err);
        CHECK(worst[1] < 1.8, "half way the feet keep to the bar: %.2f from it at worst (2.54 carried with the stems alone)", worst[1]);
        CHECK(worst[0] < 1.4 && worst[2] < 1.4, "and a quarter and three quarters of the way: %.2f, %.2f (2.08, 1.87 carried alone)", worst[0], worst[2]);
        CHECK(worst[3] < 0.1, "the second key as drawn, each foot on the bar: %.3f", worst[3]);
    }
    char dir[512];
    snprintf(dir, sizeof dir, "%s/b1u-ib-XXXXXX", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
    if (!mkdtemp(dir)) {
        CHECK(0, "mkdtemp %s", dir);
        free(A), free(B);
        return;
    }
    /* three keys: -60, 0 (a breakdown), +60, on ones over 24 frames */
    {
        char kp[3][600];
        double degs[3] = {-60, 0, 60};
        for (int i = 0; i < 3; i++) {
            snprintf(kp[i], sizeof kp[i], "%s/key%d.svg", dir, i + 1);
            char *k = ib_pendulum(degs[i]);
            b1u_write_file(kp[i], k, strlen(k));
            free(k);
        }
        b1u_ib_key keys[3] = {{kp[0], 0, 0}, {kp[1], 12, 1}, {kp[2], 24, 0}};
        b1u_ib_opts so = o;
        so.on = 1;
        char out[600];
        snprintf(out, sizeof out, "%s/seq", dir);
        int rc = b1u_inbetween(keys, 3, &so, out, &st, err, sizeof err);
        CHECK(!rc && st.drawings == 25 && st.frames == 25, "25 drawings on ones: %s (%d)", err, st.drawings);
        double ang[25], dist[25];
        int got = 0;
        for (int f = 0; f <= 24 && !rc; f++) {
            char p[700];
            snprintf(p, sizeof p, "%s/ib_%05d.svg", out, f);
            size_t n = 0;
            char *t = ib_read(p, &n);
            ib_meas m[4];
            if (t && ib_shapes(t, n, m, 4) == 3) ang[f] = ib_angle(&m[2]), dist[f] = ib_dist(&m[2]), got++;
            if (f == 0 || f == 12) {
                size_t kn = 0;
                char *k = ib_read(kp[f / 12], &kn);
                CHECK(t && k && kn == n && !memcmp(k, t, n), "frame %d is key %d as drawn", f, f / 12 + 1);
                free(k);
            }
            free(t);
        }
        CHECK(got == 25, "every frame read back: %d", got);
        if (got == 25) {
            double dmax = 0;
            for (int f = 0; f <= 24; f++) dmax = fmax(dmax, fabs(dist[f] - 200));
            CHECK(dmax < 1.5, "the whole swing keeps the arc: %.3f off at worst", dmax);
            double s01 = ang[1] - ang[0], s1011 = ang[11] - ang[10], s1112 = ang[12] - ang[11], s1213 = ang[13] - ang[12], s2324 = ang[24] - ang[23];
            CHECK(s01 > 0 && s01 < s1011 / 4, "slow out of the first key: %.2f then %.2f degrees a frame", s01, s1011);
            CHECK(s1112 > 0.8 * s1011 && s1213 > 0.8 * s1112, "no cushion at the breakdown: %.2f, %.2f, %.2f", s1011, s1112, s1213);
            CHECK(s2324 > 0 && s2324 < s1213 / 4, "slow into the last key: %.2f against %.2f", s2324, s1213);
            int mono = 1;
            for (int f = 1; f <= 24; f++) mono &= ang[f] > ang[f - 1];
            CHECK(mono, "always on its way: no frame goes back");
        }
        char man[700];
        snprintf(man, sizeof man, "%s/frames.txt", out);
        size_t mn = 0;
        char *mt = ib_read(man, &mn);
        int lines = 0;
        for (size_t i = 0; mt && i < mn; i++) lines += mt[i] == '\n';
        CHECK(mt && strstr(mt, "\nfade 0\n") && strstr(mt, "0.5000 ib_00012.svg") && lines == 27, "frames.txt: cut, not faded, with the times (%d lines)",
              lines);
        free(mt);
        /* the vector scene plays it: a layer of the directory */
        char sc[1024];
        snprintf(sc, sizeof sc, "size 240 180\nlayer a \"%s\"\n", out);
        b1u_vscene *v = b1u_vscene_parse(sc, NULL, err, sizeof err);
        b1u_vscene_info vi;
        if (v) b1u_vscene_stats(v, &vi);
        CHECK(v && vi.svgs == 25, "the vector scene reads the in-betweens: %s", v ? "" : err);
        b1u_vscene_free(v);
        b1u_ib_key bad[2] = {{kp[0], 10, 0}, {kp[1], 10, 0}};
        CHECK(b1u_inbetween(bad, 2, &so, out, &st, err, sizeof err) && strstr(err, "frame"), "keys must go forward in time: %s", err);
        CHECK(b1u_inbetween(bad, 1, &so, out, &st, err, sizeof err) && err[0], "one key is not enough: %s", err);
    }
    /* a timing chart: each drawing lies where it says */
    {
        char kp[3][600];
        for (int i = 0; i < 3; i++) {
            snprintf(kp[i], sizeof kp[i], "%s/chart%d.svg", dir, i + 1);
            char *k = ib_ball(100 + 100 * i, 180);
            b1u_write_file(kp[i], k, strlen(k));
            free(k);
        }
        static const float say[3] = {-0.1f, 0.15f, 1.2f}, even[3] = {0.25f, 0.5f, 0.75f};
        b1u_ib_opts so = o;
        so.on = 1;
        so.ease = B1U_IB_EVEN;
        double off = 0, x5 = 0;
        int same = 0, read = 0;
        for (int go = 0; go < 3; go++) { /* 0: with the chart, 1: with an even one, 2: with none */
            b1u_ib_key keys[3] = {{kp[0], 0, 0, NULL, 0}, {kp[1], 4, 0, NULL, 0}, {kp[2], 6, 0, NULL, 0}};
            if (go < 2) keys[0].chart = go ? even : say, keys[0].charted = 3;
            char out[600];
            snprintf(out, sizeof out, "%s/chart%d", dir, go);
            int rc = b1u_inbetween(keys, 3, &so, out, &st, err, sizeof err);
            for (int f = 1; f < 6 && !rc; f++) {
                char p[700], q[700];
                snprintf(p, sizeof p, "%s/ib_%05d.svg", out, f), snprintf(q, sizeof q, "%s/chart1/ib_%05d.svg", dir, f);
                size_t n = 0, m = 0;
                char *t = ib_read(p, &n), *u = go == 2 ? ib_read(q, &m) : NULL;
                ib_meas b[2];
                if (!go && t && ib_shapes(t, n, b, 2) == 1) {
                    read++;
                    if (f < 4) off = fmax(off, fabs(b[0].cx - (100 + 100 * (double)say[f - 1])));
                    if (f == 5) x5 = b[0].cx;
                }
                same += t && u && m == n && !memcmp(t, u, n);
                free(t), free(u);
            }
        }
        CHECK(read == 5 && off < 0.5, "a timing chart of -0.1, 0.15 and 1.2: %d drawings, %.3f from their places at worst (%s)", read, off, err);
        CHECK(fabs(x5 - 250) < 0.5, "and the gap without one goes by the spacing asked for: %.2f, half way from 200 to 300", x5);
        CHECK(same == 5, "an even chart gives the drawings of even spacing, byte for byte: %d of 5", same);
        b1u_ib_key keys[2] = {{kp[0], 0, 0, say, 3}, {kp[1], 5, 0, NULL, 0}};
        char out[600];
        snprintf(out, sizeof out, "%s/chart3", dir);
        CHECK(b1u_inbetween(keys, 2, &so, out, &st, err, sizeof err) && strstr(err, "3 places") && strstr(err, "4 drawings"), "a chart must fit the gap: %s", err);
        static const float off_it[2][3] = {{0.2f, 2.5f, 0.8f}, {0.2f, NAN, 0.8f}};
        for (int i = 0; i < 2; i++) {
            keys[0].chart = off_it[i], keys[1].frame = 4;
            CHECK(b1u_inbetween(keys, 2, &so, out, &st, err, sizeof err) && strstr(err, "from -1 to 2"), "and its places lie near the two keys: %s", err);
        }
    }
    /* overshoot and anticipation, on a ball that only moves across */
    {
        char kp[2][600];
        for (int i = 0; i < 2; i++) {
            snprintf(kp[i], sizeof kp[i], "%s/ball%d.svg", dir, i + 1);
            char *k = ib_ball(100 + 200 * i, 180);
            b1u_write_file(kp[i], k, strlen(k));
            free(k);
        }
        b1u_ib_key keys[2] = {{kp[0], 0, 0}, {kp[1], 24, 0}};
        b1u_ib_opts so = o;
        so.on = 1;
        so.overshoot = 0.1f;
        so.anticipation = 0.1f;
        char out[600];
        snprintf(out, sizeof out, "%s/ball", dir);
        int rc = b1u_inbetween(keys, 2, &so, out, &st, err, sizeof err);
        double xmin = 1e9, xmax = -1e9, x23 = 0;
        int rounded = 1;
        for (int f = 1; f < 24 && !rc; f++) {
            char p[700];
            snprintf(p, sizeof p, "%s/ib_%05d.svg", out, f);
            size_t n = 0;
            char *t = ib_read(p, &n);
            ib_meas m[2];
            if (t && ib_shapes(t, n, m, 2) == 1) {
                xmin = fmin(xmin, m[0].cx), xmax = fmax(xmax, m[0].cx);
                if (f == 23) x23 = m[0].cx;
                rounded &= m[0].rmax - m[0].rmin < 0.6;
            }
            free(t);
        }
        CHECK(!rc && xmin < 100 - 10, "anticipation backs off first: as far as x = %.1f (key at 100)", xmin);
        CHECK(xmax > 300 + 10 && x23 < xmax && x23 > 300, "overshoot passes the key (x = %.1f, key at 300) and settles (%.1f)", xmax, x23);
        CHECK(rounded, "the ball keeps its shape");
    }
    /* keys from pictures: traced, then in-betweened by geometry */
    {
        uint8_t *rgba = malloc(480 * 360 * 4);
        char *svg[2] = {NULL, NULL};
        size_t sl[2] = {0, 0};
        double degs[2] = {0, 50};
        for (int i = 0; i < 2 && rgba; i++) {
            char *k = ib_pendulum(degs[i]);
            b1u_svg *s = b1u_svg_parse(k, strlen(k), err, sizeof err);
            free(k);
            uint8_t *rgb = malloc(480 * 360 * 3);
            float m[6] = {1, 0, 0, 1, 0, 0};
            memset(rgb, 255, 480 * 360 * 3);
            if (s && rgb) b1u_svg_render(s, rgb, 480, 360, m, 1);
            for (int p = 0; p < 480 * 360; p++) rgba[4 * p] = rgb[3 * p], rgba[4 * p + 1] = rgb[3 * p + 1], rgba[4 * p + 2] = rgb[3 * p + 2], rgba[4 * p + 3] = 255;
            b1u_svg_free(s);
            free(rgb);
            b1u_ntrace_opts no;
            b1u_ntrace_defaults(&no);
            no.mode = B1U_NTRACE_LINE;
            svg[i] = b1u_ntrace(rgba, 480, 360, &no, &sl[i], NULL);
        }
        b1u_ib_opts so = o;
        so.match = B1U_IB_MATCH_SHAPE;
        char *mid = svg[0] && svg[1] ? b1u_ib_pair(svg[0], sl[0], svg[1], sl[1], &so, 0.5f, &len, &st, err, sizeof err) : NULL;
        ib_meas m[16];
        int k = mid ? ib_shapes(mid, len, m, 16) : 0;
        /* the bob: the shape farthest from the pivot */
        int bi = -1;
        for (int i = 0; i < k; i++)
            if (bi < 0 || ib_dist(&m[i]) > ib_dist(&m[bi])) bi = i;
        CHECK(mid && st.by_order == 0 && st.paired >= 3, "traced keys paired by geometry: %d lines (%s)", st.paired, err);
        CHECK(bi >= 0 && fabs(ib_dist(&m[bi]) - 200) < 4 && fabs(ib_angle(&m[bi]) - 25) < 2.5, "and the bob swings on its arc: %.1f from the pivot at %.1f degrees",
              bi >= 0 ? ib_dist(&m[bi]) : 0, bi >= 0 ? ib_angle(&m[bi]) : 0);
        free(mid), free(svg[0]), free(svg[1]), free(rgba);
    }
    /* a head that turns: the eyes and mouth slide across the face under bangs that hold still.
     * Registered by the nearest lines, the eyes would catch on the strands; the blocks' flow
     * finds where the face went, so each eye pairs with its eye and travels half way by u = 0.5,
     * and the strands stay put. */
    {
        char *key[2];
        double sdx = -22, sdy = 8;
        for (int q = 0; q < 2; q++) {
            size_t cap = 64000, L = 0;
            char *o2 = malloc(cap);
            L += (size_t)snprintf(o2 + L, cap - L, "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"300\" height=\"300\" viewBox=\"0 0 300 300\">\n<path d=\"");
            for (int i = 0; i < 64; i++) L += (size_t)snprintf(o2 + L, cap - L, "%s%.3f %.3f", i ? "L" : "M", 150 + 100 * cos(i * M_PI / 32), 150 + 100 * sin(i * M_PI / 32));
            L += (size_t)snprintf(o2 + L, cap - L, "Z\" fill=\"none\" stroke=\"#000\" stroke-width=\"2\"/>\n");
            for (int k = 0; k < 19; k++) {
                double x = 78 + 8 * k;
                L += (size_t)snprintf(o2 + L, cap - L, "<path d=\"M%.3f 55", x);
                for (int j = 1; j < 16; j++) L += (size_t)snprintf(o2 + L, cap - L, " L%.3f %.3f", x + 3 * sin(j * 0.8 + k), 55.0 + 5 * j);
                L += (size_t)snprintf(o2 + L, cap - L, "\" fill=\"none\" stroke=\"#000\" stroke-width=\"1.5\"/>\n");
            }
            for (int e = 0; e < 2; e++) {
                double cx = (e ? 185 : 115) + q * sdx, cy = 150 + q * sdy;
                L += (size_t)snprintf(o2 + L, cap - L, "<path d=\"");
                for (int i = 0; i < 24; i++) L += (size_t)snprintf(o2 + L, cap - L, "%s%.3f %.3f", i ? "L" : "M", cx + 10 * cos(i * M_PI / 12), cy + 13 * sin(i * M_PI / 12));
                L += (size_t)snprintf(o2 + L, cap - L, "Z\" fill=\"none\" stroke=\"#000\" stroke-width=\"2\"/>\n");
            }
            L += (size_t)snprintf(o2 + L, cap - L, "<path d=\"M%.3f %.3f L%.3f %.3f\" fill=\"none\" stroke=\"#000\" stroke-width=\"2\"/>\n</svg>\n",
                                  135 + q * sdx, 205 + q * sdy, 165 + q * sdx, 205 + q * sdy);
            key[q] = o2;
        }
        b1u_ib_opts so = o;
        so.match = B1U_IB_MATCH_SHAPE;
        so.ease = B1U_IB_EVEN;
        char *mid = b1u_ib_pair(key[0], strlen(key[0]), key[1], strlen(key[1]), &so, 0.5f, &len, &st, err, sizeof err);
        static ib_meas m[64], m0[64];
        int k = mid ? ib_shapes(mid, len, m, 64) : 0, k0 = ib_shapes(key[0], strlen(key[0]), m0, 64);
        CHECK(mid && k >= 23 && k0 == 23 && st.by_order == 0 && st.paired >= 23 && st.appearing + st.vanishing <= 2,
              "a turning face paired by geometry: %d lines paired, %d and %d in one key only (%s)", st.paired, st.appearing, st.vanishing, err);
        if (k >= 23 && k0 == 23) {
            double worst_eye = 0, worst_size = 0, worst_tip = 0;
            for (int e = 0; e < 2; e++) {
                const ib_meas *a = &m[20 + e], *b = &m0[20 + e];
                worst_eye = fmax(worst_eye, hypot(a->cx - (b->cx + sdx / 2), a->cy - (b->cy + sdy / 2)));
                worst_size = fmax(worst_size, fabs(a->r - b->r));
            }
            for (int i = 1; i <= 19; i++) worst_tip = fmax(worst_tip, hypot(m[i].x1 - m0[i].x1, m[i].y1 - m0[i].y1));
            const ib_meas *mo = &m[22];
            CHECK(worst_eye < 1.0 && worst_size < 0.6, "each eye half way across, its size kept: %.2f off, radius %.2f off", worst_eye, worst_size);
            CHECK(hypot(mo->cx - (150 + sdx / 2), mo->cy - (205 + sdy / 2)) < 1.0 && fabs(mo->len - 30) < 1.0, "the mouth too: at (%.1f, %.1f), %.1f long",
                  mo->cx, mo->cy, mo->len);
            CHECK(worst_tip < 1.0, "and the bangs hold still over them: tips %.2f off at worst", worst_tip);
        }
        free(mid), free(key[0]), free(key[1]);
    }
    /* an eye that opens: a shut eye (one heavy line curving down) to an open one (a heavy lid
     * arching up over an iris and a pupil, a light lower lid) on a face that holds still. The lid
     * comes up over the eye a share of the way at a time, flattening, and what it uncovers shows
     * below it: at u = 0.25 the top of the lid is a quarter of the way up and less of the iris
     * shows than at 0.5, where it is half way. Shutting, the lid comes down over the iris. Close
     * to either key too: a corner of the lid that hardly moves must not time the iris under the
     * lid's middle, which would show a scrap of it over the lid. And through a key drawn half
     * open, its iris cut along the lid: from the shut key that iris is uncovered, its cut edge
     * staying under the lid; on to the open key (and back) the iris is the open key's, whole,
     * uncovered (or covered) by the lid, not the cut one stretched into it: its outline stays on
     * the iris's ellipse, and the pupil stays over it. */
    {
        char *key[3] = {ib_eye_key(0), ib_eye_key(1), ib_eye_key(2)};
        b1u_ib_opts so = o;
        so.match = B1U_IB_MATCH_SHAPE;
        so.ease = B1U_IB_EVEN;
        static const struct {
            int ka, kb; /* the keys: 0 shut, 1 open, 2 half open */
            float u;
            double lid; /* where the top of the lid is: 154 shut, 141 half open, 130 open, blended */
        } cs[8] = {{0, 1, 0.25f, 148}, {0, 1, 0.5f, 142}, {1, 0, 0.5f, 142}, {0, 1, 0.04f, 153.04}, {1, 0, 0.96f, 153.04},
                   {0, 2, 0.5f, 147.5}, {2, 1, 0.5f, 135.5}, {1, 2, 0.5f, 135.5}};
        static const char *kname[3] = {"shut", "open", "half-open"};
        double iris_top[8];
        for (int c = 0; c < 8; c++) {
            const char *ka = key[cs[c].ka], *kb = key[cs[c].kb];
            char *mid = b1u_ib_pair(ka, strlen(ka), kb, strlen(kb), &so, cs[c].u, &len, &st, err, sizeof err);
            double lid = 1e9, lidlen = 0, ib[4] = {1e9, 1e9, -1e9, -1e9}, above = -1e9, off = 0;
            int niris = 0, nlid = 0, nrim = 0, last_iris = -1, first_pupil = -1;
            static double lxy[2 * 4096], cxy[2 * 4096];
            b1u_svg *s = mid ? b1u_svg_parse(mid, len, err, sizeof err) : NULL;
            if (s) {
                int ns = 0;
                b1u_svg_shape *sh = b1u_svg_shapes(s, &ns);
                for (int i = 0; i < ns; i++) {
                    double bx[6];
                    ib_extent(&sh[i], bx, 150, 160);
                    if (bx[0] < 120 || bx[2] > 190 || bx[1] < 115 || bx[3] > 165) continue; /* the left eye */
                    if (sh[i].stroke && sh[i].stroke_width > 2.8) { /* the lid: the longest heavy line */
                        ib_meas m;
                        ib_measure(&sh[i], &m);
                        if (m.len > lidlen) lidlen = m.len, lid = bx[5], nlid = ib_points(&sh[i], lxy, 4096);
                    }
                    if (sh[i].fill && fabs(sh[i].fill_rgba[2] - 0xef / 255.0) < 0.02 && fabs(sh[i].fill_rgba[0] - 0xd9 / 255.0) < 0.02) {
                        niris++, last_iris = i;
                        ib[0] = fmin(ib[0], bx[0]), ib[1] = fmin(ib[1], bx[1]), ib[2] = fmax(ib[2], bx[2]), ib[3] = fmax(ib[3], bx[3]);
                    }
                }
                /* how far any of the iris, its outline or the pupil lies over the lid's top edge;
                 * and how far the iris's outline is off its ellipse (centre (153, 145), 9 by 12) */
                for (int i = 0; i < ns; i++) {
                    double bx[6];
                    ib_extent(&sh[i], bx, 150, 160);
                    if (bx[0] < 120 || bx[2] > 190 || bx[1] < 115 || bx[3] > 165) continue;
                    int iris = sh[i].fill && fabs(sh[i].fill_rgba[0] - 0xd9 / 255.0) < 0.02 && fabs(sh[i].fill_rgba[2] - 0xef / 255.0) < 0.02;
                    int rim = sh[i].stroke && fabs(sh[i].stroke_rgba[0] - 0x6a / 255.0) < 0.02 && fabs(sh[i].stroke_rgba[2] - 0x70 / 255.0) < 0.02;
                    int pupil = sh[i].fill && sh[i].fill_rgba[0] < 0.15 && sh[i].fill_rgba[2] < 0.17;
                    if (pupil && first_pupil < 0) first_pupil = i;
                    if (!iris && !rim && !pupil) continue;
                    int nc = ib_points(&sh[i], cxy, 4096);
                    for (int k = 0; k < nc; k++) {
                        double top = 1e9;
                        for (int j = 0; j < nlid; j++)
                            if (fabs(lxy[2 * j] - cxy[2 * k]) < 0.6) top = fmin(top, lxy[2 * j + 1]);
                        if (top < 1e8) above = fmax(above, top - 1.5 - cxy[2 * k + 1]);
                        if (rim) off = fmax(off, 9 * fabs(hypot((cxy[2 * k] - 153) / 9, (cxy[2 * k + 1] - 145) / 12) - 1)), nrim++;
                    }
                }
                b1u_svg_shapes_free(sh, ns);
                b1u_svg_free(s);
            }
            iris_top[c] = ib[1];
            CHECK(mid && fabs(lid - cs[c].lid) < 1.5, "an eye from %s to %s, at u = %.2f: the top of its lid at y %.1f (%.1f: that share of the way)",
                  kname[cs[c].ka], kname[cs[c].kb], cs[c].u, lid, cs[c].lid);
            CHECK(niris >= 1 && ib[1] >= lid - 1.0 && ib[3] > 155, "and the iris shows below the lid, cut by it: from y %.1f to %.1f (%d pieces)", ib[1], ib[3], niris);
            CHECK(nlid > 0 && above <= 0.3, "and nothing of it shows over the lid: at most %.2f over its top edge", above);
            if (cs[c].ka && cs[c].kb)
                CHECK(nrim > 0 && off < 0.6 && first_pupil > last_iris, "and the iris is one ellipse the lid cuts: its outline %.2f off it at most, the pupil %s it", off,
                      first_pupil > last_iris ? "over" : "under");
            free(mid);
        }
        CHECK(iris_top[0] > iris_top[1] + 3, "less of the iris at u = 0.25 than at 0.5: its top at y %.1f, then %.1f", iris_top[0], iris_top[1]);
        free(key[0]), free(key[1]), free(key[2]);
    }
    /* a drawing is the same whichever drawings are asked for: eyes that open and shut as the head
     * turns, in-betweened on ones and on twos, draw each drawing both runs have alike, byte for
     * byte. When the lid uncovers each point of the iris is worked out from the keys, not from
     * whichever drawing happened to be worked out first. */
    {
        char kp[3][600];
        for (int i = 0; i < 3; i++) {
            snprintf(kp[i], sizeof kp[i], "%s/eye%d.svg", dir, i);
            char *k = ib_eye_key(i), *r = malloc(strlen(k) + 128), *body = strstr(k, "<rect");
            body = body ? strchr(body, '\n') : NULL;
            if (r && body) { /* the open eye's head turned 15 degrees about the face's middle */
                size_t h = (size_t)(body + 1 - k), bl = strlen(body + 1) - strlen("</svg>\n");
                memcpy(r, k, h);
                sprintf(r + h, "<g transform=\"rotate(%d 200 150)\">\n%.*s</g>\n</svg>\n", i == 1 ? 15 : 0, (int)bl, body + 1);
                b1u_write_file(kp[i], r, strlen(r));
            }
            free(k), free(r);
        }
        static const int pr[3][2] = {{0, 1}, {1, 0}, {0, 2}};
        int rcs = 0, same = 1, nf = 0;
        for (int c = 0; c < 3; c++) {
            b1u_ib_key keys[2] = {{kp[pr[c][0]], 0, 0}, {kp[pr[c][1]], 12, 0}};
            for (int r = 0; r < 2; r++) {
                b1u_ib_opts so = o;
                so.match = B1U_IB_MATCH_SHAPE;
                so.on = r + 1;
                char out[600];
                snprintf(out, sizeof out, "%s/eyes%d_on%d", dir, c, so.on);
                rcs |= b1u_inbetween(keys, 2, &so, out, &st, err, sizeof err);
            }
            for (int f = 2; f < 12 && !rcs; f += 2) {
                char p[700];
                size_t n[2] = {0, 0};
                char *t[2];
                for (int r = 0; r < 2; r++) snprintf(p, sizeof p, "%s/eyes%d_on%d/ib_%05d.svg", dir, c, r + 1, f), t[r] = ib_read(p, &n[r]);
                same &= t[0] && t[1] && n[0] == n[1] && !memcmp(t[0], t[1], n[0]);
                nf++;
                free(t[0]), free(t[1]);
            }
        }
        CHECK(!rcs && nf == 15 && same, "eyes that open and shut draw alike on ones and on twos (%d drawings both runs have): %s", nf, rcs ? err : "");
    }
    /* a contour drawn twice (ib_double_key): the stroke only the second key has lies on the still
     * line. Carried by the lines round it, it went with the lock that swings in under it as much
     * as with the line it is drawn on, and parted from that line by more than its width (5.2 at
     * the middle drawing). It now stays where the key has it on the line, all the way along it */
    {
        static double dp[2 * 8192];
        static const float du[3] = {0.5f, 0.6667f, 0.8333f};
        b1u_ib_opts so = o;
        so.ease = B1U_IB_EVEN;
        char *ka = ib_double_key(0), *kb = ib_double_key(1);
        for (int c = 0; c < 3; c++) {
            char *mid = b1u_ib_pair(ka, strlen(ka), kb, strlen(kb), &so, du[c], &len, &st, err, sizeof err);
            int np = mid ? ib_line_near(mid, len, 75, 150.5, 4, dp, 8192) : 0, on = 0;
            double off = 0;
            for (int i = 0; i < np; i++)
                if (dp[2 * i] >= 110 && dp[2 * i] <= 290) off = fmax(off, fabs(dp[2 * i + 1] - 150.5)), on++;
            CHECK(mid && on > 0 && off < 0.25, "a contour drawn twice, at u = %.2f: the stroke on the line stays %.2f from where the key has it at worst", du[c], off);
            free(mid);
        }
        CHECK(st.paired == 3 && st.appearing == 1 && st.vanishing == 0, "and the stroke is the second key's alone: %d lines paired, %d only in the second key, %d only in the first", st.paired,
              st.appearing, st.vanishing);
        free(ka), free(kb);
    }
    /* a loop that moves down a line spacing and more (ib_nose_key), past a stroke only the second
     * key draws near where it was: the field leaves it short, and from there the nearest free
     * samples are the stroke's, so it switched at the middle drawing (the first key's loop held
     * still to it, the second's drawn from it on, 16 lower). Fitted from its own shape, which lays
     * on one place only, it pairs and moves: half way down at the middle drawing */
    {
        static double dp[2 * 8192];
        b1u_ib_opts so = o;
        so.ease = B1U_IB_EVEN;
        char *ka = ib_nose_key(0), *kb = ib_nose_key(1);
        char *mid = b1u_ib_pair(ka, strlen(ka), kb, strlen(kb), &so, 0.5f, &len, &st, err, sizeof err);
        int np = mid ? ib_line_near(mid, len, 194, 138, 4, dp, 8192) : 0;
        double lo = 1e9, hi = -1e9;
        for (int i = 0; i < np; i++) lo = fmin(lo, dp[2 * i + 1]), hi = fmax(hi, dp[2 * i + 1]);
        CHECK(mid && np > 0 && fabs(0.5 * (lo + hi) - 138) < 2, "a loop that moves 16 down past a stroke drawn where it was: at the middle drawing it spans y %.1f to %.1f (half way: 127 to 149)", lo,
              hi);
        CHECK(st.paired == 5 && st.appearing == 1 && st.vanishing == 0, "and it pairs: %d lines paired, %d only in the second key, %d only in the first", st.paired, st.appearing, st.vanishing);
        free(mid), free(ka), free(kb);
    }
    /* an eye squeezed shut, its line low (where the lower lid is), that opens to one whose heavy lid
     * ends short of the corners, well above the squeezed line: the whole lid moves, its ends nearly
     * as far as its middle, not hinged at the corners. What lies between the two lines tells it from
     * a line that moved whole: the iris is there in the open key, and nothing is in the shut one. So
     * it is a lid. The iris is uncovered as the lid comes up, the part of it past the lid's end too
     * (as that end passes), and never shows over the lid; shutting, the lid covers it. Taken as a
     * line that moved whole, the iris would show whole from the middle drawing on, over the lid. */
    {
        char *ka = ib_eye_key(3), *kb = ib_eye_key(4);
        b1u_ib_opts so = o;
        so.match = B1U_IB_MATCH_SHAPE;
        so.ease = B1U_IB_EVEN;
        static const struct {
            int open;
            float u;
            double lid; /* the top of the lid over the eye's middle: 155.5 squeezed, 136 open, blended */
        } cs[4] = {{1, 0.25f, 150.6}, {1, 0.5f, 145.75}, {0, 0.5f, 145.75}, {1, 0.04f, 154.65}};
        double iris_top[4] = {0, 0, 0, 0};
        for (int c = 0; c < 4; c++) {
            const char *a = cs[c].open ? ka : kb, *b = cs[c].open ? kb : ka;
            char *mid = b1u_ib_pair(a, strlen(a), b, strlen(b), &so, cs[c].u, &len, &st, err, sizeof err);
            double lid = 1e9, lidlen = 0, top = 1e9, above = -1e9, lx0 = 1e9, ly0 = 0, lx1 = -1e9, ly1 = 0;
            int niris = 0, nlid = 0, npast = 0;
            static double lxy[2 * 4096], cxy[2 * 4096];
            b1u_svg *s = mid ? b1u_svg_parse(mid, len, err, sizeof err) : NULL;
            if (s) {
                int ns = 0;
                b1u_svg_shape *sh = b1u_svg_shapes(s, &ns);
                for (int i = 0; i < ns; i++) {
                    double bx[6];
                    ib_extent(&sh[i], bx, 150, 160);
                    if (bx[0] < 120 || bx[2] > 190 || bx[1] < 115 || bx[3] > 168) continue; /* the left eye */
                    if (sh[i].stroke && sh[i].stroke_width > 2.8) { /* the lid: the longest heavy line */
                        ib_meas m;
                        ib_measure(&sh[i], &m);
                        if (m.len > lidlen) lidlen = m.len, lid = bx[5], nlid = ib_points(&sh[i], lxy, 4096);
                    }
                }
                for (int j = 0; j < nlid; j++) {
                    if (lxy[2 * j] < lx0) lx0 = lxy[2 * j], ly0 = lxy[2 * j + 1];
                    if (lxy[2 * j] > lx1) lx1 = lxy[2 * j], ly1 = lxy[2 * j + 1];
                }
                /* how far any of the iris, its outline or the pupil lies over the lid's top edge, or
                 * past an end of the lid, over that end */
                for (int i = 0; i < ns; i++) {
                    double bx[6];
                    ib_extent(&sh[i], bx, 150, 160);
                    if (bx[0] < 120 || bx[2] > 190 || bx[1] < 115 || bx[3] > 168) continue;
                    int iris = sh[i].fill && fabs(sh[i].fill_rgba[0] - 0xd9 / 255.0) < 0.02 && fabs(sh[i].fill_rgba[2] - 0xef / 255.0) < 0.02;
                    int rim = sh[i].stroke && fabs(sh[i].stroke_rgba[0] - 0x6a / 255.0) < 0.02 && fabs(sh[i].stroke_rgba[2] - 0x70 / 255.0) < 0.02;
                    int pupil = sh[i].fill && sh[i].fill_rgba[0] < 0.15 && sh[i].fill_rgba[2] < 0.17;
                    if (!iris && !rim && !pupil) continue;
                    if (iris) niris++, top = fmin(top, bx[1]);
                    int nc = ib_points(&sh[i], cxy, 4096);
                    for (int k = 0; k < nc && nlid; k++) {
                        double x = cxy[2 * k], y = cxy[2 * k + 1], over = 1e9;
                        if (x < lx0) over = ly0, npast++;
                        else if (x > lx1) over = ly1, npast++;
                        else
                            for (int j = 0; j < nlid; j++)
                                if (fabs(lxy[2 * j] - x) < 0.6) over = fmin(over, lxy[2 * j + 1]);
                        if (over < 1e8) above = fmax(above, over - 1.5 - y);
                    }
                }
                b1u_svg_shapes_free(sh, ns);
                b1u_svg_free(s);
            }
            iris_top[c] = top;
            CHECK(mid && fabs(lid - cs[c].lid) < 1.5, "a squeezed eye %s, its lid's ends free, at u = %.2f: the top of its lid at y %.1f (%.1f: that share of the way)",
                  cs[c].open ? "opening" : "shutting", cs[c].u, lid, cs[c].lid);
            if (cs[c].u > 0.1) CHECK(niris >= 1, "and the iris shows below the lid: %d pieces, its top at y %.1f", niris, top);
            CHECK(nlid > 0 && above <= 0.3, "and nothing of it shows over the lid, past the lid's end included: at most %.2f over it (%d points past the end)", above,
                  npast);
            free(mid);
        }
        CHECK(iris_top[0] > iris_top[1] + 2, "less of the iris at u = 0.25 than at 0.5: its top at y %.1f, then %.1f", iris_top[0], iris_top[1]);
        free(ka), free(kb);
    }
    /* an eye drawn open with its lid's end running on down round the iris, as heavy as the lid: the
     * heavy line is too thick to be a lid whole, and the lid is its upper edge. It shuts low, its
     * line further from the open lid than three pairing reaches (a head nodding as the eye shuts),
     * and the shut key shades the lid between the two lines (a shadow's edge drawn in colour, a
     * highlight filled near white), more of it than the open key has of its iris. What tells the
     * lid is that the open key draws its iris there in graphite and the shut key draws no line
     * there. So it is a lid: it comes down a share of the way at a time and covers the iris and the
     * heavy end round it as it goes, nothing of either over it, and the shut key's shading is no
     * part of the open eye, which the lid would uncover as it passed: it comes with the shut
     * drawing, at the middle drawing as a line one key has does. Opening, the lid uncovers the iris.
     * Taken as no lid, the open eye shrinks whole and the drawing changes at the middle. And a
     * pencil line in the open eye that runs near the shadow the shut key draws on the lid is no
     * part of it: the lid covers it too (paired with the shadow, it stood over the lid). */
    {
        char *k7 = ib_eye_key(7), *k8 = ib_eye_key(8), *k9 = ib_eye_key(9);
        b1u_ib_opts so = o;
        so.match = B1U_IB_MATCH_SHAPE;
        so.ease = B1U_IB_EVEN;
        const struct {
            const char *open;
            int shut;
            float u;
            double lid; /* the top of the lid over the eye's middle: 128 open, 157.5 shut, blended */
        } cs[7] = {{k7, 1, 0.25f, 135.4}, {k7, 1, 0.4f, 139.8},  {k7, 1, 0.5f, 142.75}, {k7, 0, 0.25f, 150.1},
                   {k7, 0, 0.5f, 142.75}, {k9, 1, 0.45f, 141.3}, {k9, 0, 0.6f, 139.8}};
        double iris_top[7] = {0, 0, 0, 0, 0, 0, 0};
        for (int c = 0; c < 7; c++) {
            const char *a = cs[c].shut ? cs[c].open : k8, *b = cs[c].shut ? k8 : cs[c].open;
            char *mid = b1u_ib_pair(a, strlen(a), b, strlen(b), &so, cs[c].u, &len, &st, err, sizeof err);
            double lid = 1e9, lidlen = 0, top = 1e9, above = -1e9;
            int nlid = 0, lidk = -1, nshade = 0;
            static double lxy[2 * 4096], cxy[2 * 4096];
            b1u_svg *s = mid ? b1u_svg_parse(mid, len, err, sizeof err) : NULL;
            if (s) {
                int ns = 0;
                b1u_svg_shape *sh = b1u_svg_shapes(s, &ns);
                for (int i = 0; i < ns; i++) {
                    double bx[6];
                    ib_extent(&sh[i], bx, 240, 250);
                    if (bx[0] < 215 || bx[2] > 275 || bx[1] < 115 || bx[3] > 166) continue; /* the right eye */
                    if (sh[i].stroke && sh[i].stroke_width > 2.8) { /* the lid: the longest heavy line */
                        ib_meas m;
                        ib_measure(&sh[i], &m);
                        if (m.len > lidlen) lidlen = m.len, lid = bx[5], lidk = i, nlid = ib_points(&sh[i], lxy, 4096);
                    }
                }
                /* how far the iris, its outline, the pupil, the heavy end round the iris or the
                 * pencil line lies over the lid's top edge; and whether the shut key's shadow is
                 * drawn */
                for (int i = 0; i < ns; i++) {
                    double bx[6];
                    ib_extent(&sh[i], bx, 240, 250);
                    if (i == lidk || bx[0] < 215 || bx[2] > 275 || bx[1] < 115 || bx[3] > 166) continue;
                    int iris = sh[i].fill && fabs(sh[i].fill_rgba[0] - 0xd9 / 255.0) < 0.02 && fabs(sh[i].fill_rgba[2] - 0xef / 255.0) < 0.02;
                    int rim = sh[i].stroke && fabs(sh[i].stroke_rgba[0] - 0x6a / 255.0) < 0.02 && fabs(sh[i].stroke_rgba[2] - 0x70 / 255.0) < 0.02;
                    int pupil = sh[i].fill && sh[i].fill_rgba[0] < 0.15 && sh[i].fill_rgba[2] < 0.17;
                    int curl = sh[i].stroke && sh[i].stroke_width > 2.8;
                    int shade = sh[i].stroke && fabs(sh[i].stroke_rgba[0] - 0x97 / 255.0) < 0.03 && fabs(sh[i].stroke_rgba[2] - 0xa1 / 255.0) < 0.03;
                    int pencil = cs[c].open == k9 && sh[i].stroke && !shade && bx[2] < 240; /* whatever colour it blends to */
                    nshade += shade;
                    if (!iris && !rim && !pupil && !curl && !pencil) continue;
                    if (iris) top = fmin(top, bx[1]);
                    int nc = ib_points(&sh[i], cxy, 4096);
                    for (int k = 0; k < nc && nlid; k++) {
                        double x = cxy[2 * k], y = cxy[2 * k + 1], over = 1e9;
                        for (int j = 0; j < nlid; j++)
                            if (fabs(lxy[2 * j] - x) < 0.6) over = fmin(over, lxy[2 * j + 1]);
                        if (over < 1e8) above = fmax(above, over - 1.5 - y);
                    }
                }
                b1u_svg_shapes_free(sh, ns);
                b1u_svg_free(s);
            }
            iris_top[c] = top;
            CHECK(mid && fabs(lid - cs[c].lid) < 1.5, "an eye whose lid's end runs round the iris %s, at u = %.2f: the top of its lid at y %.1f (%.1f: that share of the way)",
                  cs[c].shut ? "shutting" : "opening", cs[c].u, lid, cs[c].lid);
            CHECK(top < 1e8, "and the iris shows below the lid, its top at y %.1f", top);
            CHECK(nlid > 0 && above <= 0.3, "and nothing of the iris, the heavy end round it or a pencil line by it shows over the lid: at most %.2f over it",
                  above);
            if (cs[c].shut && cs[c].u < 0.5f) CHECK(nshade == 0, "and the lid uncovers none of the shut key's shading as it comes down: %d shadow lines drawn", nshade);
            free(mid);
        }
        CHECK(iris_top[0] + 2 < iris_top[2] && iris_top[3] > iris_top[4] + 2,
              "the lid covers the iris as it shuts and uncovers it as it opens: its top at y %.1f, then %.1f shutting; %.1f, then %.1f opening", iris_top[0],
              iris_top[2], iris_top[3], iris_top[4]);
        free(k7), free(k8), free(k9);
    }
    /* an eye the animator drew anew: squeezed shut in one key (a short heavy lid, the bottom of the
     * iris peeking under it), open in the next (a heavy lash line arching over the eye, the iris
     * looking aside, a heavy bar of a pupil, a lower lid). The two heavy lines are no lid (one spans
     * more than twice the other) and have no counterparts. Paired line by line, the squeezed lid
     * and the iris under it are pulled onto the open iris, and half way they make a broken iris
     * that crosses it. So each key's eye is drawn whole in its half of the move, where its key
     * drew it (the face holds still), and the eye changes at the middle drawing. Eyes that only
     * move stay paired. */
    {
        char *ka = ib_eye_key(5), *kb = ib_eye_key(6);
        b1u_ib_opts so = o;
        so.match = B1U_IB_MATCH_SHAPE;
        so.ease = B1U_IB_EVEN;
        static double ea[2 * 8192], eb[2 * 8192], em[2 * 8192];
        double la = 0, lb = 0;
        int na = ib_eye_lines(ka, strlen(ka), ea, 8192, &la), nb = ib_eye_lines(kb, strlen(kb), eb, 8192, &lb);
        static const float us[4] = {0.25f, 0.4f, 0.6f, 0.75f};
        for (int c = 0; c < 4; c++) {
            char *mid = b1u_ib_pair(ka, strlen(ka), kb, strlen(kb), &so, us[c], &len, &st, err, sizeof err);
            double lm = 0, off = 0, lk = us[c] < 0.5 ? la : lb;
            int nm = mid ? ib_eye_lines(mid, len, em, 8192, &lm) : 0, nk = us[c] < 0.5 ? na : nb;
            const double *ek = us[c] < 0.5 ? ea : eb;
            for (int i = 0; i < nm; i++) {
                double bd = 1e18;
                for (int j = 0; j < nk; j++) bd = fmin(bd, (em[2 * i] - ek[2 * j]) * (em[2 * i] - ek[2 * j]) + (em[2 * i + 1] - ek[2 * j + 1]) * (em[2 * i + 1] - ek[2 * j + 1]));
                off = fmax(off, sqrt(bd));
            }
            CHECK(mid && nm > 0 && off < 0.5 && fabs(lm / lk - 1) < 0.1, "an eye drawn anew, at u = %.2f: the %s key's eye, whole: its lines %.2f off it at worst, %.0f%% of its length",
                  us[c], us[c] < 0.5 ? "first" : "second", off, 100 * lm / lk);
            /* the curves written for the moved lines never double back (a hook at a turn) */
            int hooks = mid ? ib_hooks(mid, len) : -1;
            CHECK(hooks == 0, "and no curve in the drawing goes back along itself: %d do", hooks);
            free(mid);
        }
        CHECK(st.vanishing == 4 && st.appearing >= 8, "the squeezed eyes' lines are not paired across: %d lines only in the first key, %d only in the second", st.vanishing,
              st.appearing);
        free(ka), free(kb);
        for (int state = 5; state <= 6; state++) {
            char *ma = ib_eye_key_at(state, 0), *mb = ib_eye_key_at(state, 3);
            char *mid = b1u_ib_pair(ma, strlen(ma), mb, strlen(mb), &so, 0.5f, &len, &st, err, sizeof err);
            CHECK(mid && st.appearing == 0 && st.vanishing == 0 && st.paired == (state == 5 ? 15 : 19), "an eye %s that moves stays paired: %d lines paired, %d and %d in one key only",
                  state == 5 ? "squeezed" : "open", st.paired, st.vanishing, st.appearing);
            free(mid), free(ma), free(mb);
        }
    }
    /* a fold that the second key draws as two lines, broken in its turn (a tracer breaks lines
     * where it will), and moved 3 down. Snapped sample by sample, both its runs went onto one of
     * the two (they lie 4 apart), out along it and back, which the pairing rightly drops (a line
     * folded over itself): the fold was gone at the middle drawing, and the second key's two
     * pieces came in there, a line spacing's fraction off where they belong. Fitted again on its
     * own (refit_lines), it lies on both, and it moves down whole, one line all the way */
    {
        static double fx[2 * 8192], fe[2 * 160];
        static const double fbox[4] = {230, 190, 310, 220};
        static const float us[3] = {0.25f, 0.5f, 0.75f};
        b1u_ib_opts so = o;
        so.match = B1U_IB_MATCH_SHAPE;
        so.ease = B1U_IB_EVEN;
        char *ka = ib_fold_key(0, 3), *kb = ib_fold_key(1, 3);
        double lk = 0;
        int ne = ib_fold_pts(fe, 0);
        for (int i = 1; i < ne; i++) lk += hypot(fe[2 * i] - fe[2 * i - 2], fe[2 * i + 1] - fe[2 * i - 1]);
        for (int c = 0; c < 3; c++) {
            char *mid = b1u_ib_pair(ka, strlen(ka), kb, strlen(kb), &so, us[c], &len, &st, err, sizeof err);
            double lm = 0, off = 0;
            int nl = 0, nm = mid ? ib_box_lines(mid, len, fbox, fx, 8192, &lm, &nl) : 0;
            ib_fold_pts(fe, 3 * us[c]);
            for (int i = 0; i < nm; i++) off = fmax(off, ib_to_poly(fx[2 * i], fx[2 * i + 1], fe, ne));
            CHECK(mid && st.paired == 11 && st.vanishing == 0 && st.appearing == 0,
                  "a fold the other key draws as two lines pairs with both, at u = %.2f: %d lines paired, %d and %d in one key only", us[c], st.paired, st.vanishing,
                  st.appearing);
            CHECK(nl == 1 && off < 0.5 && fabs(lm / lk - 1) < 0.05, "and it moves whole, one line: %d drawn, %.2f off where it belongs at worst, %.0f%% of its length", nl,
                  off, 100 * lm / lk);
            free(mid);
        }
        free(ka), free(kb);
    }
    /* a mouth 14 lower in the second key, its corner turned up instead of down, in a drawing that
     * holds still. The lip pairs, and so did the corner: the field and the pairing laid the first
     * key's corner on the second's, and the in-betweens swung it round through the lip, a hook 7
     * to 9 off where it belongs. The corner turns over between the keys, so it is drawn anew
     * (unflip_runs): the lip moves down whole, the first key's corner on it till the middle
     * drawing and the second key's from there */
    {
        static double mx[2 * 8192];
        static const double mbox[4] = {170, 145, 230, 200};
        static const float us[5] = {0.25f, 0.4f, 0.5f, 0.6f, 0.75f};
        b1u_ib_opts so = o;
        so.match = B1U_IB_MATCH_SHAPE;
        so.ease = B1U_IB_EVEN;
        char *ka = ib_mouth_key(0), *kb = ib_mouth_key(1);
        for (int c = 0; c < 5; c++) {
            int second = us[c] >= 0.5f;
            double me[6], lm = 0, off = 0;
            ib_mouth_pts(me, second, 14 * us[c]);
            char *mid = b1u_ib_pair(ka, strlen(ka), kb, strlen(kb), &so, us[c], &len, &st, err, sizeof err);
            int nl = 0, nm = mid ? ib_box_lines(mid, len, mbox, mx, 8192, &lm, &nl) : 0, hooks = mid ? ib_hooks(mid, len) : -1;
            for (int i = 0; i < nm; i++) off = fmax(off, ib_to_poly(mx[2 * i], mx[2 * i + 1], me, 3));
            CHECK(mid && nm > 0 && nl >= 1 && nl <= (second ? 2 : 1) && off < 1 && fabs(lm / 60 - 1) < 0.05 && hooks == 0,
                  "a mouth that drops as its corner turns over moves whole, at u = %.2f: the %s key's, %.1f down: %d lines drawn, %.2f off it at worst, %.0f%% of "
                  "its length, %d curves go back",
                  us[c], second ? "second" : "first", 14 * us[c], nl, off, 100 * lm / 60, hooks);
            free(mid);
        }
        CHECK(st.paired == 11 && st.vanishing == 0 && st.appearing == 1, "and only its corner is drawn anew: %d lines paired, %d only in the first key, %d only in the second",
              st.paired, st.vanishing, st.appearing);
        free(ka), free(kb);
    }
    /* a ring the second key draws open (a C, the third of it on its right gone), 10 to the right,
     * in a drawing that holds still. Paired along the C, the ring's right side was pressed onto
     * the C's two ends and drawn closed across them, a D, up to the second key, where the bar
     * across the C's mouth went at once. Opened where it has no partner (and where it was pressed
     * onto the C's ends), the ring is the first key's, whole and closed, till the middle drawing,
     * and a C from there, its mouth on the right 60 degrees wide or more, closing in from the 300
     * degrees of the ring that pair to the second key's 240; on the ring, moved its share of the
     * 10, all the way */
    {
        static double rx[2 * 8192];
        static const double rbox[4] = {180, 155, 230, 195};
        static const float us[4] = {0.25f, 0.4f, 0.6f, 0.75f};
        b1u_ib_opts so = o;
        so.match = B1U_IB_MATCH_SHAPE;
        so.ease = B1U_IB_EVEN;
        char *ka = ib_ring_key(0), *kb = ib_ring_key(1);
        for (int c = 0; c < 4; c++) {
            int second = us[c] >= 0.5f;
            double re[2 * 49], lm = 0, off = 0, gap = M_PI, cx = 200 + 10 * us[c];
            int ne = ib_ring_pts(re, 0, 10 * us[c]);
            char *mid = b1u_ib_pair(ka, strlen(ka), kb, strlen(kb), &so, us[c], &len, &st, err, sizeof err);
            int nl = 0, nm = mid ? ib_box_lines(mid, len, rbox, rx, 8192, &lm, &nl) : 0, hooks = mid ? ib_hooks(mid, len) : -1;
            for (int i = 0; i < nm; i++) {
                off = fmax(off, ib_to_poly(rx[2 * i], rx[2 * i + 1], re, ne));
                gap = fmin(gap, fabs(atan2(rx[2 * i + 1] - 175, rx[2 * i] - cx)));
            }
            int shape = second ? gap > M_PI / 6 && lm > 0.95 * 16 * M_PI && lm < 20 * M_PI : fabs(lm / (24 * M_PI) - 1) < 0.05;
            CHECK(mid && nm > 0 && nl == 1 && off < 1 && shape && hooks == 0,
                  "a ring the second key opens, at u = %.2f: %s, %.1f to the right: %d lines drawn, %.2f off the ring at worst, %.0f degrees of it, its mouth %.0f "
                  "degrees wide, %d curves go back",
                  us[c], second ? "a C" : "the first key's ring", 10 * us[c], nl, off, lm / 12 * 180 / M_PI, 2 * gap * 180 / M_PI, hooks);
            free(mid);
        }
        CHECK(st.paired == 11 && st.vanishing == 0 && st.appearing == 0, "and it pairs with the C: %d lines paired, %d only in the first key, %d only in the second", st.paired,
              st.vanishing, st.appearing);
        free(ka), free(kb);
    }
    /* a line the second key draws in three pieces, the middle one a short bar just below it with
     * a leg down to the left (a Γ: ib_gamma_key). Most of the line's samples first landed on the
     * Γ, so the samples at the first piece's end, which the Γ's leg reaches across a gap, were
     * moved onto the leg; the Γ's own run then went (a stretch of the line pressed onto a few of
     * its points), and the moved ones were left on the leg alone, the line knotted where it ran
     * on to them and back. A sample moved onto the line most of it landed on goes back where it
     * was when it joins no run there a line spacing long: the line is drawn once, never going
     * back on itself, no longer than a gentle sag makes it */
    {
        char *ka = ib_gamma_key(0), *kb = ib_gamma_key(1);
        static const float gu[3] = {0.25f, 0.5f, 0.75f};
        b1u_ib_opts so = o;
        so.match = B1U_IB_MATCH_SHAPE;
        so.ease = B1U_IB_EVEN;
        for (int c = 0; c < 3; c++) {
            char *mid = b1u_ib_pair(ka, strlen(ka), kb, strlen(kb), &so, gu[c], &len, &st, err, sizeof err);
            double gl = 0, back = 0;
            int nl = mid ? ib_long_line(mid, len, 152, 184.5, &gl, &back) : 0;
            CHECK(mid && nl == 1 && back < 0.25 && gl < 1.06 * 36.5,
                  "a line the second key draws in pieces round a short stroke, at u = %.2f: drawn %d times, going back %.2f along itself at worst, %.1f long (%.1f "
                  "from end to end)",
                  gu[c], nl, back, gl, 36.5);
            free(mid);
        }
        CHECK(st.paired == 11, "and it pairs with the pieces: %d lines paired, %d only in the first key, %d only in the second", st.paired, st.vanishing,
              st.appearing);
        free(ka), free(kb);
    }
    /* a line the second key draws as two strokes joined end to end, moved 5 to the right, the
     * lower stroke bent. A line keeps to one partner, so the samples by the joint were moved onto
     * the upper stroke and pressed onto its end: the line was kinked there, and the start of the
     * lower stroke, drawn by nothing paired, came in at the middle drawing beside it. Laid along
     * both strokes through the joint, the line is one, where its share of the move puts it, all
     * the way */
    {
        static double jx[2 * 8192];
        static const double jbox[4] = {290, 130, 320, 240};
        static const float ju[3] = {0.25f, 0.5f, 0.75f};
        b1u_ib_opts so = o;
        so.match = B1U_IB_MATCH_SHAPE;
        so.ease = B1U_IB_EVEN;
        char *ka = ib_joint_key(0), *kb = ib_joint_key(1);
        for (int c = 0; c < 3; c++) {
            double je[2 * 19], lm = 0, off = 0;
            for (int i = 0; i < 19; i++) je[2 * i] = (1 - ju[c]) * ib_joint_x(0, i) + ju[c] * ib_joint_x(1, i), je[2 * i + 1] = 140 + 5 * i;
            char *mid = b1u_ib_pair(ka, strlen(ka), kb, strlen(kb), &so, ju[c], &len, &st, err, sizeof err);
            int nl = 0, nm = mid ? ib_box_lines(mid, len, jbox, jx, 8192, &lm, &nl) : 0;
            for (int i = 0; i < nm; i++) off = fmax(off, ib_to_poly(jx[2 * i], jx[2 * i + 1], je, 19));
            CHECK(mid && nl == 1 && off < 0.75 && fabs(lm / 90 - 1) < 0.03,
                  "a line the second key draws as two strokes end to end, at u = %.2f: %d lines drawn, %.2f off where it belongs at worst, %.0f%% of its length", ju[c],
                  nl, off, 100 * lm / 90);
            free(mid);
        }
        CHECK(st.paired == 11 && st.vanishing == 0 && st.appearing == 0, "and it pairs with both: %d lines paired, %d only in the first key, %d only in the second",
              st.paired, st.vanishing, st.appearing);
        free(ka), free(kb);
    }
    /* a line the second key's tracer breaks at a corner (the line under a jaw turning down the
     * side of the neck), the drawing moving to the left, the neck holding still (or moving 3 to the
     * right) and a collar's edge 3 beside it moving with the drawing. The field carried the neck's lower end (or the
     * whole neck) over onto the collar, which the collar's own line pairs with: the line's end
     * bent toward the collar and on past the neck's end, and the part of the neck it left, drawn
     * by nothing paired, came in at the middle drawing beside it. The run that is the collar's
     * goes, and the end it frees goes on down the neck (along the stroke it was on, or laid on the
     * neck's own stroke from the corner): one line, the neck where its share of the move puts it,
     * nothing coming in */
    {
        static double lp[2 * 8192];
        static const double nbox[4] = {326, 145, 348, 195}, nm[2][2] = {{-8, 0}, {-12, 3}};
        static const float nu[3] = {0.25f, 0.5f, 0.75f};
        b1u_ib_opts so = o;
        so.match = B1U_IB_MATCH_SHAPE;
        so.ease = B1U_IB_EVEN;
        for (int k = 0; k < 2; k++) {
            char *ka = ib_neck_key(0, nm[k][0], nm[k][1]), *kb = ib_neck_key(1, nm[k][0], nm[k][1]);
            for (int c = 0; c < 3; c++) {
                char *mid = b1u_ib_pair(ka, strlen(ka), kb, strlen(kb), &so, nu[c], &len, &st, err, sizeof err);
                double off = 0, low = 0, lb = 0, at = 332 + nu[c] * nm[k][1];
                int nb = 0, np = mid ? ib_line_near(mid, len, 350, 150, 1.5, lp, 8192) : 0;
                for (int i = 0; i < np; i++)
                    if (lp[2 * i + 1] > 160) off = fmax(off, fabs(lp[2 * i] - at)), low = fmax(low, lp[2 * i + 1]);
                if (mid) ib_box_lines(mid, len, nbox, lp, 8192, &lb, &nb);
                CHECK(mid && np > 0 && off < 0.75 && low < 186 && nb == 0,
                      "a line the second key breaks at a corner, the neck moving %.0f, its end carried onto a line beside it, at u = %.2f: the neck %.2f off x %.2f "
                      "at worst, down to y %.1f (it ends at 185); pieces beside it: %d",
                      nm[k][1], nu[c], off, at, low, nb);
                free(mid);
            }
            CHECK(st.paired == 12 && st.vanishing == 0 && st.appearing == 0,
                  "and it pairs with both strokes (the neck moving %.0f): %d lines paired, %d only in the first key, %d only in the second", nm[k][1], st.paired,
                  st.vanishing, st.appearing);
            free(ka), free(kb);
        }
    }
    /* a line the second key draws longer than the first, beside a line that holds still (which
     * holds the field there, so the first key's line rides to no farther than its own end): the
     * rest no line reached came in at the middle drawing as a piece of its own, the line stopping
     * short of it until then. The line's end now draws out along it, the evenly spaced share of
     * the way to the second key's end, one line and nothing coming in */
    {
        static double lp[2 * 8192];
        static const double lk[2][3] = {{8, 0, 25}, {10, 2, 15}}, lbox[4] = {296, 170, 312, 215};
        static const float lu[3] = {0.25f, 0.5f, 0.75f};
        b1u_ib_opts so = o;
        so.match = B1U_IB_MATCH_SHAPE;
        so.ease = B1U_IB_EVEN;
        for (int k = 0; k < 2; k++) {
            char *ka = ib_long_key(0, lk[k][0], lk[k][1], lk[k][2]), *kb = ib_long_key(1, lk[k][0], lk[k][1], lk[k][2]);
            for (int c = 0; c < 3; c++) {
                char *mid = b1u_ib_pair(ka, strlen(ka), kb, strlen(kb), &so, lu[c], &len, &st, err, sizeof err);
                double at = 300 + lu[c] * lk[k][1], end = 180 + lu[c] * lk[k][2], off = 0, low = 0, lb = 0;
                int nb = 0, np = mid ? ib_line_near(mid, len, at, 150, 1.5, lp, 8192) : 0;
                for (int i = 0; i < np; i++)
                    if (lp[2 * i + 1] > 150) off = fmax(off, fabs(lp[2 * i] - at)), low = fmax(low, lp[2 * i + 1]);
                if (mid) ib_box_lines(mid, len, lbox, lp, 8192, &lb, &nb);
                CHECK(mid && np > 0 && off < 0.75 && fabs(low - end) < 0.5 && nb == 0,
                      "a line drawn %.0f longer in the second key, at u = %.2f: it ends at y %.2f (its share of the way: %.2f), %.2f off x %.2f at worst; "
                      "pieces beside it: %d",
                      lk[k][2], lu[c], low, end, off, at, nb);
                free(mid);
            }
            CHECK(st.paired == 12 && st.vanishing == 0 && st.appearing == 0,
                  "and the longer line pairs whole (%.0f longer): %d lines paired, %d only in the first key, %d only in the second", lk[k][2], st.paired,
                  st.vanishing, st.appearing);
            free(ka), free(kb);
        }
    }
    /* a line the second key draws whole and the first as two dashes: the stretch between the
     * dashes' partners, which no line reached, came in at the middle drawing as a piece of its own
     * (the dashes holding still until then). The dashes' ends now draw out along the line to meet,
     * the gap closing by its share of the way: two pieces, nothing coming in */
    {
        static const double dk[2][2] = {{14, 0}, {20, 2}};
        static const float du[3] = {0.25f, 0.5f, 0.75f};
        b1u_ib_opts so = o;
        so.match = B1U_IB_MATCH_SHAPE;
        so.ease = B1U_IB_EVEN;
        for (int k = 0; k < 2; k++) {
            char *ka = ib_dash_key(0, dk[k][0], dk[k][1]), *kb = ib_dash_key(1, dk[k][0], dk[k][1]);
            for (int c = 0; c < 3; c++) {
                char *mid = b1u_ib_pair(ka, strlen(ka), kb, strlen(kb), &so, du[c], &len, &st, err, sizeof err);
                double at = 300 + du[c] * dk[k][1], box[4] = {at - 4, 125, at + 4, 205}, lo[4] = {0}, hi[4] = {0};
                double share = (1 - du[c]) * dk[k][0], top = 0, bot = 0;
                int np = mid ? ib_box_spans(mid, len, box, lo, hi, 4) : 0;
                for (int i = 0; i < np && i < 4; i++) {
                    if (lo[i] < 140) top = hi[i];
                    if (hi[i] > 190) bot = lo[i];
                }
                CHECK(mid && np == 2 && top > 0 && bot > 0 && fabs(bot - top - share) < 0.75,
                      "a line two dashes in the first key (a gap %.0f long), whole in the second, at u = %.2f: %d pieces, the gap from y %.2f to %.2f "
                      "(%.2f long, its share: %.2f)",
                      dk[k][0], du[c], np, top, bot, bot - top, share);
                free(mid);
            }
            CHECK(st.paired == 12 && st.vanishing == 0 && st.appearing == 0,
                  "and both dashes pair, nothing else (a gap %.0f long): %d lines paired, %d only in the first key, %d only in the second", dk[k][0], st.paired,
                  st.vanishing, st.appearing);
            free(ka), free(kb);
        }
    }
    /* an iris (a ring of four short strokes) that the second key breaks half a stroke round from
     * where the first does: each stroke of the first key lies half on one stroke of the second and
     * half on the next, keeps too short a run on either, and is too short to be fitted alone, so
     * the iris went out at the middle drawing as the second key's came in. Fitted as a group, the
     * strokes pair, and the iris is half way at the middle drawing, drawn once */
    {
        static const double dx[2] = {4, -5};
        b1u_ib_opts so = o;
        so.match = B1U_IB_MATCH_SHAPE;
        so.ease = B1U_IB_EVEN;
        for (int k = 0; k < 2; k++) {
            char *ka = ib_iris_key(0, dx[k]), *kb = ib_iris_key(1, dx[k]);
            char *mid = b1u_ib_pair(ka, strlen(ka), kb, strlen(kb), &so, 0.5f, &len, &st, err, sizeof err);
            static double xy[2 * 1024];
            double box[4] = {300, 190, 322, 210}, tl = 0, x0 = 1e9, x1 = -1e9, want = 310 + dx[k] / 2;
            int nl = 0, np = mid ? ib_box_lines(mid, len, box, xy, 1024, &tl, &nl) : 0;
            for (int i = 0; i < np; i++) x0 = fmin(x0, xy[2 * i]), x1 = fmax(x1, xy[2 * i]);
            CHECK(mid && nl == 4 && fabs((x0 + x1) / 2 - want) < 0.25,
                  "an iris the keys break differently, moved %.0f: at the middle drawing %d strokes, its middle at x %.2f (half way: %.2f)", dx[k], nl,
                  (x0 + x1) / 2, want);
            CHECK(st.paired == 14 && st.vanishing == 0 && st.appearing == 0,
                  "and its strokes pair as a group (moved %.0f): %d lines paired, %d only in the first key, %d only in the second", dx[k], st.paired,
                  st.vanishing, st.appearing);
            free(mid), free(ka), free(kb);
        }
    }
    /* tone (pencil shading: fills with no line, under the lines) in-betweened as areas, never as
     * lines: the patch the second key cuts in two turns into its two pieces as it rides the
     * drawing (none of it left unfilled near the second key), the tone only one key has shrinks
     * away evenly (or grows), the area goes from the first key's to the second's with no dip or
     * swell, and nothing changes at the middle drawing */
    {
        char *ka = ib_tone_key(0), *kb = ib_tone_key(1);
        ib_tone k0, k1, t[9];
        memset(&k0, 0, sizeof k0), memset(&k1, 0, sizeof k1), memset(t, 0, sizeof t);
        int ok = !ib_tone_measure(ka, 0, &k0) && !ib_tone_measure(kb, 1, &k1);
        static const double tu[9] = {0, 0.1, 0.25, 0.4, 0.5, 0.6, 0.75, 0.9, 1};
        double worst_all = 0, worst_low = 0, worst_left = 0, worst_right = 0, worst_cx = 0;
        int strip_ok = 1;
        char *mid = NULL;
        for (int q = 0; q < 9 && ok; q++) {
            char *svg = b1u_ib_pair(ka, strlen(ka), kb, strlen(kb), &o, (float)tu[q], &len, NULL, err, sizeof err);
            ok = !ib_tone_measure(svg, tu[q], &t[q]);
            if (q == 4) mid = svg;
            else free(svg);
            if (!ok) break;
            double u = tu[q];
            worst_all = fmax(worst_all, fabs(t[q].all - (k0.all + (k1.all - k0.all) * u)) / k0.all);
            worst_low = fmax(worst_low, fabs(t[q].low - (k0.low + (k1.low - k0.low) * u)) / k0.low);
            worst_left = fmax(worst_left, fabs(t[q].left - k0.left * (1 - u)) / k0.left);
            worst_right = fmax(worst_right, fabs(t[q].right - k1.right * u) / k1.right);
            worst_cx = fmax(worst_cx, fabs(t[q].low_cx - (k0.low_cx + (k1.low_cx - k0.low_cx) * u)));
            if (q > 0 && q < 8) strip_ok &= t[q].strip > 0.05 * k0.strip && t[q].strip < t[q - 1].strip * 1.1;
        }
        CHECK(ok, "tone keys in-betweened: %s", err);
        if (ok) {
            CHECK(worst_cx < 1.5, "the tone rides the drawing: the low patch's centre %.2f off its place at worst", worst_cx);
            CHECK(worst_all < 0.05 && worst_low < 0.04, "its area goes from one key's to the other's, no dip or swell: %.1f%% off at worst (%.1f%% the low patch)",
                  100 * worst_all, 100 * worst_low);
            CHECK(worst_left < 0.12 && worst_right < 0.12 && t[8].left < 0.05 * k0.left && t[0].right < 0.05 * k1.right,
                  "a patch only one key has shrinks away evenly, or grows: %.0f%% and %.0f%% off at worst", 100 * worst_left, 100 * worst_right);
            CHECK(strip_ok && t[4].strip > 0.3 * k0.strip && t[8].strip < 0.05 * k0.strip,
                  "and a thin strip far from any other tone too, never gone at once: %.0f at the middle drawing (%.0f in its key)", t[4].strip, k0.strip);
            double i0 = ib_tone_iou(&t[0], &k0), i1 = ib_tone_iou(&t[8], &k1);
            CHECK(i0 > 0.95 && i1 > 0.95, "at either end it is that key's tone: %.3f and %.3f of it the same", i0, i1);
            CHECK(t[4].low_rgb[0] > 0xb4 - 2 && t[4].low_rgb[0] < 0xb8 + 2 && t[4].low_rgb[2] > 0xbe - 2 && t[4].low_rgb[2] < 0xc2 + 2,
                  "in the keys' own greys, not faded: #%02x%02x%02x half way", (int)t[4].low_rgb[0], (int)t[4].low_rgb[1], (int)t[4].low_rgb[2]);
            char *again = b1u_ib_pair(ka, strlen(ka), kb, strlen(kb), &o, 0.5f, &len, NULL, err, sizeof err);
            CHECK(mid && again && strlen(mid) == strlen(again) && !memcmp(mid, again, strlen(mid)), "the same keys give the same tone, byte for byte");
            free(again);
        }
        for (int q = 0; q < 9; q++) free(t[q].mask);
        free(k0.mask), free(k1.mask), free(mid), free(ka), free(kb);
    }
    /* a warm highlight as light as the shading round it in the first key, the shading a level
     * darker in the second: the highlight keeps its cream and rides the drawing, the shading keeps
     * the keys' lavender (not tinted by the highlight across the body, as when a level's colour
     * was every tone's of it), and no paper shows between them */
    {
        char *ka = ib_warm_key(0), *kb = ib_warm_key(1);
        static const double wu[5] = {0, 0.25, 0.5, 0.75, 1};
        int ok = 1, tinted = 0, paper = 0;
        double worst_body = -1e9, worst_hc = 0, worst_ha = 0, worst_hx = 0;
        for (int q = 0; q < 5 && ok; q++) {
            char *svg = b1u_ib_pair(ka, strlen(ka), kb, strlen(kb), &o, (float)wu[q], &len, NULL, err, sizeof err);
            uint8_t *px = svg ? svg_draw(svg, 320, 200) : NULL;
            free(svg);
            if (!px) {
                ok = 0;
                break;
            }
            double dx = 20 * wu[q], nw = 0, sx = 0, sc[3] = {0, 0, 0}, nc = 0;
            for (int y = 0; y < 200; y++)
                for (int x = 0; x < 320; x++) {
                    const uint8_t *p = px + 3 * (y * 320 + x);
                    double w = (p[0] + p[1]) / 2.0 - p[2]; /* red and green over blue */
                    if (w > 15) nw++, sx += x;
                    if (x >= 78 + dx && x < 102 + dx && y >= 78 && y < 87) /* the highlight's middle */
                        for (int k = 0; k < 3; k++) sc[k] += p[k], nc += !k;
                    int body = x >= 61 + dx && x < 139 + dx && y >= 71 && y < 134, near = x >= 69 + dx && x < 111 + dx && y >= 69 && y < 96;
                    if (body && !near) tinted += w > -2, worst_body = fmax(worst_body, w);
                    paper += body && p[0] >= 250 && p[1] >= 250 && p[2] >= 250;
                }
            static const double cream[3] = {0xfb, 0xef, 0xd2};
            for (int k = 0; k < 3; k++) worst_hc = fmax(worst_hc, nc > 0 ? fabs(sc[k] / nc - cream[k]) : 255);
            worst_ha = fmax(worst_ha, fabs(nw - 450) / 450);
            worst_hx = fmax(worst_hx, nw > 0 ? fabs(sx / nw - (90 + dx)) : 99);
            free(px);
        }
        CHECK(ok, "warm-highlight keys in-betweened: %s", err);
        if (ok) {
            CHECK(!tinted, "the shading keeps the keys' lavender, not tinted by the highlight: %d pixels warmer, the warmest %.1f (the keys -5 and -9)", tinted,
                  worst_body);
            CHECK(worst_hc < 4 && worst_ha < 0.15 && worst_hx < 1.5, "the highlight keeps its cream and rides the drawing: %.1f off its colour, %.0f%% off its area, %.2f off its place at worst",
                  worst_hc, 100 * worst_ha, worst_hx);
            CHECK(!paper, "and no paper shows between the highlight and the shading: %d pixels", paper);
        }
        free(ka), free(kb);
    }
    rm_tree(dir);
    free(A), free(B);
}

/* a key traced in ink from cy_picture: a disc of 11 about (cx, cy) on a page of 120 x 80 */
static char *cy_key(double cx, double cy, size_t *len) {
    uint8_t *px = cy_picture(480, 320, 4 * cx, 4 * cy, 44);
    b1u_ntrace_opts o;
    b1u_ntrace_defaults(&o);
    o.mode = B1U_NTRACE_INK, o.enlarge = 0, o.zoom = 4;
    char *t = b1u_ntrace(px, 480, 320, &o, len, NULL);
    free(px);
    return t;
}

/* a drawing on its page of 120 x 80 at four times the size: the disc in it, in the page's units */
static int cy_drawn(const char *svg, size_t len, double *cx, double *cy, double *lo, double *hi, double *wide) {
    char err[256];
    b1u_svg *s = svg ? b1u_svg_parse(svg, len, err, sizeof err) : NULL;
    if (!s) return 0;
    uint8_t *px = calloc(480 * 320, 4);
    float m[6];
    b1u_svg_fit(s, 480, 320, 0, m);
    b1u_svg_render_rgba(s, px, 480, 320, m, 1);
    b1u_svg_free(s);
    int ok = cy_disc(px, 480, 320, cx, cy, lo, hi, wide);
    free(px);
    *cx /= 4, *cy /= 4, *lo /= 4, *hi /= 4, *wide /= 4;
    return ok;
}

static void test_inbetween_carry(void) {
    section("in-betweener: ink keys carried by the network's motion and traced again");
    char err[256] = "", dir[] = "/tmp/b1ucyXXXXXX", p[3][64], q[64];
    size_t la = 0, lb = 0, lc = 0, len = 0, n2 = 0;
    char *a = cy_key(38, 45, &la), *b = cy_key(53, 36, &lb), *c = cy_key(53, 36, &lc);
    double cx = 0, cy = 0, lo = 0, hi = 0, wide = 0;
    b1u_ib_opts o;
    b1u_ib_defaults(&o);
    CHECK(o.by == B1U_IB_BY_AUTO && !o.size && !o.threads, "ink keys are carried unless it is said otherwise");
    o.size = 480, o.ease = B1U_IB_EVEN;
    b1u_ib_stats st;
    char *t = a && b ? b1u_ib_pair(a, la, b, lb, &o, 0.4f, &len, &st, err, sizeof err) : NULL;
    CHECK(t && st.carried == 1 && st.drawings == 1 && !st.paired, "an in-between of two ink keys is carried: %s", err);
    CHECK(t && strstr(t, "40% of the way from the first key to the second: the nearer key, carried by the motion that RIFE 4.25 finds") && strstr(t, "ink tracer (no model)"),
          "and says how it was made: %.400s", t ? t : "");
    CHECK(t && !strncmp(t, "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"120\" height=\"80\" viewBox=\"0 0 120 80\">\n<!--", 90) && strstr(t, "<g id=\"lines\">"), "an ink drawing on the keys' page");
    CHECK(cy_drawn(t, len, &cx, &cy, &lo, &hi, &wide) && hypot(cx - 44, cy - 41.4) < 0.5 && lo > 10.4 && hi < 11.6 && fabs(wide - 1.25) < 0.35,
          "the disc is 0.4 of the way, round and in one whole line: %.2f, %.2f, %.2f to %.2f from its middle, %.2f wide", cx, cy, lo, hi, wide);
    o.by = B1U_IB_BY_CARRY, o.threads = 1;
    char *t1 = b1u_ib_pair(a, la, b, lb, &o, 0.4f, &n2, &st, err, sizeof err);
    CHECK(t && t1 && len == n2 && !memcmp(t, t1, len), "the same bytes on one thread");
    free(t), free(t1);
    o.by = B1U_IB_BY_LINES;
    t = b1u_ib_pair(a, la, b, lb, &o, 0.4f, &len, &st, err, sizeof err);
    CHECK(t && !st.carried && st.paired > 0 && !strstr(t, "RIFE"), "by lines when that is asked: %d lines paired", st.paired);
    free(t);
    /* three keys and what is between them, with a wind-up and an overshoot; the last two keys are the same */
    int ok = mkdtemp(dir) != NULL;
    b1u_ib_key keys[3] = {{p[0], 0, 0}, {p[1], 4, 0}, {p[2], 6, 0}};
    const char *text[3] = {a, b, c};
    size_t tn[3] = {la, lb, lc};
    for (int i = 0; i < 3; i++) snprintf(p[i], sizeof p[i], "%s/key%d.svg", dir, i + 1), b1u_write_file(p[i], text[i], tn[i]);
    b1u_ib_defaults(&o);
    CHECK(o.ground == 1, "drawings are laid over the still ground unless it is said otherwise");
    o.size = 480, o.on = 1, o.anticipation = 0.15f, o.ground = 0;
    ok = ok && !b1u_inbetween(keys, 3, &o, dir, &st, err, sizeof err);
    CHECK(ok && st.drawings == 7 && st.carried == 4 && st.frames == 7 && !st.laid, "three keys on ones: %d drawings, %d of them carried (%s)", st.drawings, st.carried, err);
    double back = 0;
    for (int i = 0; i < 7 && ok; i++) {
        snprintf(q, sizeof q, "%s/ib_%05d.svg", dir, i);
        t = ib_read(q, &len);
        int k = i == 0 ? 0 : i == 4 ? 1 : i == 6 ? 2 : -1;
        if (k >= 0) CHECK(t && len == tn[k] && !memcmp(t, text[k], len), "frame %d is key %d as it was", i, k + 1);
        else {
            int f = cy_drawn(t, len, &cx, &cy, &lo, &hi, &wide);
            double u = (cx - 38) / 15, w = (45 - cy) / 9;
            if (u < back) back = u;
            CHECK(f && fabs(u - w) * 15 < 0.8 && lo > 10.4 && hi < 11.6, "frame %d: the disc whole and on its way, %.2f of it (%.2f)", i, u, w);
            if (i == 5) CHECK(f && fabs(u - 1) * 15 < 0.15 && strstr(t, "50% of the way from key 2 to key 3"), "between two keys that are the same it stays: %.3f", u);
        }
        free(t);
    }
    CHECK(back < -0.05 && back > -0.2, "it goes back first: %.2f", back);
    if (ok) {
        snprintf(q, sizeof q, "%s/frames.txt", dir);
        t = ib_read(q, &len);
        CHECK(t && strstr(t, "3 keys, 7 drawings on ones") && strstr(t, "0.1250 ib_00003.svg"), "and the list of frames");
        free(t);
    }
    /* the same laid over what stands still in the keys: the wall is the same in all, the disc each drawing's own */
    uint8_t *was[7] = {0}, *over[7] = {0};
    for (int k = 0; k < 2 && ok; k++) {
        o.ground = k;
        if (k) ok = !b1u_inbetween(keys, 3, &o, dir, &st, err, sizeof err);
        for (int i = 0; i < 7 && ok; i++) {
            snprintf(q, sizeof q, "%s/ib_%05d.svg", dir, i);
            t = ib_read(q, &len);
            ok = t && (k == !strstr(t, "<g id=\"ground\">")) == 0 && ((k ? over : was)[i] = svg_draw(t, 480, 320)) != NULL;
            free(t);
        }
    }
    CHECK(ok && st.laid == 7 && st.ground > 0.6f, "over the ground: %d of the drawings, %.2f of the picture (%s)", st.laid, (double)st.ground, err);
    long still = 0, moved = 0, before = 0, own = 0, gone = 0;
    for (int i = 0; i < 7 && ok; i++)
        for (int y = 0; y < 320; y++)
            for (int x = 0; x < 480; x++) { /* the disc's way: from 38, 45 to 53, 36, 11 round, and a little back */
                double u = (x + 0.5) / 4, v = (y + 0.5) / 4, s = ((u - 38) * 15 - (v - 45) * 9) / 306, to = hypot(u - 38 - 15 * s, v - 45 + 9 * s);
                const uint8_t *p = svg_px(over[i], 480, x, y), *r = svg_px(was[i], 480, x, y);
                if (to > 19 || s < -1.5 || s > 2.3) still++, moved += memcmp(p, svg_px(over[0], 480, x, y), 3) != 0, before += memcmp(r, svg_px(was[0], 480, x, y), 3) != 0;
                else if (r[0] > 200 && r[1] < 90) { /* red all round, and red still */
                    int red = 1;
                    for (int g = y - 2; g <= y + 2; g++)
                        for (int f = x - 2; f <= x + 2; f++) red &= svg_px(was[i], 480, f, g)[0] > 200 && svg_px(was[i], 480, f, g)[1] < 90;
                    own += red, gone += red && (abs(p[0] - r[0]) > 40 || abs(p[1] - r[1]) > 40);
                }
            }
    CHECK(ok && still > 400000 && !moved && before > 1000, "the wall is the same in all: %ld places of %ld differ, before it was %ld", moved, still, before);
    CHECK(ok && own > 15000 && !gone, "and the disc is whole: %ld places of its red, %ld gone", own, gone);
    for (int i = 0; i < 7; i++) free(was[i]), free(over[i]);
    rm_tree(dir);
    /* line art: by lines unless it is said otherwise */
    char *ka = ib_pendulum(0), *kb = ib_pendulum(12);
    b1u_ib_defaults(&o);
    o.size = 800;
    t = b1u_ib_pair(ka, strlen(ka), kb, strlen(kb), &o, 0.5f, &len, &st, err, sizeof err);
    CHECK(t && !st.carried && st.paired > 0, "keys that are not the ink tracer's go by lines");
    free(t);
    o.by = B1U_IB_BY_CARRY;
    t = b1u_ib_pair(ka, strlen(ka), kb, strlen(kb), &o, 0.5f, &len, &st, err, sizeof err);
    CHECK(t && st.carried == 1 && strstr(t, "RIFE 4.25") && !strstr(t, "<g id=\"blacks\">"), "or are carried, and traced as line art: %s", err);
    free(t), free(ka), free(kb), free(a), free(b), free(c);
}

/* the in-betweener's moves: which line goes where, and what is drawn on the way */
static void test_inbetween_moves(void) {
    section("in-betweener: which line goes where, and what is drawn on the way");
    char err[256] = "", *f[21];
    b1u_ib_stats st;
    b1u_ib_opts so;
    size_t len;
    static const double page[4] = {0, 0, 400, 300};
    b1u_ib_defaults(&so);
    so.by = B1U_IB_BY_LINES;
    so.match = B1U_IB_MATCH_SHAPE;
    so.ease = B1U_IB_EVEN;
    /* a head that nods (ib_nod_key), and one that comes up again, further: the brows are then drawn
     * among the teeth of the fringe in the one key and clear of them in the other, and seen from the
     * first of the two alone they belong to the hair */
    for (int c = 0; c < 3; c++) {
        static const double dys[3] = {14, -14, -22};
        double dy = dys[c], from = dy < 0 ? -dy : 0;
        char *ka = ib_nod_key(from), *kb = ib_nod_key(from + dy);
        int ok = ib_move(ka, kb, 4, f, &st, err, sizeof err);
        CHECK(ok && st.paired == 27 && !st.vanishing && !st.appearing, "a face that slides %.0f %s inside a head that holds still: every line pairs: %d, %d only in the first key, %d only in the second %s",
              fabs(dy), dy < 0 ? "up" : "down", st.paired, st.vanishing, st.appearing, err);
        for (int i = 1; i < 4; i++) {
            double at[2] = {0, 0}, am[2] = {0, 0};
            char *want = ib_nod_key(from + dy * i / 4);
            double off = ib_stray(f[i], want, page, at), miss = ib_stray(want, f[i], page, am);
            CHECK(ok && off < 1 && miss < 1, "and at %d/4 of it a line is %.2f off where it belongs at worst (at %.0f, %.0f), and %.2f of none (at %.0f, %.0f)", i, off, at[0], at[1], miss, am[0], am[1]);
            free(want);
        }
        ib_move_free(f, 4);
        free(ka), free(kb);
    }
    /* creases */
    for (int n = 2; n <= 4; n++)
        for (int dy = -9; dy <= 9; dy += 3) {
            if (!dy) continue;
            char *ka = ib_crease_key(n, 0), *kb = ib_crease_key(n, dy), *want = ib_crease_key(n, 0.5 * dy);
            char *mid = b1u_ib_pair(ka, strlen(ka), kb, strlen(kb), &so, 0.5f, &len, &st, err, sizeof err);
            double off = ib_stray(mid, want, page, NULL), miss = ib_stray(want, mid, page, NULL);
            CHECK(mid && off < 1 && miss < 1, "%d creases 9 apart that move %d down: half way a line %.2f off where it belongs at worst, and %.2f of none (%d paired, %d and %d in one key only)", n, dy, off, miss, st.paired,
                  st.vanishing, st.appearing);
            free(ka), free(kb), free(mid), free(want);
        }
    /* a line that parts: the second key has two lines for it, one 14 below the other. Drawn as one
     * line all the way, it was drawn across from the one to the other up to the key, where that
     * bridge went at once. It is whole in the first key's half, and the two from the middle on */
    {
        static const double all[4] = {240, 160, 400, 215};
        static double xy[2 * 8192];
        char *ka = ib_part_key(0, 14), *kb = ib_part_key(1, 14);
        int ok = ib_move(ka, kb, 20, f, &st, err, sizeof err);
        for (int c = 0; c < 5; c++) {
            static const int at[5] = {5, 9, 10, 15, 19};
            double u = at[c] / 20.0, l = 0;
            char *want = ib_part_key(1, 14 * u);
            int nl = 0, np = ok ? ib_box_lines(f[at[c]], strlen(f[at[c]]), all, xy, 8192, &l, &nl) : 0;
            double off = ib_stray(f[at[c]], want, all, NULL), miss = ib_stray(want, f[at[c]], all, NULL);
            if (u < 0.5) CHECK(ok && np > 0 && nl == 1 && l > 138 && l < 146, "a line the second key has two for, 14 apart, at u = %.2f: %d drawn, %.1f long (it was 140) %s", u, nl, l, err);
            else CHECK(ok && off < 1 && miss < 1.5, "and at u = %.2f the two, each on its way: %.2f off at worst, and %.2f of none", u, off, miss);
            free(want);
        }
        ib_move_free(f, 20);
        free(ka), free(kb);
    }
    /* a stretch of a line that the second key lacks: the line is whole in the first key's half, and
     * breaks there at the middle drawing, its two parts drawing back to the second key's ends (it was
     * drawn whole up to the key) */
    for (int g = 0; g < 2; g++) {
        static const double all[4] = {290, 120, 312, 210};
        double gap = g ? 20 : 14, dx = g ? 2 : 0;
        char *ka = ib_dash_key(1, gap, dx), *kb = ib_dash_key(0, gap, dx);
        int ok = ib_move(ka, kb, 20, f, &st, err, sizeof err);
        for (int c = 0; c < 4; c++) {
            static const int at[4] = {5, 9, 12, 19};
            double u = at[c] / 20.0, lim = u < 0.5 ? 1 : 2 + (1 - u) * gap / 2;
            char *want = u < 0.5 ? ib_dash_key(1, gap, dx * (1 - u)) : ib_dash_key(0, gap, 0);
            double off = ib_stray(f[at[c]], want, all, NULL), miss = ib_stray(want, f[at[c]], all, NULL);
            CHECK(ok && off < lim && miss < 1, "a line the second key has in two dashes (a gap %.0f long), at u = %.2f: %s, %.2f off it at worst (%.2f), and %.2f of none", gap, u, u < 0.5 ? "whole" : "the two",
                  off, lim, miss);
            free(want);
        }
        ib_move_free(f, 20);
        free(ka), free(kb);
    }
    /* a line the second key draws in two weights: each half goes to its own */
    {
        char *ka = ib_brow_key(0), *kb = ib_brow_key(1);
        int ok = ib_move(ka, kb, 20, f, &st, err, sizeof err);
        for (int c = 0; c < 2; c++) {
            int i = c ? 19 : 10;
            double u = i / 20.0, y = 180 + 6 * u, w[2] = {0, 0}, g[2] = {0, 0};
            int both = ok && (ib_look_at(f[i], 306, y, 6, &w[0], &g[0]) & ib_look_at(f[i], 354, y, 6, &w[1], &g[1]));
            CHECK(both && fabs(w[0] - (2 + 2 * u)) < 0.15 && fabs(w[1] - (2 - 0.5 * u)) < 0.15, "a brow the second key draws half heavy, half light, at u = %.2f: %.2f wide on the left, %.2f on the right (%.2f and %.2f)", u,
                  w[0], w[1], 2 + 2 * u, 2 - 0.5 * u);
            CHECK(both && fabs(g[0] - (80 - 64 * u)) < 12 && fabs(g[1] - (80 + 64 * u)) < 12, "and as dark: %.0f and %.0f (%.0f and %.0f)", g[0], g[1], 80 - 64 * u, 80 + 64 * u);
        }
        ib_move_free(f, 20);
        free(ka), free(kb);
    }
    /* a line a little longer in the second key gets there with it, not at once at the key */
    for (int c = 0; c < 2; c++) {
        double extra = c ? 2.5 : 1.5;
        char *ka = ib_long_key(0, 8, 0, extra), *kb = ib_long_key(1, 8, 0, extra), *mid = b1u_ib_pair(ka, strlen(ka), kb, strlen(kb), &so, 0.95f, &len, &st, err, sizeof err);
        double box[4] = {296, 100, 304, 215}, lo[4] = {0}, hi[4] = {0};
        int np = mid ? ib_box_spans(mid, len, box, lo, hi, 4) : 0;
        CHECK(mid && np == 1 && fabs(hi[0] - 180 - 0.95 * extra) < 0.4, "a line %.1f longer in the second key: at u = 0.95 it ends at y %.2f (%.2f)", extra, hi[0], 180 + 0.95 * extra);
        free(ka), free(kb), free(mid);
    }
    /* eyes that open from half open, and that shut to it: one iris all the way, under the lid. The half-open
     * key's is cut off along the lid, and may be drawn in other strokes; it may look aside on the way,
     * and the lower lid holds still. The strokes were paired one by one, each with whatever lay near */
    for (int c = 0; c < 16; c++) {
        static const struct {
            const char *what;
            int half, open;
            double from, to;
        } ey[8] = {{"an iris outlined, dark, and stopping at the lid in the half-open key", 1, 0, 2, 2},
                   {"an iris in a dark ring", 3, 3, 2, 2},
                   {"an iris in a dark ring that stops at the lid in the half-open key", 1, 3, 2, 2},
                   {"an iris that looks aside", 0, 0, -7, 7},
                   {"one that looks aside, dark, and stopping at the lid in the half-open key", 1, 0, -7, 7},
                   {"one in a dark ring that looks aside", 3, 3, -7, 7},
                   {"an iris that is a tone", 2, 2, 2, 2},
                   {"one that is a tone and looks aside", 2, 2, -7, 7}};
        static const double eyes[2][4] = {{125, 122, 183, 166}, {217, 122, 275, 166}};
        int k = c / 2, shuts = c % 2, worst_n = 0;
        double worst = 0, at[2] = {0, 0}, wu = 0, hw = ey[k].half ? 2.3 : 1.5, ow = ey[k].open ? 2.3 : 1.5;
        char *ka = shuts ? ib_lid_key(130, ey[k].open, ey[k].from) : ib_lid_key(141, ey[k].half, ey[k].from);
        char *kb = shuts ? ib_lid_key(141, ey[k].half, ey[k].to) : ib_lid_key(130, ey[k].open, ey[k].to);
        int ok = ib_move(ka, kb, 10, f, &st, err, sizeof err);
        for (int i = 1; i < 10 && ok; i += 2) {
            double u = i / 10.0, look = ey[k].from + (ey[k].to - ey[k].from) * u;
            char *want = ib_lid_key(shuts ? 130 + 11 * u : 141 - 11 * u, (u < 0.5) == shuts ? ey[k].open : ey[k].half, look);
            for (int e = 0; e < 2; e++) {
                double p[2] = {0, 0}, q[2] = {0, 0}, off = ib_stray(f[i], want, eyes[e], p), miss = ib_stray(want, f[i], eyes[e], q);
                int n = ib_unlike(f[i], want, eyes[e]) + ib_unlike(want, f[i], eyes[e]);
                if (fmax(off, miss) > worst) worst = fmax(off, miss), at[0] = off > miss ? p[0] : q[0], at[1] = off > miss ? p[1] : q[1], wu = u;
                if (n > worst_n) worst_n = n;
            }
            free(want);
        }
        CHECK(ok && worst < 0.8 && worst_n < 14, "%s, as the eye %s: a line %.2f off the one an eye has there at worst (at u = %.1f, near %.0f, %.0f), %d pixels unlike it %s", ey[k].what,
              shuts ? "shuts to half open" : "opens", worst, wu, at[0], at[1], worst_n, err);
        if (ey[k].half == 1 && ey[k].open != 1) {
            /* the one iris that is drawn has each key's look at that key */
            double look = shuts ? ey[k].from + 0.9 * (ey[k].to - ey[k].from) : ey[k].from + 0.1 * (ey[k].to - ey[k].from), w = 0, g = 0, wt = hw + 0.1 * (ow - hw), sh = 56 + 0.1 * (ey[k].open ? 0 : 48);
            int got = ok && ib_look_at(f[shuts ? 9 : 1], 155 + look + (look < 0 ? 9 : -9), 148, 2, &w, &g);
            CHECK(got && fabs(w - wt) < 0.1 && fabs(g - sh) < 6, "and by the half-open key it is drawn nearly as that key has it: %.2f wide, shade %.0f (%.2f, %.0f)", w, g, wt, sh);
        }
        ib_move_free(f, 10);
        free(ka), free(kb);
    }
    /* and eyes that look aside under a lid that stays where it is: the iris slides under it, whole, cut
     * where the lid is in each drawing; lid, lash and lower lid hold still. Iris and pupil were torn from
     * the lids they touch and from each other, or took the lid along */
    for (int c = 0; c < 18; c++) {
        static const struct {
            const char *what;
            double lid;
            int how;
            double look;
        } gl[9] = {{"an iris outlined, under an open lid", 130, 0, 7},
                   {"one in a dark ring, as far aside as it goes", 130, 1, 10},
                   {"one that is a tone", 130, 2, 7},
                   {"an iris outlined, under a lid half open", 141, 0, 7},
                   {"one in a dark ring that stops at the lid", 141, 1, 7},
                   {"one as far aside as it goes", 141, 1, 10},
                   {"one that is a tone", 141, 2, 7},
                   {"an iris and a pupil, both cut by the lid", 145, 5, 7},
                   {"an iris outlined, a little aside", 137, 0, 4}};
        static const double eyes[2][4] = {{122, 122, 188, 166}, {212, 122, 278, 166}};
        int k = c / 2, worst_n = 0;
        double look = c % 2 ? -gl[k].look : gl[k].look, worst = 0, at[2] = {0, 0}, wu = 0;
        char *ka = ib_lid_key(gl[k].lid, gl[k].how, -look), *kb = ib_lid_key(gl[k].lid, gl[k].how, look);
        int ok = ib_move(ka, kb, 10, f, &st, err, sizeof err);
        for (int i = 1; i < 10 && ok; i += 4) {
            double u = i / 10.0;
            char *want = ib_lid_key(gl[k].lid, gl[k].how, look * (2 * u - 1));
            for (int e = 0; e < 2; e++) {
                double p[2] = {0, 0}, q[2] = {0, 0}, off = ib_stray(f[i], want, eyes[e], p), miss = ib_stray(want, f[i], eyes[e], q);
                int n = ib_unlike(f[i], want, eyes[e]) + ib_unlike(want, f[i], eyes[e]);
                if (fmax(off, miss) > worst) worst = fmax(off, miss), at[0] = off > miss ? p[0] : q[0], at[1] = off > miss ? p[1] : q[1], wu = u;
                if (n > worst_n) worst_n = n;
            }
            free(want);
        }
        CHECK(ok && !st.vanishing && !st.appearing && worst < 1.5 && worst_n < 5,
              "%s, that looks %s under it: a line %.2f off the one an eye has there at worst (at u = %.1f, near %.0f, %.0f), %d pixels unlike it (%d lines in one key alone) %s", gl[k].what,
              look > 0 ? "right" : "left", worst, wu, at[0], at[1], worst_n, st.vanishing + st.appearing, err);
        ib_move_free(f, 10);
        free(ka), free(kb);
    }
    /* a heavy brow that comes down past a short stroke only the first key has: the stroke goes with it
     * to the middle, as thin as it is, and is gone from there (it was drawn into the brow, thicker
     * and thicker) */
    {
        static const double all[4] = {290, 130, 390, 180};
        static double xy[2 * 8192];
        char *ka = ib_side_key(0, 0, 0), *kb = ib_side_key(0, 1, 1);
        int ok = ib_move(ka, kb, 20, f, &st, err, sizeof err);
        for (int c = 0; c < 4; c++) {
            static const int at[4] = {5, 9, 11, 18};
            const char *d = f[at[c]];
            double u = at[c] / 20.0, y = 145 + 12 * u, l = 0, w = 0, g = 0, bw = 0, bg = 0;
            char *want = ib_side_key(0, 1, u);
            int nl = 0, np = d ? ib_box_lines(d, strlen(d), all, xy, 8192, &l, &nl) : 0;
            int brow = ib_look_at(d, 340, y, 2, &bw, &bg), lone = ib_look_at(d, 339, y + 9, 3.5, &w, &g);
            double miss = ib_stray(want, d, all, NULL);
            CHECK(ok && np > 0 && brow && fabs(bw - 4.5) < 0.05 && miss < 0.8 && nl == (u < 0.5 ? 2 : 1) && lone == (u < 0.5) && (!lone || fabs(w - 2) < 0.05),
                  "a brow that comes down past a stroke the second key lacks, at u = %.2f: %d lines, the brow %.2f wide and %.2f off at worst, the stroke %.2f wide", u, nl, bw, miss, w);
            free(want);
        }
        ib_move_free(f, 20);
        free(ka), free(kb);
    }
    /* what else a line can do beside others: one in the open that the second key lacks is drawn where it
     * is, whole, in the first key's half and not after it; a line that turns off at its end, which the
     * second key has as two, keeps its corner; one that runs up to another and stops short of it in the
     * second key draws back from it on the way */
    for (int k = 1; k < 4; k++) {
        static const double all[4] = {290, 120, 390, 210};
        static const char *what[3] = {"a stroke in the open that the second key lacks", "a line that turns off at its end, two lines in the second key",
                                      "a line that runs up to another, and short of it in the second key"};
        char *ka = ib_side_key(k, 0, 0), *kb = ib_side_key(k, 1, 1);
        int ok = ib_move(ka, kb, 20, f, &st, err, sizeof err);
        for (int c = 0; c < 3; c++) {
            static const int at[3] = {5, 9, 15};
            double u = at[c] / 20.0;
            char *want = ib_side_key(k, k == 1 && u > 0.5, u);
            double off = ib_stray(f[at[c]], want, all, NULL), miss = ib_stray(want, f[at[c]], all, NULL);
            CHECK(ok && off < 0.7 && miss < 0.7, "%s, at u = %.2f: %.2f off at worst, and %.2f of none", what[k - 1], u, off, miss);
            free(want);
        }
        ib_move_free(f, 20);
        free(ka), free(kb);
    }
}

/* with arguments, only the tests whose names have one of them in it: ./bin/b1u-test flow carry */
static int wanted(const char *name, int argc, char **argv) {
    for (int i = 1; i < argc; i++)
        if (strstr(name, argv[i])) return 1;
    return argc < 2;
}
#define RUN(f) \
    do { \
        if (wanted(#f, argc, argv)) f(); \
    } while (0)

int main(int argc, char **argv) {
    double t0 = b1u_now_ms();
    use_test_font();
    RUN(test_core);
    RUN(test_codecs);
    RUN(test_asm);
    RUN(test_ops);
    RUN(test_memory_ops);
    RUN(test_scene);
    RUN(test_thread_invariance);
    RUN(test_quantum);
    RUN(test_audio);
    RUN(test_choreo);
    RUN(test_solo);
    RUN(test_paint);
    RUN(test_tensors);
    RUN(test_params_snapshot);
    RUN(test_trace);
    RUN(test_finish);
    RUN(test_smears);
    RUN(test_worlds);
    RUN(test_characters);
    RUN(test_conversation);
    RUN(test_robots);
    RUN(test_weapons);
    RUN(test_backview);
    RUN(test_svg);
    RUN(test_svg_groups);
    RUN(test_svg_structure);
    RUN(test_svg_hairlines);
    RUN(test_svg_coverage);
    RUN(test_svg_tiles);
    RUN(test_svg_blend);
    RUN(test_svg_hair_edges);
    RUN(test_svg_layers);
    RUN(test_svg_layer_bounds);
    RUN(test_svg_text);
    RUN(test_vscene);
    RUN(test_ntrace);
    RUN(test_enlarge);
    RUN(test_flow);
    RUN(test_cut);
    RUN(test_rows_full);
    RUN(test_ground_alike);
    RUN(test_ground);
    RUN(test_carry);
    RUN(test_ntrace_ink);
    RUN(test_ntrace_soft);
    RUN(test_inbetween);
    RUN(test_inbetween_moves);
    RUN(test_inbetween_carry);
    RUN(test_game);
    RUN(test_synth);
    RUN(test_ffi);
    RUN(test_concurrency);
    drop_test_font();
    fprintf(stderr, "\n%d checks passed, %d failed (%.1f s)\n", g_pass, g_fail, (b1u_now_ms() - t0) / 1000.0);
    return g_fail ? 1 : 0;
}
