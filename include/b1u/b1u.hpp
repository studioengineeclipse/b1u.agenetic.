// B1U C++ SDK: header-only RAII over the C API (b1u.h), for C++ hosts such as game engines.
//
//   b1u::engine e(1280, 720);
//   e.prompt("a forest path with old stone ruins", 7);
//   b1u::pack corpus("anime.b1w");
//   b1u::synth s(corpus);
//   s.prompt("a forest path with old stone ruins");
//   e.attach(std::move(s));                 // the engine owns it from here on
//   std::vector<uint8_t> rgb = e.render(t, frame);
//
// Ownership is exclusive and movable (no copies); every failure the C API reports is thrown
// as b1u::error. Output is the C engine's, bit for bit: the SDK adds no arithmetic.
#ifndef B1U_HPP
#define B1U_HPP

#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "b1u/b1u.h"

namespace b1u {

struct error : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// SHA-256 of a byte buffer, hex: the determinism check B1U's tests use
inline std::string sha256(const std::vector<uint8_t> &v) {
    uint8_t d[32];
    char hx[65];
    b1u_sha256_oneshot(v.data(), v.size(), d);
    b1u_hex(d, 32, hx);
    return std::string(hx);
}

// a sealed tensor pack (.b1w): parameters, snapshots, corpora
class pack {
    b1u_tpack p_;

public:
    pack() { b1u_tpack_init(&p_); }
    explicit pack(const std::string &path) {
        b1u_tpack_init(&p_);
        char err[256] = {0};
        if (b1u_tpack_load(&p_, path.c_str(), err, sizeof err)) {
            b1u_tpack_free(&p_);
            throw error("b1u: " + std::string(err));
        }
    }
    ~pack() { b1u_tpack_free(&p_); }
    pack(pack &&o) noexcept : p_(o.p_) { b1u_tpack_init(&o.p_); }
    pack &operator=(pack &&o) noexcept {
        if (this != &o) {
            b1u_tpack_free(&p_);
            p_ = o.p_;
            b1u_tpack_init(&o.p_);
        }
        return *this;
    }
    pack(const pack &) = delete;
    pack &operator=(const pack &) = delete;

    int size() const { return p_.n; }
    const b1u_tensor *find(const std::string &name) const { return b1u_tpack_find(&p_, name.c_str()); }
    void save(const std::string &path) const {
        if (b1u_tpack_save(&p_, path.c_str())) throw error("b1u: cannot write " + path);
    }
    const b1u_tpack *raw() const { return &p_; }
    b1u_tpack *raw() { return &p_; }

    // learn a corpus from videos/images; captions[i] (may be empty) captions paths[i]
    static pack learn(const std::vector<std::string> &paths, const std::vector<std::string> &captions, int w, int h,
                      float every_sec = 0.25f, int max_frames = 0) {
        std::vector<const char *> ps, cs;
        for (size_t i = 0; i < paths.size(); i++) {
            ps.push_back(paths[i].c_str());
            cs.push_back(i < captions.size() && !captions[i].empty() ? captions[i].c_str() : nullptr);
        }
        pack out;
        char err[256] = {0};
        if (b1u_corpus_learn(ps.data(), cs.data(), (int)ps.size(), w, h, every_sec, max_frames, out.raw(), err, sizeof err))
            throw error("b1u: " + std::string(err));
        return out;
    }
};

// SYNTH: generates final pixels from a learned corpus
class synth {
    b1u_synth *s_ = nullptr;

public:
    static b1u_synth_opts defaults() {
        b1u_synth_opts o;
        b1u_synth_defaults(&o);
        return o;
    }
    explicit synth(const pack &corpus, const b1u_synth_opts &o = defaults()) {
        char err[256] = {0};
        s_ = b1u_synth_new(corpus.raw(), &o, err, sizeof err);
        if (!s_) throw error("b1u: " + std::string(err));
    }
    ~synth() { b1u_synth_free(s_); }
    synth(synth &&o) noexcept : s_(o.s_) { o.s_ = nullptr; }
    synth &operator=(synth &&o) noexcept {
        if (this != &o) {
            b1u_synth_free(s_);
            s_ = o.s_;
            o.s_ = nullptr;
        }
        return *this;
    }
    synth(const synth &) = delete;
    synth &operator=(const synth &) = delete;

    void prompt(const std::string &p) { b1u_synth_set_prompt(s_, p.c_str()); }
    b1u_synth_stats stats() const {
        b1u_synth_stats st;
        b1u_synth_get_stats(s_, &st);
        return st;
    }
    b1u_synth *raw() { return s_; }
    b1u_synth *release() { return std::exchange(s_, nullptr); }
};

class engine {
    b1u_engine *e_ = nullptr;

public:
    engine(int w, int h, int threads = 0) : e_(b1u_engine_new(w, h, threads)) {
        if (!e_) throw error("b1u: invalid engine size " + std::to_string(w) + "x" + std::to_string(h));
    }
    ~engine() { b1u_engine_free(e_); }
    engine(engine &&o) noexcept : e_(o.e_) { o.e_ = nullptr; }
    engine &operator=(engine &&o) noexcept {
        if (this != &o) {
            b1u_engine_free(e_);
            e_ = o.e_;
            o.e_ = nullptr;
        }
        return *this;
    }
    engine(const engine &) = delete;
    engine &operator=(const engine &) = delete;

    void prompt(const std::string &p, uint64_t seed = 1) {
        char err[256] = {0};
        if (b1u_engine_set_prompt(e_, p.c_str(), seed, err, sizeof err)) throw error("b1u: " + std::string(err));
    }
    // one RGB8 frame (w*h*3) at time t; frame numbers that follow each other continue a video
    std::vector<uint8_t> render(float t, int frame) {
        std::vector<uint8_t> rgb((size_t)width() * height() * 3);
        char err[256] = {0};
        if (b1u_engine_render(e_, t, frame, rgb.data(), err, sizeof err)) throw error("b1u: " + std::string(err));
        return rgb;
    }
    // the still at time t: the frame the CLI and the HTTP server render for the same t
    std::vector<uint8_t> render(float t) { return render(t, frame_at(t)); }
    int frame_at(float t) const { return b1u_engine_frame_at(e_, t); }
    void input(int channel, float v) { b1u_engine_set_input(e_, channel, v); }
    // the engine takes the synthesiser: every frame's final pixels come from its corpus
    void attach(synth &&s) { b1u_engine_set_post_owned(e_, b1u_synth_post, s.release(), b1u_synth_free_void); }
    int width() const { return b1u_engine_width(e_); }
    int height() const { return b1u_engine_height(e_); }
    b1u_engine *raw() { return e_; }
};

} // namespace b1u

#endif
