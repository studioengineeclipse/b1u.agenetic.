# SYNTH: pixels from a learned corpus

SYNTH generates a frame's final pixels from real frames that B1U has learned. Every output
pixel is a pixel that was actually drawn, painted, or filmed in the corpus, so the linework,
cel shading, brush texture, film grain, and compression texture of the reference material all
carry through. B1U's own render of the prompt acts as the **guide**. It decides what goes where:
the world, the light, and where the characters stand. The corpus decides how every pixel looks.

There is no neural network. Like any non-parametric model, the corpus *is* the weights, and
inference is a deterministic, seeded search on the Atom Fabric. The same corpus, prompt, and
seed produce byte-identical frames at any thread count.

```sh
# learn: decode, sample, caption, and seal a corpus (the "weights")
b1u learn forest.mp4 --tags "forest ruins path stone trees moth creature" \
          fight.mp4  --tags "fight woman girl red outfit man street" \
          ref.png    --tags "forest ruins path" \
          -w 960 -h 540 --every 0.25 -o anime.b1w

# generate: any render, video, or live session can take a corpus
b1u render "a forest path with old stone ruins and god rays" --corpus anime.b1w -o still.png
b1u video  "a forest glade at dawn" --corpus anime.b1w -d 6 -o glade.avi
b1u render "..." --corpus anime.b1w --guide guide.png     # also save the guide frame
b1u serve --corpus anime.b1w                               # live studio: every stream, still and video
B1U_SYNTH_DEBUG=dbg/x b1u render "..." --corpus anime.b1w   # dump stacked bands, subject maps, field
```

## The corpus (`.b1w`)

A corpus is an ordinary sealed tensor pack (see [TENSORS.md](TENSORS.md)):

| tensor | dtype / shape | contents |
|---|---|---|
| `frames` | u8 [N,H,W,3] | the learned pixels, scaled to cover W×H and centre-cropped |
| `source` | i32 [N,2] | source file index and time in ms for each frame |
| `subject` | u8 [N,H,W] | where each frame has drawn subjects (characters, creatures) |

The pack metadata records the source files, the size, the sampling interval, and
`tags.<i>`, the caption for source *i*.

**Decoding.** PNG input is decoded by B1U's own decoder. B1U has no H.264 or JPEG decoder,
so video containers and JPEG input are decoded by `ffmpeg`, if it is installed, into raw
RGB. It is used only for that.

**Sampling.** Frames are taken every `--every` seconds, and near-duplicates of the previous
kept frame are dropped.

**Subject maps.** The map separates drawn subjects from painted scenery without a neural
net. It combines three cues:

1. **Ink.** Characters and creatures are inked: thin lines darker than both sides. Painted
   backgrounds are not. Line density, relative to the frame's own median (so a halftone or a
   busy painting does not count as all subject), finds inked cores.
2. **Motion.** For video, each frame is compared with its neighbouring frames from the same
   source after the camera's shift between them is removed. The shift is searched at quarter
   resolution, then refined to the pixel. Whatever still differs is moving against its world,
   which catches characters whose outlines are soft.
3. **Colour.** The cores from 1 and 2 give a colour model of the subjects, and the far-away
   rest of the frame gives one of the scenery. Colours far more likely on the subjects, and
   within reach of a core, join them. This fills the cel areas between the lines, such as a
   jacket or a wing.

Each map is split into connected components, one per character, and each component records
its box, colour and silhouette.

**Captions.** Captions are how a prompt finds its material, the same way a captioned dataset
is searched. They work as follows:

- Each prompt word is classified by B1U's lexicon as a **character** word (people, species,
  garments, traits, fighting, colours) or a **scenery** word.
- Corpus frames are ranked by how many of the prompt's words their source's caption carries.
- Scenery words rank the frames for the world. Character words rank the frames for the subject.

## Generation on the fabric

The fabric is stacked like a chip. The output region is on top. Below it, K corpus frames
chosen for the shot each occupy their own band of atoms, holding their pixels, structure
features, and subject map in the memory stack. A field entry `(k, x, y)` addresses corpus atom
`((k+1)·Hp + y)·W + x` and is read with `GATHER`. Every pass begins with a tile-uniform branch
that retires corpus tiles, so the stacked corpus costs memory, not time.

The memory-stack planes are laid out as follows:

