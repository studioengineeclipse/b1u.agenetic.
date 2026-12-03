#!/usr/bin/env python3
"""
B1U evaluation gate: measure renders, compare them with a blessed baseline, refuse regressions.

    python3 tools/eval/b1u_eval.py run   [--cases a,b] [--bin bin/b1u] [--json out.json]
    python3 tools/eval/b1u_eval.py check [--cases a,b] [--strict-perf]   # exit 1 on regression
    python3 tools/eval/b1u_eval.py bless [--cases a,b]                   # write the baseline

Cases live in tools/eval/cases.json. A case's corpus is either "@synthetic" (built here from
two B1U renders, so the gate runs anywhere) or a path that may use $VARS (for corpora learned
from private material, e.g. B1U_EVAL_CORPORA=/path). A baseline applies only to the exact
corpus it was measured on: corpora are identified by their pack seal (SHA-256), and a case
whose corpus is missing or differs is reported SKIPPED, never passed.

What is measured (and why):
  identical      output digest equals the baseline's: the strongest statement, nothing changed
  flicker_*      mean |RGB difference| between consecutive frames (0..255): median, mean, max,
                 and jumps (frames changing by more than 20) -- temporal stability
  patch_error    the synthesiser's final mean patch distance -- fit of output to corpus
  coherence      share of atoms continuing their neighbour's copy -- intact drawn structure
  detail         mean luminance gradient -- reported, not gated (sharper is not always better)
  wall_s, peak_rss_mb   cost; warnings unless --strict-perf
A regression in a deterministic metric fails the check; an unchanged digest passes outright.
"""
import argparse
import hashlib
import json
import os
import re
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))

try:
    import numpy as np
    from PIL import Image
except ImportError as e:  # the gate needs both; say so plainly
    sys.stderr.write("b1u_eval: needs numpy and Pillow (%s)\n" % e)
    sys.exit(2)

# tolerances for deterministic metrics (values may only get worse by this much)
TOL = {"flicker_median": 0.05, "flicker_mean": 0.05, "flicker_max": 0.5, "jumps": 0,
       "patch_error_rel": 0.02, "coherence_pts": 0.5}
PERF = {"wall_s": 1.5, "peak_rss_mb": 1.25}


def pack_seal(path):
    """the SHA-256 a .b1w pack is sealed with (its last 32 bytes, after "SEAL")"""
    with open(path, "rb") as f:
        f.seek(-36, os.SEEK_END)
        tail = f.read(36)
    if tail[:4] != b"SEAL":
        raise ValueError("%s is not a sealed .b1w pack" % path)
    return tail[4:].hex()


def run_child(cmd, log):
    """run cmd, its stderr to log; return (exit code, wall seconds, peak RSS MB of that child)"""
    t0 = time.time()
    with open(log, "w") as lf:
        p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=lf)
        _, status, ru = os.wait4(p.pid, 0)
    return os.waitstatus_to_exitcode(status), time.time() - t0, ru.ru_maxrss / 1024.0


SYNTHETIC = {
    # scenery only
    "@synthetic": [("a forest path with stone ruins anime", "forest ruins path stone trees"),
                   ("snowy mountains at dawn", "mountains snow lake")],
    # scenery plus B1U-drawn characters (inked, so the subject maps find them): exercises
    # character slots, compositing and the clean plate without any private material
    "@synthetic-chars": [("a forest path with stone ruins anime", "forest ruins path stone trees"),
                         ("a girl in a red kimono standing in a forest", "girl red kimono forest"),
                         ("a boy in a blue jacket standing in a forest", "boy blue jacket forest")],
}


