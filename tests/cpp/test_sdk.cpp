// C++ SDK tests: what a C++ host (a game engine) relies on.
#include "b1u/b1u.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <unistd.h>

static int g_pass = 0, g_fail = 0;
#define CHECK(c, ...)                                                    \
    do {                                                                 \
        if (c) g_pass++;                                                 \
        else {                                                           \
            g_fail++;                                                    \
            std::fprintf(stderr, "  FAIL %s:%d: ", __FILE__, __LINE__);  \
            std::fprintf(stderr, __VA_ARGS__);                           \
            std::fputc('\n', stderr);                                    \
        }                                                                \
    } while (0)

static std::string tmpdir() {
    const char *t = std::getenv("TMPDIR");
    return std::string(t ? t : "/tmp") + "/b1u-cpp-" + std::to_string((int)getpid());
}

static void write_png(const std::string &path, const std::vector<uint8_t> &rgb, int w, int h) {
    b1u_buf b;
    b1u_buf_init(&b);
    b1u_png_encode(rgb.data(), w, h, 3, 6, nullptr, 0, &b);
    b1u_write_file(path.c_str(), b.data, b.len);
    b1u_buf_free(&b);
}

int main() {
    const int W = 160, H = 90;
    std::fprintf(stderr, "[C++ SDK: RAII, errors as exceptions, determinism, corpus + synth]\n");

    // the same frame from 1 and 4 threads, through the SDK, is bit-identical
    {
        b1u::engine a(W, H, 1), b(W, H, 4);
        a.prompt("a forest path with stone ruins", 7);
        b.prompt("a forest path with stone ruins", 7);
        auto fa = a.render(1.0f, 30), fb = b.render(1.0f, 30);
        CHECK(fa.size() == (size_t)W * H * 3, "frame size %zu", fa.size());
        CHECK(b1u::sha256(fa) == b1u::sha256(fb), "1 vs 4 threads differ");
        // the still at t is the frame on the scene's own timeline (this scene: 24 fps)
        CHECK(a.frame_at(1.0f) == 24, "frame_at(1) = %d", a.frame_at(1.0f));
        CHECK(b1u::sha256(a.render(1.0f)) == b1u::sha256(a.render(1.0f, 24)), "render(t) is not the frame at t");
    }
    // failures become exceptions
    {
        bool threw = false;
        try {
            b1u::engine bad(4, 4);
        } catch (const b1u::error &) {
            threw = true;
        }
        CHECK(threw, "an invalid engine size did not throw");
        threw = false;
        try {
            b1u::pack missing("/nonexistent/corpus.b1w");
        } catch (const b1u::error &) {
            threw = true;
        }
        CHECK(threw, "a missing pack did not throw");
    }
    // ownership moves, the moved-from object is empty, the new owner works
    {
        b1u::engine a(W, H);
        a.prompt("snowy mountains at dawn", 3);
        b1u::engine b(std::move(a));
        CHECK(a.raw() == nullptr && b.raw() != nullptr, "move left two owners");
        CHECK(!b.render(0.5f, 0).empty(), "moved engine does not render");
    }
    // learn a corpus, round-trip it through a sealed file, generate from it via the engine
    {
        std::string dir = tmpdir();
        std::string mk = "mkdir -p '" + dir + "'";
        CHECK(std::system(mk.c_str()) == 0, "mkdir");
        const char *srcs[2] = {"a forest path with stone ruins anime", "snowy mountains at dawn"};
        std::vector<std::string> paths;
        for (int i = 0; i < 2; i++) {
            b1u::engine e(W, H);
            e.prompt(srcs[i], 11 + i);
            std::string p = dir + "/src" + std::to_string(i) + ".png";
            write_png(p, e.render(0.5f, 0), W, H);
            paths.push_back(p);
        }
        b1u::pack corpus = b1u::pack::learn(paths, {"forest ruins path", "mountains snow"}, W, H);
        const b1u_tensor *fr = corpus.find("frames");
        CHECK(fr && fr->rank == 4 && fr->shape[0] == 2, "learned frames tensor");
        corpus.save(dir + "/c.b1w");
        b1u::pack again(dir + "/c.b1w");
        CHECK(again.size() == corpus.size(), "sealed round trip: %d vs %d tensors", again.size(), corpus.size());

        std::string out[2];
        for (int run = 0; run < 2; run++) {
            b1u::engine e(W, H, run ? 4 : 1);
            e.prompt("a forest glade with old ruins", 5);
            auto raw = e.render(1.0f, 0);
            b1u_synth_opts o = b1u::synth::defaults();
            o.k = 2;
            b1u::synth s(again, o);
            s.prompt("a forest glade with old ruins");
            e.attach(std::move(s));
            CHECK(s.raw() == nullptr, "attach did not take ownership");
            auto gen = e.render(1.0f, 0); /* same instant as `raw`: only the post stage differs */
            CHECK(b1u::sha256(gen) != b1u::sha256(raw), "synth left the frame unchanged");
            out[run] = b1u::sha256(gen);
        }
        CHECK(out[0] == out[1], "synth output differs between 1 and 4 threads");
        std::string rm = "rm -rf '" + dir + "'";
        (void)!std::system(rm.c_str());
    }
    std::fprintf(stderr, "\n%d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
