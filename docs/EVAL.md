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
