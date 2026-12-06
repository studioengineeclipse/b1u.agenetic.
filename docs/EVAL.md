# Evaluation gate

`tools/eval/b1u_eval.py` measures renders and compares them with a blessed baseline
(`tools/eval/baseline.json`). It refuses changes that make the output measurably worse.

```sh
make eval                                              # check every case that can run here
B1U_EVAL_CORPORA=/path/to/corpora make eval            # include cases on private corpora
python3 tools/eval/b1u_eval.py run --cases fight-360   # measure only
python3 tools/eval/b1u_eval.py bless                   # accept the current output as the baseline
```

## Cases

Cases are defined in `tools/eval/cases.json`.

**Synthetic cases** learn their corpus from B1U renders, so they run anywhere:

- `syn-still` and `syn-video` use scenery only. The integration suite checks them.
- `syn-chars` also includes B1U-drawn characters, so it exercises character slots,
  compositing and the plate.

**Private-corpus cases** (`forest-540`, `fight-360`) run when `B1U_EVAL_CORPORA` points at
prebuilt corpora. These are identified by their pack seal.

**Learned-corpus cases** (`fight-learn`, `fight-learn-fill`) learn their corpus from source
clips when `B1U_EVAL_SOURCES` points at them. These are identified by their sources (the
bytes of each file, its caption) and the learn settings, not by the resulting pack, so a
change to learning itself, such as subject detection, is judged on its results. The
synthetic corpora are identified by their recipe in the same way.

**Likeness cases** (`ref-forest`, `ref-hallway`) need no corpus. They render the prompt
alone at four seeds and score how much the frames look like a reference image, a painted
background from `B1U_EVAL_SOURCES`. They measure what B1U's own painter makes, before any
synthesis. The first five scores do not depend on where things are in the frame:

- **palette**: overlap of the 8×8×8 RGB histograms;
- **hue**: overlap of the hue histograms of the saturated pixels;
- **tone**: overlap of the luminance histograms;
- **texture**: overlap of the histograms of gradient strength (how busy, how soft);
- **spectrum**: how closely the luminance power spectrum falls off, 100 − 50 × |slope difference|.

The sixth does:

- **framing**: whether the frame is composed like the reference. It is the mean of two
  parts, ×100:
  - where the masses of light and dark lie: the correlation of the two 16×9 luminance
    maps, negative values counted as 0;
  - which way the main lines run, and where: the cosine of the two gradient-orientation
    energy maps (8 directions in 8×5 cells, at 160×90).

  A reference's thin black bands at its top or bottom are cropped off first: they are not
  part of the picture. (The hallway reference has 23 rows at the top and 4 at the bottom;
  the forest's has 10 at the top. Earlier sections say the references have no bars. Those
  bands are too thin to frame a picture, but they are there, and the five statistics above
  still see them.)

Each is 0..100, averaged over the seeds, so one lucky seed does not decide. Each may not
drop by more than 1 point.

A case whose corpus or reference is missing or different is reported **SKIPPED**, never
passed.

## Metrics

| metric | meaning | gated |
|---|---|---|
| digest | SHA-256 of the output frames: equal means nothing changed (**IDENTICAL**) | passes outright |
| flicker_median / mean / max | mean \|RGB difference\| between consecutive frames, 0..255 | may not grow beyond tolerance |
| jumps | frames that change by more than 20 | may not grow |
| patch_error | the synthesiser's final mean patch distance | may not grow by more than 2% |
| coherence | share of atoms continuing their neighbour's copy | may not drop by more than 0.5 points |
| coherence_detail | the same, among atoms where the output has drawn detail (gradient above median) | may not drop by more than 0.5 points |
| layout | correlation ×100 of the output's and the guide's luminance, box-averaged to 1/16 scale, frame 0 | may not drop by more than 2 points |
| detail | mean luminance gradient | reported only (sharper is not always better) |
| wall_s, peak_rss_mb | time and peak memory of that render's process | warn beyond 1.5× / 1.25×; fail with `--strict-perf` |

**Why `layout` exists.** `patch_error` and `coherence` reward closeness to the corpus. On
their own they would score "copy one corpus frame whole and ignore the prompt" as the best
possible output. `layout` measures what the prompt contributes: B1U's guide frame (written
with `--guide`) sets where the masses of light and dark sit. A change that lets the corpus
override that composition fails the gate even when its patch metrics improve. The guide is
written alongside the output and does not change it, so digests are unaffected.

## Why it exists

Commit `0309189` shipped a regression: the fight benchmark's median flicker rose from 12.39 to
14.08, and its jumps from 10 to 12. The cause was removing the morphological opening from guide
figure masks during a debugging step whose hypothesis was later falsified. The gate rejects
that build (exit 1) and passes the fix (**IDENTICAL**).

The regressed build had a *lower* patch error (0.0215 vs 0.0250). That is why no single
metric is trusted alone.

The gate also keeps trade-offs out of the default. Filling plate holes lowered flicker on the
fight benchmarks by 21–25% but cost 1.1–1.3 points of coherence. The hypothesis that the
coherence loss was confined to smooth regions was tested by adding `coherence_detail`. It
was falsified: detail coherence fell just as much, while the same metric flags a known-bad
fill strongly (−6.6 points). So the fill ships as the opt-in `--fill-holes`, and its own
case tracks it. Once `layout` existed, the baseline showed a second cost. On the same corpus the
fill keeps less of the prompt's composition: layout 20.97 against 39.95 without it.

## Re-blessing the fight cases: the guide changed

Prompts no longer produce 3D scenes. Every prompt now paints its world, and a fight is two
drawn characters animated by the choreography (see `docs/ARCHITECTURE.md`). The fight cases'
guide therefore changed from the 3D cel-shaded render to the painted, drawn fight. The
scenery cases stayed **IDENTICAL**. The three fight cases were re-blessed on the same corpora,
because their old baselines measured a guide that prompts no longer produce:

| measure | `fight-360` | `fight-learn` | `fight-learn-fill` |
|---|---|---|---|
| flicker median | 11.92 → 7.96 | 11.44 → 3.90 | 9.18 → 4.03 |
| flicker max | 24.21 → 31.12 | 31.35 → 24.86 | 23.41 → 24.52 |
| jumps | 10 → 12 | 14 → 2 | 2 → 2 |
| patch error | 0.0121 → 0.0116 | 0.0121 → 0.0107 | 0.0054 → 0.0083 |
| coherence | 47.5 → 40.6 | 47.8 → 40.5 | 47.2 → 39.8 |
| coherence among detail | 48.0 → 48.2 | 47.1 → 42.4 | 46.1 → 42.7 |
| layout | 41.09 → 51.94 | 39.83 → 55.61 | 20.73 → 48.86 |

The painted fight is steadier (median flicker down 33–66%) and keeps more of the prompt's
composition (layout up 11–28 points). It costs 7–8 points of coherence: the corpus
characters are copied in shorter runs. That loss, and `fight-360`'s higher maximum flicker
and two extra jumps, are what the next changes to the fight cases are measured against.