def synthetic_corpus(b1u, work, which="@synthetic"):
    """a corpus made from B1U renders, captioned; deterministic"""
    out = os.path.join(work, which.strip("@") + ".b1w")
    if os.path.exists(out):
        return out
    srcs = SYNTHETIC[which]
    args = [b1u, "learn"]
    for i, (prompt, tags) in enumerate(srcs):
        # the scenery corpus keeps its original file names: learn records them in the pack,
        # so renaming would change the corpus seal and orphan its baseline
        stem = "src%d" % i if which == "@synthetic" else "%s-src%d" % (which.strip("@"), i)
        png = os.path.join(work, stem + ".png")
        rc, _, _ = run_child([b1u, "render", prompt, "-w", "320", "-h", "180", "--seed", str(11 + i), "-o", png],
                             os.path.join(work, stem + ".log"))
        if rc != 0:
            raise RuntimeError("could not render synthetic corpus source %d" % i)
        args += [png, "--tags", tags]
    args += ["-w", "320", "-h", "180", "-o", out]
    rc, _, _ = run_child(args, os.path.join(work, which.strip("@") + "-learn.log"))
    if rc != 0:
        raise RuntimeError("could not learn the synthetic corpus")
    return out


def load_frames(paths):
    return [np.asarray(Image.open(p).convert("RGB"), dtype=np.float32) for p in paths]


def measure_frames(frames):
    m = {}
    lum = [f @ np.array([0.299, 0.587, 0.114], np.float32) for f in frames]
    det = [float(np.abs(np.diff(L, axis=0)).mean() + np.abs(np.diff(L, axis=1)).mean()) for L in lum]
    m["detail"] = round(float(np.mean(det)), 4)
    if len(frames) > 1:
        d = np.array([np.abs(frames[i + 1] - frames[i]).mean() for i in range(len(frames) - 1)])
        m["flicker_median"] = round(float(np.median(d)), 4)
        m["flicker_mean"] = round(float(d.mean()), 4)
        m["flicker_max"] = round(float(d.max()), 4)
        m["jumps"] = int((d > 20).sum())
    m["frames"] = len(frames)
    return m


SYNTH_RE = re.compile(r"synth: ([\d.]+) ms, ([\d.]+) G lane-ops, mean patch error ([\d.]+), coherence ([\d.]+)%")


def run_case(case, b1u, work):
    corpus = case["corpus"]
    if corpus in SYNTHETIC:
        corpus = synthetic_corpus(b1u, work, corpus)
    else:
        corpus = os.path.expandvars(corpus)
        if "$" in corpus or not os.path.exists(corpus):
            return {"status": "SKIPPED", "reason": "corpus not available: %s" % case["corpus"]}
    seal = pack_seal(corpus)
    d = os.path.join(work, case["name"])
    os.makedirs(d, exist_ok=True)
    base = [b1u, case["kind"], case["prompt"], "-w", str(case["w"]), "-h", str(case["h"]), "--corpus", corpus]
    base += case.get("args", [])
    if case["kind"] == "render":
        out = os.path.join(d, "out.png")
        cmd = base + ["-t", str(case.get("t", 0)), "-o", out]
    else:
        out = os.path.join(d, "f")
        cmd = base + ["-d", str(case["d"]), "--fps", str(case["fps"]), "--no-audio", "-o", out]
    log = os.path.join(d, "stderr.log")
    rc, wall, rss = run_child(cmd, log)
    if rc != 0:
        return {"status": "ERROR", "reason": "exit %d (see %s)" % (rc, log)}
    files = [out] if case["kind"] == "render" else sorted(
        os.path.join(d, x) for x in os.listdir(d) if x.startswith("f_") and x.endswith(".png"))
    if not files:
        return {"status": "ERROR", "reason": "no output written"}
    h = hashlib.sha256()
    for p in files:
        with open(p, "rb") as f:
            h.update(f.read())
    m = measure_frames(load_frames(files))
    stats = SYNTH_RE.findall(open(log).read())
    if stats:
        last = stats[-1]
        m["patch_error"] = float(last[2])
        m["coherence"] = float(last[3])
    m.update({"digest": h.hexdigest(), "corpus_seal": seal, "wall_s": round(wall, 2), "peak_rss_mb": round(rss, 1),
              "status": "MEASURED"})
    return m


