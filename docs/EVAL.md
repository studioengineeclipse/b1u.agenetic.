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
the corpora. Each corpus is identified by its pack seal (SHA-256). A baseline applies only
to the exact corpus it was measured on; a case whose corpus is missing or different is
reported **SKIPPED**, never passed.

## Metrics

| metric | meaning | gated |
|---|---|---|
| digest | SHA-256 of the output frames: equal means nothing changed (**IDENTICAL**) | passes outright |
| flicker_median / mean / max | mean \|RGB difference\| between consecutive frames, 0..255 | may not grow beyond tolerance |
| jumps | frames that change by more than 20 | may not grow |
| patch_error | the synthesiser's final mean patch distance | may not grow by more than 2% |
| coherence | share of atoms continuing their neighbour's copy | may not drop by more than 0.5 points |
| detail | mean luminance gradient | reported only (sharper is not always better) |
| wall_s, peak_rss_mb | time and peak memory of that render's process | warn beyond 1.5× / 1.25×; fail with `--strict-perf` |

## Why it exists

Commit `0309189` shipped a regression: the fight benchmark's median flicker rose from 12.39 to
14.08, and its jumps from 10 to 12. The cause was removing the morphological opening from guide
figure masks during a debugging step whose hypothesis was later falsified. The gate rejects
that build (exit 1) and passes the fix (**IDENTICAL**).

The regressed build had a *lower* patch error (0.0215 vs 0.0250). That is why no single
metric is trusted alone.
