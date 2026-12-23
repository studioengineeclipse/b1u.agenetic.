# B1U architecture

## Layers

1. **Core** (`src/core`) provides xoshiro256** seeded by splitmix64, SHA-256, CRC32, Adler-32, and buffers. These are the only sources of variation in the engine. It also holds the tensor layer (`tensor.c`): typed arrays, bit-exact f16, quantisation, ULP diffs, and sealed `.b1w` packs. Frame snapshots and parameter packs both use it.
2. **Atom Fabric** (`src/fabric`) is the machine: the ISA, the tile-parallel broadcast executor with uniformity tracking, seeded noise, the verifier, the `.b1a`/`.b1x` toolchain, and `b1u_pb`, the program builder every compiler uses. The builder handles register allocation, constant pooling, labels, and fix-ups.
3. **Compilers** turn content into atom programs.
   - `src/sem`: prompt → scene IR. It tokenizes, binds compounds, resolves modifier and noun scopes, synthesizes composites, places them on the terrain (sharing the host terrain function with the renderer), and frames the camera.
   - `src/render/compile3d.c`: scene → two-pass program.
     - Pass 1 sphere-traces the scene and computes per-atom lighting, materials, sky, water, and fog.
     - Pass 2 reads neighbours for ink outlines, bloom, weather, and style transforms.
     - The `map` subroutine owns registers r38..r63; the main body owns r0..r37.
     - Branch-skippable blocks write results in place, so tiles never read stale registers.
   - `src/motion`: KAGENASHI JMV renderer, one program drawing 40 parametric shape slots with tile culling.
   - `src/paint`: the PAINT dense 2.5D painter (forest and corridor templates). Every palette, light, and grading constant is read through a named parameter registry (`b1u_paint_params`). Scene `param` overrides replace values by name before code generation.
   - `src/quantum`: one atom program per gate.
4. **Host animation** sets per-frame uniforms: camera paths, music phase, choreography joints, limb bounds, and motion-slot states. It is closed-form in `t`, so any frame can be rendered independently (random access, live scrubbing, parallel export).
5. **Audio** (`src/audio`) is a seeded arrangement with Karplus-Strong plucks, a Schroeder reverb, foley from choreography contacts, and Japanese formant speech. `b1u_music_state_at()` exposes the same clock to the visuals.
6. **Codecs** (`src/codec`): DEFLATE (LZ77 with dynamic, fixed, or stored blocks), inflate, PNG encode/decode, baseline JPEG, GIF, AVI/MJPEG+PCM, WAV, and Y4M.
7. **Surfaces:** the CLI (`src/cli`), the live HTTP studio (`src/serve`), and the game (`src/game`).
8. **Vector** (`src/svg`, docs/VECTOR.md).
   - `svg.c` reads SVG (XML, CSS, transforms, paths and arcs, shapes, gradients, `use`/`symbol`) in two passes and normalises every shape to moves, lines, cubics and closes in root user space; a cubic standing for a curve Chromium keeps as a quad or a conic (`Q`/`T`, circles, ellipses, rounded corners) also carries that curve. The result is a display list of shapes and groups. A group (opacity, clip path, mask, filter) is drawn to a premultiplied float buffer, then filtered, clipped, masked and composited. Strokes are a nonzero union of quads, joins and caps.
   - `aaa.c` is a port of Skia's analytic anti-aliasing, its edge clipper and its rect fillers. Fills, and strokes of straight-line shapes, get their edge coverage there, as Chromium gets it, tile by tile: `svg.c` cuts the page into Chromium's raster tiles (256 pixels, overlapping by a border pixel) and draws each shape into every tile it touches as a device of its own. Glyphs, curved strokes and paths with points that are not finite use `svg.c`'s area rasterizer (16 sub-scanlines, exact horizontal coverage). Rows are drawn in bands on threads; the bytes are the same at any thread count, because a filtered group also draws its filter's reach of rows beyond the band.
   - `font.c` reads TrueType and OpenType CFF fonts (collections and CID-keyed CFF included; every read bounds-checked), scans the font directories once, and matches CSS families, weights and styles to faces, with metric-compatible substitutes and a fallback by character coverage. `svg.c` lays out `<text>` with it (kerning, ligatures, anchors, `textLength`, baselines, decorations, synthetic styles) and turns the glyphs into ordinary filled shapes.
   - `svgfx.c` runs filter primitives on those buffers. Blurs are three box passes on exact integer sums; everything else is per pixel, so results do not depend on where a buffer starts.
   - `vscene.c` animates SVG layers from a `.b1v` scene (eased keys, sway, camera with per-layer depth, traced sequences with cross-fades). It exports through the engine's own codecs, with music from the audio engine.
   - `trace.c` runs the Unlimited-SVG sidecar (`tools/usvg/vectorize.py`, PyTorch). One process takes a batch, cached by content hash, and every result is read back with `svg.c`. It is optional.
   - `ntrace.c` is the native tracer: pictures and video frames to SVG in C, as colour regions or as line-art strokes. `ink.c` is its ink mode: strokes that taper, solid blacks and colour areas, from a frame enlarged by `src/nn`. `soft.c` draws the borders between those areas soft where the picture is. `vgeom.c` holds the curve fitting they share with the in-betweener.
   - `src/nn` runs the two networks built into the library. `enlarge.c` runs Real-ESRGAN's `realesr-animevideov3`: a picture at four times its size with sharp lines. `flow.c` runs RIFE 4.25 (from Practical-RIFE): where everything in one picture goes in the other. Their weights are sealed `.b1w` packs linked into the library. The convolutions are plain C with the compiler's vector types and give the same bits at every vector width and thread count.
   - `inbetween.c` makes the drawings between key drawings: it pairs the keys' lines (ids, drawing order, or registration of piece-wise similarities turned about the joints), moves them as rigidly as the keys allow over a mesh solved by least squares (envelope Cholesky), holds what does not move, carries parts along circle splines through three or more keys, and spaces the drawings with slow in and slow out, anticipation and overshoot. Only + − × ÷ and square roots, with its own series for turns: the same keys give the same bytes everywhere.
   - `carry.c` and `carried.c` make them the other way, for inked and painted keys: the nearer key is carried whole by `flow.c`'s motion and traced again by `ink.c`. The motion is first calmed, timed evenly and kept stiff where the keys do not agree; where the nearer key cannot know what is there, a least cut (`src/core/cut.h`) lets the other key in.
   - `ground.c` draws what stands still in a shot once, from the mean of all the drawings that agree on it, and lays each drawing over it, cut out to where it differs. `alike.h` says where two pictures look the same.