## Fitting the painter to two painted backgrounds

The painter was reworked to look like two painted anime backgrounds (a forest with ruins, a
school hallway at sunset), then its named parameters were fitted to them.

- **Forest structure:**
  - foliage in two offset sheets of lobed leaf clusters, the upper one shading the lower;
  - a crown over each tree;
  - undergrowth beside the path, kept low in front of the ruins;
  - trunks that fork into limbs and branches;
  - bark plates, and form light on the trunks.
- **Hallway structure:**
  - glossy vinyl tiles that mirror the hall (`corr.floor_tile=0` keeps the waxed boards);
  - window trees broken into leaf sprays.
- **Fitting:** a coordinate search over the colour and grading parameters, scored by the
  likeness measures on seeds 7, 11, 23 and 42 (hallway: 2, 7, 11, 23).
- **Checking:** on seeds the fit never saw (3, 5, 19, 77), the committed painter against
  the new one:

| prompt | palette | hue | tone | texture | spectrum | mean |
|---|---|---|---|---|---|---|
| forest with ruins in sunlight | 44.48 → 62.45 | 59.09 → 93.72 | 81.19 → 72.08 | 76.78 → 94.10 | 82.12 → 96.51 | 68.73 → 83.77 |
| forest path with ruins (second prompt) | 34.92 → 42.20 | 46.41 → 60.49 | 73.39 → 71.98 | 74.92 → 84.47 | 88.09 → 93.79 | 63.55 → 70.59 |
| school hallway at sunset | 29.71 → 70.25 | 28.91 → 78.59 | 73.79 → 86.14 | 85.63 → 93.13 | 88.09 → 93.46 | 61.23 → 84.31 |

The fit traded the forest's **tone** for the other four measures (forest −9.1 points,
second forest prompt −1.4). The frames cover a narrower range of values than the reference,
with few bright sunlit areas. Round 2 (below) made most of it up.

## Re-blessing after the painter change: the guide changed again

Every gated case paints its guide with the painter, so the change moves them all. The
synthetic corpora also learn from it. The cases were re-blessed on the same corpora:

| measure | `syn-still` | `syn-video` | `syn-chars` | `forest-540` | `fight-360` | `fight-learn` | `fight-learn-fill` |
|---|---|---|---|---|---|---|---|
| flicker median | — | 2.14 → 1.90 | 1.47 → 2.06 | — | 7.96 → 8.32 | 3.90 → 4.63 | 4.03 → 4.98 |
| flicker max | — | 4.89 → 4.16 | 7.01 → 14.91 | — | 31.12 → 32.15 | 24.86 → 33.37 | 24.52 → 31.23 |
| jumps | — | 0 → 0 | 0 → 0 | — | 12 → 13 | 2 → 7 | 2 → 7 |
| patch error | 0.0896 → 0.0709 | 0.0940 → 0.0758 | 0.0401 → 0.0512 | 0.0200 → 0.0174 | 0.0116 → 0.0146 | 0.0107 → 0.0192 | 0.0083 → 0.0163 |
| coherence | 35.6 → 38.1 | 56.1 → 54.9 | 65.5 → 77.0 | 54.8 → 55.0 | 40.6 → 40.1 | 40.5 → 45.0 | 39.8 → 44.9 |
| coherence among detail | 43.9 → 48.4 | 65.1 → 64.1 | 77.6 → 87.8 | 60.0 → 57.8 | 48.2 → 44.9 | 42.4 → 52.1 | 42.7 → 52.4 |
| layout | 97.63 → 98.56 | 98.32 → 98.72 | 77.31 → 73.76 | 90.69 → 94.20 | 51.94 → 53.14 | 55.61 → 54.84 | 48.86 → 49.24 |

The likeness cases were blessed for the first time. At their own settings (960×540, the fit's
seeds), the committed painter against the new one:

| case | palette | hue | tone | texture | spectrum |
|---|---|---|---|---|---|
| `ref-forest` | 40.48 → 62.89 | 48.16 → 93.48 | 72.39 → 74.88 | 78.82 → 88.44 | 87.88 → 94.44 |
| `ref-hallway` | 29.35 → 70.09 | 28.77 → 78.11 | 73.73 → 85.49 | 66.88 → 72.73 | 82.79 → 87.09 |

What got better:

- Every likeness measure, on both references.
- `syn-still` on every measure.
- The forest scenery case: patch error −13%, layout +3.5.
- Coherence on the character cases: `syn-chars` +11.5, the learned fights +4.5 and +5.1.

What got worse, and is now what the next changes are measured against:

- **The fight cases' patch error.** `fight-360` +26%, `fight-learn` +79%,
  `fight-learn-fill` +96%. The learned fights went from 2 jumps to 7, and their maximum
  flicker rose by 7–9.
- **`syn-chars` flicker.** It comes from the first frames: frame-to-frame change is 14.9,
  then 6.7 and 3.4, settling to 1.0. The synthesiser takes longer to settle on the new guide.
  Its layout fell 3.6 points.
- **Small drops.** `forest-540` coherence among detail −2.2; `syn-video` coherence −1.2.

Likeness depends on the render size: the fit ran at 480×270 and the cases measure at
960×540. The hallway's texture is 93.1 at the small size and 72.7 at the large one, so the
fit should be repeated at the size people watch.

## Round 2: the reference's layout, refitted at the size people watch

The forest was laid out like the reference, then both scenes were refitted at 960×540.

- **Camera:** the scenery camera has a normal lens (focal 1.8, about 80° across); it was a
  wide one (1.2).
- **Forest layout:**
  - a broad paved way, about 3.5 m;
  - framing trunks at the frame's edges;
  - low ruin walls lining the path, the shrine stone down its middle;
  - far crowns in haze filling the middle distance;
  - the sun high to the upper right, its shafts coming in from there.
- **Foliage:**
  - each leaf mass is lit as a volume, bright on the side toward the sun;
  - trunk moss climbs in streaks;
  - ivy is dark between its leaves.
- **Ruin walls:** rows of cut blocks of uneven height, laid in staggered courses, with narrow
  joints. Here and there a block has fallen and lies at the wall's foot. Moss grows in patches
  on the tops as on the faces. Light bounced off the paving fills the faces turned from the
  sun. Before, a wall was one box with a solid green top and near-black ends.
- **Prompt words:** sakura, cherry blossom, maple and momiji now imply trees, so "cherry
  blossoms" alone paints a grove, not an empty field.
- **Refit:** the colours and the screen tone, now at 960×540, the size the likeness cases
  measure:
  - forest: dark and highlight foliage, stone;
  - hallway: wall, window-wall light, sunset horizon.

  The grain moves every frame, so it stayed out of the fit: raising it would add flicker.
