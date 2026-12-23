# B1U

B1U is a deterministic generative media engine. You give it a prompt, a scene file, or
a hand-written atom program. It returns images, video with synchronized audio, live
streams, and quantum-circuit results. Everything a prompt makes is computed by **B1U's own
machine, the Atom Fabric**, from (input, seed), with no neural networks and no external image
or audio services. Every component lives in this repository: the virtual machine, the
compilers, every codec, the synthesizer, the SVG rasterizer, and the HTTP server. It is C11
that builds with only a C compiler, `libc`, `libm`, and pthreads, and no third-party
libraries.

B1U also works from drawings: it traces frames and keys into SVG and draws the in-betweens.
See [docs/VECTOR.md](docs/VECTOR.md). Three trained networks can help there. They only work
on pictures you give them:

- two are built in, and B1U's own C code runs them:
  - `realesr-animevideov3` from [Real-ESRGAN](https://github.com/xinntao/Real-ESRGAN)
    (BSD-3-Clause, 1.25 MB). It enlarges anime frames four times with sharp lines.
    `b1u enlarge` and `b1u vectorize --mode ink` use it;
  - RIFE 4.25 from [Practical-RIFE](https://github.com/hzwer/Practical-RIFE) (MIT, 11.4 MB).
    It finds how everything moves from one key drawing to the next. `b1u inbetween` uses it
    for inked and painted keys;
- a large one is optional: Baidu's Unlimited-SVG, run as a Python sidecar, traces pictures into
  SVG. Without it `b1u vectorize` uses B1U's own tracer in C.

```
prompt ──► semantic compiler ──► scene IR (.b1s) ──► compiler ──► atom program (.b1a / .b1x)
                                                                       │
seed ─────────────────────────────────────────────────────────► Atom Fabric (W×H atoms)
                                                                       │
                                    frames ◄── memory-stack planes ◄───┘
                                    audio  ◄── synthesizer (same music clock drives visuals)
```

## Build and test

```sh
make                 # bin/b1u, bin/b1u-test, bin/b1u-game-demo (native vector width)
make PORTABLE=1      # baseline-ISA build: same pixels, bit for bit
make test            # 1358 unit/property + 113 end-to-end + 9 vectorize-sidecar + 16 C++ SDK + 14 Java
                     # checks, then 16 C# + 16 Dart + 16 Swift + 7 Kotlin where those toolchains exist
make eval            # evaluation gate: renders vs the blessed baseline (docs/EVAL.md)
```

## Use it

```sh
./bin/b1u render "red glass spheres floating over a misty lake at sunset" -o lake.png
./bin/b1u video  "two fighters duel in a dojo anime" -d 8 -o fight.avi       # MJPEG + PCM audio
./bin/b1u video  "a forest glade in summer" -d 4 --fps 30 -o glade.gif         # moving background, 30 fps
./bin/b1u audio  "calm lake at dawn" -o calm.wav
./bin/b1u voice  "konnichiwa sekai" -o hello.wav                              # Japanese formant voice
./bin/b1u serve  --port 8080        # live studio: open http://127.0.0.1:8080/
```

The same prompt and seed always produce the same pixels and samples, whatever the thread
count. Add `--seed N` for variations, `-w/-h` for size, and `--quality 0|1|2`.

GIF frame delays are whole centiseconds, so B1U alternates them to keep the requested rate
exactly. A 30 fps clip runs 3, 3, 4, 3, 3, 4… hundredths: 120 frames are 4.000 s.

### Datasets of moving backgrounds

`b1u dataset` renders every prompt in a list (one per line, `#` comments) at each seed and
each frame rate. It writes `manifest.jsonl` alongside the clips. Each manifest row gives the
file, prompt, seed, frame rate, frame count, duration, size, byte count, SHA-256, and the
words the prompt bound. The clips are deterministic, so the SHA-256 values reproduce on any
machine and thread count; the integration suite checks this.

```sh
./bin/b1u dataset backgrounds.txt -o bg --seeds 1,2,3 --rates 16,30 -d 4 -w 640 -h 360
./bin/b1u dataset backgrounds.txt -o bg-avi --ext avi        # MJPEG + audio instead of GIF
```

### Rendering across processes

Frames are a pure function of prompt, seed, size, time and frame number, so a timeline can be
split up. `b1u video … --from F --to T -o dir/f` renders only that range. The Go farm shards
a video across worker processes, or across machines through a wrapper, and writes a manifest
of every frame's SHA-256. It then re-renders sample frames under a different sharding and
checks them; the integration suite checks the farm against a single run. With `--corpus`,
synthesis carries state from frame to frame, so the farm refuses it unless `-allow-shots` is
given.

```sh
(cd tools/farm && go build -o b1u-farm .)
tools/farm/b1u-farm -b1u bin/b1u -prompt "neon city at night" -w 1280 -h 720 -d 30 -fps 24 -workers 8 -o out/f
```

### Live generation

`b1u serve` runs a web studio. You type a prompt, press **Live**, and the Atom Fabric
renders frames in real time, streamed to the browser as MJPEG. Each live session uses
dynamic resolution: the fabric size adapts so the stream holds its frame rate. The
studio also exports PNG, GIF, AVI with audio, and WAV, shows the scene IR and atom
assembly, runs quantum circuits, and hosts the game.

### What prompts can describe

The lexicon binds about 800 words across 27 concept classes. You can list them with
`b1u lexicon`:

- **Scenery:** forests, trees and pines; pillars, torii and rocks (ruins); roads and paths; flowers and mushrooms. They shape the painted world.
- **Worlds:** glade, forest, meadow, lakeshore, mountains; spring, summer, autumn, winter and snow; interiors (hallway, classroom, school).
- **Light and sky:** day, dawn, sunset, night, overcast, storm.
- **Finishes:** oil painting, painterly, impasto; sketch, pencil, drawing (see STROKE below).
- **Pace:** fast, slow, and similar words set the camera's and the action's speed.
- The lexicon also binds words for materials, render styles, weather and camera moves. The painter does not draw them; like every word, they change the seed.
- **People:** "a woman walking in the rain", "a runner on a road", "a dancer at sunset". A single figure walks or runs with a real gait cycle, dances locked to the music's beat, or idles, and the camera tracks it.
- **Fights:** "a girl in red fights a man in a navy vest", "two ninjas fighting on a rooftop". Two characters are generated and drawn into the painted scene, outdoors or in a hall, and animated by a procedural, overlapping attack/defence/counter choreography. The camera frames the pair from the side at three-quarters and tracks them.
  - Each person's words dress that person: traits and garments after "fights", "vs" or "against", or after the second person's noun, belong to the second fighter. A colour named after a person ("a girl in red") dresses that person.
  - Named colours with no garment dress the fighters in order ("red and blue fighters").
  - Foley is synced to every contact.
- **Painted scenes:** every prompt renders as an animated painted scene. Interior words ("hallway", "classroom", "school") choose the hall; everything else is the outdoor world described below.

Prompts never produce 3D primitives, capsule figures or motion-graphics shapes. Words for
objects B1U cannot paint ("golden torus") are recorded and perturb the seed of the scene, like
unbound words.

Words B1U has no model for are reported as *unbound*. They still perturb the seed and
compose a world, never a sculpture. B1U does not claim to understand words it doesn't.

### Worlds, not shapes

Every prompt generates a whole painted world with the dense painter, the empty prompt and
unknown words included. A world grammar composes it.

- **Biome:** glade, forest, meadow, or lakeshore.
- **Season:** summer; spring, with cherry canopies and falling petals; autumn, with fire-coloured foliage and blowing leaves; or winter, with frost, snow, snowfall, and blue skylight.
- **Features:** a winding stone path, mossy ruins, flowers, a lake with sky reflections, ripples, glints, and a sand shoreline, and layered mountain ranges with lit and shadowed faces, gullies, snowcaps, and haze.
- **Density and light:** vegetation density, plus time of day and sky.

**Characters are generated too.** Each person in a world comes from a genome sampled from
the prompt and seed:
- body plan (adult, chibi, plush, muscular), anime proportions, and a feminine or masculine build;
- hair style (spiky, short, bob, long, ponytail, bun, bald) and colour;
- species features: elf, cat or fox ears, bear ears, horns, tail;
- face: eye size and colour, brow angle;
- a layered outfit: jacket or blouse, kimono robe with wide sleeves, trousers, skirt or hakama, belt with knot and tails, cape, hood;
- school uniforms: the sailor uniform (seifuku) and the boys' high-collared uniform (gakuran);
- garment patterns: koi, stripes, checks, dots, seigaiha.

Words bind traits. Colours and patterns attach to the next garment ("red robe", "koi pants"),
and archetypes imply outfits (samurai, ninja, monk, wizard, witch, karate). School words
("schoolgirl", "schoolboy", "student", "classmates", "school uniform", "seifuku", "gakuran")
dress people in school uniforms. The seed samples everything else, so every seed is a
different person.

The painter draws the genome as an anime character. It is not a model, and not capsules or
shapes in motion. The host projects the pose onto the screen with the world's camera. Every
atom then paints the illustration in screen space, back to front, the way an animator lays
a cel:
- **Body.** A neck, a torso with chest, waist and hips, shoulders, thighs and calves, and hands.
- **Garments.** Each is cut to the body:
  - the sailor collar has its V, white stripe and back flap, with a red scarf bow;
  - the pleated skirt has alternating pleat shading and a zigzag hem, worn with knee socks and school shoes;
  - the gakuran has a standing collar, a front opening and brass buttons;
  - sleeves have cuffs, trousers have a crease, and wrap robes have lapels.
- **Head.** A round cranium tapers to a pointed anime chin that turns with the head. The eyes have:
  - lids;
  - a thick upper lash line that flicks at the outer corner;
  - an iris gradient, a pupil and two highlights;
  - a lid shadow, a blink every few seconds, and a narrower far eye when the head turns.
- **Face.** A small nose shade, a mouth that smiles or shouts in a fight, blush, and brows over the hair.
- **Hair.** A fringe of pointed locks fanning from the crown casts a shadow on the forehead. The hair over the crown has partings. Back hair falls in pointed strands, or ties into a ponytail or bun. The highlight is the broken anime ring on the lit side.
- **Seen from behind.** When the face turns away, the back of the head is hair: lines part from the crown's whorl and the locks end in points over darker hair beneath, so pale hair does not read as a plain ball. Long hair, a bob or a ponytail then falls over the back instead of behind it. Hair hangs toward the ground, so a bowed head's hair falls down, not out along the spine.
- **Shading.** Flat cel colour, a shadow band on the side away from the sun, a lit rim on dark cloth, and an inked outline whose weight follows the figure's size.
- **Grounding.** A contact shadow grounds the figure, and the halftone finish stays off the character.

The figure is depth-tested into the world, so trunks and foreground grass can overlap it. It
stands three-quarter to the camera or walks toward a tracking camera.
- **Standing.** Its arms hang loose, its hands clasp in front of its waist, or one hand rests on its hip, by the seed.
- **Walking and running.** Walking, its arms swing from the shoulder. Running, they pump bent at the elbow.

**Characters talk.** Words such as "talking", "chatting", "conversation" or "whispering" start
a conversation, and one schedule drives the picture and the sound:
- the speakers take turns, and a lone speaker pauses between sentences;
- each turn is a phrase of Japanese-sounding syllables, spoken by the formant voice in the speaker's register and from the speaker's side of the stereo field;
- the speaker's mouth opens with the vowel of each syllable as the voice says it: wide for "a", narrow for "i" and "u", closed between words;
- the speaker's hand rises to gesture with the words, and now and then both hands open;
- the listener nods, and both turn their heads to each other;
- the music steps back under the dialogue. Framing words move the camera: "close-up" or "portrait" frames the head and
shoulders, and "medium shot" frames the waist up.

**Robots.** "Robot", "mecha", "mech", "android", "cyborg", "droid" and "automaton" name a
character that is drawn as a machine, never as a person. It fights, walks and talks like any
other character ("a girl with a sword fights a robot", "two robots fight", "a girl and a red
robot talking").
- **Body.** Armour plates sit over a dark jointed frame: plated thighs, knee guards, shins that flare toward the ankle, boots, ribbed waist and neck, a broad chest plate with vents and a glowing core, heavy gauntlets and big shoulder guards. Seams and trim bands mark the plates.
- **Head.** A domed helmet with a squared jaw and a grilled face plate, side sensor pods, a dark visor with two glowing eyes, and a V-shaped crest. The eyes slope fiercely in a fight, and they brighten as the robot speaks.
- **Robot girl.** "A robot girl" or "an android girl" is slimmer, with a rounder helmet, a smooth face, round cyan or green eyes, headphone-like pods, and plates cut like a fringe and falling like hair behind her head.
- **Shading.** The plates are cel-painted metal: a flat colour, a hard shadow that deepens toward the far edge, and a bright specular streak on the lit side.
- **Colour.** A colour named just before the word colours the main plates ("a white robot"). Otherwise the seed picks a scheme: white with red and blue, gunmetal with orange, olive with tan, crimson with black, or indigo with gold. An opponent in a fight glows red or amber.
- **Voice.** A robot's lines go through a ring modulator and are quantised, so it sounds like a machine.

**Weapons.** "A girl with a sword", "a robot with a beam sword", "two girls with spears fight":
a named weapon is drawn in the right hand of the person it follows. A plural arms both, and so
does "a sword fight". A samurai or a swordsman carries a katana, and a knight carries a sword,
unless the prompt arms them otherwise.
- **Kinds.**
  - "Sword", "katana" or "blade": a slightly curved katana, with a round guard and a dark cord-wrapped grip showing pale diamonds.
  - "Longsword", "broadsword" or "rapier": a straight sword with a fuller, a brass cross guard and a pommel.
  - "Dagger", "knife", "tanto" or "kunai".
  - "Spear", "lance" or "naginata": a wooden shaft and a leaf-shaped head.
  - "Staff" or "bo": iron caps on its ends.
  - "Beam sword", "laser sword" or "glowing sword": a blade of light, with a white core and a halo, in a robot's eye colour, a hero's blue or an opponent's red.
- **Painting.** The steel is painted metal with a hard highlight, and its ink line is finer than the body's.
- **In a fight.**
  - An armed fighter holds the blade in both hands, its point toward the opponent's throat.
  - The punches become cuts: a thrust, a diagonal cut from the shoulder, a horizontal cut, a rising cut and an overhead cut. Each has a wind-up, a swing, and a follow-through it holds.
  - Blocks and parries meet with the blade.
  - The pair stands farther apart, and a bare-handed opponent steps in to strike.
  - Each swing leaves an anime slash: a white crescent along the path of the blade's tip, broad behind the blade and fading to a point. A wind-up and a return leave none.
- **Sound.**
  - A cut through the air swishes.
  - A cut that lands bites.
  - Steel stopped by a blade or a machine rings.
  - Every sound lands on the same contact times as a bare-handed fight.
- **Out of a fight.** The weapon is held in one hand, leaning forward from the forearm, so a lowered sword points ahead of the feet.

```sh
./bin/b1u video  "a girl with a sword fights a robot in a city arena anime" -d 6 --fps 30 -o sword.avi
./bin/b1u video  "a robot with a beam sword fights a knight in a forest" -d 4 --fps 16 -o beam.gif
./bin/b1u render "two samurai fight in a school hallway at sunset" -t 1 -o samurai.png
./bin/b1u render "a girl with a sword fights a robot in a city arena anime" -o robot.png
./bin/b1u render "close-up of a robot girl talking in a forest" -o android.png
./bin/b1u render "a catgirl with koi pants by a lake" -o cat.png
./bin/b1u video  "a samurai girl walking in a cherry blossom forest" -d 8 -o samurai.avi
./bin/b1u render "close-up of a girl in a school uniform standing in a forest" -o seifuku.png
./bin/b1u video  "a boy and a girl talking in a school hallway at sunset" -d 3 --fps 16 -o hall.gif
./bin/b1u video  "medium shot of a boy and a girl talking in a school hallway at sunset" -d 6 -o talk.avi  # with voices
```

Prompt words fix what they name, such as "snowy mountains at dawn", "cherry blossoms by a
lake", or "autumn meadow at sunset". The seed composes everything else, so each seed is a
different world. The world can be painted, drawn, or printed with the STROKE finishes.

## Vector: traced pictures, SVG, vector scenes

```sh
./bin/b1u vectorize ref.png -o ref.svg --png        # the picture as SVG: Unlimited-SVG if installed, else the native tracer
./bin/b1u vectorize key.png --engine native -o key.svg   # the native tracer: same bytes on every machine
./bin/b1u vectorize frame.png --mode ink -o frame.svg    # an inked or painted anime frame: tapering lines, solid blacks, colour, soft shading
./bin/b1u enlarge frame.png -o frame-4x.png         # four times the size, with sharp lines (Real-ESRGAN's anime network)
./bin/b1u vectorize clip.mp4 --every 0.5 -o shots/  # frames of a video, with frames.txt timing
./bin/b1u svg ref.svg -w 3840 -o ref-4k.png         # B1U's own rasterizer, any size
./bin/b1u inbetween k1.png bd.png k2.png -o ib/ --at 0,8,20 --breakdown 2 --video swing.gif   # the drawings between keys
./bin/b1u animate scene.b1v -o scene.avi            # SVG layers, keys, camera parallax, music
./bin/b1u video shots/ -o retrace.avi               # render/video take .b1v, .svg and traced dirs too
```

**Tracing.** Unlimited-SVG converts an existing image into editable SVG. It does not
make images from text. It runs on a CUDA GPU, or on the CPU in bf16. On this repository's
4-core test machine, the CPU run is about 20 minutes per complex image. Traces are cached
by content, so each picture is traced once.

**Rendering.** The SVG reader, rasterizer and filters are B1U's own code. They draw group
opacity, clip paths, masks, patterns, markers, clipped viewports with
`preserveAspectRatio`, and the filter primitives traced SVGs use (blurs, offsets, floods,
composites, blends, colour matrices, turbulence, displacement). Strokes thinner than a
pixel are drawn as Chromium's Skia draws them, as fixed-point hairlines. On fifteen feature
sheets they match Chromium with a mean error of 0.1–0.7 of 255, and thin strokes drawn
at 0.45× to 1× match to 0.05–0.09.

**Text.** Traced SVGs carry their lettering as `<text>`. B1U reads the machine's TrueType
and OpenType fonts itself and lays text out the way Chromium does: font matching with
metric-compatible substitutes, kerning, ligatures, anchors, `textLength`, baselines,
decorations, and synthetic bold and italic. With the same fonts it matches Chromium to a
mean error of 0.05–0.85 of 255 on its text sheets, and 3.0 on a page of small text, where
Chromium hints the glyphs and B1U does not. Not yet: `textPath`, right-to-left text,
complex scripts and colour emoji.

**In-betweens.** `b1u inbetween` draws the frames between key drawings, the way an
animator's in-betweens are drawn. The spacing has slow out and slow in, anticipation and
overshoot, on ones, twos or threes. What does not move between the keys stays still. It has
two ways to work:

- Inked and painted keys are carried. A trained network (RIFE 4.25) finds where everything
  goes. Each in-between is the nearer key, moved whole and traced again, so lines keep their
  weight and nothing fades or doubles. What stands still in a shot is drawn once and lies under
  all its drawings, as a painted background does, so it does not shimmer.
- Pencil keys, and SVGs drawn by hand, go by their lines. The lines of the keys are paired and
  moved as rigidly as the keys allow, so a part that turns swings on an arc about its pivot
  and keeps its volume. Three or more keys carry the motion along a circle spline through
  them, so a breakdown bends the path.

Keys are SVGs, or pictures that the native tracer traces first. A timing chart (`--chart`) puts each
drawing exactly where an animator wants it between two keys. `b1u ground` draws the background of any
traced shot once for all its drawings. See [docs/VECTOR.md](docs/VECTOR.md).

**Scenes.** A `.b1v` scene animates SVG layers into video: eased keys, an idle sway, and a
camera with per-layer depth for parallax. Sequence layers play traced frames, with
cross-fades.

Setup, the scene format, the measurements and the limits are in
[docs/VECTOR.md](docs/VECTOR.md).

## PAINT: dense painted frames

PAINT mode (`mode paint` in a `.b1s`, chosen for every prompt) spends the
fabric's budget on pixel density instead of geometry. Every atom shoots one exact ray against
analytic primitives (ground, cylinders, boxes, interior planes), so all texture sits in true
perspective. It then layers procedural micro-detail on the hit, with anti-aliasing widths
taken from the pixel's world footprint. A second pass reads neighbours to add bloom,
chromatic fringe, split-tone grading, screen-tone halftone and film grain. Letterbox bars are
off by default (the painted references have none); `--param post.letterbox=1` adds them.

- **Forest template:** framing trunks with bark fissures, moss, and ivy, each forking into spreading limbs (oblique cylinders traced like the trunks) that climb into its crown. The near trunks fork above the frame and rise straight out of the picture. Mossy masonry ruins and a shrine, with the undergrowth kept low in front of them; each stone is a distance field with its edges worn round and its faces eroded and pitted. A winding path of flagstones with grassy joints, cracks, and moss. Thin grass blades in clumps and flower clusters. Canopy dapple, cast trunk shadows, god rays, and drifting pollen. Anime leaf clumps in depth-tested layers, built from the new `voro` cellular op, their edges broken into pointed leaves.
- **Corridor template:** a school hallway in low sun, framed as its painters frame it: a low camera, a high ceiling, the floor filling the lower half and the far doors large enough to read. Sunlight is traced from every point back through the window wall, so frames, meeting rails, the handrail and swaying pleated curtains print exact light patches, with penumbra that grows away from the glass. The same test, integrated along each view ray near the windows, gives volumetric light shafts and the dust motes floating in them. Other detail:
  - Floor and ceiling: large glossy vinyl tiles reflect the hall through one Fresnel-weighted bounce, painted the way hall floors are painted: what is brighter than the floor (the windows, the lights) shows in it, what is darker only shades it a little (`corr.floor_tile=0` paints waxed, staggered floorboards with a softer reflection instead). The ceiling has acoustic tiles, beams, and fluorescent fittings.
  - Window wall: low glass bays with a handrail across them, over a low wall in deep shadow.
  - Other wall: glazed by default, the shaded side of an open walkway, with dark frames, a warm handrail and skirting, and the school's trees lit from in front through the glass. `corr.left_glass=0` paints the classroom side instead: sliding doors with glazed panels, class plates, frosted windows, notice boards with pinned papers and text lines, and a hydrant box with its red lamp.
  - Through the glass: sky, stratus clouds, distant blocks with lit windows, utility poles with sagging wires, and tree clumps (backlit on the sun side), each on its own parallax plane.
  - At the end of the hall: glazed double doors between glass side panels, bright but readable.

```sh
./bin/b1u render "an anime school hallway at sunset" -w 1920 -h 1080 -o hall.png
./bin/b1u video  "a forest path with stone ruins" -d 8 -o forest.avi
```

## STROKE: painted and drawn frames

Add "oil painting", "painterly", or "impasto" to a prompt, or "sketch", "pencil", or
"drawing". B1U then repaints or redraws the rendered frame, stroke by stroke, on the
fabric. The finish is a stack of extra passes appended to any compiled program: painted
scenery, painted fights, or a hand-written atom program. It works live as well as offline.

1. **Flow field:** each frame's luminance becomes a Sobel structure tensor, smoothed into a coherent flow field.
2. **Oil:** three layers of brush strokes go down, coarse to fine.
   - A pre-pass computes every stroke once and stores it in a cell grid on the memory stack: flow at its seed, colour averaged along its spine, a per-stroke value and temperature shift, and local detail.
   - Each atom then gathers the strokes seeded around it. Strokes taper, show their bristles, and run dry toward the tail. The highest-priority covering stroke wins.
   - Fine strokes land only where the image has detail, as a painter refines.
   - Finally the paint height is lit as impasto relief, with canvas weave where the paint is thin.
3. **Sketch / pencil:** graphite goes onto toothy paper.
   - Three hatching families are switched on by tone. They wobble, and they lift and break with pencil pressure.
   - Doubled contour lines come from jittered luminance edges.
   - Sketch adds a light wash of the scene's colour; pencil is pure graphite.

- **Film** ("35mm film", "film grain", "celluloid"): a photochemical print.
  - The frame weaves in the gate, and highlights bloom red through the emulsion (halation).
  - Grain clumps per dye layer and is strongest in the midtones.
  - Exposure flickers, and the print carries dust and the odd scratch.
  - All of it is keyed on the frame number, so every frame differs and every render is identical.

```sh
./bin/b1u render "two fighters duel in a dojo oil painting" -o oil.png
./bin/b1u video  "a forest path with stone ruins pencil" -d 8 -o pencil.avi
./bin/b1u video  "an anime school hallway at sunset 35mm film" -d 8 -o film.avi
```

Sizes are defined at 540p and scale with the frame, so a program compiled once paints
identically at any resolution and under dynamic-resolution streaming.

## SYNTH: pixels from a learned corpus

`b1u learn` turns videos and images into a sealed corpus: their frames, where each frame's
drawn subjects are, and a caption for each source. `--corpus` then generates every final
pixel from those learned frames on the Atom Fabric. B1U's own render of the prompt is the
guide that decides the world, the light, and where the characters stand. A PatchMatch search
over a stacked fabric, refined coarse to fine with EM texture rounds, copies the corpus's real
linework, cel shading, and painted texture into that layout. There is no neural network: the
corpus is the weights, and inference is a deterministic search. The tests check that every
generated pixel is a corpus pixel and that output is identical across thread counts. See
[docs/SYNTH.md](docs/SYNTH.md).

```sh
./bin/b1u learn forest.mp4 --tags "forest ruins path stone trees" ref.png --tags "forest ruins" -o anime.b1w
./bin/b1u render "a forest path with old stone ruins and god rays" --corpus anime.b1w -o still.png
./bin/b1u video  "a forest glade at dawn" --corpus anime.b1w -d 6 -o glade.avi
./bin/b1u serve  --corpus anime.b1w     # the live studio generates from the corpus too
```

## Tensors and parameters

Every number B1U computes or is driven by can be captured and replayed exactly. `--dump-tensors`
writes a sealed `.b1w` pack containing:

- every fabric plane as f32 [H,W], plus the display frame;
- the uniform bank and the atom program's bytes;
- every resolved parameter, with provenance.

`b1u tensor info|stats|diff|convert|png` inspects, compares, and requantises packs. Diffs
report ULP distance, and f16 conversion is checked exhaustively. `b1u params` lists a
template's palette, light, and grading parameters by name, and `--params` / `--param`
overrides them. They travel in the scene IR as `param` lines. These are authored and
procedural parameters, not trained weights. See [docs/TENSORS.md](docs/TENSORS.md).

```sh
./bin/b1u params "an anime school hallway at sunset" -o hall.b1w
./bin/b1u render "an anime school hallway at sunset" --param corr.sun=2.8,1.0,0.4 --dump-tensors snap.b1w
./bin/b1u tensor diff snap.b1w other.b1w      # bit-identical? else max |d|, RMS, max ULP per tensor
```

## The Atom Fabric

The fabric is a 2D array of **atoms**, one per output pixel, specified at 1 µm pitch. Each
atom has 64 float registers and a vertical **memory stack** of up to 64 planes. Atoms
are grouped in 16×16 **tiles**. One instruction stream is broadcast to all tiles; control
flow (`jany`, `jnone`, `loop`, `call`) is tile-uniform; `barrier` splits passes. Atoms
read neighbours (`ldn`), gather (`gather`), and sample (`sample`) from the stack, and
write their own cells (`stp`). This is the architecture of a pixel-processor array.

- **ISA:** 67 opcodes, 8-byte instructions. See [docs/ISA.md](docs/ISA.md).
- **Assembly:** `.b1a` text with labels, aliases, metadata, and a constant pool. Disassembly round-trips byte-identically.
- **Binary:** `.b1x` carries a seed, a plane count, a SHA-256 of the executable content, and provenance metadata. Tampered binaries are rejected.
- **Verifier:** checks operand ranges, labels, control flow crossing barriers, and plane read/write races.
- **Determinism:** registers read as zero at the start of every pass on every tile, and the RNG, noise, and hashes are seeded. Output is bit-identical across 1–N worker threads, and the tests check this.
- **Uniformity tracking:** ops on values that are equal across a tile execute once instead of 256 times. This exact optimization is verified bit-identical against full-lane execution.
- **Tooling:**
  - `B1U_PROFILE=1` gives a per-instruction profile.
  - `B1U_POISON=1` NaN-poisons registers to catch read-before-write.
  - `--dump-planes` writes the memory stack as images.
  - `--dump-tensors` captures the memory stack as exact f32 tensors.
  - `b1u trace --pixel X,Y` lists every instruction one atom executed, with operand values, results, bit patterns, branch outcomes, and the first non-finite value.

Write programs by hand:

```sh
./bin/b1u video --program examples/asm/plasma.b1a -d 6 -o plasma.avi
./bin/b1u video --program examples/asm/life.b1a -w 320 -h 180 -d 8 -o life.gif   # Conway's Life, one atom per cell
./bin/b1u compile "a forest path at dusk" -o forest.b1x --asm forest.b1a         # see what a prompt compiles to
```

## Quantum circuits

`b1u quantum circuit.b1q` runs exact state-vector simulation on the fabric. Each atom holds
one complex amplitude, and every gate is an atom program that gathers its partner
amplitude and applies the unitary, with any number of controls. It supports
`h x y z s sdg t tdg sx rx ry rz p u3`, controlled forms (`cx`, `ccx`, `cp`, `crz`, …),
`swap`, `mcx/mcz`, mid-circuit `measure`, `shots`, and the macros `qft`, `iqft`, `grover`,
`ghz`, and `bell`. Results are checked against an independent double-precision simulator
in the test suite. The 10-qubit Grover example finds its target with p = 0.99945, matching
theory. See [docs/QUANTUM.md](docs/QUANTUM.md).

## Video-game integration

`include/b1u/game.h` and `src/game/game.c` implement **ORB DRIFT**, a lane runner whose
whole world is a B1U scene rendered by the fabric:

- **Dynamic objects:** host-driven positions through uniforms.
- **Sparse repetition:** obstacles and gems exist where a seeded hash says so. The game logic queries the same hash functions as the atom program, so collisions match the pixels exactly.
- **Determinism:** `bin/b1u-game-demo` plays with an autopilot, records AVI, and replays the run to verify bit-identical frames. You can also play it in the browser studio.

Any host engine can embed B1U the same way through `include/b1u/b1u.h`:

```c
b1u_engine *e = b1u_engine_new(1280, 720, 0);
b1u_engine_set_prompt(e, "pixel art castle on hills at sunset", 7, err, sizeof err);
b1u_engine_set_input(e, 0, player_x);          // in0..in3 reach atom programs as @in0..@in3
b1u_engine_render(e, t, frame, rgb, err, sizeof err);
```

## Measured performance

These numbers come from a 4-vCPU cloud container at 640×360 (one `render` call each, compile
included):

| content | ms / frame |
|---|---|
| PAINT corridor (shafts, motes, floor reflection) | ~140 |
| PAINT forest (layered foliage, ruins, path) | ~320 |
| painted fight in the forest (two drawn characters, choreography) | ~340 |
| painted fight in a corridor | ~140 |
| STROKE oil finish (3 stroke layers + impasto), added to any of the above | ~+260 |
| SYNTH from a corpus (k=6, 3 levels; new shot), added to any of the above | ~+900 |

Live streaming adapts resolution to hold the requested frame rate.

## What is real, precisely

- **"No CPU, no GPU":** B1U targets its own machine, the Atom Fabric, and uses no GPU API, no SIMD intrinsics, no ML runtime, and no external library (the two built-in networks run in B1U's own C code). Software still has to execute on physical hardware. Today the fabric is emulated by worker threads on whatever processor runs B1U. The ISA is specified so it could be implemented directly in silicon as a pixel-processor array, but that chip does not exist yet.
- **Quantum:** this is exact mathematical simulation. Memory and time grow as 2ⁿ (limit 22 qubits), so it reproduces what an ideal quantum computer would output without providing physical quantum speed-up.
- **Learning:** `b1u learn` decodes PNG itself. For video containers and JPEG, which B1U has no decoder for, it uses an installed `ffmpeg` only to get raw RGB frames. Rendering, synthesis, and every output codec remain B1U's own. SYNTH reproduces what its corpus contains and does not invent material the corpus lacks.
- **Vector tracing:** `b1u vectorize` runs a neural network (Unlimited-SVG, through PyTorch in a separate Python process) when it is installed. Its weights (6.7 GB) are not part of this repository. Otherwise it uses the native tracer, which is plain C. Either way it redraws pictures it is given; it does not generate pictures from prompts. The native tracer's colour mode posterizes soft film frames into bands of flat or shaded regions, and its line-art mode gives each stroke one width. Its ink mode keeps tapering lines, solid blacks and soft shading; it first enlarges the frame with a network from Real-ESRGAN, which guesses fine detail, and the SVG says so. Drawing, animating and encoding the SVGs are B1U's own code.
- **Generation:** prompts compile to procedural scenes within the vocabulary above. That covers a wide, growing space, but it is not open-ended photoreal generation of arbitrary concepts; unbound words are reported as such.

## Layout

```
include/b1u/     public headers (b1u.h umbrella)
src/fabric/      Atom Fabric VM, ISA tables, assembler, verifier, program builder
src/codec/       deflate/inflate, PNG, JPEG, GIF, AVI, WAV, Y4M
src/sem/         lexicon, prompt → scene compiler, .b1s format
src/render/      3D scene compiler, host animation, combat choreography
src/motion/      KAGENASHI JMV motion-design compiler + director
src/paint/       PAINT dense 2.5D painter (forest, corridor) + parameter registry; STROKE finish (oil, sketch)
src/synth/       SYNTH: corpus learning, PatchMatch/EM pixel synthesis on the stacked fabric
src/svg/         SVG reader + rasterizer (Skia's analytic coverage, ported), filters, font reader + text layout, vector scenes (.b1v), tracing plumbing, native tracer (colour, line art, ink), in-betweener
src/nn/          the two built-in networks, each with its weights as a .b1w pack, its licence and the C code that runs it: the enlarger (Real-ESRGAN's anime network) and the motion between two pictures (RIFE 4.25)
src/audio/       music, foley, formant voice
src/quantum/     state-vector circuits on the fabric, .b1q interpreter
src/serve/       HTTP live studio
src/game/        ORB DRIFT
tests/           unit/property tests, CLI integration script
examples/        atom programs, quantum circuits, game demo
tools/eval/      evaluation gate (Python): metrics, baseline, regression check
tools/usvg/      Unlimited-SVG sidecar (Python): image -> SVG on CUDA or CPU, used by b1u vectorize
tools/nn/        pack the two networks' published weights into .b1w files (Python, checks their SHA-256)
tools/b1w-rs/    independent .b1w reader/verifier/writer (Rust, std only): format conformance
tools/farm/      render farm (Go, stdlib only): shards a video across processes, bit-identical
tools/api/       the HTTP API as a typed contract + client (TypeScript), with a contract test
tools/api-php/   the HTTP API client for PHP (same contract), with an independent PNG decoder
tools/scene-dsl/ compose .b1s scenes in code (Ruby): named materials, loops, overrides
include/b1u/b1u.hpp  C++ SDK (header-only RAII; tests in tests/cpp)
bindings/java/   Java binding (JNI): engines on any thread over one shared corpus; `make shared` builds libb1u.so
include/b1u/ffi.h  flat C ABI for foreign bindings: handles, numbers, UTF-8 text and bytes, no structs
bindings/csharp/ C# binding for .NET 8 (P/Invoke over ffi.h)
bindings/dart/   Dart binding (dart:ffi over ffi.h, no package dependencies)
bindings/swift/  Swift binding (native C import of ffi.h through a module map; Swift 6 mode)
bindings/kotlin/ Kotlin layer over the Java binding: engine { }, lazy video frames(), option text
tests/js/        browser test of the live studio's JavaScript (Playwright, headless Chromium)
docs/            architecture, ISA, scene format, quantum, tensors/parameters, synth, eval, API
```
