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

A case whose corpus is missing or different is reported **SKIPPED**, never passed.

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