## Determinism contract

`(content, seed, t, resolution)` → identical pixels on any thread count. These are enforced:

- registers are zero at every pass start;
- every random source is seeded;
- noise permutation tables are derived from the seed;
- host animation is a pure function of `t`;
- floating-point contraction is disabled (`-ffp-contract=off`), so builds for the native vector unit (default) and `PORTABLE=1` builds round identically;
- tests compare 1/2/4/7-thread renders and repeat the game twice bit-for-bit.

The contract also holds across paths and across concurrent callers:

- **Same request, every front end.** A still at time t is frame `b1u_engine_frame_at(t)` on
  the scene's own timeline. With a corpus, the synthesiser is seeded from the render seed
  (`b1u_synth_seed_for`). An HTTP request therefore has the CLI's pixels for the same
  arguments. So do the C++ SDK, the Java and Kotlin bindings, and the C#, Dart and Swift
  bindings over the flat C ABI (`ffi.h`). The PHP test and each binding's test check this,
  stills and whole videos included. The video timeline (frame count and frame times) is one
  library function (`b1u_video_frames`, `b1u_video_time`), and so is the synth option parser
  (`b1u_synth_opts_parse`). No front end re-derives either.
- **No shared mutable state.** The library keeps none between independent engines. Three
  races were found and removed:
  - a numeral word returned in one static lexicon entry;
  - the GIF quantizer's global sort channel;
  - lazily cached environment flags.

  The CRC table is published with `pthread_once`.
- **No platform-dependent ordering.** The GIF palette's median cut uses a stable counting sort
  rather than `qsort`, whose order of ties differs between C libraries.
- **What checks it.**
  - A unit test runs 8 threads compiling prompts and encoding GIFs and compares them with the
    serial results.
  - A unit test has 8 threads attach one corpus through the C ABI while its creator releases
    it, and compares their frames with serial renders.
  - The Java, C# and Swift tests render from 8 threads over one shared corpus, the Dart test
    from 8 isolates, and the Kotlin test from 4 threads.
  - The integration suite sends concurrent GIF/AVI/WAV requests to the server.
  - The unit suite runs clean under ThreadSanitizer (541 checks, no warnings), including the
    8-thread corpus attach and release through the C ABI. The one race it had reported, on the
    lazily cached environment flags, is fixed.

## Choreography (fights)

`src/render/choreo.c` plans attack → defence → counter events. Every counter starts before
the previous action finishes, and the first frame is already mid-exchange. The resulting
contact list feeds the audio foley. Poses are guard pose plus action envelopes (anticipation,
strike, hold, recovery) solved with 2-bone IK. Tests check bone-length preservation, fighter
separation, and the overlap rule.

