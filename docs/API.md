# B1U APIs

## C (link `build/libb1u.a`, include `b1u/b1u.h`)

```c
b1u_engine *b1u_engine_new(int w, int h, int threads);          // threads 0 = all cores
int  b1u_engine_set_prompt(b1u_engine*, const char *prompt, uint64_t seed, char *err, size_t n);
int  b1u_engine_set_scene(b1u_engine*, const b1u_scene*, char *err, size_t n);
int  b1u_engine_set_program(b1u_engine*, const b1u_program*, char *err, size_t n);
int  b1u_engine_render(b1u_engine*, float t, int frame, uint8_t *rgb, char *err, size_t n);
void b1u_engine_set_input(b1u_engine*, int channel, float value);   // @in0..@in3
int  b1u_engine_resize(b1u_engine*, int w, int h);
int  b1u_export_video(b1u_engine*, const char *path, int fmt, float dur, float fps, int audio, ...);
int  b1u_export_png(b1u_engine*, const char *path, float t, ...);
int  b1u_export_frames(b1u_engine*, const char *prefix, float dur, float fps, int from, int to, ...); // a range, as PNGs
int  b1u_export_audio(b1u_engine*, const char *path, float dur, ...);
int  b1u_engine_snapshot(b1u_engine*, float t, int frame, b1u_tpack *out, ...);  // exact tensors of one frame
void b1u_engine_set_post(b1u_engine*, b1u_post_fn fn, void *user);  // post stage on every frame (+ subject mask)
```

SYNTH (`synth.h`): learn a corpus, then generate every final pixel from it:

```c
int  b1u_corpus_learn(const char *const *paths, const char *const *captions, int n, int w, int h,
                      float every_sec, int max_frames, b1u_tpack *out, char *err, size_t errn);
b1u_synth *b1u_synth_new(const b1u_tpack *corpus, const b1u_synth_opts *o, char *err, size_t errn);
void b1u_synth_set_prompt(b1u_synth*, const char *prompt);           // caption ranking
void b1u_synth_set_time(b1u_synth*, float t);                         // video time: characters animate
int  b1u_synth_frame(b1u_synth*, const uint8_t *guide, const float *subject, int w, int h,
                     uint8_t *out, int continue_field, char *err, size_t errn);
b1u_engine_set_post(e, b1u_synth_post, synth);                        // or attach to an engine
```

Lower layers are public too:

| header | what it exposes |
|---|---|
| `fabric.h` | machine, assembler, verifier, builder |
| `scene.h` | IR, `.b1s` read/write, 3D compiler, per-frame animation |
| `motion.h`, `audio.h`, `quantum.h`, `choreo.h` | the corresponding subsystems |
| `codec.h` | every encoder and decoder |
| `game.h` | ORB DRIFT |
| `tensor.h` | tensors (f32/f16/u8/i32), exact f16 conversion, ULP distance, stats, diff, sealed `.b1w` packs |
| `synth.h` | corpus learning and PatchMatch/EM pixel synthesis on the fabric |

### Scenes from code

`b1u_scene` is a plain struct. Fill in materials (`mats`) and objects (`objs`), then pass
it to `b1u_engine_set_scene`. Each object takes a `shape`, `pos`, `size`, `rot`, `pivot`,
and `mat`. Optional object features:

- **Animation:** `anim` (spin, bob, pulse, bounce, sway) with `anim_speed`, `anim_amp`, and `phase`.
- **Limited repetition:** `rep_n` and `rep_s`, with per-instance variation through `vary`.
- **Sparse presence:** `sparse` and `density`. Use `b1u_hash2f` with the same seed on the host to know which cells exist.
- **Host-driven position:** `dyn` makes the object's offset come from `@p[dyn..dyn+2]`.

## C++ (`include/b1u/b1u.hpp`, header-only)

Every public C header carries `extern "C"` guards, so C++ hosts such as game engines link
against `build/libb1u.a` directly. The SDK adds exclusive, movable ownership, and turns
failures into `b1u::error` exceptions:

```cpp
b1u::engine e(1280, 720);
e.prompt("a girl with a sword fights a robot in a city arena anime", 7);
b1u::synth s(b1u::pack("anime.b1w"));
s.prompt("a girl with a sword fights a robot in a city arena anime");
e.attach(std::move(s));                      // the engine owns the synthesiser now
std::vector<uint8_t> rgb = e.render(t, frame);
std::string id = b1u::sha256(rgb);           // determinism check
```

The SDK adds no arithmetic, so its output is the C engine's, bit for bit. `make cpp-test`
checks:

- 1-thread and 4-thread renders are identical;
- failures throw;
- moved-from objects are empty;
- a corpus can be learned, saved, reloaded and generated from.

The tests are clean under ASan and UBSan.

`e.render(t)` with no frame number renders the still at time t. That is frame `e.frame_at(t)`
on the scene's own timeline, the same frame the CLI and the HTTP server render for t.

## Shared library (`make shared` → `build/libb1u.so`)

This is the same library built position-independent, for any foreign-function interface
(Python ctypes, PHP FFI, Ruby FFI, …). Its pixels are the static library's: the Java test
below compares them against the CLI.

## Java (`bindings/java`, JNI; JDK 16+)