| planes | output region | corpus bands |
|---|---|---|
| 0–2 | the guide's colour | the corpus pixels |
| 3–5 | the guide's structure features | the corpus's structure features |
| 6–8, 9–11 | nearest-neighbour field, ping-pong | — |
| 12 | match error | — |
| 13–15 | the generated pixels | — |
| 16 | the guide's subject mask | the corpus subject map |
| 17 | which aligned character slot an atom starts on | — |
| 18 | per-atom guide weight (low in plate holes) | — |
| 19 | texture energy (only when `--energy` > 0) | texture energy |

### Choosing the frames

Frames are chosen in this order:

1. **Captions** decide the tier: frames carrying more of the prompt's words come first.
2. A **descriptor** ranks frames within a tier. It combines tone and colour layout on a 4×4 grid,
   contrast, and texture energy (busy foliage and drawn detail versus flat walls and sky).
   Near-duplicates are skipped.
3. Each **figure** in the guide gets its own slot, or two when there is one figure. The slot holds
   the corpus character that fits best. Fit is judged by:
   - caption, scored on the prompt's character words;
   - silhouette overlap (IoU on a 24×24 grid);
   - completeness (characters cut off by the frame edge cost more);
   - colour;
   - scale (magnifying a small subject blurs it).

   The frame is resampled so that this character's box lands on that figure's box. Atoms on a
   figure start their search on it, in place. Figures are PAINT's drawn characters, fighters
   included; they write their coverage to plane 16.

### Matching

A match costs the following terms:

| term | what it measures |
|---|---|
| **guide** | Low-passed luminance and colour at 5 sparse taps. The guide is moved into the corpus's tonal language first: luminance is matched in mean and spread, colour is moved halfway. The low pass means the guide controls layout, light, and colour masses but none of the drawing. |
| **texture** | Full-resolution colour at a 3×3 grid of taps between the current output and the corpus patch. This term makes every output patch converge to a real corpus patch. |
| **subject** | Drawn subjects are copied where the guide has a character, and painted scenery elsewhere. B1U's figures write their coverage to plane 16, and the engine hands it to the post stage. |
| **placement** | A weak prior: ground comes from ground and canopy from canopy. |
| **anchor** | On the guide's character, moving away from the aligned subject costs, so the character copies as a whole and only deforms to fit. |

### Iterations

1. **Pyramid.** Levels run from coarse to fine; at 360p that means ¼, ½, and full resolution.
   At the coarsest level, a random field is followed by eight guide-only PatchMatch passes and a
   vote.
2. **EM rounds.** Each round is four PatchMatch passes with the texture term against the last
   vote, then a new vote.
3. **Pass structure.** A pass propagates by jump flooding at halving distances. Continuing a
   neighbour's copy is favoured, which keeps whole drawn structures intact. A random search
   around the best match and one exploration into another corpus frame follow.
4. **Moving up a level.** The field and the pixels are carried to the next level.
5. **Final vote.** Each atom collects the corpus pixels that its 3×3 neighbourhood's matches
   place on it, weighted by match quality and with its own match counted more. In coherent
   regions this reproduces the corpus exactly; seams average a few candidates.
6. **Grade.** The output's mean and spread, in the matching space, move part of the way
   toward the guide's, so the shot keeps the prompt's light.

### Characters

B1U's figure decides where a character stands and how large it is. The corpus character
brings everything else: its silhouette, drawing, colours and pose.

1. The aligned corpus frame is composited into the guide around each figure, feathered into
   B1U's world, so the guide asks for that character itself.
2. The guide's subject mask there becomes the corpus character's own.
3. The tonal transfer is skipped on composited material: it is already in the corpus's
   language, so an in-place copy costs nothing.
4. A strong anchor (`--anchor`) keeps the character in one piece. Search only deforms it
   where the world meets it.

### Background plate

When the shot has characters, the cleanest of the shot's world frames (by rank and least
subject coverage, with its own characters masked out) is laid under the guide at strength
0.8. The world then copies coherently from a real background instead of being rebuilt from
B1U's flat guide geometry. In video the plate pans with B1U's camera, following the guide's
measured shift between frames. `--plate v` sets the strength (0 turns the plate off), and
`--plate auto` restores the default.

**Plate holes.** Where the plate's own frame had characters, the plate is masked out and
B1U's guide shows through. That guide is often flat geometry, such as an object with no
corpus counterpart, so the guide term is down-weighted there (plane 18). The world in the
holes is then synthesised from the corpus by coherence with its surroundings, as in
PatchMatch inpainting. On the fight benchmark this halves the patch error (0.0250 → 0.0123)
and lowers flicker (12.39 → 11.88), with no regression on any case.

**Filling holes (opt-in, `--fill-holes`).** The plate's character holes can instead be
filled by continuing the background around them (push-pull). This is done only when the
plate frame comes from a video clip, where its masks had motion evidence. A still's masks
rest on ink alone, and they can mark large false regions. On the fight benchmarks the fill
trades:

| measure | change |
|---|---|
| flicker | −21% to −25% |
| jumps | 10–14 → 1–2 |
| patch error | −55% |
| coherence | −1.1 to −1.3 points, also among atoms with drawn detail |

It is not a pure improvement, so it is not the default.

Rejected by the evaluation gate:

- Filling the holes with a smooth push-pull fill improved the fight more (8.57 flicker, 2 jumps).
  But when corpus subject maps mark large false regions, as B1U's own outlined foliage does, the
  fill replaces real background with smooth colour, and the synthetic character case regressed.
- Mosaicking the holes from other world frames brought in their characters' remnants.

### Video

- **Continuing a shot.** Frame *n+1* continues the field from frame *n*. The chosen corpus
  frames stay. The previous frame's pixels are the texture target of the first round, which
  holds the drawing steady from frame to frame.
- **Moving characters.** Characters move as they were drawn. Each subject slot steps through
  the following frames of its own source clip at the corpus's sampling rate (0.25 s, which at
  12 fps is animating on threes), ping-ponging at the ends of its own shot in that clip. A cut
  in the source (the shot descriptors of two consecutive frames more than `SRC_CUT`, 0.45,
  apart) ends the span, so a character never jumps to another shot. Each step tracks the
  character by silhouette, place and size, and re-places it on B1U's moving figure. A step
  that changes it by more than `SLOT_TRACK` (1.2) is not the same character moving, and the
  slot holds its frame. On the atoms of an accepted step, the new pose replaces the old one as
  the texture target.
- **Cuts.** A cut in the guide (a mean change above `--cut`, by default 0.06) starts a new
  shot with the full pyramid. Inside one video, a cut keeps the world bands and the plate (the
  same place, seen anew) and picks the characters again for the new framing, so a close-up
  gets a close-up drawing rather than a magnified small one.

## Options

Option values are taken as given, so 0 means 0. A value outside an option's range is an error
rather than being silently clamped. `b1u serve --corpus` applies the same options to every
live session.

| option | default | meaning |
|---|---|---|
| `--k N` | 6 | corpus frames stacked per shot |
| `--iters N` | 3 | EM rounds at the coarsest level |
| `--structure v` | 2 | weight of the guide's layout against the corpus texture |
| `--blur px` | H/60 | guide low-pass radius |
| `--coherence v` | 0.3 | bias toward continuing a neighbour's copy |
| `--place v` | 0.04 | placement prior |
| `--subject v` | 0.4 | subject channel weight |
| `--chroma v` | 0.35 | colour weight relative to luminance in the match |
| `--energy v` | 0 (off) | texture-energy channel (busy against flat), for guides whose surfaces are textured like the corpus's |
| `--grade v` | 0.5 | how far the output's colour moves toward the guide's light |
| `--sharp v` | 4 | final vote: weight of the atom's own match against its 8 neighbours |
| `--anchor v` | 20 | how rigidly an aligned corpus character keeps its shape on its figure |
| `--plate auto\|v` | auto | background plate strength 0..1 (auto: 0.8 with characters, off for scenery; 0: off) |
| `--fill-holes` | off | fill the plate's character holes when its masks had motion evidence: steadier video, slightly more fragmented drawing |
| `--synth-mix v` | 0 | blend of the guide's own colour |

`--sharp 1e6` makes every atom show exactly its own match. The test suite uses this to
check provenance: **every generated pixel is a pixel of the learned corpus**. It also checks
thread invariance, the corpus seal, caption ranking, and continued fields.

## Performance

On a 4-vCPU container with k = 6, three levels, and the default rounds:

| size | new shot | continued video frame |
|---|---|---|
| 640×360 | about 0.8–1.0 s (4.5 G atom operations) | less |
| 960×540 | about 2.2 s (11 G atom operations) | about 1.3 s |

A 960×540 video changes by about 1.2/255 per frame on average, so the drawing holds steady.

## Limits, precisely

Characters are real drawn characters from the corpus, re-placed and re-timed by B1U's
staging. Their poses are the poses the corpus drew; B1U chooses which, where, how large, and
when.

SYNTH can only show what its corpus contains. A prompt whose world or characters the
corpus has never seen is rebuilt from the nearest material it does have. The result
improves with captioned, on-topic corpora: forest scenes for forests, and the character you
want for characters. Characters are copied, with deformation, from aligned corpus subjects;
SYNTH does not invent a new character design that appears nowhere in the corpus.