- **The screen tone fades on small frames.** The fit raised the static dot screen to 0.338 on
  both scenes. That is not the measure being gamed: the references carry a printed screen of
  their own, a 45° lattice on a 4-pixel cell. Their fine texture is still stronger than ours:
  high-pass energy in flat areas is 18–21 in the references and 13–14 in our frames.

  At full strength on every frame size, though, the screen broke synthesis on the small cases:
  `syn-chars` coherence fell to 57.0%, `syn-still` to 27.3%. In a 320×180 frame a
  pixel-scale screen is no longer fine texture but a coarse pattern over the picture, and
  patches are matched on it instead of on the scene. So the screen now:
  - is at full strength from 480 lines up;
  - fades between 480 and 240 lines;
  - is gone at 240 lines and below.

Rejected in this round, because the measure did not show them helping:

- **Ivy on the near framing trunk:** −0.56 on the second forest prompt, and it turned the
  trunk into a mottled column.
- **A sky-lit edge on the trunks facing the path:** −0.25 forest, −0.02 second prompt, and
  barely visible.
- **A stronger, warmer wall fill (0.3):** −0.45 and −0.66. The fill was kept at 0.12, where it
  measures −0.27 on the second prompt (within the spread between seeds) and +0.03 on the
  forest. The cut blocks alone measure level with the plain boxes: −0.01 and −0.12.

On seeds the fit never saw (3, 5, 19, 77), at 960×540, the committed painter against the new
one:

| prompt | palette | hue | tone | texture | spectrum | mean |
|---|---|---|---|---|---|---|
| forest with ruins in sunlight | 61.94 → 68.55 | 93.82 → 94.56 | 71.44 → 82.16 | 89.31 → 90.79 | 94.84 → 99.00 | 82.27 → 87.01 |
| forest path with ruins (second prompt) | 42.02 → 48.06 | 59.58 → 61.23 | 72.33 → 80.82 | 83.86 → 87.44 | 94.81 → 97.24 | 70.52 → 74.96 |
| school hallway at sunset | 70.28 → 70.45 | 78.37 → 79.14 | 85.76 → 85.02 | 73.28 → 93.50 | 87.16 → 89.09 | 78.97 → 83.44 |

The forest's tone loss from the first fit is mostly made up: +10.7 points, and +8.5 on the
second prompt. The hallway's tone fell 0.7.

Re-blessed on the same corpora:

| measure | `syn-still` | `syn-video` | `syn-chars` | `forest-540` | `fight-360` | `fight-learn` | `fight-learn-fill` |
|---|---|---|---|---|---|---|---|
| flicker median | — | 1.90 → 1.74 | 2.06 → 1.86 | — | 8.32 → 8.36 | 4.63 → 4.64 | 4.98 → 5.00 |
| flicker max | — | 4.16 → 4.18 | 14.91 → 9.84 | — | 32.15 → 31.92 | 33.37 → 33.43 | 31.23 → 31.45 |
| jumps | — | 0 → 0 | 0 → 0 | — | 13 → 13 | 7 → 7 | 7 → 7 |
| patch error | 0.0709 → 0.0762 | 0.0758 → 0.0870 | 0.0512 → 0.0482 | 0.0174 → 0.0153 | 0.0146 → 0.0149 | 0.0192 → 0.0192 | 0.0163 → 0.0163 |
| coherence | 38.1 → 41.0 | 54.9 → 58.3 | 77.0 → 61.8 | 55.0 → 52.8 | 40.1 → 39.9 | 45.0 → 44.5 | 44.9 → 44.8 |
| coherence among detail | 48.4 → 47.6 | 64.1 → 64.5 | 87.8 → 68.1 | 57.8 → 55.9 | 44.9 → 44.0 | 52.1 → 51.5 | 52.4 → 51.9 |
| layout | 98.56 → 97.60 | 98.72 → 98.26 | 73.76 → 71.90 | 94.20 → 94.25 | 53.14 → 51.94 | 54.84 → 55.73 | 49.24 → 49.42 |