def compare(name, cur, ref, strict_perf):
    """-> (verdict, notes). verdict: IDENTICAL, PASS, REGRESSION, WARN, SKIPPED, NO_BASELINE"""
    if cur.get("status") != "MEASURED":
        return cur.get("status", "ERROR"), [cur.get("reason", "")]
    if ref is None:
        return "NO_BASELINE", ["bless this case to start gating it"]
    if ref.get("corpus_seal") != cur["corpus_seal"]:
        return "SKIPPED", ["corpus differs from the baseline's (seal %s.. vs %s..)" % (cur["corpus_seal"][:12], ref.get("corpus_seal", "?")[:12])]
    notes, bad, warn = [], False, False
    for k in ("flicker_median", "flicker_mean", "flicker_max", "jumps"):
        if k in ref and k in cur and cur[k] > ref[k] + TOL[k]:
            bad = True
            notes.append("%s %.4g > baseline %.4g" % (k, cur[k], ref[k]))
    if "patch_error" in ref and "patch_error" in cur and cur["patch_error"] > ref["patch_error"] * (1 + TOL["patch_error_rel"]) + 1e-6:
        bad = True
        notes.append("patch_error %.5f > baseline %.5f" % (cur["patch_error"], ref["patch_error"]))
    if "coherence" in ref and "coherence" in cur and cur["coherence"] < ref["coherence"] - TOL["coherence_pts"]:
        bad = True
        notes.append("coherence %.1f%% < baseline %.1f%%" % (cur["coherence"], ref["coherence"]))
    for k, f in PERF.items():
        if k in ref and ref[k] > 0 and cur[k] > ref[k] * f:
            warn = True
            notes.append("%s %.1f > %.1fx baseline %.1f" % (k, cur[k], f, ref[k]))
    if cur["digest"] == ref.get("digest"):
        return ("WARN" if warn and strict_perf else "IDENTICAL"), notes
    if bad:
        return "REGRESSION", notes
    if warn and strict_perf:
        return "REGRESSION", notes
    return ("WARN" if warn else "PASS"), notes


def main():
    ap = argparse.ArgumentParser(description="B1U evaluation gate")
    ap.add_argument("mode", choices=["run", "check", "bless"])
    ap.add_argument("--bin", default=os.path.join(ROOT, "bin", "b1u"))
    ap.add_argument("--cases", default="", help="comma-separated case names (default: all)")
    ap.add_argument("--case-file", default=os.path.join(HERE, "cases.json"))
    ap.add_argument("--baseline", default=os.path.join(HERE, "baseline.json"))
    ap.add_argument("--json", default="", help="also write the measurements here")
    ap.add_argument("--strict-perf", action="store_true", help="time/memory beyond tolerance fail the check")
    ap.add_argument("--keep", default="", help="keep outputs in this directory")
    a = ap.parse_args()
    cases = json.load(open(a.case_file))["cases"]
    if a.cases:
        want = set(a.cases.split(","))
        cases = [c for c in cases if c["name"] in want]
    work = a.keep or tempfile.mkdtemp(prefix="b1u-eval-")
    os.makedirs(work, exist_ok=True)
    base = json.load(open(a.baseline)) if os.path.exists(a.baseline) else {"cases": {}}
    results, verdicts = {}, {}
    for c in cases:
        r = run_case(c, a.bin, work)
        results[c["name"]] = r
        v, notes = compare(c["name"], r, base["cases"].get(c["name"]), a.strict_perf)
        verdicts[c["name"]] = v
        shown = {k: r[k] for k in ("flicker_median", "jumps", "patch_error", "coherence", "detail", "wall_s", "peak_rss_mb") if k in r}
        print("%-16s %-11s %s%s" % (c["name"], v, json.dumps(shown), ("  " + "; ".join(notes)) if notes else ""))
    if a.json:
        json.dump(results, open(a.json, "w"), indent=1, sort_keys=True)
    if a.mode == "bless":
        for k, r in results.items():
            if r.get("status") == "MEASURED":
                base["cases"][k] = r
        base["note"] = "blessed with tools/eval/b1u_eval.py bless; a case gates only against the corpus it was measured on"
        json.dump(base, open(a.baseline, "w"), indent=1, sort_keys=True)
        print("baseline written: %s" % a.baseline)
        return 0
    if a.mode == "check":
        if any(v in ("REGRESSION", "ERROR") for v in verdicts.values()):
            return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