```java
try (Synth corpus = Synth.load(Path.of("anime.b1w"), Synth.Options.defaults());
     Engine e = new Engine(1280, 720, 4)) {
    e.prompt("a girl with a sword fights a robot in a city arena anime", 7).attach(corpus);
    BufferedImage still = e.image(1.5f);      // = b1u render ... --seed 7 -t 1.5 --corpus anime.b1w
    byte[] rgb = e.render(t, frame);          // consecutive frames continue a video
}
```

`make java-test` builds `build/libb1u_jni.so` (the JNI glue linked with the library's
position-independent objects, self-contained) and the classes. Load the library with
`-Db1u.jni=path/to/libb1u_jni.so`, or put it on `java.library.path`.

- **Engines and corpora.** An `Engine` belongs to one thread at a time. Engines are
  independent, and any number of them, on any threads, can share one `Synth`. Each engine
  gets a synthesiser of its own over the shared, read-only corpus, seeded and ranked for its
  content as the CLI does, the same arrangement `b1u serve` uses.
- **Lifetimes.** A `Synth` closed while engines still use it is freed when the last one
  detaches. An engine that is never closed is freed by a `Cleaner`.
- **Text.** Text crosses JNI as standard UTF-8 bytes. JNI's own "modified UTF-8" would encode
  characters outside the BMP (emoji, rare kanji) differently from what the CLI receives, and
  so change the scene.

The test (`bindings/java/test/B1UTest.java`, 14 checks) compares the binding against the real
CLI. It decodes the CLI's PNGs with the JDK's own reader. It covers:

- prompts, an emoji prompt, `.b1s` scenes and corpus synthesis;
- re-targeting an attached engine;
- 8 Java threads × 3 renders over one shared corpus, which must equal the serial renders;
- a corpus closed mid-use;
- errors as `B1UException` with the library's message.

## HTTP (`b1u serve --port 8080 [--host 127.0.0.1]`)

The typed contract is `tools/api/b1u-api.ts` (TypeScript). It describes every endpoint's
parameters and response, and its `B1UClient` checks each response against that description:
status, content type, PNG and JPEG markers, the multipart MJPEG framing, and the JSON shape.
A client built on it fails loudly on drift instead of misreading a response. The integration
suite runs `tools/api/contract.test.ts` against a live server; the checks include
byte-identical PNGs for identical requests.

**A request is the CLI render with the same arguments.** `GET /frame.png?prompt=P&seed=S&t=T&w=W&h=H`
on a server started with options X has the same pixels as `b1u render P --seed S -t T -w W -h H X`.
That covers a server with a corpus too, and stills that come after other requests. Three
things make it hold:

- A still at time t is frame `b1u_engine_frame_at(t)`, which is t times the scene's own fps.
- With a corpus, each request seeds the shared synthesiser's search with its own seed
  (`b1u_synth_set_seed`, `b1u_synth_seed_for`).
- An omitted `seed` is 0, which is the CLI's default.

The integration suite checks this pixel for pixel. Each case it covers once diverged: a 24 fps
scene rendered frame 30, the server's start-up seed replaced the request's, and the default seed
was 1.

Both clients have `media(kind, params)` for the GIF, AVI and WAV endpoints. It checks the content type and the container signature (GIF89a, or RIFF with form type `AVI ` / `WAVE`).

The PHP client `tools/api-php/B1UClient.php` (PHP 8.1+, core only) speaks the same contract.
Its test, `tools/api-php/contract_test.php`, checks three things:

- Its endpoint table equals the TypeScript one, so the two clients cannot drift apart.
- Stills over HTTP equal CLI stills. It compares the pixels, not the file bytes, because CLI
  PNGs carry provenance text chunks.
- B1U's PNGs decode with a decoder written from the PNG specification, independently of B1U's
  encoder. The decoder checks every chunk's CRC and undoes all five row filters, and is itself
  cross-checked against libpng (GD) when PHP has it.

| endpoint | returns |
|---|---|
| `GET /` | web studio |
| `GET /stream?prompt=&seed=&w=&h=&fps=` | live MJPEG with dynamic resolution; each part carries `X-B1U-Time` and `X-B1U-Fabric` |
| `GET /frame.png`, `/frame.jpg?prompt=&seed=&t=` | one frame: the CLI's still for the same arguments (`seed` defaults to 0, as in the CLI) |
| `GET /video.avi?prompt=&dur=&fps=` | MJPEG + PCM AVI |
| `GET /video.gif?prompt=&dur=` | animated GIF |
| `GET /audio.wav?prompt=&dur=` | music + foley |
| `GET /scene?prompt=` | scene IR (`.b1s`) |
| `GET /asm?prompt=` | atom assembly |
| `POST /quantum` (body = `.b1q`), `?json=1` | quantum report |
| `GET /game/new?seed=&w=&h=` → `{"sid":…}` | new game session |
| `GET /game/stream?sid=`, `GET /game/input?sid=&key=left\|right\|jump\|restart&down=1\|0` | play |
| `GET /api/info` | engine and fabric description |

The server binds to 127.0.0.1 by default and caps resolution (1920×1080), duration
(`--max-seconds`, default 120), and request size.

## Scene text (`.b1s`)

`b1u scene "<prompt>"` prints the full IR:

- one `key value` line per scene field (enums by name);
- `mat …`, `obj …`, and `fig …` lines of `key=value` pairs.

- `param <name> v[,v,v,v]` lines: named numeric overrides (see [TENSORS.md](TENSORS.md)).

Edit it and render with `--scene file.b1s`. Write → read → write is byte-identical.