The likeness cases at their own settings (960×540, the fit's seeds):

| case | palette | hue | tone | texture | spectrum |
|---|---|---|---|---|---|
| `ref-forest` | 62.89 → 69.75 | 93.48 → 93.31 | 74.88 → 83.52 | 88.44 → 93.14 | 94.44 → 99.08 |
| `ref-hallway` | 70.09 → 70.22 | 78.11 → 78.94 | 85.49 → 84.69 | 72.73 → 93.70 | 87.09 → 89.10 |

What got better:

- **Forest likeness:** palette, tone, texture and spectrum.
- **Hallway likeness:** texture +21.0, the gap left open by the first fit.
- **`syn-chars` flicker:** its maximum 14.9 → 9.8, its median 2.06 → 1.86.
- **`syn-video`:** flicker median 1.90 → 1.74; coherence +3.4.
- **`syn-still`:** coherence +2.9.
- **`forest-540`:** patch error −12%.

What got worse, and is now what the next changes are measured against:

- **`syn-chars` coherence −15.2, among detail −19.7, layout −1.9.** It is the layout's doing,
  not the colours' or the screen's: the round-2 layout alone, before any refit, already
  measures 62.0 / 70.6 / 69.99.

  The case's corpus has three frames: the ruins (painted in winter at its seed), the girl,
  and the boy. The synthesiser takes most of the girl's spring forest from the winter frame,
  which it already did before. With the new layout, that patchwork is blotchier.
- **Patch error:** `syn-video` +15%, `syn-still` +7.5%.
- **Small drops:**
  - `forest-540` coherence −2.2;
  - `fight-360` layout −1.2;
  - `fight-360` and `fight-learn` coherence among detail −0.9 and −0.6.

## Round 3: no letterbox, a hall with an end, refitted

- **No letterbox bars by default.** The painted references have none. The bars had been
  flattering the spectrum measure: two black bands add contrast at the largest scale, which
  steepens the spectral slope. The reference's slope is −2.50; ours was −2.49 with the bars
  and −2.36 without them. `--param post.letterbox=1` still adds them.
- **The hall has an end.** Before, the corridor ran on into darkness. Now, 34 m down, it
  closes in a wall with a tall window full of evening light (mullions every 0.775 m, a
  transom), as in the reference.
- **A normal lens indoors.** The corridor's focal length is now 1.55, up from 1.05, so the
  end of the hall is not a pin-prick.
- **Softer reflections in the floor.** A ceiling light seen in the polished floor is a soft
  glow drawn out along the hall. Before, it was a sharp dash, and a row of them read as
  road markings.
- **Refit at 960×540, on the fit's seeds:**
  - hallway: window-wall light, floor tile, haze, vignette;
  - forest: haze and the highlight foliage.

  The paler window wall alone is worth +1.35 on the hallway, mostly in hue; the reference's
  right-hand wall is a pale lilac grey. The geometry alone (end wall, lens, reflections) took
  the hallway from 83.79 to 85.94, on the build without bars.

Rejected in this round, because the measure did not show them helping:

- **Foreground plants in the near corners,** five variants: −0.21 to −1.12 on the forest. The
  reference's corner foliage is a light green, about (77, 125, 94); ours came out darker and
  more teal, and brightening it did not help.
- **Finer foliage** (smaller leaf masses at every depth): −0.83 with the bars, −0.92 without.

On seeds the fit never saw (3, 5, 19, 77), at 960×540, the committed painter against the new
one:

| prompt | palette | hue | tone | texture | spectrum | mean |
|---|---|---|---|---|---|---|
| forest with ruins in sunlight | 68.55 → 68.13 | 94.56 → 94.06 | 82.16 → 84.02 | 90.79 → 94.87 | 99.00 → 95.65 | 87.01 → 87.35 |
| forest path with ruins (second prompt) | 48.06 → 47.72 | 61.23 → 62.12 | 80.82 → 81.20 | 87.44 → 90.45 | 97.24 → 95.36 | 74.96 → 75.37 |
| school hallway at sunset | 70.45 → 71.72 | 79.14 → 84.64 | 85.02 → 91.36 | 93.50 → 93.31 | 89.09 → 99.18 | 83.44 → 88.04 |

**What the bars are worth now.** Dropping the bars alone, before the refit, cost the forest
0.69 and the second prompt 0.18. After the refit they no longer help. The same new painter
with `post.letterbox=1` measures 87.36, 75.19 and 86.93 against 87.35, 75.37 and 88.04
without them. So the likeness measure no longer favours the bars, and the references have
none.

Re-blessed on the same corpora:

| measure | `syn-still` | `syn-video` | `syn-chars` | `forest-540` | `fight-360` | `fight-learn` | `fight-learn-fill` |
|---|---|---|---|---|---|---|---|
| flicker median | — | 1.74 → 1.81 | 1.86 → 1.94 | — | 8.36 → 8.35 | 4.64 → 4.61 | 5.00 → 4.99 |
| flicker max | — | 4.18 → 3.74 | 9.84 → 8.11 | — | 31.92 → 31.10 | 33.43 → 33.49 | 31.45 → 31.23 |
| jumps | — | 0 → 0 | 0 → 0 | — | 13 → 13 | 7 → 7 | 7 → 7 |
| patch error | 0.0762 → 0.0566 | 0.0870 → 0.0633 | 0.0482 → 0.0412 | 0.0153 → 0.0149 | 0.0149 → 0.0141 | 0.0192 → 0.0189 | 0.0163 → 0.0163 |
| coherence | 41.0 → 38.1 | 58.3 → 52.5 | 61.8 → 59.8 | 52.8 → 54.2 | 39.9 → 39.8 | 44.5 → 44.9 | 44.8 → 44.8 |
| coherence among detail | 47.6 → 45.7 | 64.5 → 61.9 | 68.1 → 67.4 | 55.9 → 57.0 | 44.0 → 44.1 | 51.5 → 51.8 | 51.9 → 52.8 |
| layout | 97.60 → 98.43 | 98.26 → 98.74 | 71.90 → 73.26 | 94.25 → 95.16 | 51.94 → 47.85 | 55.73 → 53.90 | 49.42 → 48.73 |

The likeness cases at their own settings (960×540, the fit's seeds):

| case | palette | hue | tone | texture | spectrum |
|---|---|---|---|---|---|
| `ref-forest` | 69.75 → 68.97 | 93.31 → 92.76 | 83.52 → 85.18 | 93.14 → 96.70 | 99.08 → 93.89 |
| `ref-hallway` | 70.22 → 71.77 | 78.94 → 84.56 | 84.69 → 91.22 | 93.70 → 93.42 | 89.10 → 99.18 |

What got better:

- **Hallway likeness:** +4.6 on unseen seeds. Hue +5.5, tone +6.3 and spectrum +10.1, from
  the hall's end, the lens and the paler window wall.
- **Forest texture:** +4.1 and +3.0 on unseen seeds; tone +1.9 on the first prompt.
- **Patch error:** −26% on `syn-still`, −27% on `syn-video`, −15% on `syn-chars`, −5% on
  `fight-360`.
- **Layout:** `syn-chars` +1.4, `forest-540` +0.9.
- **`forest-540` coherence:** +1.4.
- **Flicker maximum:** `syn-chars` 9.84 → 8.11, `syn-video` 4.18 → 3.74.

What got worse, and is now what the next changes are measured against:

- **`fight-360` layout −4.1 (51.94 → 47.85): the bars.** The layout score is the
  correlation between the output and its own guide. Two black bands in both images were
  correlation the synthesiser got for free. The same build with `post.letterbox=1` measures
  exactly 51.94. The city arena itself is unchanged.
- **The forest's spectrum: −5.2 on `ref-forest`, −3.3 and −1.9 on unseen seeds.** This is
  also the bars, for the reason given at the top of this section.
- **Coherence on the small synthetic cases:** `syn-video` −5.8, `syn-still` −2.9, `syn-chars`
  −2.0. Neither change explains it on its own.
  - With the bars back: 39.1, 52.1 and 61.8.
  - With the old forest colours instead: 38.0, 54.4 and 60.6.

  These cases draw from a corpus of two 320×180 renders, so any change to the painted forest
  moves them by a few points. Their patch error fell by a quarter at the same time.
- **Flicker median:** `syn-video` +0.07, `syn-chars` +0.07.
- **`fight-learn` layout −1.8.**

## Round 4: the forest's shapes

Side by side with the reference, the forest's colours were close but its shapes read as
rendered rather than painted:

- the ruins were ruled boxes;
- the near grass was a row of even dark spikes;
- the paving joints were dark lines, like ink;
- leaf masses broke at their edges into round dots;
- the near trunk forked into a Y of two thick, straight limbs.

The changes, each measured on seeds the fit never saw (3, 5, 19, 77) at 960×540 and listed
in the order they were added:

| change | forest | second prompt |
|---|---|---|
| committed (round 3) | 87.35 | 75.37 |
| **weathered stones:** each ruin block is a distance field, its arrises worn round, its faces eroded in broad shallow hollows and finely pitted; lit by the field's own gradient | 87.15 | 75.21 |
| **thin grass in clumps:** blades a third as wide, of uneven height, a few catching the sun; few stand on the paved way | 87.51 | 75.55 |
| **grassy joints:** a hand wide and green, not dark lines | 87.71 | 75.75 |
| **pointed leaves:** each fine cell of a leaf mass holds one pointed leaf turned its own way, not a round dot | 87.79 | 75.83 |
| **a straight near trunk:** it forks above the frame, so it rises out of the picture as the reference's do | 87.77 | 75.73 |
| **slimmer forks on the farther trees:** they fork inside their crowns | 87.79 | 75.74 |

The stones alone measure a little lower (−0.20 and −0.16). The last two changes measure level,
within the spread between seeds. They were kept because the reference's trunks are straight
and its branches slender. The likeness measure works on colour and texture statistics at
320×180, where it cannot see a shape.

**A blade is at least about a pixel wide at its foot.** At 320×180 the thin blades came out
under a pixel wide and vanished. That cost `syn-chars` 3.5 points of layout on its own: the
bold dark spikes had been shapes the synthesiser could copy. A painter working that small lays
fewer, bolder strokes, so a blade's foot is now at least 1.6 / (frame height) of the screen
across. At 540 lines and up nothing changes. The minimum takes `syn-chars` layout back from
68.46 to 70.99.

Rejected in this round:

- **A stronger leaf fringe** (leaves weigh 0.28 in a mass's edge instead of 0.18): −0.33
  and −0.49.
- **Bushes far down the way** (at 22 and 32 m), so no bare ground meets the sky between the
  trunks. Three variants, all lower:
  - dark: −0.53, −0.87;
  - hazed: −0.17, −0.28;
  - the far band only: −0.35, −0.13.
- **Softer dark gaps inside the leaf masses:** +0.01 and −0.01, level.
- **Thin spreading branches under the middle-distance crowns:** they drew in front of their
  own crowns as straight sticks. Rejected on sight.
- **A colour refit** of the stone, the grass and the moss for the new shapes: no move gained
  more than 0.15, so the colours stay.
- **In the hallway, no dust motes** (−0.46: the measure likes their fine texture) and **a
  glossier floor** (+0.09, within noise).

The hallway is unchanged at 88.04.

Re-blessed on the same corpora:

| measure | `syn-still` | `syn-video` | `syn-chars` | `forest-540` | `fight-360` | `fight-learn` | `fight-learn-fill` |
|---|---|---|---|---|---|---|---|
| flicker median | — | 1.81 → 1.83 | 1.94 → 1.82 | — | 8.35 → 8.34 | 4.61 → 4.60 | 4.99 → 4.99 |
| flicker max | — | 3.74 → 3.66 | 8.11 → 7.50 | — | 31.10 → 31.11 | 33.49 → 33.46 | 31.23 → 31.33 |
| jumps | — | 0 → 0 | 0 → 0 | — | 13 → 13 | 7 → 7 | 7 → 7 |
| patch error | 0.0566 → 0.0576 | 0.0633 → 0.0660 | 0.0412 → 0.0423 | 0.0149 → 0.0147 | 0.0141 → 0.0138 | 0.0189 → 0.0188 | 0.0163 → 0.0164 |
| coherence | 38.1 → 36.3 | 52.5 → 49.7 | 59.8 → 61.0 | 54.2 → 54.2 | 39.8 → 39.3 | 44.9 → 44.2 | 44.8 → 44.7 |
| coherence among detail | 45.7 → 43.7 | 61.9 → 60.0 | 67.4 → 69.1 | 57.0 → 57.2 | 44.1 → 43.7 | 51.8 → 51.3 | 52.8 → 52.8 |
| layout | 98.43 → 98.40 | 98.74 → 98.64 | 73.26 → 70.99 | 95.16 → 95.36 | 47.85 → 46.17 | 53.90 → 52.25 | 48.73 → 47.12 |

The likeness cases at their own settings (960×540, the fit's seeds):

| case | palette | hue | tone | texture | spectrum |
|---|---|---|---|---|---|
| `ref-forest` | 68.97 → 69.36 | 92.76 → 92.16 | 85.18 → 85.39 | 96.70 → 96.08 | 93.89 → 97.85 |
| `ref-hallway` | 71.77 → 71.77 | 84.56 → 84.56 | 91.22 → 91.22 | 93.42 → 93.42 | 99.18 → 99.18 |

What got better:

- **Forest likeness on unseen seeds:** +0.44 and +0.37 (the step table above).
- **`ref-forest` spectrum:** +4.0. Palette +0.4, tone +0.2.
- **Patch error:** −2% on `fight-360`, −1% on `forest-540`.
- **`syn-chars`:** coherence +1.2, coherence among detail +1.7, flicker maximum 8.11 → 7.50,
  flicker median 1.94 → 1.82.
- **`forest-540` layout:** +0.2.

What got worse, and is now what the next changes are measured against:

- **`syn-chars` layout −2.3 (73.26 → 70.99): the thin grass.** The bisect below puts
  −3.2 of it on the grass, which the minimum blade width then wins back in part.
- **Fight layouts −1.6 to −1.7 on all three cases.** The fight arena is the forest template in
  autumn, so its guide now has the straight near trunk and the thin grass. That the thin
  grass costs the most here, as it does on `syn-chars`, is an assumption: the fight cases were
  not bisected (each run takes six minutes).
- **Fight coherence:** −0.5, −0.7 and −0.1. `fight-learn` fails the gate at 44.2 against 44.9.
- **Coherence on the small synthetic stills and video:** `syn-still` −1.8, `syn-video` −2.8.
  Patch error +2% and +4%. `syn-video` flicker mean 2.08 → 2.16.
- **`ref-forest` hue −0.6, texture −0.6.**

The bisect ran the three synthetic cases on each build in the order the changes went in.
Coherence moves 1 to 3 points at every step, in both directions, so no single change
accounts for the loss. It reads as noise in a 320×180 measure, but that is an assumption.

| build | `syn-still` coherence | `syn-video` coherence | `syn-chars` coherence | `syn-chars` layout |
|---|---|---|---|---|
| committed (round 3) | 38.1 | 52.5 | 59.8 | 73.26 |
| + stones | 37.9 | 53.9 | 59.3 | 73.55 |
| + grass | 36.0 | 50.4 | 60.0 | 70.03 |
| + joints | 37.2 | 53.0 | 59.6 | 70.27 |
| + leaves | 39.0 | 51.0 | 60.6 | 69.35 |
| + trunk | 36.8 | 51.0 | 59.3 | 68.49 |
| + far forks | 35.8 | 51.6 | 59.7 | 68.46 |
| + minimum blade width (this round) | 36.3 | 49.7 | 61.0 | 70.99 |

Every gated case paints its guide with the painter, so a painter change moves them all, as it
did in rounds 2 and 3. The changes were kept for the measure this work is about, likeness to
the reference on unseen seeds, which they raise. The losses above are what the next round
must clear.

## Drawn anime characters: the fight guides changed

Characters are now drawn as anime characters rather than stroked limbs. The drawing has:
- a neck, a torso with chest, waist and hips, thighs and calves, and hands;
- an anime head: a cranium tapering to a pointed chin, lidded eyes with lashes, iris, pupil, highlights and blinks;
- a fringe of pointed locks and falling back hair;
- garments cut to the body, including the sailor uniform and the gakuran.

The scenery cases and the forest reference stay **IDENTICAL**. The cases whose guide draws a
character were re-blessed on the same corpora:

| measure | `syn-chars` | `fight-360` | `fight-learn` | `fight-learn-fill` |
|---|---|---|---|---|
| flicker median | 1.82 → 1.94 | 8.34 → 4.45 | 4.60 → 9.48 | 4.99 → 9.39 |
| flicker max | 7.50 → 7.66 | 31.11 → 32.90 | 33.46 → 28.53 | 31.33 → 27.41 |
| jumps | 0 → 0 | 13 → 5 | 7 → 15 | 7 → 13 |
| patch error | 0.0423 → 0.0415 | 0.0138 → 0.0144 | 0.0188 → 0.0150 | 0.0164 → 0.0095 |
| coherence | 61.0 → 60.2 | 39.3 → 39.0 | 44.2 → 38.6 | 44.7 → 38.9 |
| coherence among detail | 69.1 → 68.7 | 43.7 → 43.4 | 51.3 → 43.1 | 52.8 → 44.4 |
| layout | 70.99 → 71.15 | 46.17 → 42.71 | 52.25 → 32.05 | 47.12 → 27.40 |

What got better:
- **`fight-360` is steadier.** Median flicker fell 47% and jumps fell from 13 to 5.
- **The learned fights match the corpus more closely.** Patch error fell 20% and 42%, and maximum flicker fell by 4–5.
- **`syn-chars`.** Patch error fell 2% and layout rose 0.2.

What got worse, and is what the next change to the fight cases is measured against:
- **The fights learned from the source clips flicker twice as much.** Their median rose 4.6 → 9.5 and 5.0 → 9.4. Jumps rose from 7 to 15 and 13, coherence fell about 6 points, and layout fell 20 points.
  - The painted guide itself is no less steady. A 4 s, 12 fps render of the fight prompt changes by a median of 10.65 per frame before and 10.54 after.
  - The loss is therefore in how the synthesiser follows the new drawing. It now copies full-body fighters from the clips where it used to copy one large head (seen in the kept frames, not measured), and it switches between source shots more often.
  - Keeping full-body fighters on a steady reference is the open character-slot work.
- **`fight-360`.** Layout −3.5, maximum flicker +1.8, patch error +4%.
- **`syn-chars`.** Median flicker +0.12 and coherence −0.8.

Two other results from this round:
- **The hallway colour refit was rejected.** It was a colour refit for the round-5 framing (`corr.ambient`, `corr.wall`, `corr.window_wall`, `corr.haze`, `corr.floor_gloss` and others). On the gate's unseen seeds it raised tone (+3.2), texture (+2.4) and spectrum (+3.3), but lowered hue (−6.2), palette (−1.8) and framing (−8.3). Its mean fell, so the committed values stay. `ref-hallway` renders identically to the previous commit and is still not re-blessed while round 5 continues.
- **A bug the gate caught.** While this work was in progress, the word "school" in "an anime school hallway at sunset" put a uniformed student into an empty hall. "School" is a place: only a named person, or a garment such as "uniform", brings a character in.

## Characters that stand, walk and talk naturally

The poses changed:
- Standing figures no longer keep their hands on their hips. Their arms hang, their hands clasp in front of the waist, or one hand rests on the hip.
- Walkers swing hanging arms, and runners pump bent ones.
- Talking figures gesture, nod and turn their heads to each other.

The drawn arms changed too: slimmer, tapered, with a forearm swell, hanging from narrower, sloped shoulders on girls.

The scenery cases and `ref-forest` stay **IDENTICAL**. The character cases were re-blessed:

| measure | `syn-chars` | `fight-360` | `fight-learn` | `fight-learn-fill` |
|---|---|---|---|---|
| flicker median | 1.94 → 1.93 | 4.45 → 4.44 | 9.48 → 9.50 | 9.39 → 9.40 |
| flicker max | 7.66 → 7.61 | 32.90 → 32.88 | 28.53 → 28.62 | 27.41 → 27.37 |
| jumps | 0 → 0 | 5 → 5 | 15 → 14 | 13 → 13 |
| patch error | 0.0415 → 0.0410 | 0.0144 → 0.0144 | 0.0150 → 0.0150 | 0.0095 → 0.0095 |
| coherence | 60.2 → 59.8 | 39.0 → 39.0 | 38.6 → 38.6 | 38.9 → 38.9 |
| coherence among detail | 68.7 → 67.9 | 43.4 → 43.5 | 43.1 → 43.1 | 44.4 → 44.5 |
| layout | 71.15 → 70.99 | 42.71 → 42.68 | 32.05 → 31.97 | 27.40 → 27.32 |

- **The fights barely move.** The arms are drawn thinner, but the fight poses are unchanged.
- **`syn-chars`.** It learns from and draws standing characters, so it moves most.
  - Better: patch error −1.2% and flicker slightly lower.
  - Worse: coherence among detail −0.8, overall coherence −0.4 and layout −0.16. The coherence-among-detail drop is past its tolerance, and it is what the next change is measured against.
- **Timing.** This run shared the machine with video renders, so its timings were not blessed. The previous timing references were kept.

The gate has no conversation case. The unit suite covers conversations:
- no two speakers at once, and both take turns;
- mouths open only while speaking, within 0 to 1;
- the speaking hand rises to chest height, and standing hands rest low;
- bone lengths are kept while talking;
- the talk words bind.

## Robots drawn as machines, and corpus characters that stay in their shot

**The guide changed.** Every fight case prompts "a girl with a sword fights a robot". Until now
the robot was drawn as a second girl. It is now drawn as a machine: a 2.1 m armoured robot with
a visor head and glowing eyes (see the README's "Robots"). The scenery cases and `ref-forest`
stay **IDENTICAL**. `dlay` was also restructured to free registers sooner, and the scenery
digests confirm that this alone changed no pixel.

**The robot exposed a SYNTH fault.** With the new guide, SYNTH chose a different corpus
character for the robot: the mecha from the user's clip. Each subject slot steps through its
character's source clip every 0.25 s, and that clip cuts between shots, so the character
jumped between shots every three frames. The robot drawing alone gave 30 jumps on each fight
case (`robot only` below). Two changes in `follow_figures` (`src/synth/synth.c`) fix it:
- **`SRC_CUT` (0.45).** A slot steps only within its own shot. Its span ends where the shot descriptor of two consecutive corpus frames changes by more than 0.45. Over the `chars360` corpus, consecutive frames 0.25 s apart have a median distance of 0.22, and 0.45 marks the most abrupt 30%.
- **`SLOT_TRACK` (1.2, was 2.5).** A slot steps only to a frame where its character plausibly continues: a similar silhouette, place and size. Otherwise it holds its frame. At 2.5, a silhouette with no overlap still passed.

Against the same robot guide, these changes cut jumps by about two thirds and raise coherence
by about 3 points on all three fight cases. Patch error rises 6–16%, because a held frame fits
the moving guide less closely.

| measure | case | baseline (girl vs "robot" girl) | robot only | robot + SYNTH fix (blessed) |
|---|---|---|---|---|
| flicker median | `fight-360` | 4.44 | 7.64 | 5.81 |
| | `fight-learn` | 9.50 | 7.81 | 5.42 |
| | `fight-learn-fill` | 9.40 | 7.73 | 5.46 |
| flicker mean | `fight-360` | 6.20 | 13.03 | 8.99 |
| | `fight-learn` | 10.88 | 13.22 | 9.15 |
| | `fight-learn-fill` | 10.51 | 12.86 | 8.85 |
| flicker max | `fight-360` | 32.88 | 32.38 | 34.44 |
| | `fight-learn` | 28.62 | 35.43 | 36.43 |
| | `fight-learn-fill` | 27.37 | 34.47 | 34.16 |
| jumps | `fight-360` | 5 | 30 | 11 |
| | `fight-learn` | 14 | 30 | 12 |
| | `fight-learn-fill` | 13 | 31 | 12 |
| patch error | `fight-360` | 0.0144 | 0.0126 | 0.0135 |
| | `fight-learn` | 0.0150 | 0.0130 | 0.0138 |
| | `fight-learn-fill` | 0.0095 | 0.0092 | 0.0106 |
| coherence | `fight-360` | 39.0 | 39.4 | 42.5 |
| | `fight-learn` | 38.6 | 39.3 | 42.4 |
| | `fight-learn-fill` | 38.9 | 39.8 | 42.5 |
| coherence among detail | `fight-360` | 43.5 | 43.9 | 46.6 |
| | `fight-learn` | 43.1 | 43.8 | 46.5 |
| | `fight-learn-fill` | 44.5 | 45.0 | 47.2 |
| layout | `fight-360` | 42.68 | 31.57 | 31.57 |
| | `fight-learn` | 31.97 | 29.14 | 29.14 |
| | `fight-learn-fill` | 27.32 | 25.66 | 25.66 |

Against the old baseline:
- **The real-footage fight corpus is steadier.** On `fight-learn` and `fight-learn-fill`, median flicker falls 9.5 → 5.4, mean flicker falls, jumps fall 14 → 12 and 13 → 12, and coherence rises about 4 points. Flicker max rises by about 7. `fight-learn-fill`'s patch error rises 11%.
- **`fight-360` is less steady than before.** Median flicker rises 4.44 → 5.81 and jumps rise 5 → 11. Coherence rises 3.5 points, and patch error falls 6%.
- **Layout falls on every fight case:** −11.1 on `fight-360`, −2.8 and −1.7 on the others. Layout correlates SYNTH's first frame with the guide's, and both changed. For the robot's place, the first frame is now a full-body mecha and a girl from the user's mecha clip. Before, it was a close-up of a corpus character's hair. That is a better frame to look at, and it scores lower. The fault behind both is the open character-slot work (task 29): the corpus characters are placed by subject, not composed into the guide's shot.
- **Timing.** This run had the machine to itself. `fight-learn` and `fight-learn-fill` took about 115 s, against about 80 s at the last blessing, in both runs with the robot. `ref-forest`, whose output is identical, also ran 50% slower in this run, so part of that is the machine. The new timings were blessed as measured.

The gate has no robot case of its own. The unit suite covers robots:
- "robot", "mecha", "android", "cyborg" and "droid" bind, and a robot fights, walks and talks;
- a colour just before the word colours the robot, not the person named before it;
- the robot's program compiles and verifies in the hall, the scene that leaves it the fewest free registers;
- it renders the same on 1 and 4 threads, and is drawn differently from a person in the same shot;
- it speaks in its own voice.

`ref-hallway` was not re-blessed. Its numbers equal the previous run's, and round 5 of the hall
is still open.

## Held weapons: the fight guides changed again

**The guide changed.** Every fight case prompts "a girl with a sword fights a robot". "Sword"
was not a bound word, so the girl held nothing. She now holds a katana in both hands. Her
punches become cuts, each swing leaves a slash, and the pair stands farther apart (see the
README's "Weapons"). Binding the word also changed the prompt's world. An unbound word
perturbs the seed, and "sword" no longer does, so the sunlit autumn grove became a night forest
with autumn foliage. The six other cases stay **IDENTICAL**.

To separate the two changes, a variant binary bound the word but drew no weapon (`new world,
no weapon` below). It was built only for this measurement and is not in the tree.

| measure | case | baseline (old world) | new world, no weapon | new world + sword (blessed) |
|---|---|---|---|---|
| flicker median | `fight-360` | 5.81 | 6.15 | 4.34 |
| | `fight-learn` | 5.42 | 4.09 | 4.35 |
| | `fight-learn-fill` | 5.46 | 4.29 | 4.59 |
| flicker mean | `fight-360` | 8.99 | 7.39 | 5.07 |
| | `fight-learn` | 9.15 | 4.63 | 5.08 |
| | `fight-learn-fill` | 8.85 | 4.93 | 5.41 |
| flicker max | `fight-360` | 34.44 | 28.11 | 16.02 |
| | `fight-learn` | 36.43 | 14.41 | 16.07 |
| | `fight-learn-fill` | 34.16 | 16.21 | 17.38 |
| jumps | `fight-360` | 11 | 2 | 0 |
| | `fight-learn` | 12 | 0 | 0 |
| | `fight-learn-fill` | 12 | 0 | 0 |
| patch error | `fight-360` | 0.0135 | 0.0132 | 0.0080 |
| | `fight-learn` | 0.0138 | 0.0108 | 0.0081 |
| | `fight-learn-fill` | 0.0106 | 0.0097 | 0.0072 |
| coherence | `fight-360` | 42.5 | 40.4 | 39.5 |
| | `fight-learn` | 42.4 | 40.3 | 40.1 |
| | `fight-learn-fill` | 42.5 | 41.1 | 40.3 |
| coherence among detail | `fight-360` | 46.6 | 45.8 | 40.5 |
| | `fight-learn` | 46.5 | 45.6 | 42.4 |
| | `fight-learn-fill` | 47.2 | 46.2 | 42.0 |
| layout | `fight-360` | 31.57 | 24.53 | 19.06 |
| | `fight-learn` | 29.14 | 32.59 | 20.04 |
| | `fight-learn-fill` | 25.66 | 28.00 | 14.64 |

What each change did:
- **The new world alone** steadied the real-footage corpus. On `fight-learn` and `fight-learn-fill`, jumps fall from 12 to 0 and mean flicker roughly halves. Patch error falls 22% and 9%, and layout rises 2.3–3.5 points. Coherence falls 1.4–2.1 points on all three cases, and `fight-360` loses 7 points of layout.
- **The sword** lowers patch error by a further 25–39% on every case. On `fight-360` it also cuts median flicker from 6.15 to 4.34 and jumps from 2 to 0. It costs 3.2–5.3 points of coherence among detail and 5–13 points of layout. On the real-footage corpus, median flicker rises 0.26–0.30, still well below the old baseline.

Against the old baseline:
- **Steadier on every case.**
  - Jumps fall from 11–12 to 0.
  - Median flicker falls from 5.4–5.8 to 4.3–4.6.
  - Mean flicker falls from about 9 to about 5.
  - Flicker max falls from about 35 to 16–17.
- **Patch error falls 32–41%.**
- **Worse:**
  - Coherence falls 2.2–3.0 points.
  - Coherence among detail falls 4.1–6.1 points.
  - Layout falls 9.1–12.5 points.

**Why layout falls.** In both new-world runs, SYNTH's first frame is a corpus close-up from the
user's mecha clip that shares none of the guide's composition. With the sword it is a close-up
of hair. Without it, it is a full-body mecha, which scores higher. Which corpus frame a
character slot takes depends on the guide's figure pixels, and the sword and the wider stance
change those pixels. The fault is the same open character-slot work (task 29) noted at the
robot blessing.

**Why coherence among detail falls: not measured.** One plausible cause is that the blade and
the slash are thin, bright detail that no corpus frame contains, but no run here tests that.

**Timing.** `fight-360` took 120 s, against 105 s at the last blessing. The other two cases
took 117 s and 123 s, against 117 s and 114 s. The new timings were blessed as measured.

**A fault this world exposed.** In the new world the girl's head is drawn as a blank pale disc,
with or without the sword. The no-weapon variant draws it the same way. The fault lies in how
this character is drawn, not in the weapon. It was not fixed in this round.

`ref-hallway` still reports the regression it reported before this change, with the same digest
as the previous run. Round 5 of the hall is still open.

## Seen from behind: the blank head was the back of her head

**The diagnosis.** The previous round recorded the sword girl's head as "a blank pale disc" and
called it a drawing fault. Rendering the same frame with other hair settings showed what it
was. The fight camera looks over her shoulder at the robot, so we see the back of her head.
With dark hair it reads as hair. Her near-white hair had no part lines and only a faint cel
band, so it read as a ball. Her long hair was laid behind her coat, so from behind only a
sliver of it showed.

**The guide changed** (see the README's "Seen from behind"):
- **The back of the head.** Part lines run from the crown, and lock tips end in points over darker hair beneath.
- **Hair over the back.** Seen from behind, long hair, a bob or a ponytail is laid over the back. The pass is weighted by how far the face is turned away and is skipped where the face is toward us.
- **Hair hangs.** The fall's axis swings 70% of the way to vertical, so hair falls toward the ground. This changes front views slightly too: `syn-chars` differs from its baseline in 26 guide pixels.

A new unit test dyes the girl's top a colour nothing else in the shot has, then counts how much
of it long hair hides compared with short hair. On an upright frame from behind, long hair must
hide at least 20% of her top. From the front, it must hide under 2%. Linked against the
previous library, the test fails: from behind, long hair hid 0 of 872 pixels of her top.

The gate: `syn-still`, `syn-video`, `forest-540` and `ref-forest` stay **IDENTICAL**.
`ref-hallway` reports the same regression as before, with the same digest. Four cases changed,
compared here with the weapons blessing:

| measure | `syn-chars` | `fight-360` | `fight-learn` | `fight-learn-fill` |
|---|---|---|---|---|
| flicker median | 1.934 → 1.936 | 4.344 → 4.344 | 4.349 → 4.388 | 4.589 → 4.608 |
| flicker max | 7.61 → 7.61 | 16.02 → 16.03 | 16.07 → 16.14 | 17.38 → 17.42 |
| patch error | 0.04103 → 0.04112 | 0.00798 → 0.00796 | 0.00813 → 0.00801 | 0.00722 → 0.00727 |
| coherence | 59.8 → 59.4 | 39.5 → 40.1 | 40.1 → 40.0 | 40.3 → 40.4 |
| coherence among detail | 67.9 → 67.9 | 40.5 → 41.8 | 42.4 → **41.4** | 42.0 → 42.4 |
| layout | 70.99 → 70.99 | 19.06 → 19.48 | 20.04 → 19.68 | 14.64 → 14.75 |

- **`fight-360` and `fight-learn-fill` pass and improve** on coherence (+0.6 and +0.1 points), coherence among detail (+1.3 and +0.4) and layout (+0.4 and +0.1). `fight-learn-fill`'s patch error rises 0.7%.
- **`fight-learn` fails one measure.** Its coherence among detail falls 1.0 point against a 0.5-point tolerance. Its patch error falls 1.5%, and median flicker rises 0.04, within tolerance.
- **`syn-chars` passes.** Coherence falls 0.4 points, within tolerance, after a 26-pixel change to the guide.

All four were re-blessed as measured. This round was kept for what the gate cannot measure:
the user's own fight prompt now draws a girl seen from behind, and the unit test pins that
behaviour. The `fight-learn` loss is the price recorded here. SYNTH's measures moved in both
directions over a guide change this small, as they did for the weapons, so they are not
evidence about whether the hair is drawn well.

**Timing.** `syn-chars` was blessed at 2.3 s, against 1.6 s before. Its output differs only
slightly from the previous blessing. In the check run, `syn-video` also ran 50% over its time
with an **IDENTICAL** output, so the slowdown is the machine's, not the code's.

## Tuning a default

A default changes only when a candidate passes every gated measure on every case. Nine
candidates were screened on five cases (`syn-still`, `syn-video`, `syn-chars`, `forest-540` and
`fight-360`), each against the defaults of the time (coherence 0.25):

| candidate | result | the measure that decided it |
|---|---|---|
| background plate 0.8 for scenery too | rejected | layout −27 to −39 points on the scenery cases: the plate's corpus frame replaced the prompt's composition |
| plate 0.8 + coherence 0.55, and also with structure 0.7 | rejected | layout −27 to −44 points, although patch error fell 32–83% and coherence rose 12–35 points |
| structure 0.7 (less guide weight) | rejected | coherence −3.1 to −4.4 points on the synthetic scenery cases; `syn-chars` layout −2.45 |
| coherence 0.55 | rejected | flicker: `syn-video` max +0.84, `fight-360` median +0.32 |
| coherence 0.45 | rejected | flicker on `syn-video` and `fight-360`, and one more jump |
| coherence 0.55 at a shot's start, 0.25 within a shot | rejected | the fight camera's cuts make most frames shot starts, so the fight measures as at 0.55 (median flicker +0.32), plus one jump |
| coherence 0.35 | rejected | `fight-360` median flicker +0.054 (tolerance 0.05) |
| **coherence 0.30** | **adopted** | passes on all seven cases |

The plate candidates are the reason `layout` exists. By patch error and coherence they were
the best candidates screened. By eye, a plated forest also looked richer. It was a corpus frame
drawn over the prompt.

Coherence 0.30 against 0.25, on all seven cases:

- **Better on every case:** patch error (−1.8% to −6.5%), coherence (+2.0 to +3.1 points) and coherence among atoms with drawn detail (+1.9 to +4.3 points).
- **Within tolerance:** layout moves −0.31 to +0.19 points and jumps are unchanged. Mean flicker falls or stays within +0.006.
- **Worst flicker margin:** `fight-360`'s median, +0.040 against a 0.05 tolerance.
- **Real-footage fight corpus:** median flicker falls, 11.58 → 11.44.