The painter stages a fight for its camera (`stage_fight` in `src/paint/paint.c`). It turns the
pair about its centre so the camera sees it from the side at three-quarters, keeps the pair
centred as the camera tracks it, and scales each fighter to its height. The two characters
are then drawn like any other character, from the projected joints. The painter draws each
one as an anime character (`fig_style`, `fig_back`, `fig_legs`, `fig_skirt`, `fig_torso`,
`fig_outfit`, `fig_arms` and `fig_head` in the same file):
- each body part and garment is a distance field in a frame that rides its bones;
- the parts are laid back to front, each with a flat cel colour, a shadow band away from the sun, and ink;
- a mask stops the far arm and the far leg from painting over the body in front of them.
- the hair's fall is laid twice. `fig_back` lays it behind the body. `fig_fall_over` lays it again over the torso, masked by how far the face is turned away (the head's `fv`, from the face's depth uniform), and skips tiles where the face is toward us, so this pass leaves a front view unchanged. Its frame comes from `dframe_g`, which swings the head's axis 70% of the way toward the screen's up, so the hair hangs;
- seen from behind, `fig_head` paints the back of the head: a shadow under zigzag lock tips, and four part lines from the whorl (`dstrand`), kept inside the hair's ink line.

A robot (`B1U_OUTFIT_ROBOT`, set by `gen_robot` in `src/sem/sem.c`) is drawn by `fig_robot`
instead, from the same joints:
- `rob_legs`, `rob_neck`, `rob_torso`, `rob_arms` and `rob_head` lay armour plates over a dark frame, with the same far-limb masks;
- the look's garments carry the plate colours: the jacket the main plates, its second colour the trim, and the trousers the secondary plates. The skin carries the frame and the eye colour the glow;
- `dband` paints trim bands and panel cuts across a part, and `dseam` draws a seam inside a part;
- `dglow` paints a light (eyes, chest core) with a bright core and a halo;
- with `fdr.metal` set, `dlay` paints metal: a deeper shadow core and a hard specular streak.

A held weapon (`b1u_figure_look.weapon`, `B1U_WPN_*`) is four derived points that
`b1u_fig_build` puts in the right fist (`B1U_FP_WPNB`, `WPNG`, `WPNM`, `WPNT`):
- the grip's butt, the guard, the blade's middle and the tip;
- the middle is bowed toward the edge on a katana, the edge being the forearm's side of the blade;
- in a fight's guard, where both hands hold it, the blade runs from the left hand through the right;
- otherwise it leans forward from the forearm;
- with no weapon, all four sit on the fist.

`fig_weapon` paints the points before the arms, so the hands close over the grip. In the far
hand, it is masked behind the body.

`b1u_choreo.armed` makes an armed fighter hold the blade two-handed in the choreography:
- `arm_hands` turns the hand attacks into cuts, each a wind-up, a swing through the contact pose (a quadratic through it) and a held follow-through;
- blocks and parries are made with the blade;
- the plan, and so every contact time the audio uses, is unchanged.

The painter's host stages the pair again at five earlier times along the swing
(`slash_trails`). It projects the blade tip into `B1U_R3_TRAIL`, and `gen_slash` paints the
crescent after the whole scene, so layers drawn after the characters do not cover it.

The hall leaves the robot fewer free registers than the forest. `dlay` keeps its shadow and ink
temporaries in their own scopes, which holds the robot's head under the 64-register file there.
A unit test compiles the robot in the hall to keep that true.

A conversation (`fig_mode` 5, `B1U_SOLO_TALK`) runs on one schedule in
`src/render/choreo.c`.
- `b1u_talk_turns` lists the turns of speech, and `b1u_talk_phrase` gives each turn's words as romaji.
- `b1u_talk_level` says how much a figure is speaking at time t. `b1u_pose_talk` turns that into gestures and nods.
- `b1u_talk_mouth` gives the mouth's opening from the vowel of the mora being said. One mora lasts `B1U_TALK_MORA` seconds, the same length the formant voice gives it.
- The host writes the opening into each figure's projected block, and the painter shapes the mouth from it.
- The audio renders each turn's phrase with `b1u_voice_render` at the turn's start, so the lips and the voice agree.
- Each figure's frame also carries `B1U_FF_HEADFACE`, where its face looks, so a head can turn to the other speaker while the body stays put.

The visuals
and the audio plan the same exchange (same seed, energy and arena), and the plan is
prefix-stable: a clip shorter than the scene has the same contacts at the same times.

## Motion director (abstract MV)

A phrase is one bar. Each phrase derives its layout from the previous one along a
continuity graph: circles → rings → orbit → grid → checker → split → bars → stairs → lines.
Hidden slots park at their last position so new shapes emerge from existing ones. Between
phrase morphs, beat-level micro-operations (nudge, snap-rotate, pop, flip, colour swap)
land on the beat with expo-out easing. Section energy sets density and how much colour
information is on screen.
